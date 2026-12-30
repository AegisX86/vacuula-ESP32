/*
 * Vacuula ESP32, robot registry
 *
 * Author: Aigis (P.R_Aigis), 2026
 */
#include "registry.h"

#include <cstdio>
#include <ctime>

#include "config.h"
#include "gen4_server.h"
#include "jsonx.h"
#include "log.h"
#include "platform.h"
#include "util.h"

static const char* TAG = "registry";

Registry g_registry;
EventLog g_events;

static std::string robots_path() { return plat::data_dir() + "/robots.json"; }

void Registry::load() {
  std::lock_guard<std::mutex> lock(mutex_);
  robots_.clear();
  std::string text;
  if (!read_file(robots_path(), text)) {
    VLOGI(TAG, "no robots.json yet");
    return;
  }
  JsonDocument document(BigAllocator::instance());
  if (deserializeJson(document, text) || !document.is<JsonObject>()) {
    VLOGE(TAG, "robots.json is corrupt, starting empty");
    return;
  }
  for (JsonPair entry : document.as<JsonObject>()) {
    if (robots_.size() >= GEN4_MAX_STORED_ROBOTS) break;
    RobotInfo robot;
    robot.serial = entry.key().c_str();
    robot.type = entry.value()["type"] | "neato.gen4";
    robot.name = entry.value()["name"] | "";
    robot.label_serial = entry.value()["label_serial"] | "";
    robots_[robot.serial] = robot;
  }
  VLOGI(TAG, "loaded %u robot(s)", static_cast<unsigned>(robots_.size()));
}

void Registry::save_locked() {
  JsonDocument document(BigAllocator::instance());
  document.to<JsonObject>();
  for (auto& [serial, robot] : robots_) {
    JsonObject entry = document[serial].to<JsonObject>();
    entry["type"] = robot.type;
    entry["name"] = robot.name;
    entry["label_serial"] = robot.label_serial;
  }
  std::string text;
  serializeJson(document, text);
  mkdirs(plat::data_dir());
  if (!write_file(robots_path(), text.data(), text.size())) VLOGE(TAG, "failed to write robots.json");
}

Registry::AddResult Registry::add_if_missing(const std::string& serial, const std::string& label_serial) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (robots_.count(serial)) return AddResult::AlreadyKnown;
  if (robots_.size() >= GEN4_MAX_STORED_ROBOTS) return AddResult::Full;
  RobotInfo robot;
  robot.serial = serial;
  robot.label_serial = label_serial;
  robot.name = "gen4-" + label_serial;  /* upstream's default name */
  robots_[serial] = robot;
  save_locked();
  return AddResult::Added;
}

bool Registry::rename(const std::string& serial, const std::string& name) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto found = robots_.find(serial);
  if (found == robots_.end()) return false;
  found->second.name = name;
  save_locked();
  return true;
}

bool Registry::known(const std::string& serial) {
  std::lock_guard<std::mutex> lock(mutex_);
  return robots_.count(serial) > 0;
}

void Registry::set_connected(const std::string& serial, const std::shared_ptr<RobotSession>& session) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto found = live_.find(serial);
  if (found != live_.end() && found->second.get() != session.get())
    VLOGW(TAG, "robot %s reconnected, replacing its old session", serial.c_str());
  live_[serial] = session;
}

bool Registry::set_disconnected(const std::string& serial, const RobotSession* session) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto found = live_.find(serial);
  if (found == live_.end() || found->second.get() != session) return false;
  live_.erase(found);
  return true;
}

std::shared_ptr<RobotSession> Registry::session(const std::string& serial) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto found = live_.find(serial);
  return found == live_.end() ? nullptr : found->second;
}

size_t Registry::connected_count() {
  std::lock_guard<std::mutex> lock(mutex_);
  return live_.size();
}

std::string Registry::snapshot_json() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::string out = "{";
  bool first = true;
  for (auto& [serial, robot] : robots_) {
    if (!first) out += ", ";
    first = false;
    out += python_json_string(serial) + ": {\"type\": " + python_json_string(robot.type) +
           ", \"connected\": " + (live_.count(serial) ? "true" : "false") +
           ", \"name\": " + python_json_string(robot.name) +
           ", \"label_serial\": " + python_json_string(robot.label_serial) + "}";
  }
  return out + "}";
}

