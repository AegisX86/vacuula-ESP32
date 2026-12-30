/*
 * Vacuula ESP32, Gen4 robot link
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of upstream server/src/vacuula_server/gen4/{init,handlers}.py
 */

/* Arduino.h must come before lwIP's socket headers. lwIP defines
   INADDR_NONE as a macro, which breaks Arduino's
   `extern const IPAddress INADDR_NONE` once ArduinoJson pulls Arduino.h in
   further down. */
#ifdef ARDUINO
#include <Arduino.h>
#endif

#include "gen4_server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <new>
#include <thread>

#include "config.h"
#include "headroom.h"
#include "jsonx.h"
#include "log.h"
#include "mapconv.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "packet.h"
#include "platform.h"
#include "registry.h"
#include "settings.h"
#include "sse.h"
#include "store.h"
#include "util.h"
#if defined(MBEDTLS_PSA_CRYPTO_C)
#include "psa/crypto.h"
#endif

static const char* TAG = "gen4";

#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL  /* a closed socket must not raise SIGPIPE on Linux */
#else
#define SEND_FLAGS 0
#endif

static constexpr size_t RECEIVE_BUFFER_BYTES = 4096;
static constexpr int WRITE_TIMEOUT_MS = 15000;

/* ---- Socket and TLS helpers ------------------------------------------------- */

static int tls_random(void*, unsigned char* out, size_t length) {
  plat::fill_random(out, length);
  return 0;
}

static std::string tls_error_text(int code) {
  char description[128];
  /* Our own socket callbacks return these. The board's mbedTLS has no text
     for them and printed "UNKNOWN ERROR CODE (004C)" when a robot was
     unplugged. */
  if (code == MBEDTLS_ERR_NET_RECV_FAILED) {
    snprintf(description, sizeof(description), "connection lost while receiving");
  } else if (code == MBEDTLS_ERR_NET_SEND_FAILED) {
    snprintf(description, sizeof(description), "connection lost while sending");
  } else if (code == MBEDTLS_ERR_NET_CONN_RESET) {
    snprintf(description, sizeof(description), "connection reset by the robot");
  } else {
#if defined(MBEDTLS_ERROR_C)
    mbedtls_strerror(code, description, sizeof(description));
#else
    snprintf(description, sizeof(description), "mbedTLS error");
#endif
  }
  char out[180];
  snprintf(out, sizeof(out), "-0x%04X %s", static_cast<unsigned>(-code), description);
  return out;
}

/* mbedTLS I/O callbacks on a non-blocking socket */
static int tls_send(void* context, const unsigned char* data, size_t length) {
  int socket_fd = *static_cast<int*>(context);
  ssize_t sent = ::send(socket_fd, data, length, SEND_FLAGS);
  if (sent >= 0) return static_cast<int>(sent);
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return MBEDTLS_ERR_SSL_WANT_WRITE;
  if (errno == EPIPE || errno == ECONNRESET) return MBEDTLS_ERR_NET_CONN_RESET;
  return MBEDTLS_ERR_NET_SEND_FAILED;
}

static int tls_receive(void* context, unsigned char* buffer, size_t length) {
  int socket_fd = *static_cast<int*>(context);
  ssize_t received = ::recv(socket_fd, buffer, length, 0);
  if (received >= 0) return static_cast<int>(received);  /* 0: the peer closed */
  if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return MBEDTLS_ERR_SSL_WANT_READ;
  if (errno == ECONNRESET) return MBEDTLS_ERR_NET_CONN_RESET;
  return MBEDTLS_ERR_NET_RECV_FAILED;
}

/* 1 when the socket is ready, 0 on timeout, -1 on error */
static int wait_for_socket(int socket_fd, bool for_reading, int timeout_ms) {
  fd_set sockets;
  FD_ZERO(&sockets);
  FD_SET(socket_fd, &sockets);
  struct timeval timeout;
  timeout.tv_sec = timeout_ms / 1000;
  timeout.tv_usec = (timeout_ms % 1000) * 1000;
  int ready = for_reading ? select(socket_fd + 1, &sockets, nullptr, nullptr, &timeout)
                          : select(socket_fd + 1, nullptr, &sockets, nullptr, &timeout);
  if (ready < 0 && errno == EINTR) return 0;
  return ready < 0 ? -1 : (ready > 0 ? 1 : 0);
}

/* Robot serials become directory names, so only plain identifiers pass. */
static bool valid_serial(const std::string& serial) { return is_safe_identifier(serial, GEN4_MAX_SERIAL_LENGTH); }

