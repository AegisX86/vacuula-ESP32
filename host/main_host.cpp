/*
 * Vacuula ESP32, PC test server
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Runs the same core as the firmware (src/core) on Linux, with a small
 * HTTP/1.1 server standing in for ESP-IDF's esp_http_server. Used with
 * host/fake_robot.py and the tests in tests/, or with a real robot
 * pointed at the PC.
 *
 * The request limits match src/esp32/http_esp32.cpp, so the hostile
 * tests exercise the same behaviour the board has: body size limits,
 * a cap on slow workers and event streams, parked robot commands, and
 * an idle timeout.
 *
 * Environment: HTTP_PORT (8080), GEN4_PORT (3443), VACUULA_DATA,
 * VACUULA_CERT_DIR ("none" for a release build), VACUULA_SETTINGS (a
 * settings partition image), VACUULA_WEB, VACUULA_FS_BYTES (see
 * platform_host.cpp).
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <thread>

#include "../src/core/api.h"
#include "../src/core/gen4_server.h"
#include "../src/core/log.h"
#include "../src/core/registry.h"
#include "../src/core/settings.h"
#include "../src/core/store.h"
#include "../src/core/util.h"
#include "../src/core/waiting.h"
#include "config.h"

static constexpr size_t MAX_HEADER_BYTES = 16 * 1024;
static constexpr int SOCKET_TIMEOUT_S = 10;  /* like the board's recv/send_wait_timeout */

static std::atomic<int> slow_workers{0};
static std::atomic<int> event_streams{0};

static const char* status_text(int status) {
  switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 301: return "Moved Permanently";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default: return "Status";
  }
}

static bool send_all(int socket_fd, const char* data, size_t length) {
  while (length > 0) {
    ssize_t sent = send(socket_fd, data, length, MSG_NOSIGNAL);
    if (sent <= 0) return false;
    data += sent;
    length -= static_cast<size_t>(sent);
  }
  return true;
}

