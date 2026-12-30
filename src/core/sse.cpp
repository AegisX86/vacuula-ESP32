/*
 * Vacuula ESP32, server-sent event streams
 *
 * Author: Aigis (P.R_Aigis), 2026
 */
#include "sse.h"

#include <sys/time.h>

#include <chrono>
#include <cstdio>

#include "config.h"
#include "jsonx.h"
#include "log.h"
#include "registry.h"

static const char* TAG = "sse";

SseHub g_sse;

static constexpr size_t CLIENT_QUEUE_MAX = 100;  /* upstream CLIENT_QUEUE_MAX */

void SseClient::push(const std::string& frame) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (queue_.size() >= CLIENT_QUEUE_MAX) queue_.pop_front();
    queue_.push_back(to_ps(frame));
  }
  frame_ready_.notify_one();
}

bool SseClient::pop(std::string& frame, int timeout_ms) {
  std::unique_lock<std::mutex> lock(mutex_);
  bool ready = frame_ready_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                     [&] { return !queue_.empty() || evicted_; });
  if (!ready || evicted_) return false;
  frame = to_std(queue_.front());
  queue_.pop_front();
  return true;
}

void SseClient::evict() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    evicted_ = true;
  }
  frame_ready_.notify_all();
}

bool SseClient::evicted() {
  std::lock_guard<std::mutex> lock(mutex_);
  return evicted_;
}

std::shared_ptr<SseClient> SseHub::subscribe(const std::string& serial, size_t max_clients) {
  auto client = std::make_shared<SseClient>(serial);
  std::shared_ptr<SseClient> oldest;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (max_clients > 0 && clients_.size() >= max_clients) {
      oldest = clients_.front();  /* clients_ is in subscription order */
      clients_.erase(clients_.begin());
    }
    clients_.push_back(client);
  }
  if (oldest) {
    VLOGI(TAG, "%u event streams open, closing the oldest", static_cast<unsigned>(max_clients));
    oldest->evict();
  }
  return client;
}

void SseHub::unsubscribe(const std::shared_ptr<SseClient>& client) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto position = clients_.begin(); position != clients_.end(); ++position) {
    if (*position == client) {
      clients_.erase(position);
      return;
    }
  }
}

void SseHub::publish_global(const std::string& frame) {
  /* Collect the targets first and push outside the hub lock, so a slow
     push never holds up subscribe/unsubscribe. */
  std::vector<std::shared_ptr<SseClient>> targets;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& client : clients_)
      if (client->serial().empty()) targets.push_back(client);
  }
  for (auto& client : targets) client->push(frame);
}

void SseHub::publish_robot(const std::string& serial, const std::string& frame) {
  std::vector<std::shared_ptr<SseClient>> targets;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& client : clients_)
      if (!client->serial().empty() && client->serial() == serial) targets.push_back(client);
  }
  for (auto& client : targets) client->push(frame);
}

int SseHub::client_count() {
  std::lock_guard<std::mutex> lock(mutex_);
  return static_cast<int>(clients_.size());
}

void notify_robots_changed() {
  /* upstream: _frame("robots", robots_snapshot()) */
  g_sse.publish_global("event: robots\ndata: " + g_registry.snapshot_json() + "\n\n");
}

void publish_robot_event(const std::string& serial, const std::string& json) {
  if (json.size() > ROBOT_EVENT_MAX_FORWARD_BYTES) {
    VLOGW(TAG, "event from %s is %u bytes, too large to forward", serial.c_str(),
          static_cast<unsigned>(json.size()));
    return;
  }
  struct timeval now;
  gettimeofday(&now, nullptr);
  double timestamp = static_cast<double>(now.tv_sec) + static_cast<double>(now.tv_usec) / 1e6;

  /* upstream robot_event(): json.dumps({...}) + "\n", sent as "data: ...\n\n" */
  std::string message = "{\"serial\": " + python_json_string(serial) + ", \"type\": \"neato.gen4\", \"data\": " +
                        json + ", \"ts\": " + python_float_repr(timestamp) + "}\n";
  g_sse.publish_robot(serial, "data: " + message + "\n\n");
}