/* ---- Session -------------------------------------------------------------- */

RobotSession::RobotSession(int socket_fd, std::string peer_ip)
    : socket_fd_(socket_fd), peer_ip_(std::move(peer_ip)), connected_at_ms_(plat::uptime_ms()) {
  mbedtls_ssl_init(&ssl_);
  mbedtls_ssl_config_init(&ssl_config_);
  mbedtls_x509_crt_init(&certificate_);
  mbedtls_pk_init(&private_key_);
  last_receive_ms_ = connected_at_ms_;
}

RobotSession::~RobotSession() {
  mbedtls_ssl_free(&ssl_);
  mbedtls_ssl_config_free(&ssl_config_);
  mbedtls_x509_crt_free(&certificate_);
  mbedtls_pk_free(&private_key_);
  if (socket_fd_ >= 0) ::close(socket_fd_);
}

std::string RobotSession::serial() const {
  std::lock_guard<std::mutex> lock(serial_mutex_);
  return serial_;
}

bool RobotSession::enqueue(std::string json) {
  if (closing_) return false;
  std::lock_guard<std::mutex> lock(send_queue_mutex_);
  if (send_queue_.size() >= GEN4_SEND_QUEUE_MAX) return false;
  send_queue_.push_back(std::move(json));
  return true;
}

void RobotSession::close_after(const char* reason) {
  std::string who = serial();
  VLOGW(TAG, "closing %s (%s): %s", who.empty() ? "connection" : who.c_str(), peer_ip_.c_str(), reason);
  if (!who.empty()) g_events.add_note(who, std::string("link closed: ") + reason);
  closing_ = true;
}

bool RobotSession::tls_setup() {
  /* The Arduino build of mbedTLS frees the certificate and key after each
     handshake (CONFIG_MBEDTLS_DYNAMIC_FREE_CONFIG_DATA), so every session
     parses its own copy instead of sharing one config. */
  /* mbedTLS wants PEM text with its terminating NUL counted */
  const std::string& certificate_pem = settings().tls_certificate;
  const std::string& key_pem = settings().tls_private_key;
  if (certificate_pem.empty() || key_pem.empty()) {
    VLOGE(TAG, "no TLS certificate and key: write settings with the web flasher, or build with certs/");
    return false;
  }
  int result = mbedtls_x509_crt_parse(&certificate_, reinterpret_cast<const unsigned char*>(certificate_pem.c_str()),
                                      certificate_pem.size() + 1);
  if (result != 0) {
    VLOGE(TAG, "certificate parse failed: %s", tls_error_text(result).c_str());
    return false;
  }
  result = mbedtls_pk_parse_key(&private_key_, reinterpret_cast<const unsigned char*>(key_pem.c_str()), key_pem.size() + 1,
                                nullptr, 0, tls_random, nullptr);
  if (result != 0) {
    VLOGE(TAG, "private key parse failed: %s", tls_error_text(result).c_str());
    return false;
  }
  result = mbedtls_ssl_config_defaults(&ssl_config_, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM,
                                       MBEDTLS_SSL_PRESET_DEFAULT);
  if (result != 0) {
    VLOGE(TAG, "ssl_config_defaults: %s", tls_error_text(result).c_str());
    return false;
  }
  mbedtls_ssl_conf_rng(&ssl_config_, tls_random, nullptr);
  /* Upstream uses Python's default server context (TLS 1.2 and up). The
     Arduino mbedTLS build has TLS 1.3 disabled, so 1.2 it is. */
  mbedtls_ssl_conf_min_tls_version(&ssl_config_, MBEDTLS_SSL_VERSION_TLS1_2);
  mbedtls_ssl_conf_max_tls_version(&ssl_config_, MBEDTLS_SSL_VERSION_TLS1_2);
  /* Robots have no client certificate */
  mbedtls_ssl_conf_authmode(&ssl_config_, MBEDTLS_SSL_VERIFY_NONE);
  result = mbedtls_ssl_conf_own_cert(&ssl_config_, &certificate_, &private_key_);
  if (result != 0) {
    VLOGE(TAG, "ssl_conf_own_cert: %s", tls_error_text(result).c_str());
    return false;
  }
  result = mbedtls_ssl_setup(&ssl_, &ssl_config_);
  if (result != 0) {
    VLOGE(TAG, "ssl_setup: %s", tls_error_text(result).c_str());
    return false;
  }
  mbedtls_ssl_set_bio(&ssl_, &socket_fd_, tls_send, tls_receive, nullptr);
  return true;
}