std::string Registry::debug_snapshot_json() {
  std::lock_guard<std::mutex> lock(mutex_);
  JsonDocument document(BigAllocator::instance());
  document.to<JsonObject>();

  auto add_robot = [&](const std::string& serial, const RobotInfo* robot) {
    JsonObject entry = document[serial].to<JsonObject>();
    entry["type"] = robot ? robot->type : "neato.gen4";
    auto live = live_.find(serial);
    entry["connected"] = live != live_.end();
    entry["name"] = robot ? robot->name : "(identifying) " + serial;
    entry["label_serial"] = robot ? robot->label_serial : "";
    if (live == live_.end()) return;
    const RobotSession& session = *live->second;
    JsonObject link = entry["link"].to<JsonObject>();
    link["ip"] = session.peer_ip();
    link["connected_for_s"] = (plat::uptime_ms() - session.connected_at_ms()) / 1000;
    link["last_rx_s_ago"] = (plat::uptime_ms() - session.last_rx_ms()) / 1000;
    link["heartbeats_rx"] = session.heartbeats_rx();
    link["packets_rx"] = session.packets_rx();
    link["tls"] = session.tls_info();
  };
  for (auto& [serial, robot] : robots_) add_robot(serial, &robot);
  /* Logged in but not yet answered info.robot, or the stored list is full */
  for (auto& [serial, session] : live_)
    if (!robots_.count(serial)) add_robot(serial, nullptr);

  std::string text;
  serializeJson(document, text);
  return text;
}

std::shared_ptr<PendingReply> Registry::add_pending(const std::string& request_id) {
  auto pending = std::make_shared<PendingReply>();
  std::lock_guard<std::mutex> lock(mutex_);
  pending_[request_id] = pending;
  return pending;
}

void Registry::remove_pending(const std::string& request_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  pending_.erase(request_id);
}

bool Registry::fulfill(const std::string& request_id, int code, const std::string& content) {
  std::shared_ptr<PendingReply> pending;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto found = pending_.find(request_id);
    if (found == pending_.end()) return false;
    pending = found->second;
    pending_.erase(found);
  }
  std::function<void()> on_answer;
  {
    std::lock_guard<std::mutex> lock(pending->mutex);
    pending->code = code;
    pending->content = content;
    pending->done = true;
    on_answer = pending->on_answer;
  }
  pending->answered.notify_all();
  if (on_answer) on_answer();
  return true;
}

void Registry::ignore_reply(const std::string& request_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  /* Robots that never answer would otherwise grow this forever */
  if (ignored_.size() >= 32) ignored_.erase(ignored_.begin());
  ignored_.push_back(request_id);
}

bool Registry::consume_ignored(const std::string& request_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto position = ignored_.begin(); position != ignored_.end(); ++position) {
    if (*position == request_id) {
      ignored_.erase(position);
      return true;
    }
  }
  return false;
}

/* ---- Event log ------------------------------------------------------------ */

void EventLog::push(Entry entry) {
  std::lock_guard<std::mutex> lock(mutex_);
  entry.sequence = next_sequence_++;
  if (ring_.size() < EVENT_RING_SIZE) {
    ring_.push_back(std::move(entry));
  } else {
    ring_[oldest_] = std::move(entry);
    oldest_ = (oldest_ + 1) % EVENT_RING_SIZE;
  }
}

void EventLog::add(const std::string& serial, const std::string& json) {
  Entry entry;
  entry.timestamp = static_cast<int64_t>(time(nullptr));
  entry.serial = to_ps(serial);
  if (json.size() > EVENT_MAX_BYTES) {
    entry.is_note = true;
    entry.payload = to_ps("\"event too large to keep (" + std::to_string(json.size()) + " bytes)\"");
  } else {
    entry.is_note = false;
    entry.payload = to_ps(json);
  }
  push(std::move(entry));
}

void EventLog::add_note(const std::string& serial, const std::string& text) {
  Entry entry;
  entry.timestamp = static_cast<int64_t>(time(nullptr));
  entry.serial = to_ps(serial);
  entry.is_note = true;
  entry.payload = to_ps(python_json_string(text));
  push(std::move(entry));
}

std::string EventLog::since_json(uint32_t since) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::string out = "{\"next\":" + std::to_string(next_sequence_) + ",\"events\":[";
  bool first = true;
  const size_t count = ring_.size();
  for (size_t offset = 0; offset < count; offset++) {
    const Entry& entry = ring_[(oldest_ + offset) % count];
    if (entry.sequence < since) continue;
    if (!first) out += ',';
    first = false;
    out += "{\"seq\":" + std::to_string(entry.sequence) + ",\"ts\":" + std::to_string(entry.timestamp) +
           ",\"serial\":" + python_json_string(to_std(entry.serial)) + ",\"" + (entry.is_note ? "note" : "data") +
           "\":";
    out.append(entry.payload.data(), entry.payload.size());
    out += "}";
  }
  out += "]}";
  return out;
}
