/*
 * Vacuula ESP32, floor plan promote and demote
 *
 * Author: Aigis (P.R_Aigis), 2026
 */
#include "promote.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "config.h"
#include "gen4_server.h"
#include "jsonx.h"
#include "log.h"
#include "mbedtls/base64.h"
#include "pildraw.h"
#include "platform.h"
#include "registry.h"
#include "rle_deflate.h"
#include "util.h"

static const char* TAG = "promote";

static constexpr uint8_t INSIDE_ZONE_PIXEL = 0xFF;
static constexpr int NOGO_LINE_WIDTH = 9;      /* upstream gen4/app.py */
static constexpr int PROMOTE_TIMEOUT_S = 60;   /* the robot unpacks and checks every image first */
static const char* NOGO_TRACK_UUID = "a5730f32-3214-4fa8-bfc4-92ca4f83abcf";  /* fixed in upstream */

/* Path map cell values (upstream _mark_targets_inside_zones) */
static constexpr uint8_t CELL_TARGET = 6;
static constexpr uint8_t CELL_TARGET_IN_ZONE = 4;

static std::string base64_encode(const std::string& data) {
  size_t encoded_length = 0;
  mbedtls_base64_encode(nullptr, 0, &encoded_length, reinterpret_cast<const unsigned char*>(data.data()), data.size());
  std::string out(encoded_length, '\0');
  if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(&out[0]), encoded_length, &encoded_length,
                            reinterpret_cast<const unsigned char*>(data.data()), data.size()) != 0)
    return {};
  out.resize(encoded_length);  /* the size mbedTLS asks for includes a NUL */
  return out;
}

/* Corners of a shape in map pixels. upstream:
   pts = [(p[0] * imgsize[0], p[1] * imgsize[1]) for p in boundary.vertices] */
static std::vector<PointF> shape_points(const Boundary& shape, const FloorRecord& floor_plan) {
  std::vector<PointF> points;
  const pstring& vertices = shape.vertices;
  for (JsonSpan vertex : json_items(json_span(vertices.data(), vertices.size()))) {
    auto coordinates = json_items(vertex);
    if (coordinates.size() < 2) continue;
    points.push_back({json_number(coordinates[0]) * floor_plan.image_width,
                      json_number(coordinates[1]) * floor_plan.image_height});
  }
  return points;
}

static void draw_shape(Bitmap& image, const Boundary& shape, const FloorRecord& floor_plan) {
  auto points = shape_points(shape, floor_plan);
  if (shape.type == "polyline") {
    pil::line(image, points, NOGO_LINE_WIDTH, true);
  } else if (shape.type == "polygon") {
    pil::polygon(image, points);
  }
}

std::string track_pgm_header(const FloorRecord& floor_plan) {
  auto origin = json_items(json_span(floor_plan.origin.data(), floor_plan.origin.size()));
  std::string origin_x = origin.size() > 0 ? python_number(origin[0]) : "None";
  std::string origin_y = origin.size() > 1 ? python_number(origin[1]) : "None";
  char alignment[64];
  snprintf(alignment, sizeof(alignment), "%.6f", floor_plan.alignment);
  std::string comment = "# Neato metadata: origin_x=" + origin_x + " origin_y=" + origin_y +
                        " resolution=" + python_float_repr(floor_plan.resolution) + " alignment=" + alignment;
  /* 16-bit samples, and the maxval line ends in a bare CR: that is what
     the robot's own maps look like, see upstream's comments. */
  return "P5\r\n" + comment + "\r\n" + std::to_string(floor_plan.image_width) + " " +
         std::to_string(floor_plan.image_height) + "\r\n65535\r";
}

bool build_track_image(const FloorRecord& floor_plan, const std::vector<const Boundary*>& shapes, std::string& out) {
  Bitmap image(floor_plan.image_width, floor_plan.image_height);
  if (!image.ok()) return false;
  for (const Boundary* shape : shapes) draw_shape(image, *shape, floor_plan);

  /* The image goes to the compressor as runs, straight from the bitmap:
     each pixel is a big-endian 16-bit sample, 0x0000 or 0xFFFF, so a run
     of pixels is a run of twice as many equal bytes. An empty row is one
     run, and runs carry on across rows. */
  RunLengthDeflater compressor;
  std::string header = track_pgm_header(floor_plan);
  if (!compressor.write(header.data(), header.size())) return false;
  const uint64_t row_bytes = static_cast<uint64_t>(floor_plan.image_width) * 2;
  for (int y = 0; y < floor_plan.image_height; y++) {
    plat::pause_if_busy();
    if (image.row_is_empty(y)) {
      if (!compressor.add_run(0, row_bytes)) return false;
      continue;
    }
    int run_start = 0;
    bool run_inside = image.get(0, y);
    for (int x = 1; x <= floor_plan.image_width; x++) {
      if (x < floor_plan.image_width && image.get(x, y) == run_inside) continue;
      const uint8_t sample_byte = run_inside ? INSIDE_ZONE_PIXEL : 0;
      if (!compressor.add_run(sample_byte, static_cast<uint64_t>(x - run_start) * 2)) return false;
      if (x < floor_plan.image_width) {
        run_start = x;
        run_inside = image.get(x, y);
      }
    }
  }
  return compressor.finish(out);
}