bool RobotSession::handshake() {
  const int64_t started_ms = plat::uptime_ms();
  const int64_t deadline_ms = started_ms + GEN4_HANDSHAKE_TIMEOUT_S * 1000;
  for (;;) {
    int result = mbedtls_ssl_handshake(&ssl_);
    if (result == 0) break;
    if (result != MBEDTLS_ERR_SSL_WANT_READ && result != MBEDTLS_ERR_SSL_WANT_WRITE) {
      VLOGE(TAG, "TLS handshake with %s failed: %s", peer_ip_.c_str(), tls_error_text(result).c_str());
      return false;
    }
    if (plat::uptime_ms() > deadline_ms) {
      VLOGE(TAG, "TLS handshake with %s timed out", peer_ip_.c_str());
      return false;
    }
    if (wait_for_socket(socket_fd_, result == MBEDTLS_ERR_SSL_WANT_READ, 500) < 0) return false;
  }
  tls_info_ = std::string(mbedtls_ssl_get_version(&ssl_)) + " " + mbedtls_ssl_get_ciphersuite(&ssl_);
  VLOGI(TAG, "TLS up with %s in %lld ms (%s)", peer_ip_.c_str(),
        static_cast<long long>(plat::uptime_ms() - started_ms), tls_info_.c_str());
  return true;
}

bool RobotSession::write_all(const uint8_t* data, size_t length) {
  size_t written = 0;
  const int64_t deadline_ms = plat::uptime_ms() + WRITE_TIMEOUT_MS;
  while (written < length) {
    int result = mbedtls_ssl_write(&ssl_, data + written, length - written);
    if (result > 0) {
      plat::note_robot_send();
      written += static_cast<size_t>(result);
      continue;
    }
    if (result == MBEDTLS_ERR_SSL_WANT_WRITE || result == MBEDTLS_ERR_SSL_WANT_READ) {
      if (plat::uptime_ms() > deadline_ms) {
        VLOGE(TAG, "write to %s timed out", peer_ip_.c_str());
        return false;
      }
      if (wait_for_socket(socket_fd_, result == MBEDTLS_ERR_SSL_WANT_READ, 200) < 0) return false;
      continue;
    }
    VLOGE(TAG, "write to %s failed: %s", peer_ip_.c_str(), tls_error_text(result).c_str());
    return false;
  }
  return true;
}

bool RobotSession::send_packet(const uint8_t* body, size_t length) {
  /* Header and body in one write, like upstream's sendall(header + body),
     in case a robot expects them in the same TLS record. */
  std::string framed(4 + length, '\0');
  encode_packet_header(length, reinterpret_cast<uint8_t*>(&framed[0]));
  if (length) memcpy(&framed[4], body, length);
  return write_all(reinterpret_cast<const uint8_t*>(framed.data()), framed.size());
}

bool RobotSession::flush_send_queue() {
  for (;;) {
    std::string message;
    {
      std::lock_guard<std::mutex> lock(send_queue_mutex_);
      if (send_queue_.empty()) return true;
      message = std::move(send_queue_.front());
      send_queue_.pop_front();
    }
    if (!send_json(message)) return false;
  }
}

void RobotSession::run() {
  VLOGI(TAG, "connection from %s", peer_ip_.c_str());
  int flags = fcntl(socket_fd_, F_GETFL, 0);
  fcntl(socket_fd_, F_SETFL, flags | O_NONBLOCK);

  /* An exception here (out of memory, mostly) ends this connection only.
     The robot reconnects on its own. */
  try {
    if (tls_setup() && handshake()) {
      tls_up_ = true;
      receive_loop();
    }
  } catch (const std::bad_alloc&) {
    VLOGE(TAG, "out of memory serving %s, closing the link", peer_ip_.c_str());
  } catch (const std::exception& error) {
    VLOGE(TAG, "error serving %s: %s", peer_ip_.c_str(), error.what());
  } catch (...) {
    VLOGE(TAG, "unknown error serving %s", peer_ip_.c_str());
  }
  closing_ = true;
  if (tls_up_) mbedtls_ssl_close_notify(&ssl_);  /* best effort */

  std::string who = serial();
  if (who.empty()) {
    VLOGI(TAG, "connection from %s closed before login", peer_ip_.c_str());
    return;
  }
  try {
    if (g_registry.set_disconnected(who, this)) {
      g_events.add_note(who, "robot disconnected");
      VLOGI(TAG, "robot %s disconnected", who.c_str());
      notify_robots_changed();
    } else {
      VLOGI(TAG, "old connection of robot %s closed (it had already reconnected)", who.c_str());
    }
  } catch (...) {
    /* Nothing sensible left to do; the thread is ending anyway. */
  }
}

