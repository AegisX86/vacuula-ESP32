/*
 * Vacuula ESP32, floor plan promote and demote
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of upstream gen4/app.py post_promote(), demote_floorplan(),
 * _build_pgm_bytes() and _mark_targets_inside_zones().
 *
 * Promoting makes a stored run's floor map the one the robot navigates by.
 * The robot gets the floor map, the path map, one image of all no-go
 * shapes and one image per cleaning zone, each as a zlib-compressed
 * 16-bit PGM in base64, all in one request. tests/api_e2e.py checks the
 * payload against what upstream builds for the same floor plan.
 */
#pragma once

#include <string>
#include <vector>

#include "psram.h"
#include "store.h"

struct PromoteResult {
  int status = 200;
  std::string body;  /* JSON */
};

PromoteResult promote_floorplan(const std::string& serial, const std::string& map_id);
/* Tells the robot to drop a promoted floor plan, without waiting for its
   answer (as upstream does). False with "Robot not connected" when the
   robot isn't connected. */
bool demote_floorplan(const std::string& serial, const std::string& map_id, std::string& message);

/* ---- Building blocks, exposed for tests ---- */

/* Compressed 16-bit PGM with the given shapes drawn in, as upstream sends
   no-go and cleaning zone images. */
bool build_track_image(const FloorRecord& floor_plan, const std::vector<const Boundary*>& shapes, std::string& out);
/* The path map with every "6" (target) cell inside a cleaning polygon
   changed to "4". Returns the original map when nothing changes or on
   any problem, like upstream. */
std::string mark_targets_inside_zones(const std::string& path_map, const std::vector<const Boundary*>& cleaning_zones,
                                      const FloorRecord& floor_plan, int* changed_count = nullptr);
/* The PGM header of the images sent to the robot for a floor plan. */
std::string track_pgm_header(const FloorRecord& floor_plan);