/* ---- Marking targets inside cleaning zones ------------------------------------ */

namespace {

/* Largest decompressed path map we look at. Anything bigger can't be a
   map within MAP_MAX_DIMENSION and is treated as a decompression bomb. */
constexpr size_t MAX_INFLATED_PATH_MAP = static_cast<size_t>(MAP_MAX_DIMENSION) * MAP_MAX_DIMENSION * 2 + 65536;

/* First pass: total decompressed size, and the first 2 KB for the header. */
struct MeasureState {
  size_t total = 0;
  std::string head;
};

bool measure_sink(const uint8_t* data, size_t length, void* context) {
  auto* state = static_cast<MeasureState*>(context);
  if (state->head.size() < 2048) state->head.append(reinterpret_cast<const char*>(data), length < 2048 ? length : 2048);
  state->total += length;
  return state->total <= MAX_INFLATED_PATH_MAP;
}

/* Second pass: copy the map through the compressor, changing target
   cells that fall inside the mask. The pixel position is counted along
   instead of worked out from the byte offset, which saved two divisions
   for each of the map's 4 million bytes. */
struct PatchState {
  size_t position = 0;        /* offset in the decompressed map */
  size_t pixel_offset = 0;    /* where the pixels start */
  int bytes_per_pixel = 1;
  int width = 0;
  const Bitmap* mask = nullptr;
  RunLengthDeflater* compressor = nullptr;
  int changed = 0;
  int x = 0, y = 0;           /* of the pixel the next byte belongs to */
  int byte_in_pixel = 0;
  int high_byte = 0;  /* of the current 16-bit sample, which may have been in the previous chunk */
  std::string chunk;
};

bool patch_sink(const uint8_t* data, size_t length, void* context) {
  auto* state = static_cast<PatchState*>(context);
  state->chunk.assign(reinterpret_cast<const char*>(data), length);
  for (size_t index = 0; index < length; index++) {
    if (state->position++ < state->pixel_offset) continue;
    if (state->y < state->mask->height()) {
      const uint8_t byte = data[index];
      if (state->bytes_per_pixel == 1) {
        if (byte == CELL_TARGET && state->mask->get(state->x, state->y)) {
          state->chunk[index] = static_cast<char>(CELL_TARGET_IN_ZONE);
          state->changed++;
        }
      } else if (state->byte_in_pixel == 0) {
        state->high_byte = byte;
      } else if (state->high_byte == 0 && byte == CELL_TARGET && state->mask->get(state->x, state->y)) {
        /* Big-endian 6 is 0x00 0x06 and 4 is 0x00 0x04: only the low byte
           changes, so the high byte can already be out with the last chunk. */
        state->chunk[index] = static_cast<char>(CELL_TARGET_IN_ZONE);
        state->changed++;
      }
    }
    if (++state->byte_in_pixel == state->bytes_per_pixel) {
      state->byte_in_pixel = 0;
      if (++state->x == state->width) {
        state->x = 0;
        state->y++;
      }
    }
  }
  return state->compressor->write(state->chunk.data(), state->chunk.size());
}

/* upstream _pgm_tokens(buf, n): the first n whitespace-separated header
   tokens, skipping '#' comments */
std::vector<std::string> pgm_tokens(const std::string& buffer, size_t token_count) {
  std::vector<std::string> tokens;
  auto is_space = [](char symbol) { return symbol == ' ' || symbol == '\t' || symbol == '\r' || symbol == '\n'; };
  size_t position = 0;
  while (tokens.size() < token_count && position < buffer.size()) {
    char symbol = buffer[position];
    if (is_space(symbol)) {
      position++;
    } else if (symbol == '#') {
      size_t line_end = buffer.find('\n', position);
      position = line_end == std::string::npos ? buffer.size() : line_end + 1;
    } else {
      size_t token_end = position;
      while (token_end < buffer.size() && !is_space(buffer[token_end]) && buffer[token_end] != '#') token_end++;
      tokens.push_back(buffer.substr(position, token_end - position));
      position = token_end;
    }
  }
  return tokens;
}

}  // namespace

