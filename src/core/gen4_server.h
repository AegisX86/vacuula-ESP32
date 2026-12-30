/*
 * Vacuula ESP32, Gen4 robot link
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of upstream server/src/vacuula_server/gen4/{init,handlers}.py
 *
 * D8/D9/D10 robots connect over TLS to port 3443 and keep the connection
 * open. Every message is a 4-byte big-endian length and a body (see
 * packet.h). A session goes like this:
 *
 *   robot -> server  {"signature": ..., "serial": ...}           login
 *   server -> robot  {"code": 200, "session": ..., "body": {...}}
 *   server -> robot  request info.robot
 *   robot -> server  response {"serial_number": <label serial>}  robot is listed
 *   robot -> server  {"type": "event", ...}                       state updates
 *   robot -> server  request maps.create                          a finished run
 *   server -> robot  request <ability>                            from the web app
 *   either way       0x06 heartbeat, 0x00 close
 *
 * Design notes:
 *   One thread per connection. Only that thread touches the TLS context;
 *   web requests hand their messages over with enqueue().
 *   Nothing on the network is trusted until it has logged in: before
 *   that a connection gets a 16 KB packet limit and GEN4_LOGIN_TIMEOUT_S
 *   to log in, so a stray device can't hold a robot slot or make us
 *   allocate megabytes. The protocol has no real authentication (neither
 *   does upstream), so a logged-in "robot" is still only trusted as far
 *   as a robot is: its messages are size-limited and validated too.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

class RobotSession : public std::enable_shared_from_this<RobotSession> {
 public:
  RobotSession(int socket_fd, std::string peer_ip);
  ~RobotSession();
  RobotSession(const RobotSession&) = delete;
  RobotSession& operator=(const RobotSession&) = delete;

  /* Thread body; returns when the connection is gone. Never throws. */
  void run();

  /* Queue a JSON message for the robot. Thread-safe. False if the link is
     closing or the queue is full. */
  bool enqueue(std::string json);

  std::string serial() const;
  const std::string& peer_ip() const { return peer_ip_; }
  int64_t connected_at_ms() const { return connected_at_ms_; }
  uint32_t heartbeats_rx() const { return heartbeats_received_.load(); }
  uint32_t packets_rx() const { return packets_received_.load(); }
  int64_t last_rx_ms() const { return last_receive_ms_.load(); }
  /* Set once during the handshake, before the session is registered;
     the registry mutex orders that write before any reader. */
  const std::string& tls_info() const { return tls_info_; }

 private:
  bool tls_setup();
  bool handshake();
  void receive_loop();
  bool write_all(const uint8_t* data, size_t length);
  bool send_packet(const uint8_t* body, size_t length);
  bool send_json(const std::string& json) {
    return send_packet(reinterpret_cast<const uint8_t*>(json.data()), json.size());
  }
  bool flush_send_queue();
  void on_packet(uint8_t* data, size_t length);
  void on_json(uint8_t* data, size_t length);
  void handle_login(const std::string& serial);
  void handle_info_robot_reply(int code, const std::string& label_serial);
  void handle_maps_create(uint8_t* message, size_t length, const std::string& request_id);
  void close_after(const char* reason);

  int socket_fd_;
  std::string peer_ip_;
  int64_t connected_at_ms_;
  mutable std::mutex serial_mutex_;
  std::string serial_;  /* empty until login */
  bool logged_in_ = false;

  mbedtls_ssl_context ssl_;
  mbedtls_ssl_config ssl_config_;
  mbedtls_x509_crt certificate_;
  mbedtls_pk_context private_key_;
  bool tls_up_ = false;
  std::string tls_info_;

  std::mutex send_queue_mutex_;
  std::deque<std::string> send_queue_;
  std::atomic<bool> closing_{false};

  std::atomic<uint32_t> heartbeats_received_{0};
  std::atomic<uint32_t> packets_received_{0};
  std::atomic<int64_t> last_receive_ms_{0};
  int64_t last_heartbeat_sent_ms_ = 0;

  std::string info_request_id_;  /* outstanding info.robot request, if any */
  int64_t info_request_ms_ = 0;
};

/* Accepts robot connections on GEN4_PORT, one thread per robot. */
namespace gen4 {
bool start(uint16_t port);
int active_sessions();
}  // namespace gen4
