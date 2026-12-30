/*
 * Vacuula ESP32, run and floor plan store
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Replaces upstream's SQLite tables and uploads/maps folder for Gen4 robots.
 *
 * What upstream keeps, and where it lives here:
 *   gen4__floor_plan + gen4__run   one FloorRecord per maps.create (upstream
 *                                  creates both rows with the same id)
 *   gen4__boundary                 one file per floor plan
 *   uploads/maps/<serial>/<id>/    the two compressed maps
 *
 * Layout on flash, flat per robot because LittleFS spends a whole 4 KB
 * block on every directory:
 *   /littlefs/r/<serial>/index.json   all records of that robot
 *   /littlefs/r/<serial>/<id>.f       floor map (rank_binary.pgm.nz)
 *   /littlefs/r/<serial>/<id>.p       path map  (real_binary.pgm.nz)
 *   /littlefs/r/<serial>/<id>.b       boundaries (no-go lines, zones)
 *
 * Design notes:
 *   Upstream keeps every run forever. A few MB of flash can't, so when
 *   space runs low the oldest runs are pruned, except floor plans that are
 *   promoted or in the maps list. The index lives in PSRAM and is written
 *   back whole on every change; it is small (about 1 KB per run).
 *   One recursive mutex guards everything. Record lookups return copies so
 *   no caller holds a reference into the index while another thread
 *   changes it.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "psram.h"

struct FloorRecord {
  pstring id, robot;

  /* gen4__floor_plan columns */
  pstring name = "(unnamed)";
  bool promoted = false;
  bool in_maps_list = false;
  pstring base;    /* JSON "[x, y, dir]" as Python writes it */
  pstring origin;  /* JSON "[x, y]" */
  double resolution = 0;
  double alignment = 0;
  int image_width = 0, image_height = 0;
  pstring created_at;

  /* gen4__run columns */
  pstring started_by;
  pstring battery_consumed;  /* JSON number text */
  bool cleaning_complete = false;
  pstring timing;  /* compact JSON as the robot sent it */
  pstring runs;    /* compact JSON */

  /* bookkeeping, not shown by the API */
  int64_t received = 0;  /* time() when stored, decides pruning order */
  uint64_t bytes = 0;    /* size of both map files */
};

/* A no-go line or cleaning zone, as the web app posts it. */
struct Boundary {
  pstring id, name, color, type, function;
  pstring vertices;  /* compact JSON array of [x, y] fractions of the map size */
  bool enabled = false;
};

class Store {
 public:
  void init();

  /* maps.create. Prunes old runs if needed; false (with a reason) if the
     maps still don't fit. A run with an id we already have replaces it. */
  bool add(const FloorRecord& record, const std::string& floor_map, const std::string& path_map,
           std::string& error);

  pvector<FloorRecord> records(const std::string& serial);
  bool get(const std::string& serial, const std::string& id, FloorRecord& out);
  /* Upstream looks some floor plans up by id alone (session.get). */
  bool get_by_id(const std::string& id, FloorRecord& out);
  bool exists(const std::string& id);
  /* Change a record in place and save. False if there is no such record. */
  bool update(const std::string& serial, const std::string& id, const std::function<void(FloorRecord&)>& change);
  bool update_by_id(const std::string& id, const std::function<void(FloorRecord&)>& change);
  void update_all(const std::string& serial, const std::function<void(FloorRecord&)>& change);

  enum class MapFile { Floor, Path };
  bool read_map(const std::string& serial, const std::string& id, MapFile which, std::string& out);
  /* Path of a stored map file, or "" if there is none. */
  std::string map_path(const std::string& serial, const std::string& id, MapFile which);

  pvector<Boundary> boundaries(const std::string& map_id);
  /* False if the floor plan doesn't exist or the file can't be written. */
  bool set_boundaries(const std::string& map_id, const pvector<Boundary>& boundaries);

  /* Per-robot record counts and sizes for the /esp page. */
  std::string debug_json();

 private:
  struct RobotRecords {
    pvector<FloorRecord> records;
  };
  std::string robot_dir(const std::string& serial) const;
  std::string file_path(const std::string& serial, const std::string& id, const char* extension) const;
  void load_robot(const std::string& serial);
  bool save_robot(const std::string& serial);
  void delete_files(const std::string& serial, const std::string& id);
  bool make_room(uint64_t bytes_needed);
  bool drop_oldest_unprotected();
  /* Serial of the robot that owns a floor plan, "" if none does. */
  std::string owner_of(const std::string& map_id);

  std::recursive_mutex mutex_;
  std::map<std::string, RobotRecords> robots_;
};

extern Store g_store;

/* upstream get_boundaries() output, Python json.dumps formatting */
std::string boundaries_json(const pvector<Boundary>& boundaries);
