/*
 * Vacuula ESP32, robot registry
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of the Gen4 parts of upstream's robots table and robots_snapshot().
 *
 * Three kinds of state about robots, all behind one mutex:
 *   stored robots    serial, name and label, saved in robots.json
 *   live sessions    which robots are connected right now
 *   pending replies  web requests waiting for a robot's answer
 * The robot threads and the web threads both use this, so nothing here
 * hands out references into its maps; callers get copies or shared_ptrs.
 */
#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "psram.h"

class RobotSession;

struct RobotInfo {
  std::string serial;
  std::string type = "neato.gen4";
  std::string name;
  std::string label_serial;  /* the serial printed on the robot's label */
};

/* A request sent to a robot that a web request is waiting on. The robot
   thread fills it in and wakes the waiter: a thread blocked on
   `answered`, or the parked-command thread through `on_answer`
   (core/waiting.h). */
struct PendingReply {
  std::mutex mutex;
  std::condition_variable answered;
  bool done = false;
  int code = 0;
  std::string content;  /* the robot's whole response message, compact JSON */
  /* Set under `mutex`; called without it, after `done` is set */
  std::function<void()> on_answer;
};

class Registry {
 public:
  /* ---- Stored robots (robots.json) ---- */
  void load();
  enum class AddResult { Added, AlreadyKnown, Full };
  /* Remember a robot after it has identified itself. */
  AddResult add_if_missing(const std::string& serial, const std::string& label_serial);
  bool rename(const std::string& serial, const std::string& name);
  /* upstream get_robot_by_serial(): only stored robots count */
  bool known(const std::string& serial);

  /* ---- Live connections ---- */
  void set_connected(const std::string& serial, const std::shared_ptr<RobotSession>& session);
  /* Removes the entry only if it still belongs to `session`: when a robot
     reconnects, the old connection closing must not unlist the new one. */
  bool set_disconnected(const std::string& serial, const RobotSession* session);
  std::shared_ptr<RobotSession> session(const std::string& serial);
  /* Robots logged in right now (connections still logging in don't count) */
  size_t connected_count();

  /* {serial: {type, connected, name, label_serial}} byte for byte like
     upstream's robots_snapshot(). Stored robots only. */
  std::string snapshot_json();
  /* The same plus link details, and robots still identifying (/esp page). */
  std::string debug_snapshot_json();

  /* ---- Outstanding robot requests ---- */
  std::shared_ptr<PendingReply> add_pending(const std::string& request_id);
  void remove_pending(const std::string& request_id);
  /* Hand a robot's response to whoever waits for it. False if nobody does
     (the request timed out, or the id is unknown). */
  bool fulfill(const std::string& request_id, int code, const std::string& content);
  /* Requests sent without waiting (demote): their replies are expected
     and dropped quietly instead of being logged as strays. */
  void ignore_reply(const std::string& request_id);
  bool consume_ignored(const std::string& request_id);

 private:
  void save_locked();

  std::mutex mutex_;
  std::map<std::string, RobotInfo> robots_;
  std::map<std::string, std::shared_ptr<RobotSession>> live_;
  std::map<std::string, std::shared_ptr<PendingReply>> pending_;
  std::vector<std::string> ignored_;
};

extern Registry g_registry;

/* The last EVENT_RING_SIZE robot events and notes, for the /esp page,
   which polls /api/debug/events?since=<sequence>. Kept in PSRAM: a robot
   state report is about 1 KB, small enough that a plain std::string
   would land in internal RAM, and 64 of them would take ~65 KB of it. */
class EventLog {
 public:
  /* `json` must be valid JSON (from python_json_dumps) */
  void add(const std::string& serial, const std::string& json);
  void add_note(const std::string& serial, const std::string& text);
  /* {"next": <sequence>, "events": [{seq, ts, serial, data|note}, ...]} */
  std::string since_json(uint32_t since);

 private:
  struct Entry {
    uint32_t sequence;
    int64_t timestamp;
    pstring serial;
    pstring payload;  /* robot JSON, or a JSON string literal for notes */
    bool is_note;
  };
  void push(Entry entry);

  std::mutex mutex_;
  pvector<Entry> ring_;
  size_t oldest_ = 0;  /* index of the oldest entry once the ring is full */
  uint32_t next_sequence_ = 1;
};

extern EventLog g_events;