void RobotSession::receive_loop() {
  /* Small limit until the peer has logged in, see the header. */
  PacketAssembler assembler(GEN4_PRELOGIN_MAX_PACKET_BYTES);
  /* In PSRAM like the TLS buffers it is filled from */
  std::unique_ptr<uint8_t, void (*)(void*)> buffer(static_cast<uint8_t*>(plat::ps_alloc(RECEIVE_BUFFER_BYTES)),
                                                   plat::ps_free);
  if (!buffer) throw std::bad_alloc();
  last_heartbeat_sent_ms_ = plat::uptime_ms();
  auto deliver = [this, &assembler](uint8_t* data, size_t length) {
    on_packet(data, length);
    /* Raised right away, so a packet that follows the login in the same
       read is already measured against the full limit. */
    if (logged_in_) assembler.set_max_length(GEN4_MAX_PACKET_BYTES);
  };

  while (!closing_) {
    if (!flush_send_queue()) break;
    const int64_t now_ms = plat::uptime_ms();

    if (!logged_in_ && now_ms - connected_at_ms_ > GEN4_LOGIN_TIMEOUT_S * 1000) {
      VLOGW(TAG, "%s did not log in within %d s, dropping it", peer_ip_.c_str(), GEN4_LOGIN_TIMEOUT_S);
      break;
    }
    if (logged_in_ && now_ms - last_heartbeat_sent_ms_ >= GEN4_HEARTBEAT_INTERVAL_S * 1000) {
      const uint8_t heartbeat = 0x06;
      if (!send_packet(&heartbeat, 1)) break;
      last_heartbeat_sent_ms_ = now_ms;
      note_stack_headroom(ThreadKind::RobotLink);  /* every 30 s covers the uploads in between */
    }
    if (now_ms - last_receive_ms_ > GEN4_IDLE_TIMEOUT_S * 1000) {
      VLOGW(TAG, "nothing from %s for %d s, dropping the link", peer_ip_.c_str(), GEN4_IDLE_TIMEOUT_S);
      break;
    }
    if (!info_request_id_.empty() && now_ms - info_request_ms_ > GEN4_INFO_ROBOT_TIMEOUT_S * 1000) {
      VLOGE(TAG, "robot %s did not answer info.robot in time", serial().c_str());
      info_request_id_.clear();
    }

    /* Data may already sit decrypted inside mbedTLS, so only wait on the
       socket when it has nothing buffered. */
    if (mbedtls_ssl_get_bytes_avail(&ssl_) == 0 && !mbedtls_ssl_check_pending(&ssl_)) {
      int ready = wait_for_socket(socket_fd_, true, 50);
      if (ready < 0) break;
      if (ready == 0) continue;
    }

    int result = mbedtls_ssl_read(&ssl_, buffer.get(), RECEIVE_BUFFER_BYTES);
    if (result > 0) {
      last_receive_ms_ = plat::uptime_ms();
      plat::note_robot_receive();
      auto status = assembler.feed(buffer.get(), static_cast<size_t>(result), deliver);
      if (status == PacketAssembler::Result::TooLarge) {
        VLOGE(TAG, "%s (%s) announced a %u byte packet, the limit is %u", serial().c_str(), peer_ip_.c_str(),
              static_cast<unsigned>(assembler.rejected_length()),
              static_cast<unsigned>(logged_in_ ? GEN4_MAX_PACKET_BYTES : GEN4_PRELOGIN_MAX_PACKET_BYTES));
        close_after("packet too large");
        break;
      }
      if (status == PacketAssembler::Result::NoMemory) {
        VLOGE(TAG, "out of memory for a %u byte packet from %s (free PSRAM %u, largest block %u)",
              static_cast<unsigned>(assembler.rejected_length()), peer_ip_.c_str(),
              static_cast<unsigned>(plat::free_psram()), static_cast<unsigned>(plat::largest_psram_block()));
        close_after("out of memory for a packet");
        break;
      }
      continue;
    }
    if (result == MBEDTLS_ERR_SSL_WANT_READ || result == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
    if (result == 0 || result == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || result == MBEDTLS_ERR_NET_CONN_RESET ||
        result == MBEDTLS_ERR_SSL_CONN_EOF) {
      VLOGI(TAG, "%s closed the connection", peer_ip_.c_str());
      break;
    }
    VLOGE(TAG, "read from %s failed: %s", peer_ip_.c_str(), tls_error_text(result).c_str());
    break;
  }
}

void RobotSession::on_packet(uint8_t* data, size_t length) {
  if (closing_) return;  /* more packets can follow in the same read */
  packets_received_++;
  if (length == 1 && data[0] == 0x06) {
    heartbeats_received_++;
    VLOGD(TAG, "heartbeat from %s", serial().c_str());
    return;
  }
  if (length == 1 && data[0] == 0x00) {
    VLOGI(TAG, "CLOSE from %s", serial().c_str());
    closing_ = true;
    return;
  }
  if (length == 0) return;
  on_json(data, length);
}

/* A short, printable excerpt of a packet for the log */
static std::string preview(const uint8_t* data, size_t length, size_t limit) {
  std::string text(reinterpret_cast<const char*>(data), length > limit ? limit : length);
  for (char& symbol : text)
    if (symbol < 0x20 || symbol > 0x7E) symbol = '.';
  return text + (length > limit ? "..." : "");
}

void RobotSession::on_json(uint8_t* data, size_t length) {
  const char* text = reinterpret_cast<const char*>(data);

  /* Strict check first; see json_validate() for why ArduinoJson alone
     isn't enough. Big packets (maps.create with both maps inside) are only
     validated, small ones are also compacted so they can be forwarded. */
  const bool big = length > GEN4_BIG_JSON_BYTES;
  std::string compact;
  if (!json_validate(text, length, big ? nullptr : &compact)) {
    VLOGW(TAG, "invalid JSON packet (%u bytes) from %s: %s", static_cast<unsigned>(length),
          logged_in_ ? serial().c_str() : peer_ip_.c_str(), preview(data, length, 80).c_str());
    if (!logged_in_) close_after("first message was not valid JSON");
    return;
  }

  JsonDocument document(BigAllocator::instance());
  DeserializationError error;
  if (big) {
    /* Keep the multi-megabyte map blobs out of the document; they are
       decoded straight from the packet buffer. */
    JsonDocument filter;
    filter["type"] = true;
    filter["id"] = true;
    filter["code"] = true;
    filter["to"] = true;
    error = deserializeJson(document, text, length, DeserializationOption::Filter(filter),
                            DeserializationOption::NestingLimit(32));
  } else {
    error = deserializeJson(document, compact, DeserializationOption::NestingLimit(32));
  }
  if (error) {
    VLOGW(TAG, "could not parse a %u byte packet from %s: %s", static_cast<unsigned>(length),
          logged_in_ ? serial().c_str() : peer_ip_.c_str(), error.c_str());
    if (!logged_in_) close_after("first message could not be parsed");
    return;
  }

  /* The first message must be the login, as upstream expects. Anything
     else before it is refused: there is no robot to file it under. */
  if (!logged_in_) {
    if (document["signature"].isNull() || !document["serial"].is<const char*>()) {
      close_after("first message was not a login");
      return;
    }
    /* Read from the text, not as a C string: an escaped NUL ("\u0000")
       would otherwise cut the serial short and slip past the check. */
    std::string login_serial = json_string(json_member(json_span(compact.data(), compact.size()), "serial"));
    if (!valid_serial(login_serial)) {
      VLOGE(TAG, "login from %s with an unusable serial \"%s\"", peer_ip_.c_str(),
            preview(reinterpret_cast<const uint8_t*>(login_serial.data()), login_serial.size(), 80).c_str());
      close_after("serial number has characters this server doesn't accept");
      return;
    }
    handle_login(login_serial);
    return;
  }

  const std::string type = document["type"] | "";
  const std::string id = document["id"] | "";
  const std::string who = serial();

  /* What upstream passes on is json.dumps(json.loads(packet)); doing the
     same keeps the bytes the web app sees identical. */
  auto as_upstream_writes_it = [&]() { return python_json_dumps(json_span(compact.data(), compact.size())); };

  if (type == "event") {
    if (big) {
      VLOGW(TAG, "event from %s is %u bytes, ignoring it", who.c_str(), static_cast<unsigned>(length));
      return;
    }
    VLOGI(TAG, "event from %s: %s", who.c_str(), preview(data, length, 160).c_str());
    std::string event = as_upstream_writes_it();
    g_events.add(who, event);
    publish_robot_event(who, event);
  } else if (type == "response") {
    int code = document["code"] | 0;
    if (!info_request_id_.empty() && id == info_request_id_) {
      info_request_id_.clear();
      handle_info_robot_reply(code, document["body"]["serial_number"] | "");
      return;
    }
    if (big) {
      VLOGW(TAG, "response %s from %s is %u bytes, too large to pass on", id.c_str(), who.c_str(),
            static_cast<unsigned>(length));
      g_registry.fulfill(id, 502, "{\"error\": \"robot response too large\"}");
      return;
    }
    if (!g_registry.fulfill(id, code, as_upstream_writes_it()) && !g_registry.consume_ignored(id))
      VLOGW(TAG, "response %s from %s matches no pending request (late?)", id.c_str(), who.c_str());
  } else if (type == "request") {
    const std::string service = document["to"]["service"] | "";
    if (service == "maps.create") {
      handle_maps_create(data, length, id);
    } else {
      /* Upstream doesn't answer these yet either (see its request_map TODO) */
      VLOGW(TAG, "robot %s asked for service '%s', not handled: %s", who.c_str(), service.c_str(),
            preview(data, length, 200).c_str());
      g_events.add_note(who, "unhandled robot request: " + service);
    }
  } else {
    VLOGW(TAG, "unknown message type '%s' from %s: %s", type.c_str(), who.c_str(), preview(data, length, 200).c_str());
  }
}

void RobotSession::handle_login(const std::string& login_serial) {
  {
    std::lock_guard<std::mutex> lock(serial_mutex_);
    serial_ = login_serial;
  }
  logged_in_ = true;
  g_registry.set_connected(login_serial, shared_from_this());

  JsonDocument response;
  response["code"] = 200;
  response["session"] = uuid4();
  response["datetime"] = now_iso_utc();
  JsonObject body = response["body"].to<JsonObject>();
  body["ip_address"] = peer_ip_;
  body["timezone"] = settings().timezone;
  body["robot_id"] = login_serial;
  body["user_id"] = "vacuula-user";
  std::string response_text;
  serializeJson(response, response_text);
  if (!clock_is_set()) VLOGW(TAG, "clock not synced yet, the robot gets a wrong date");
  if (!send_json(response_text)) {
    closing_ = true;
    return;
  }

  /* Ask for the label serial; the robot is listed once it answers. */
  info_request_id_ = uuid4();
  info_request_ms_ = plat::uptime_ms();
  std::string request = "{\"type\":\"request\",\"id\":\"" + info_request_id_ +
                        "\",\"to\":{\"service\":\"robot\"},\"body\":{\"ability\":\"info.robot\"}}";
  if (!send_json(request)) {
    closing_ = true;
    return;
  }
  VLOGI(TAG, "robot %s logged in from %s", login_serial.c_str(), peer_ip_.c_str());
  g_events.add_note(login_serial, "logged in from " + peer_ip_);
}

void RobotSession::handle_info_robot_reply(int code, const std::string& label_serial) {
  const std::string who = serial();
  if (code != 200) {
    VLOGE(TAG, "robot %s refused info.robot with status %d", who.c_str(), code);
    return;
  }
  if (!is_printable_ascii(label_serial, GEN4_MAX_SERIAL_LENGTH)) {
    VLOGE(TAG, "robot %s answered info.robot without a usable serial_number", who.c_str());
    return;
  }
  switch (g_registry.add_if_missing(who, label_serial)) {
    case Registry::AddResult::Added:
      VLOGI(TAG, "robot %s identified as %s (new robot)", who.c_str(), label_serial.c_str());
      break;
    case Registry::AddResult::AlreadyKnown:
      VLOGI(TAG, "robot %s identified as %s", who.c_str(), label_serial.c_str());
      break;
    case Registry::AddResult::Full:
      VLOGE(TAG, "robot %s not saved: already %d robots stored", who.c_str(), GEN4_MAX_STORED_ROBOTS);
      g_events.add_note(who, "not saved, the robot list is full");
      return;
  }
  g_events.add_note(who, "identified as " + label_serial);
  notify_robots_changed();
}

void RobotSession::handle_maps_create(uint8_t* message, size_t length, const std::string& request_id) {
  /* upstream gen4/handlers.py maps_create(): store both maps, add a floor
     plan named "(unnamed)" that isn't in the maps list plus a run record,
     and answer 201. */
  const int64_t started_ms = plat::uptime_ms();
  const std::string who = serial();
  auto reply = [&](int code, const char* body_json) {
    send_json("{\"type\": \"response\", \"id\": " + python_json_string(request_id) +
              ", \"code\": " + std::to_string(code) + ", \"body\": " + body_json + "}");
  };

  /* Read every field we keep before the map blobs are decoded in place,
     which turns parts of the buffer into binary. */
  JsonSpan root = json_span(reinterpret_cast<const char*>(message), length);
  JsonSpan body = json_member(root, "body");
  JsonSpan rank_uuid = json_member(body, "rank_uuid");
  JsonSpan robot_base = json_member(json_member(body, "robot"), "base");
  JsonSpan origin = json_member(json_member(body, "map"), "origin");
  JsonSpan timing = json_member(body, "timing");
  JsonSpan runs = json_member(body, "runs");

  FloorRecord record;
  record.id = to_ps(json_string(rank_uuid));
  record.robot = to_ps(who);
  record.base = to_ps("[" + python_number(json_member(robot_base, "x")) + ", " +
                      python_number(json_member(robot_base, "y")) + ", " +
                      python_number(json_member(robot_base, "dir")) + "]");
  record.origin = to_ps("[" + python_number(json_member(origin, "x")) + ", " +
                        python_number(json_member(origin, "y")) + "]");
  record.created_at = to_ps(json_string(json_member(timing, "end")));
  record.started_by = to_ps(json_string(json_member(body, "started_by")));
  record.battery_consumed = to_ps(python_number(json_member(body, "battery_consumed")));
  record.cleaning_complete = json_bool(json_member(body, "cleaning_complete"));
  /* timing and runs are shown by the API as they came. They are part of
     a validated document, so compacting them can't fail. */
  std::string timing_text = "null", runs_text = "[]";
  if (timing.ok()) json_validate(timing.text, timing.length, &timing_text);
  if (runs.ok()) json_validate(runs.text, runs.length, &runs_text);
  record.timing = to_ps(timing_text);
  record.runs = to_ps(runs_text);

  if (!is_safe_identifier(to_std(record.id), 64)) {
    VLOGE(TAG, "maps.create from %s without a usable rank_uuid", who.c_str());
    reply(500, "{}");
    return;
  }
  size_t floor_text_length = 0, path_text_length = 0;
  char* floor_text = find_json_string_value(reinterpret_cast<char*>(message), length, "rank_binary", &floor_text_length);
  char* path_text = find_json_string_value(reinterpret_cast<char*>(message), length, "real_binary", &path_text_length);
  if (!floor_text || !path_text) {
    VLOGE(TAG, "maps.create from %s without map data", who.c_str());
    reply(500, "{}");
    return;
  }
  long floor_length = base64_decode_inplace(floor_text, floor_text_length);
  long path_length = base64_decode_inplace(path_text, path_text_length);
  if (floor_length <= 0 || path_length <= 0) {
    VLOGE(TAG, "maps.create from %s: map data is not valid base64", who.c_str());
    reply(500, "{}");
    return;
  }
  if (static_cast<size_t>(floor_length) > MAP_MAX_COMPRESSED_BYTES ||
      static_cast<size_t>(path_length) > MAP_MAX_COMPRESSED_BYTES) {
    VLOGE(TAG, "maps.create from %s: maps of %ld and %ld bytes, the limit is %u", who.c_str(), floor_length,
          path_length, static_cast<unsigned>(MAP_MAX_COMPRESSED_BYTES));
    reply(500, "{}");
    return;
  }
  std::string floor_map(floor_text, static_cast<size_t>(floor_length));
  std::string path_map(path_text, static_cast<size_t>(path_length));

  MapFacts facts = map_facts(reinterpret_cast<const uint8_t*>(floor_map.data()), floor_map.size());
  if (!facts.ok) {
    VLOGE(TAG, "maps.create from %s: the floor map is not a readable PGM", who.c_str());
    reply(500, "{}");
    return;
  }
  record.resolution = pgm_metadata_number(facts.metadata, "resolution");
  record.alignment = pgm_metadata_number(facts.metadata, "alignment");
  record.image_width = facts.width;
  record.image_height = facts.height;

  std::string store_error;
  bool stored = g_store.add(record, floor_map, path_map, store_error);
  const std::string id = to_std(record.id);
  VLOGI(TAG, "maps.create from %s, run %s: packet %u bytes, floor map %ld bytes (%dx%d), path map %ld bytes, %s in %lld ms",
        who.c_str(), id.c_str(), static_cast<unsigned>(length), floor_length, facts.width, facts.height, path_length,
        stored ? "stored" : "NOT stored", static_cast<long long>(plat::uptime_ms() - started_ms));
  if (stored) {
    g_events.add_note(who, "run " + id + " stored (" + std::to_string(floor_length + path_length) + " bytes of maps)");
  } else {
    VLOGE(TAG, "run %s not stored: %s", id.c_str(), store_error.c_str());
    g_events.add_note(who, "run " + id + " received but not stored: " + store_error);
  }
  /* Acknowledge either way so the robot doesn't keep uploading the same
     run; trouble with our storage isn't something the robot can fix. */
  reply(201, "{\"floorplan\": false}");
}

/* ---- Listener ----------------------------------------------------------------- */

namespace gen4 {

static std::atomic<int> active_count{0};

int active_sessions() { return active_count.load(); }

static void configure_socket(int socket_fd) {
  int enable = 1;
  setsockopt(socket_fd, SOL_SOCKET, SO_KEEPALIVE, &enable, sizeof(enable));
  setsockopt(socket_fd, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof(enable));
#ifdef TCP_KEEPIDLE
  /* Notice a robot that dropped off Wi-Fi within about a minute */
  int idle_s = 30, interval_s = 10, probe_count = 3;
  setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle_s, sizeof(idle_s));
  setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval_s, sizeof(interval_s));
  setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPCNT, &probe_count, sizeof(probe_count));