std::string mark_targets_inside_zones(const std::string& path_map, const std::vector<const Boundary*>& cleaning_zones,
                                      const FloorRecord& floor_plan, int* changed_count) {
  if (changed_count) *changed_count = 0;
  const auto* compressed = reinterpret_cast<const uint8_t*>(path_map.data());

  MeasureState measured;
  if (!plat::inflate_stream(compressed, path_map.size(), measure_sink, &measured)) return path_map;
  if (measured.head.compare(0, 2, "P5") != 0) return path_map;
  auto tokens = pgm_tokens(measured.head, 4);  /* P5, width, height, maxval */
  if (tokens.size() < 4) {
    VLOGW(TAG, "path map has a malformed header, not marking targets");
    return path_map;
  }
  char* parse_end = nullptr;
  long maxval = strtol(tokens[3].c_str(), &parse_end, 10);
  if (!parse_end || *parse_end || maxval < 1 || maxval > 65535) return path_map;
  int bytes_per_pixel = maxval > 255 ? 2 : 1;

  /* Like upstream, the pixels are taken to be the last width*height*bpp
     bytes, with the floor plan's size. A header of 4..1024 bytes before
     them is the sanity check that the two maps really match. */
  size_t pixel_bytes = static_cast<size_t>(floor_plan.image_width) * static_cast<size_t>(floor_plan.image_height) *
                       static_cast<size_t>(bytes_per_pixel);
  if (measured.total < pixel_bytes) return path_map;
  size_t pixel_offset = measured.total - pixel_bytes;
  if (pixel_offset < 4 || pixel_offset > 1024) {
    VLOGW(TAG, "path map size doesn't match the floor plan (offset %u, %d byte pixels), not marking targets",
          static_cast<unsigned>(pixel_offset), bytes_per_pixel);
    return path_map;
  }

  Bitmap mask(floor_plan.image_width, floor_plan.image_height);
  if (!mask.ok()) return path_map;
  bool any_polygon = false;
  for (const Boundary* zone : cleaning_zones) {
    if (zone->type != "polygon") continue;
    auto points = shape_points(*zone, floor_plan);
    if (points.size() < 3) continue;
    pil::polygon(mask, points);
    any_polygon = true;
  }
  if (!any_polygon) return path_map;

  RunLengthDeflater compressor;
  PatchState patch;
  patch.pixel_offset = pixel_offset;
  patch.bytes_per_pixel = bytes_per_pixel;
  patch.width = floor_plan.image_width;
  patch.mask = &mask;
  patch.compressor = &compressor;
  if (!plat::inflate_stream(compressed, path_map.size(), patch_sink, &patch)) return path_map;
  if (patch.changed == 0) return path_map;
  std::string out;
  if (!compressor.finish(out)) return path_map;
  if (changed_count) *changed_count = patch.changed;
  VLOGI(TAG, "marked %d target cell(s) inside cleaning zones", patch.changed);
  return out;
}

/* ---- Demote and promote ------------------------------------------------------------ */

static std::string robot_request(const std::string& request_id, const std::string& body_json) {
  return "{\"type\": \"request\", \"id\": \"" + request_id + "\", \"to\": {\"service\": \"robot\"}, \"body\": " +
         body_json + "}";
}

bool demote_floorplan(const std::string& serial, const std::string& map_id, std::string& message) {
  auto session = g_registry.session(serial);
  if (!session) {
    message = "Robot not connected";
    return false;
  }
  std::string request_id = uuid4();
  g_registry.ignore_reply(request_id);
  session->enqueue(robot_request(
      request_id, "{\"ability\": \"maps.demote_floorplan\", \"rank_uuid\": " + python_json_string(map_id) + "}"));
  g_store.update(serial, map_id, [](FloorRecord& record) { record.promoted = false; });
  return true;
}

static PromoteResult error_result(int status, const std::string& message) {
  return {status, "{\"error\": " + python_json_string(message) + "}"};
}

