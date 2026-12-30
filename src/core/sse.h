/*
 * Vacuula ESP32, server-sent event streams
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of upstream handlers/events.py and connect_robot().
 *
 * The web app keeps two streams open per tab:
 *   GET /api/events                  "event: robots" frames whenever the
 *                                    robot list or a connection changes
 *   GET /api/robot/<serial>/connect  that robot's events, wrapped as
 *                                    {serial, type, data, ts}
 * Each open stream is an SseClient with its own queue. Publishing copies a
 * frame into every matching queue; the stream's worker thread sends it.
 */
#pragma once

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "psram.h"

class SseClient {
 public:
  /* serial "" subscribes to /api/events, anything else to that robot */
  explicit SseClient(std::string serial) : serial_(std::move(serial)) {}
  const std::string& serial() const { return serial_; }

  /* Queue a frame. A full queue drops its oldest frame, like upstream's
     put_drop_oldest(), so a stalled browser can't use up memory. */
  void push(const std::string& frame);
  /* Wait up to timeout_ms for the next frame. False on timeout or when
     the client has been evicted. */
  bool pop(std::string& frame, int timeout_ms);

  /* Closed by the hub to make room for a newer stream; the stream's
     thread should end. */
  void evict();
  bool evicted();

 private:
  std::string serial_;
  std::mutex mutex_;
  std::condition_variable frame_ready_;
  /* PSRAM: up to CLIENT_QUEUE_MAX frames of ~1 KB each per stream */
  std::deque<pstring, PsAlloc<pstring>> queue_;
  bool evicted_ = false;
};

class SseHub {
 public:
  /* Adds a client. If that makes more than max_clients, the oldest one is
     evicted. */
  std::shared_ptr<SseClient> subscribe(const std::string& serial, size_t max_clients);
  void unsubscribe(const std::shared_ptr<SseClient>& client);
  void publish_global(const std::string& frame);
  void publish_robot(const std::string& serial, const std::string& frame);
  int client_count();

 private:
  std::mutex mutex_;
  std::vector<std::shared_ptr<SseClient>> clients_;
};

extern SseHub g_sse;

/* Send the robot list to /api/events subscribers (upstream
   notify_robots_changed()). */
void notify_robots_changed();
/* Forward one robot event to that robot's /connect subscribers. `json`
   must come from python_json_dumps(), which never writes a line break, so
   it can't end the "data:" line early or inject fields. Events larger
   than ROBOT_EVENT_MAX_FORWARD_BYTES are not forwarded. */
void publish_robot_event(const std::string& serial, const std::string& json);
