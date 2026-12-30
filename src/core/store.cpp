/*
 * Vacuula ESP32, run and floor plan store
 *
 * Author: Aigis (P.R_Aigis), 2026
 */
#include "store.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <ctime>

#include "config.h"
#include "jsonx.h"
#include "log.h"
#include "platform.h"
#include "util.h"

static const char* TAG = "store";

Store g_store;

/* index.json and boundary files are written by us, so these limits only
   matter if the flash gets corrupted. */
static constexpr size_t MAX_INDEX_BYTES = 4u * 1024u * 1024u;
static constexpr size_t MAX_BOUNDARY_FILE_BYTES = 1024u * 1024u;

static std::string root_dir() { return plat::data_dir() + "/r"; }

std::string Store::robot_dir(const std::string& serial) const { return root_dir() + "/" + safe_path_component(serial); }

std::string Store::file_path(const std::string& serial, const std::string& id, const char* extension) const {
  return robot_dir(serial) + "/" + safe_path_component(id) + extension;
}

/* ---- index.json ----------------------------------------------------------- */

static void append_string_field(std::string& out, const char* key, const pstring& value) {
  out += python_json_string(key) + ": " + python_json_string(to_std(value)) + ", ";
}

/* Raw JSON fields are stored as text; an empty one is written as `fallback`. */
static std::string raw_or(const pstring& value, const char* fallback) {
  return value.empty() ? std::string(fallback) : to_std(value);
}

static std::string record_to_json(const FloorRecord& record) {
  std::string out = "{";
  append_string_field(out, "id", record.id);
  append_string_field(out, "robot", record.robot);
  append_string_field(out, "name", record.name);
  out += std::string("\"promoted\": ") + (record.promoted ? "true" : "false") + ", ";
  out += std::string("\"in_maps_list\": ") + (record.in_maps_list ? "true" : "false") + ", ";
  out += "\"base\": " + raw_or(record.base, "null") + ", ";
  out += "\"origin\": " + raw_or(record.origin, "null") + ", ";
  out += "\"resolution\": " + python_float_repr(record.resolution) + ", ";
  out += "\"alignment\": " + python_float_repr(record.alignment) + ", ";
  out += "\"imgsize\": [" + std::to_string(record.image_width) + ", " + std::to_string(record.image_height) + "], ";
  append_string_field(out, "created_at", record.created_at);
  append_string_field(out, "started_by", record.started_by);
  out += "\"battery_consumed\": " + raw_or(record.battery_consumed, "0") + ", ";
  out += std::string("\"cleaning_complete\": ") + (record.cleaning_complete ? "true" : "false") + ", ";
  out += "\"timing\": " + raw_or(record.timing, "null") + ", ";
  out += "\"runs\": " + raw_or(record.runs, "null") + ", ";
  out += "\"received\": " + std::to_string(record.received) + ", ";
  out += "\"bytes\": " + std::to_string(record.bytes) + "}";
  return out;
}

/* Clamp a stored number before converting it to an integer type; casting
   an out-of-range double is undefined in C++. */
static double clamp_number(double value, double low, double high) {
  if (!(value >= low)) return low;  /* also catches NaN */
  return value > high ? high : value;
}

static bool record_from_json(JsonSpan object, FloorRecord& record) {
  record.id = to_ps(json_string(json_member(object, "id")));
  if (!is_safe_identifier(to_std(record.id), 64)) return false;
  record.robot = to_ps(json_string(json_member(object, "robot")));
  record.name = to_ps(json_string(json_member(object, "name")));
  record.promoted = json_bool(json_member(object, "promoted"));
  record.in_maps_list = json_bool(json_member(object, "in_maps_list"));

  auto raw = [](JsonSpan value) { return value.ok() && !json_is_null(value) ? to_ps(value.str()) : pstring(); };
  record.base = raw(json_member(object, "base"));
  record.origin = raw(json_member(object, "origin"));
  record.resolution = json_number(json_member(object, "resolution"));
  record.alignment = json_number(json_member(object, "alignment"));
  auto size = json_items(json_member(object, "imgsize"));
  if (size.size() == 2) {
    record.image_width = static_cast<int>(clamp_number(json_number(size[0]), 0, MAP_MAX_DIMENSION));
    record.image_height = static_cast<int>(clamp_number(json_number(size[1]), 0, MAP_MAX_DIMENSION));
  }
  record.created_at = to_ps(json_string(json_member(object, "created_at")));
  record.started_by = to_ps(json_string(json_member(object, "started_by")));
  record.battery_consumed = raw(json_member(object, "battery_consumed"));
  record.cleaning_complete = json_bool(json_member(object, "cleaning_complete"));
  record.timing = raw(json_member(object, "timing"));
  record.runs = raw(json_member(object, "runs"));
  record.received = static_cast<int64_t>(clamp_number(json_number(json_member(object, "received")), 0, 4e18));
  record.bytes = static_cast<uint64_t>(clamp_number(json_number(json_member(object, "bytes")), 0, 4e18));
  return true;
}