PromoteResult promote_floorplan(const std::string& serial, const std::string& map_id) {
  /* One promote at a time. Each holds a few MB of images and base64, and
     two at once for the same robot would race on which one ends up
     marked as promoted. */
  static std::mutex promote_mutex;
  std::lock_guard<std::mutex> one_at_a_time(promote_mutex);

  if (!g_registry.session(serial)) return error_result(400, "Robot not connected");
  FloorRecord floor_plan;
  if (!g_store.get_by_id(map_id, floor_plan) || to_std(floor_plan.robot) != serial)
    return error_result(404, "Map not found");

  pvector<Boundary> all_boundaries = g_store.boundaries(map_id);
  std::vector<const Boundary*> cleaning_zones, nogo_shapes;
  for (auto& boundary : all_boundaries) {
    if (!boundary.enabled) continue;
    if (boundary.function == "cleaning") cleaning_zones.push_back(&boundary);
    if (boundary.function == "nogo") nogo_shapes.push_back(&boundary);
  }

  /* upstream demotes the currently promoted plan first */
  for (auto& record : g_store.records(serial)) {
    if (record.promoted) {
      std::string message;
      if (!demote_floorplan(serial, to_std(record.id), message)) return error_result(400, message);
      break;
    }
  }

  const int64_t started_ms = plat::uptime_ms();
  std::string nogo_image;
  if (!build_track_image(floor_plan, nogo_shapes, nogo_image))
    return error_result(500, "Failed to build the no-go map (out of memory?)");

  const int64_t nogo_done_ms = plat::uptime_ms();

  std::string cleaning_tracks = "[";
  for (size_t index = 0; index < cleaning_zones.size(); index++) {
    std::string zone_image;
    if (!build_track_image(floor_plan, {cleaning_zones[index]}, zone_image))
      return error_result(500, "Failed to build a cleaning zone map");
    if (index) cleaning_tracks += ", ";
    cleaning_tracks += "{\"track_uuid\": " + python_json_string(to_std(cleaning_zones[index]->id)) +
                       ", \"binary\": " + python_json_string(base64_encode(zone_image)) + "}";
  }
  cleaning_tracks += "]";
  const int64_t zones_done_ms = plat::uptime_ms();

  std::string floor_map, path_map;
  if (!g_store.read_map(serial, map_id, Store::MapFile::Floor, floor_map) ||
      !g_store.read_map(serial, map_id, Store::MapFile::Path, path_map))
    return error_result(500, "Failed to read map files");
  std::string patched_path_map = mark_targets_inside_zones(path_map, cleaning_zones, floor_plan);
  const int64_t path_done_ms = plat::uptime_ms();

  auto base = json_items(json_span(floor_plan.base.data(), floor_plan.base.size()));
  auto base_value = [&](size_t index) { return index < base.size() ? python_number(base[index]) : std::string("null"); };
  std::string payload = "{\"ability\": \"maps.promote_floorplan\", \"rank_uuid\": " + python_json_string(map_id) +
                        ", \"rank_binary\": " + python_json_string(base64_encode(floor_map)) +
                        ", \"real_binary\": " + python_json_string(base64_encode(patched_path_map)) +
                        ", \"old_rank_uuid\": null, \"base\": {\"x\": " + base_value(0) + ", \"y\": " + base_value(1) +
                        ", \"dir\": " + base_value(2) + "}, \"date_created\": " +
                        python_json_string(to_std(floor_plan.created_at)) + ", \"nogo_track\": {\"track_uuid\": \"" +
                        NOGO_TRACK_UUID + "\", \"binary\": " + python_json_string(base64_encode(nogo_image)) +
                        "}, \"cleaning_tracks\": " + cleaning_tracks + "}";
  /* Where the time goes, so slow promotes can be told apart */
  VLOGI(TAG,
        "promote %s: %u no-go shape(s), %u cleaning zone(s), payload %u bytes, built in %lld ms "
        "(no-go map %lld, zone maps %lld, path map %lld, payload %lld)",
        map_id.c_str(), static_cast<unsigned>(nogo_shapes.size()), static_cast<unsigned>(cleaning_zones.size()),
        static_cast<unsigned>(payload.size()), static_cast<long long>(plat::uptime_ms() - started_ms),
        static_cast<long long>(nogo_done_ms - started_ms), static_cast<long long>(zones_done_ms - nogo_done_ms),
        static_cast<long long>(path_done_ms - zones_done_ms), static_cast<long long>(plat::uptime_ms() - path_done_ms));

  auto session = g_registry.session(serial);
  if (!session) return error_result(400, "Robot not connected");
  std::string request_id = uuid4();
  auto pending = g_registry.add_pending(request_id);
  if (!session->enqueue(robot_request(request_id, payload))) {
    g_registry.remove_pending(request_id);
    return error_result(502, "Failed to send promote to robot");
  }
  {
    std::unique_lock<std::mutex> lock(pending->mutex);
    bool answered = pending->answered.wait_for(lock, std::chrono::seconds(PROMOTE_TIMEOUT_S),
                                               [&] { return pending->done; });
    if (!answered) {
      lock.unlock();
      g_registry.remove_pending(request_id);
      VLOGE(TAG, "robot %s did not answer the promote in time", serial.c_str());
      return error_result(504, "Robot did not acknowledge promote in time");
    }
  }
  if (pending->code != 200) {
    VLOGE(TAG, "robot %s rejected the promote with status %d", serial.c_str(), pending->code);
    return error_result(502, "Robot rejected promote (status " + std::to_string(pending->code) + ")");
  }

  /* The run could have been pruned while we waited */
  if (!g_store.exists(map_id)) return error_result(404, "Map not found");
  g_store.update_all(serial, [&](FloorRecord& record) { record.promoted = to_std(record.id) == map_id; });
  return {200, payload};
}