#endif
}

static void accept_loop(int listen_fd) {
  for (;;) {
    struct sockaddr_in address;
    socklen_t address_length = sizeof(address);
    int client_fd = ::accept(listen_fd, reinterpret_cast<struct sockaddr*>(&address), &address_length);
    if (client_fd < 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      continue;
    }
    char ip_text[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &address.sin_addr, ip_text, sizeof(ip_text));

    /* Connections that haven't logged in count too. They are dropped after
       GEN4_LOGIN_TIMEOUT_S, so a slot can't be held for long. */
    if (active_count.load() >= GEN4_MAX_ROBOTS) {
      VLOGW(TAG, "refusing %s: already %d robot connections", ip_text, GEN4_MAX_ROBOTS);
      ::close(client_fd);
      continue;
    }
    /* A TLS session and its thread need ~40 KB of internal RAM. Without it
       the robot is turned away and simply connects again a little later. */
    if (!plat::internal_memory_available(MIN_FREE_INTERNAL_FOR_ROBOT, MIN_INTERNAL_BLOCK)) {
      VLOGW(TAG, "refusing %s for now: internal RAM low (%u free, largest block %u)", ip_text,
            static_cast<unsigned>(plat::free_internal_heap()), static_cast<unsigned>(plat::largest_internal_block()));
      ::close(client_fd);
      continue;
    }
    configure_socket(client_fd);

    std::shared_ptr<RobotSession> session;
    try {
      session = std::make_shared<RobotSession>(client_fd, ip_text);
    } catch (...) {
      VLOGE(TAG, "out of memory for a new connection from %s", ip_text);
      ::close(client_fd);
      continue;
    }
    active_count++;
    plat::prepare_thread("gen4-robot", GEN4_SESSION_STACK_BYTES);
    try {
      std::thread([session]() {
        session->run();
        active_count--;
      }).detach();
    } catch (...) {
      /* The session's destructor closes the socket */
      active_count--;
      VLOGE(TAG, "could not start a thread for %s", ip_text);
    }
  }
}

bool start(uint16_t port) {
#if defined(MBEDTLS_PSA_CRYPTO_C)
  psa_crypto_init();
#endif
  int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd < 0) {
    VLOGE(TAG, "socket() failed: %d", errno);
    return false;
  }
  int enable = 1;
  setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));
  struct sockaddr_in address;
  memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  address.sin_port = htons(port);
  if (::bind(listen_fd, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) != 0 ||
      ::listen(listen_fd, 4) != 0) {
    VLOGE(TAG, "bind/listen on port %u failed: %d", port, errno);
    ::close(listen_fd);
    return false;
  }
  plat::prepare_thread("gen4-accept", 6 * 1024);
  std::thread([listen_fd]() { accept_loop(listen_fd); }).detach();
  VLOGI(TAG, "Gen4 listening on port %u", port);
  return true;
}

}  // namespace gen4