void Store::load_robot(const std::string& serial) {
  RobotRecords& robot = robots_[serial];
  robot.records.clear();
  std::string text;
  if (!read_file(robot_dir(serial) + "/index.json", text, MAX_INDEX_BYTES)) return;

  /* The index is written by save_robot(), but a power cut at the wrong
     moment or worn flash could still leave garbage; skip anything that
     doesn't check out rather than trusting it. */
  std::string compact;
  if (!json_validate(text.data(), text.size(), &compact)) {
    VLOGE(TAG, "index of %s is damaged, its runs are not listed", serial.c_str());
    return;
  }
  for (JsonSpan item : json_items(json_span(compact.data(), compact.size()))) {
    FloorRecord record;
    if (record_from_json(item, record)) robot.records.push_back(std::move(record));
  }
}

bool Store::save_robot(const std::string& serial) {
  auto found = robots_.find(serial);
  if (found == robots_.end()) return false;
  std::string text = "[";
  bool first = true;
  for (auto& record : found->second.records) {
    if (!first) text += ",\n";
    first = false;
    text += record_to_json(record);
  }
  text += "]";
  mkdirs(robot_dir(serial));
  if (!write_file(robot_dir(serial) + "/index.json", text.data(), text.size())) {
    VLOGE(TAG, "failed to write the index of %s", serial.c_str());
    return false;
  }
  return true;
}

void Store::init() {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  /* Firmware before 0.2 kept runs in /runs/<serial>/<id>/; that layout is gone. */
  if (file_exists(plat::data_dir() + "/runs")) {
    remove_tree(plat::data_dir() + "/runs");
    VLOGI(TAG, "removed run storage of an older firmware");
  }
  mkdirs(root_dir());
  DIR* directory = opendir(root_dir().c_str());
  if (directory) {
    struct dirent* entry;
    while ((entry = readdir(directory)) != nullptr) {
      if (entry->d_name[0] == '.') continue;
      load_robot(entry->d_name);
    }
    closedir(directory);
  }
  size_t record_count = 0;
  for (auto& [serial, robot] : robots_) record_count += robot.records.size();
  VLOGI(TAG, "%u floor plan / run record(s) for %u robot(s)", static_cast<unsigned>(record_count),
        static_cast<unsigned>(robots_.size()));
}

/* ---- Space management ------------------------------------------------------- */

void Store::delete_files(const std::string& serial, const std::string& id) {
  unlink(file_path(serial, id, ".f").c_str());
  unlink(file_path(serial, id, ".p").c_str());
  unlink(file_path(serial, id, ".b").c_str());
}

bool Store::drop_oldest_unprotected() {
  /* The oldest run, across all robots, that is neither promoted nor in the
     maps list. Those two are what the user chose to keep. */
  std::string oldest_serial;
  size_t oldest_index = 0;
  int64_t oldest_time = INT64_MAX;
  for (auto& [serial, robot] : robots_) {
    for (size_t index = 0; index < robot.records.size(); index++) {
      const FloorRecord& record = robot.records[index];
      if (record.promoted || record.in_maps_list) continue;
      if (record.received < oldest_time) {
        oldest_time = record.received;
        oldest_serial = serial;
        oldest_index = index;
      }
    }
  }
  if (oldest_serial.empty()) return false;

  auto& records = robots_[oldest_serial].records;
  std::string id = to_std(records[oldest_index].id);
  records.erase(records.begin() + static_cast<long>(oldest_index));
  delete_files(oldest_serial, id);
  save_robot(oldest_serial);
  VLOGI(TAG, "pruned run %s of %s to free flash", id.c_str(), oldest_serial.c_str());
  return true;
}