/* A peek that doesn't block: 0 bytes means the client closed its end. */
static bool client_still_connected(int socket_fd) {
  char byte;
  ssize_t got = recv(socket_fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
  if (got > 0) return true;
  if (got == 0) return false;
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

static void send_simple(int socket_fd, int status, const std::string& json) {
  std::string out = "HTTP/1.1 " + std::to_string(status) + " " + status_text(status) +
                    "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(json.size()) +
                    "\r\nConnection: close\r\n\r\n" + json;
  send_all(socket_fd, out.data(), out.size());
}

/* Parse "Name: value" lines into lower-case names. */
static void parse_headers(const std::string& head, HttpRequest& request) {
  size_t line_start = head.find("\r\n");
  while (line_start != std::string::npos) {
    size_t next = head.find("\r\n", line_start + 2);
    std::string line = head.substr(line_start + 2, (next == std::string::npos ? head.size() : next) - line_start - 2);
    size_t colon = line.find(':');
    if (colon != std::string::npos) {
      std::string name = line.substr(0, colon), value = line.substr(colon + 1);
      for (auto& symbol : name) symbol = static_cast<char>(tolower(static_cast<unsigned char>(symbol)));
      while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.erase(value.begin());
      while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.pop_back();
      request.headers[name] = value;
    }
    line_start = next;
  }
}

static void send_response(int socket_fd, const HttpResponse& response) {
  std::string out = "HTTP/1.1 " + std::to_string(response.status) + " " + status_text(response.status) + "\r\n";
  if (!response.content_type.empty()) out += "Content-Type: " + response.content_type + "\r\n";
  for (auto& header : response.headers) out += header.first + ": " + header.second + "\r\n";
  if (response.stream) {
    out += "Connection: close\r\n\r\n";  /* the body ends when the socket closes */
    if (send_all(socket_fd, out.data(), out.size()))
      response.stream([socket_fd](const char* data, size_t length) { return send_all(socket_fd, data, length); },
                      [socket_fd]() { return client_still_connected(socket_fd); });
    return;
  }
  std::string body = response.body;
  if (response.static_data) {
    body.assign(reinterpret_cast<const char*>(response.static_data), response.static_length);
  } else if (!response.file_path.empty()) {
    std::ifstream file(response.file_path, std::ios::binary);
    body.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  }
  out += "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
  send_all(socket_fd, out.data(), out.size());
  send_all(socket_fd, body.data(), body.size());
}

static void serve_client(int socket_fd) {
  struct timeval timeout = {SOCKET_TIMEOUT_S, 0};
  setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

  std::string received;
  char buffer[4096];
  size_t header_end = std::string::npos;
  while (header_end == std::string::npos) {
    ssize_t got = recv(socket_fd, buffer, sizeof(buffer), 0);
    if (got <= 0) {
      close(socket_fd);
      return;
    }
    received.append(buffer, static_cast<size_t>(got));
    header_end = received.find("\r\n\r\n");
    if (header_end == std::string::npos && received.size() > MAX_HEADER_BYTES) {
      send_simple(socket_fd, 431, "{\"error\": \"Headers too large\"}");
      close(socket_fd);
      return;
    }
  }

  HttpRequest request;
  std::string head = received.substr(0, header_end);
  size_t first_space = head.find(' ');
  size_t second_space = first_space == std::string::npos ? std::string::npos : head.find(' ', first_space + 1);
  if (second_space == std::string::npos) {
    send_simple(socket_fd, 400, "{\"error\": \"Bad request line\"}");
    close(socket_fd);
    return;
  }
  request.method = head.substr(0, first_space);
  std::string target = head.substr(first_space + 1, second_space - first_space - 1);
  size_t question = target.find('?');
  request.path = target.substr(0, question);
  if (question != std::string::npos) request.query = target.substr(question + 1);
  parse_headers(head, request);

  /* Refuse oversized bodies before reading them */
  const std::string length_text = request.header("content-length");
  char* parse_end = nullptr;
  unsigned long long content_length = length_text.empty() ? 0 : strtoull(length_text.c_str(), &parse_end, 10);
  if ((!length_text.empty() && (!parse_end || *parse_end)) || content_length > api_max_body_bytes(request)) {
    send_simple(socket_fd, 413, "{\"error\": \"Body too large or unreadable\"}");
    close(socket_fd);
    return;
  }
  request.body = received.substr(header_end + 4);
  if (request.body.size() > content_length) request.body.resize(content_length);
  while (request.body.size() < content_length) {
    ssize_t got = recv(socket_fd, buffer, sizeof(buffer), 0);
    if (got <= 0) {
      close(socket_fd);
      return;
    }
    request.body.append(buffer, static_cast<size_t>(std::min<size_t>(got, content_length - request.body.size())));
  }

  /* Same worker limits as the board */
  RouteKind kind = api_route_kind(request);
  std::atomic<int>* counter = nullptr;
  if (kind != RouteKind::Fast) {
    counter = kind == RouteKind::EventStream ? &event_streams : &slow_workers;
    int limit = kind == RouteKind::EventStream ? HTTP_MAX_EVENT_STREAM_THREADS : HTTP_MAX_ASYNC_WORKERS;
    if (counter->fetch_add(1) >= limit) {
      counter->fetch_sub(1);
      send_simple(socket_fd, 503, "{\"error\": \"Server busy, try again\"}");
      close(socket_fd);
      return;
    }
  }
  if (kind == RouteKind::EventStream) {
    /* An event stream is quiet between keepalives; don't time it out */
    struct timeval no_timeout = {0, 0};
    setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &no_timeout, sizeof(no_timeout));
  }
  try {
    HttpResponse response = api_handle(request);
    if (response.waiting) {
      /* Parked like on the board: this thread ends now, and the answer
         thread sends the response and closes the socket */
      auto send_and_close = [socket_fd](const HttpResponse& answer) {
        send_response(socket_fd, answer);
        close(socket_fd);
      };
      if (park_until_answered(response.waiting, send_and_close)) return;
      response.waiting->cancel();
      response = HttpResponse();
      response.status = 503;
      response.body = "{\"error\": \"Server busy, try again\"}";
    }
    send_response(socket_fd, response);
  } catch (const std::exception& error) {
    VLOGE("http", "error while sending %s: %s", request.path.c_str(), error.what());
  }
  if (counter) counter->fetch_sub(1);
  close(socket_fd);
}

int main() {
  signal(SIGPIPE, SIG_IGN);
  settings_init();
  setenv("TZ", settings().timezone_posix.c_str(), 1);
  tzset();
  int http_port = getenv("HTTP_PORT") ? atoi(getenv("HTTP_PORT")) : 8080;
  int gen4_port = getenv("GEN4_PORT") ? atoi(getenv("GEN4_PORT")) : GEN4_PORT;

  VLOGI("main", "Vacuula ESP32 core (host build) %s", FIRMWARE_VERSION);
  mkdirs(plat::data_dir());
  g_registry.load();
  g_store.init();
  if (!gen4::start(static_cast<uint16_t>(gen4_port))) return 1;

  int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
  int enable = 1;
  setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  address.sin_port = htons(static_cast<uint16_t>(http_port));
  if (bind(listen_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || listen(listen_fd, 16) != 0) {
    perror("http bind");
    return 1;
  }
  VLOGI("main", "HTTP on port %d", http_port);
  for (;;) {
    int client_fd = accept(listen_fd, nullptr, nullptr);
    if (client_fd < 0) continue;
    std::thread(serve_client, client_fd).detach();
  }
}