bool Store::make_room(uint64_t bytes_needed) {
  for (;;) {
    uint64_t total = 0, used = 0;
    if (!plat::fs_space(total, used)) return true;  /* can't tell; let the write decide */
    uint64_t free_bytes = total > used ? total - used : 0;
    if (free_bytes >= bytes_needed + STORAGE_RESERVE_BYTES) return true;
    if (!drop_oldest_unprotected()) return false;
  }
}

/* LittleFS stores files in whole 4 KB blocks */
static uint64_t size_on_flash(uint64_t size) { return ((size + 4095) / 4096) * 4096; }

bool Store::add(const FloorRecord& incoming, const std::string& floor_map, const std::string& path_map,
                std::string& error) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  FloorRecord record = incoming;
  const std::string serial = to_std(record.robot), id = to_std(record.id);
  if (!is_safe_identifier(id, 64)) {
    error = "run id is not a plain identifier";
    return false;
  }
  RobotRecords& robot = robots_[serial];

  /* A re-upload of the same id replaces the old record but keeps what the
     user set. (Upstream fails on the duplicate key and answers 500.) */
  for (auto position = robot.records.begin(); position != robot.records.end(); ++position) {
    if (position->id == record.id) {
      record.name = position->name;
      record.promoted = position->promoted;
      record.in_maps_list = position->in_maps_list;
      robot.records.erase(position);
      break;
    }
  }

  /* both maps, plus room for the index to grow and LittleFS metadata */
  uint64_t bytes_needed = size_on_flash(floor_map.size()) + size_on_flash(path_map.size()) + 8192;
  if (!make_room(bytes_needed)) {
    error = "not enough flash (" + std::to_string(bytes_needed) + " bytes needed) and nothing left to prune";
    return false;
  }
  mkdirs(robot_dir(serial));
  if (!write_file(file_path(serial, id, ".f"), floor_map.data(), floor_map.size()) ||
      !write_file(file_path(serial, id, ".p"), path_map.data(), path_map.size())) {
    delete_files(serial, id);
    error = "failed to write the map files";
    return false;
  }
  record.received = static_cast<int64_t>(time(nullptr));
  record.bytes = floor_map.size() + path_map.size();
  robot.records.push_back(record);
  if (!save_robot(serial)) {
    error = "failed to write the index";
    return false;
  }
  return true;
}

/* ---- Lookups and changes ----------------------------------------------------- */

pvector<FloorRecord> Store::records(const std::string& serial) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto found = robots_.find(serial);
  return found == robots_.end() ? pvector<FloorRecord>() : found->second.records;
}

bool Store::get(const std::string& serial, const std::string& id, FloorRecord& out) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto found = robots_.find(serial);
  if (found == robots_.end()) return false;
  for (auto& record : found->second.records) {
    if (to_std(record.id) == id) {
      out = record;
      return true;
    }
  }
  return false;
}

bool Store::get_by_id(const std::string& id, FloorRecord& out) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  for (auto& [serial, robot] : robots_) {
    for (auto& record : robot.records) {
      if (to_std(record.id) == id) {
        out = record;
        return true;
      }
    }
  }
  return false;
}

bool Store::exists(const std::string& id) { return !owner_of(id).empty(); }

bool Store::update(const std::string& serial, const std::string& id, const std::function<void(FloorRecord&)>& change) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto found = robots_.find(serial);
  if (found == robots_.end()) return false;
  for (auto& record : found->second.records) {
    if (to_std(record.id) == id) {
      change(record);
      save_robot(serial);
      return true;
    }
  }
  return false;
}

bool Store::update_by_id(const std::string& id, const std::function<void(FloorRecord&)>& change) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  for (auto& [serial, robot] : robots_) {
    for (auto& record : robot.records) {
      if (to_std(record.id) == id) {
        change(record);
        save_robot(serial);
        return true;
      }
    }
  }
  return false;
}

void Store::update_all(const std::string& serial, const std::function<void(FloorRecord&)>& change) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto found = robots_.find(serial);
  if (found == robots_.end()) return;
  for (auto& record : found->second.records) change(record);
  save_robot(serial);
}

bool Store::read_map(const std::string& serial, const std::string& id, MapFile which, std::string& out) {
  return read_file(file_path(serial, id, which == MapFile::Floor ? ".f" : ".p"), out, MAP_MAX_COMPRESSED_BYTES);
}

std::string Store::map_path(const std::string& serial, const std::string& id, MapFile which) {
  std::string path = file_path(serial, id, which == MapFile::Floor ? ".f" : ".p");
  return file_exists(path) ? path : std::string();
}

/* ---- Boundaries ---------------------------------------------------------------- */

std::string Store::owner_of(const std::string& map_id) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  for (auto& [serial, robot] : robots_)
    for (auto& record : robot.records)
      if (to_std(record.id) == map_id) return serial;
  return {};
}

std::string boundaries_json(const pvector<Boundary>& boundaries) {
  /* upstream get_boundaries() key order */
  std::string out = "[";
  bool first = true;
  for (auto& boundary : boundaries) {
    if (!first) out += ", ";
    first = false;
    out += "{\"id\": " + python_json_string(to_std(boundary.id)) +
           ", \"name\": " + python_json_string(to_std(boundary.name)) +
           ", \"enabled\": " + (boundary.enabled ? "true" : "false") +
           ", \"color\": " + python_json_string(to_std(boundary.color)) +
           ", \"vertices\": " + (boundary.vertices.empty() ? std::string("[]") : to_std(boundary.vertices)) +
           ", \"function\": " + python_json_string(to_std(boundary.function)) +
           ", \"type\": " + python_json_string(to_std(boundary.type)) + "}";
  }
  return out + "]";
}

pvector<Boundary> Store::boundaries(const std::string& map_id) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  pvector<Boundary> out;
  std::string owner = owner_of(map_id);
  if (owner.empty()) return out;
  std::string text, compact;
  if (!read_file(file_path(owner, map_id, ".b"), text, MAX_BOUNDARY_FILE_BYTES)) return out;
  if (!json_validate(text.data(), text.size(), &compact)) {
    VLOGE(TAG, "boundaries of %s are damaged, ignoring them", map_id.c_str());
    return out;
  }
  for (JsonSpan object : json_items(json_span(compact.data(), compact.size()))) {
    Boundary boundary;
    boundary.id = to_ps(json_string(json_member(object, "id")));
    boundary.name = to_ps(json_string(json_member(object, "name")));
    boundary.enabled = json_bool(json_member(object, "enabled"));
    boundary.color = to_ps(json_string(json_member(object, "color")));
    JsonSpan vertices = json_member(object, "vertices");
    boundary.vertices = vertices.ok() ? to_ps(vertices.str()) : pstring("[]");
    boundary.function = to_ps(json_string(json_member(object, "function")));
    boundary.type = to_ps(json_string(json_member(object, "type")));
    out.push_back(std::move(boundary));
  }
  return out;
}

bool Store::set_boundaries(const std::string& map_id, const pvector<Boundary>& boundaries) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  std::string owner = owner_of(map_id);
  if (owner.empty()) return false;
  std::string path = file_path(owner, map_id, ".b");
  if (boundaries.empty()) {
    unlink(path.c_str());
    return true;
  }
  std::string text = boundaries_json(boundaries);
  return write_file(path, text.data(), text.size());
}

std::string Store::debug_json() {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  std::string out = "{";
  bool first = true;
  for (auto& [serial, robot] : robots_) {
    if (!first) out += ", ";
    first = false;
    size_t kept_count = 0;
    uint64_t map_bytes = 0;
    for (auto& record : robot.records) {
      if (record.promoted || record.in_maps_list) kept_count++;
      map_bytes += record.bytes;
    }
    out += python_json_string(serial) + ": {\"records\": " + std::to_string(robot.records.size()) +
           ", \"kept_floor_plans\": " + std::to_string(kept_count) + ", \"map_bytes\": " + std::to_string(map_bytes) +
           "}";
  }
  return out + "}";
}
