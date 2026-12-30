/*
 * Vacuula ESP32, fuzz harness
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Throws random and mutated input at every parser and decoder in src/core,
 * meant to run under AddressSanitizer and UndefinedBehaviorSanitizer
 * (cmake -DVACUULA_SANITIZE=ON). A crash, a sanitizer report or a failed
 * check is a bug; a clean run prints a summary and exits 0.
 *
 *   fuzz_core [iterations] [seed]       all targets
 *   fuzz_core json-diff < corpus.txt    for tests/fuzz_json_diff.py
 *
 * Design notes:
 *   No libFuzzer: the toolchain this was developed on has no clang
 *   sanitizer runtime, so this is a plain loop with a seeded generator.
 *   Each target builds inputs that are almost right (a real PGM with one
 *   number changed, valid JSON with a byte flipped), because that reaches
 *   much deeper into the code than pure noise.
 *
 *   json-diff mode reads one base64 line per input and prints whether the
 *   validator accepted it and what python_json_dumps() makes of it; the
 *   Python script compares that with json.loads()/json.dumps().
 */
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "../src/core/api.h"
#include "../src/core/jsonx.h"
#include "../src/core/mapconv.h"
#include "../src/core/packet.h"
#include "../src/core/pildraw.h"
#include "../src/core/platform.h"
#include "../src/core/promote.h"
#include "../src/core/registry.h"
#include "../src/core/rle_deflate.h"
#include "../src/core/settings.h"
#include "../src/core/store.h"
#include "../src/core/util.h"
#include "../src/core/waiting.h"
#include "config.h"

static std::mt19937_64 generator;
static int failures = 0;

static uint64_t random_below(uint64_t limit) { return limit ? generator() % limit : 0; }
static bool coin(int percent) { return random_below(100) < static_cast<uint64_t>(percent); }

static void check(bool condition, const char* what) {
  if (condition) return;
  failures++;
  fprintf(stderr, "CHECK FAILED: %s\n", what);
}

/* ---- Input builders ------------------------------------------------------------ */

static std::string random_bytes(size_t max_length) {
  std::string bytes(random_below(max_length + 1), '\0');
  for (char& symbol : bytes) symbol = static_cast<char>(random_below(256));
  return bytes;
}

static std::string random_json_string() {
  static const char* const pieces[] = {"a", "serial", "\\n", "\\\"", "\\u00e9", "\\ud83d\\ude00", "\\ud800", "é", " ",
                                       "\\\\", "\\/", "id", "type", "event", "\\u0000", "日本"};
  std::string out = "\"";
  int count = static_cast<int>(random_below(6));
  for (int piece = 0; piece < count; piece++) out += pieces[random_below(sizeof(pieces) / sizeof(pieces[0]))];
  return out + "\"";
}

static std::string random_json_number() {
  static const char* const numbers[] = {"0", "-0", "1", "-1", "0.1", "1e5", "1E-7", "123456789012345678901234567890",
                                        "3.141592653589793", "1e400", "-1e-400", "2.5e+3", "40.0", "0.02", "1e22"};
  return numbers[random_below(sizeof(numbers) / sizeof(numbers[0]))];
}

static std::string random_json(int depth) {
  switch (depth > 0 ? random_below(7) : random_below(4)) {
    case 0: return random_json_string();
    case 1: return random_json_number();
    case 2: return coin(50) ? "true" : (coin(50) ? "false" : "null");
    case 3: return random_json_number();
    case 4:
    case 5: {
      std::string out = "{";
      int count = static_cast<int>(random_below(5));
      for (int member = 0; member < count; member++) {
        if (member) out += coin(70) ? ", " : ",";
        /* repeated keys on purpose: dicts keep the last value */
        out += coin(30) ? "\"id\"" : random_json_string();
        out += coin(70) ? ": " : ":";
        out += random_json(depth - 1);
      }
      return out + "}";
    }
    default: {
      std::string out = "[";
      int count = static_cast<int>(random_below(5));
      for (int item = 0; item < count; item++) {
        if (item) out += coin(50) ? ", " : ",\n";
        out += random_json(depth - 1);
      }
      return out + "]";
    }
  }
}

/* Small random edits: flip, insert, delete, duplicate, truncate. */
static std::string mutate(std::string data) {
  int edits = 1 + static_cast<int>(random_below(4));
  for (int edit = 0; edit < edits; edit++) {
    size_t position = random_below(data.size() + 1);
    switch (random_below(6)) {
      case 0:
        if (!data.empty() && position < data.size()) data[position] = static_cast<char>(random_below(256));
        break;
      case 1: data.insert(position, 1, "{}[]\",:\\0123456789eE.-+ntf\n"[random_below(28)]); break;
      case 2:
        if (position < data.size()) data.erase(position, 1 + random_below(4));
        break;
      case 3:
        if (!data.empty()) {
          size_t start = random_below(data.size());
          data.insert(position, data.substr(start, random_below(16)));
        }
        break;
      case 4: data.resize(position); break;
      default:
        if (position < data.size()) data[position] ^= static_cast<char>(1u << random_below(8));
    }
  }
  return data;
}

static std::string zlib_compress(const std::string& data) {
  uLongf length = compressBound(data.size());
  std::string out(length, '\0');
  compress2(reinterpret_cast<Bytef*>(&out[0]), &length, reinterpret_cast<const Bytef*>(data.data()), data.size(), 6);
  out.resize(length);
  return out;
}

/* A PGM like the robot sends, with random size, depth and metadata, often
   slightly broken. */
static std::string random_pgm(bool keep_valid) {
  static const int sizes[] = {1, 2, 7, 64, 300, 0, -5, 4096, 4097, 100000, 2147483647};
  int width = keep_valid || coin(80) ? 1 + static_cast<int>(random_below(200)) : sizes[random_below(11)];
  int height = keep_valid || coin(80) ? 1 + static_cast<int>(random_below(200)) : sizes[random_below(11)];
  int maxval = coin(60) ? 255 : (coin(50) ? 65535 : static_cast<int>(random_below(70000)));
  if (keep_valid && (maxval < 1 || maxval > 65535)) maxval = 255;
  std::string header = "P5\n# Neato metadata: origin_x=" + random_json_number() + " origin_y=-" + random_json_number() +
                       " resolution=0.02 alignment=0.008727 junk=1_000 bad=1__0\n" + std::to_string(width) + " " +
                       std::to_string(height) + "\n" + std::to_string(maxval) + "\n";
  int bytes_per_pixel = maxval < 256 ? 1 : 2;
  size_t pixel_bytes =
      width > 0 && height > 0 && width <= 400 && height <= 400 ? static_cast<size_t>(width) * height * bytes_per_pixel : 64;
  std::string pixels(pixel_bytes, '\0');
  for (char& value : pixels) value = static_cast<char>(coin(20) ? 6 : random_below(256));
  if (!keep_valid && coin(20)) pixels.resize(random_below(pixels.size() + 1));
  std::string image = header + pixels;
  if (!keep_valid && coin(20)) image = mutate(image);
  return image;
}

/* ---- Targets ------------------------------------------------------------------------ */

static void fuzz_packets() {
  PacketAssembler assembler(1 + random_below(5000));
  std::string stream = random_bytes(2000);
  /* sometimes well-formed packets in front */
  if (coin(50)) {
    std::string body = random_json(3);
    uint8_t header[4];
    encode_packet_header(body.size(), header);
    stream = std::string(reinterpret_cast<char*>(header), 4) + body + stream;
  }
  size_t position = 0;
  while (position < stream.size()) {
    size_t take = 1 + random_below(300);
    if (take > stream.size() - position) take = stream.size() - position;
    auto result = assembler.feed(reinterpret_cast<const uint8_t*>(stream.data() + position), take,
                                 [](uint8_t* data, size_t length) { check(data[length] == 0, "packet NUL-terminated"); });
    if (result != PacketAssembler::Result::Ok) break;
    position += take;
  }
}

static void exercise_spans(JsonSpan value, int depth) {
  if (depth > 40) return;
  json_is_int_literal(value);
  python_number(value);
  json_string(value);
  json_bool(value);
  json_number(value);
  for (auto& member : json_members(value)) exercise_spans(member.second, depth + 1);
  for (auto item : json_items(value)) exercise_spans(item, depth + 1);
}

static void fuzz_json() {
  std::string text = random_json(1 + static_cast<int>(random_below(5)));
  if (coin(60)) text = mutate(text);
  if (coin(5)) text = std::string(random_below(2000), '[');  /* deep nesting */

  std::string compact;
  bool valid = json_validate(text.data(), text.size(), &compact);
  JsonSpan span = json_span(text.data(), text.size());
  exercise_spans(span, 0);  /* must survive invalid text too */
  if (valid) {
    check(compact.find('\n') == std::string::npos, "compact JSON has no newline");
    std::string again;
    check(json_validate(compact.data(), compact.size(), &again) && again == compact, "compact JSON stays the same");
    std::string dumped = python_json_dumps(json_span(compact.data(), compact.size()));
    check(dumped.find('\n') == std::string::npos, "python_json_dumps has no newline");
    check(json_validate(dumped.data(), dumped.size()), "python_json_dumps output is valid JSON");
  }
  python_float_repr(std::ldexp(static_cast<double>(generator()), static_cast<int>(random_below(2000)) - 1000));
}

static void fuzz_base64() {
  std::string text = coin(50) ? random_bytes(200) : std::string("QUJD\\/EFG\\n+_-=") + random_bytes(20);
  base64_decode_inplace(&text[0], text.size());

  std::string message = "{\"rank_binary\": \"" + random_bytes(40) + "\", \"real_binary\":" + random_bytes(10);
  if (coin(50)) message = mutate(message);
  size_t value_length = 0;
  char* value = find_json_string_value(&message[0], message.size(), "rank_binary", &value_length);
  if (value) check(value >= message.data() && value + value_length <= message.data() + message.size(), "value inside buffer");
  find_json_string_value(&message[0], message.size(), "real_binary", &value_length);
}

static void fuzz_maps() {
  std::string compressed = zlib_compress(random_pgm(false));
  if (coin(20)) compressed = mutate(compressed);
  if (coin(3)) compressed = zlib_compress(random_pgm(true) + std::string(3 * 1024 * 1024, '\0'));  /* trailing bomb */

  for (MapKind kind : {MapKind::Floor, MapKind::Path}) {
    std::string out, error;
    bool converted = map_to_json(
        kind, reinterpret_cast<const uint8_t*>(compressed.data()), compressed.size(),
        [&](const char* data, size_t length) {
          if (out.size() < (1u << 20)) out.append(data, length);
          return true;
        },
        ", \"base\": null", &error);
    if (converted && out.size() < (1u << 20)) check(json_validate(out.data(), out.size()), "converted map is valid JSON");
  }
  MapFacts facts = map_facts(reinterpret_cast<const uint8_t*>(compressed.data()), compressed.size());
  if (facts.ok) check(facts.width >= 1 && facts.width <= MAP_MAX_DIMENSION, "map width within limits");
}

static double random_coordinate() {
  static const double specials[] = {0, -1, 1e6, -1e6, 1e7, 1e300, -1e300, 0.5, 1999.999};
  switch (random_below(4)) {
    case 0: return specials[random_below(9)];
    case 1: return std::numeric_limits<double>::quiet_NaN();
    case 2: return coin(50) ? std::numeric_limits<double>::infinity() : -std::numeric_limits<double>::infinity();
    default: return static_cast<double>(random_below(400)) - 100 + random_below(1000) / 1000.0;
  }
}

static void fuzz_drawing() {
  Bitmap image(1 + static_cast<int>(random_below(300)), 1 + static_cast<int>(random_below(300)));
  std::vector<PointF> points(random_below(12));
  for (auto& point : points) point = {random_coordinate(), random_coordinate()};
  pil::polygon(image, points);
  pil::line(image, points, static_cast<int>(random_below(30)) - 2, coin(50));
}

static Boundary random_boundary() {
  Boundary boundary;
  boundary.id = to_ps(uuid4());
  boundary.type = coin(50) ? "polygon" : "polyline";
  boundary.function = coin(50) ? "cleaning" : "nogo";
  boundary.enabled = true;
  std::string vertices = "[";
  int count = static_cast<int>(random_below(8));
  for (int corner = 0; corner < count; corner++) {
    if (corner) vertices += ", ";
    vertices += "[" + random_json_number() + ", " + (coin(10) ? std::string("\"x\"") : random_json_number()) + "]";
  }
  vertices += "]";
  boundary.vertices = to_ps(coin(10) ? mutate(vertices) : vertices);
  return boundary;
}

static void fuzz_promote_images() {
  FloorRecord floor_plan;
  floor_plan.image_width = static_cast<int>(random_below(120));
  floor_plan.image_height = static_cast<int>(random_below(120));
  floor_plan.origin = to_ps(coin(80) ? "[-40000, -40000]" : mutate("[1, 2]"));
  floor_plan.resolution = 0.02;
  floor_plan.alignment = coin(90) ? 0.008727 : std::numeric_limits<double>::quiet_NaN();
  pvector<Boundary> boundaries;
  int count = static_cast<int>(random_below(4));
  for (int shape = 0; shape < count; shape++) boundaries.push_back(random_boundary());
  std::vector<const Boundary*> shapes;
  for (auto& boundary : boundaries) shapes.push_back(&boundary);

  std::string image;
  build_track_image(floor_plan, shapes, image);
  std::string path_map = zlib_compress(random_pgm(coin(50)));
  mark_targets_inside_zones(path_map, shapes, floor_plan);
}

static void fuzz_store_files(const std::string& data_dir) {
  /* A damaged index or boundary file must be skipped, not trusted */
  std::string robot_dir = data_dir + "/r/FUZZROBOT";
  mkdirs(robot_dir);
  std::string index = "[{\"id\": \"run-1\", \"robot\": \"FUZZROBOT\", \"imgsize\": [" + random_json_number() + ", " +
                      random_json_number() + "], \"received\": " + random_json_number() + ", \"bytes\": " +
                      random_json_number() + "}]";
  if (coin(50)) index = mutate(index);
  write_file(robot_dir + "/index.json", index.data(), index.size());
  std::string boundaries = "[{\"id\": \"b\", \"vertices\": [[0.1, 0.2]], \"type\": \"polygon\"}]";
  if (coin(50)) boundaries = mutate(boundaries);
  write_file(robot_dir + "/run-1.b", boundaries.data(), boundaries.size());
  g_store.init();
  g_store.boundaries("run-1");
  g_store.records("FUZZROBOT");
}

/* Random requests against the whole API, with no robot connected. */
static void fuzz_api(const std::vector<std::string>& known_ids) {
  static const char* const methods[] = {"GET", "POST", "DELETE", "PUT", "OPTIONS", "HEAD", "PATCH"};
  static const char* const segments[] = {"api", "robot", "FUZZROBOT", "maps", "run", "runs", "boundaries", "promote",
                                         "use", "unuse", "command", "connect", "debug", "mapfile", "floor", "path",
                                         "..", ".", "%2e%2e", "%00", "%zz", "events", "log", "server", "cert", "esp",
                                         "assets", "index.html", "x.js", "convert", "status", "store"};
  HttpRequest request;
  request.method = methods[random_below(7)];
  int segment_count = static_cast<int>(random_below(7));
  for (int segment_index = 0; segment_index < segment_count; segment_index++) {
    std::string segment = segments[random_below(sizeof(segments) / sizeof(segments[0]))];
    if (!known_ids.empty() && coin(15)) segment = known_ids[random_below(known_ids.size())];
    request.path += "/" + segment;
  }
  if (request.path.empty()) request.path = "/";
  if (coin(30)) request.query = coin(50) ? "since=" + std::to_string(generator()) : "kind=floor&download=true";
  static const char* const hosts[] = {"192.168.1.50", "vacuula-esp.local", "evil.example.com", "", "[::1]:80",
                                      "localhost:8080", "a..b", "x.lan."};
  request.headers["host"] = hosts[random_below(8)];
  if (coin(40)) request.headers["origin"] = coin(50) ? "http://" + request.headers["host"] : "http://evil.example.com";
  if (coin(10)) request.headers["sec-fetch-site"] = "cross-site";
  if (request.method == "POST") {
    switch (random_below(4)) {
      case 0: request.body = "{\"name\": " + random_json_string() + ", \"enabled\": true}"; break;
      case 1:
        request.body = "[{\"id\": \"b1\", \"name\": \"n\", \"color\": \"#fff\", \"type\": \"polygon\", \"vertices\": "
                       "[[0.1, 0.1], [0.5, 0.1], [0.3, 0.6]], \"enabled\": true, \"function\": \"nogo\"}]";
        break;
      case 2: request.body = zlib_compress(random_pgm(coin(50))); break;
      default: request.body = random_json(3);
    }
    if (coin(30)) request.body = mutate(request.body);
  }

  RouteKind kind = api_route_kind(request);
  if (kind != RouteKind::Fast && request.path.find("promote") != std::string::npos) return;  /* waits on a robot */
  HttpResponse response = api_handle(request);
  if (response.waiting) {
    /* A robot command reached a connected robot; nothing here answers, so
       drop it instead of waiting out the timeout */
    response.waiting->cancel();
    return;
  }
  check(response.status >= 100 && response.status <= 599, "HTTP status in range");
  if (response.stream) {
    size_t streamed = 0;
    response.stream(
        [&](const char*, size_t length) {
          streamed += length;
          /* event streams never end by themselves; hang up after the first frame */
          return kind != RouteKind::EventStream && streamed < (4u << 20);
        },
        []() { return false; });
  }
  if (response.content_type == "application/json" && !response.body.empty() && response.body != "OK" && !response.stream)
    check(json_validate(response.body.data(), response.body.size()), "JSON responses are valid JSON");
}

static void check_trust_rules() {
  struct Case {
    const char* method;
    const char* host;
    const char* origin;
    bool expected;
  };
  static const Case cases[] = {
      {"GET", "192.168.1.50", "", true},
      {"GET", "vacuula-esp.local", "", true},
      {"GET", "vacuula-esp", "", true},
      {"GET", "[fe80::1]:80", "", true},
      {"GET", "attacker.example.com", "", false},  /* DNS rebinding */
      {"GET", "vacuula-esp.local.attacker.com", "", false},
      {"POST", "192.168.1.50", "http://192.168.1.50", true},
      {"POST", "192.168.1.50", "", true},  /* curl, scripts */
      {"POST", "192.168.1.50", "http://attacker.example.com", false},  /* CSRF */
      {"POST", "192.168.1.50", "null", false},
      {"POST", "192.168.1.50", "http://192.168.1.50.attacker.com", false},
      {"DELETE", "vacuula-esp.local", "http://VACUULA-ESP.local", true},
      {"POST", "vacuula-esp.local:8080", "http://vacuula-esp.local", false},  /* port differs */
  };
  for (const Case& test : cases) {
    HttpRequest request;
    request.method = test.method;
    request.path = "/api/robots";
    request.headers["host"] = test.host;
    if (*test.origin) request.headers["origin"] = test.origin;
    std::string reason;
    if (request_is_trusted(request, reason) != test.expected) {
      failures++;
      fprintf(stderr, "CHECK FAILED: trust %s Host=%s Origin=%s expected %d\n", test.method, test.host, test.origin,
              test.expected);
    }
  }
}

/* ---- json-diff mode -------------------------------------------------------------------- */

static int json_diff_mode() {
  std::string line;
  while (std::getline(std::cin, line)) {
    std::string text = line;
    long length = base64_decode_inplace(&text[0], text.size());
    if (length < 0) {
      puts("E");
      continue;
    }
    text.resize(static_cast<size_t>(length));
    std::string compact;
    if (!json_validate(text.data(), text.size(), &compact)) {
      puts("0");
      continue;
    }
    std::string dumped = python_json_dumps(json_span(compact.data(), compact.size()));
    printf("1 %s\n", dumped.c_str());
  }
  return 0;
}

/* RunLengthDeflater output must inflate (with zlib, which also checks the
   Adler-32) to exactly what went in. Inputs mix the run lengths where
   the match splitting changes (1..3, 258..261, 516..519), long runs,
   random bytes, and enough runs to need several blocks. */
static void fuzz_run_deflater() {
  static const uint64_t edge_lengths[] = {1, 2, 3, 4, 257, 258, 259, 260, 261, 262, 515, 516, 517, 518, 519};
  std::string expected;
  RunLengthDeflater compressor;
  const int pieces = static_cast<int>(random_below(coin(5) ? 40000 : 60));
  const bool few_values = coin(70);
  bool ok = true;
  for (int piece = 0; piece < pieces && ok; piece++) {
    const uint8_t value = static_cast<uint8_t>(few_values ? (coin(50) ? 0 : 0xFF) : random_below(256));
    switch (random_below(4)) {
      case 0: {
        uint64_t count = edge_lengths[random_below(sizeof(edge_lengths) / sizeof(edge_lengths[0]))];
        expected.append(count, static_cast<char>(value));
        ok = compressor.add_run(value, count);
        break;
      }
      case 1: {
        uint64_t count = coin(3) ? 200000 + random_below(400000) : random_below(5000);
        expected.append(count, static_cast<char>(value));
        ok = compressor.add_run(value, count);
        break;
      }
      default: {
        std::string bytes = coin(50) ? random_bytes(static_cast<size_t>(random_below(64)))
                                     : std::string(random_below(40), static_cast<char>(value));
        expected += bytes;
        ok = compressor.write(bytes.data(), bytes.size());
      }
    }
  }
  std::string compressed;
  check(ok && compressor.finish(compressed), "run compressor accepts its input");
  std::string inflated(expected.size() + 1, '\0');
  uLongf inflated_size = inflated.size();
  int result = uncompress(reinterpret_cast<Bytef*>(&inflated[0]), &inflated_size,
                          reinterpret_cast<const Bytef*>(compressed.data()), compressed.size());
  inflated.resize(inflated_size);
  check(result == Z_OK && inflated == expected, "run compressor output inflates to its input");
}

/* A settings partition image around `payload`, as tools/make_settings.py
   writes it */
static std::string settings_image(const std::string& payload, uint8_t version = SETTINGS_FORMAT_VERSION,
                                  uint8_t flags = 0, int64_t length_override = -1) {
  std::string image = "VSET";
  image += static_cast<char>(version);
  image += static_cast<char>(flags);
  image += std::string(2, '\0');
  const uint32_t length = length_override >= 0 ? static_cast<uint32_t>(length_override)
                                                : static_cast<uint32_t>(payload.size());
  const uint32_t crc = settings_crc32(reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
  for (int shift = 0; shift < 32; shift += 8) image += static_cast<char>((length >> shift) & 0xFF);
  for (int shift = 0; shift < 32; shift += 8) image += static_cast<char>((crc >> shift) & 0xFF);
  return image + payload;
}

static bool settings_accepted(const std::string& image, Settings* out = nullptr, std::string* problem = nullptr) {
  Settings base, parsed;
  std::string why;
  const bool accepted =
      parse_settings_image(reinterpret_cast<const uint8_t*>(image.data()), image.size(), base, parsed, why);
  if (out) *out = parsed;
  if (problem) *problem = why;
  return accepted;
}

/* Fixed cases first: the rules a hostile or damaged image must not get past */
static void check_settings_rules() {
  const std::string good = "{\"wifi_ssid\": \"home\", \"hostname\": \"vac\", \"timezone\": \"Europe/Berlin\"}";
  Settings parsed;
  std::string problem;
  check(settings_accepted(settings_image(good), &parsed) && parsed.wifi_ssid == "home" && parsed.hostname == "vac",
        "a good settings image is read");
  check(settings_crc32(reinterpret_cast<const uint8_t*>("123456789"), 9) == 0xCBF43926u, "CRC-32 check value");
  check(!settings_accepted(std::string(64, '\xFF'), nullptr, &problem) && problem.empty(), "erased flash is blank");
  check(!settings_accepted(settings_image(good, 2)), "a newer format is refused");
  check(!settings_accepted(settings_image(good, 1, 1)), "unknown flags (an encrypted payload) are refused");
  check(!settings_accepted(settings_image(good, 1, 0, 0xFFFFFFF0)), "a length past the end is refused");
  check(!settings_accepted(settings_image(good, 1, 0, 0)), "a zero length is refused");
  check(!settings_accepted(settings_image("{\"wifi_ssid\": \"a\", \"wifi_ssid\": \"b\"}")),
        "a key given twice is refused");
  check(!settings_accepted(settings_image("{\"wifi_ssid\": 5}")), "a number where a string belongs is refused");
  check(!settings_accepted(settings_image("{\"wifi_ssid\": \"a\\u0000b\"}")), "a NUL inside a value is refused");
  check(!settings_accepted(settings_image("{\"hostname\": \"a\\u0000\"}")), "a NUL in the hostname is refused");
  check(!settings_accepted(settings_image("{\"static_ip\": \"10.0.0.2\"}")), "a static IP without gateway is refused");
  check(!settings_accepted(settings_image("{\"tls_certificate\": \"-----BEGIN CERTIFICATE-----\"}")),
        "a certificate without its key is refused");
  check(!settings_accepted(settings_image("[1, 2]")), "a payload that isn't an object is refused");
  check(settings_accepted(settings_image("{\"from_a_newer_flasher\": \"x\"}")), "unknown keys are skipped");
  std::string image = settings_image(good);
  image[image.size() - 3] ^= 0x20;
  check(!settings_accepted(image, nullptr, &problem) && problem.find("checksum") != std::string::npos,
        "a flipped bit is caught by the checksum");
}

/* Random and mutated images: never a crash, and whatever is accepted
   obeys the rules the rest of the firmware relies on */
static void fuzz_settings() {
  static const char* const keys[] = {"wifi_ssid", "wifi_password", "hostname", "static_ip", "gateway", "subnet",
                                     "dns", "extra_hosts", "timezone", "timezone_posix", "ota_password",
                                     "tls_certificate", "tls_private_key", "other"};
  std::string payload = "{";
  const int members = static_cast<int>(random_below(6));
  for (int member = 0; member < members; member++) {
    if (member) payload += ", ";
    payload += std::string("\"") + keys[random_below(sizeof(keys) / sizeof(keys[0]))] + "\": ";
    payload += coin(80) ? random_json_string() : random_json(2);
  }
  payload += "}";
  std::string image = settings_image(payload);
  if (coin(30)) image = mutate(image);
  Settings parsed;
  if (!settings_accepted(image, &parsed)) return;
  bool hostname_ok = true;
  for (char symbol : parsed.hostname) hostname_ok &= (islower(static_cast<unsigned char>(symbol)) ||
                                                      isdigit(static_cast<unsigned char>(symbol)) || symbol == '-');
  check(hostname_ok, "accepted hostnames are letters, digits and dashes");
  check(parsed.wifi_ssid.size() <= 32 && parsed.wifi_ssid.find('\0') == std::string::npos, "accepted SSIDs fit");
  check(parsed.static_ip.empty() || (!parsed.gateway.empty() && !parsed.subnet.empty()),
        "an accepted static IP comes with a gateway and subnet");
}

/* Bitmap::row_is_empty() against a pixel-by-pixel check, on widths that
   don't fill whole bytes so rows start and end mid-byte */
static void fuzz_bitmap_rows() {
  const int width = 1 + static_cast<int>(random_below(70));
  const int height = 1 + static_cast<int>(random_below(12));
  Bitmap image(width, height);
  if (!image.ok()) return;
  const int pixels = static_cast<int>(random_below(4));
  for (int index = 0; index < pixels; index++)
    image.point(static_cast<int>(random_below(width)), static_cast<int>(random_below(height)));
  for (int y = 0; y < height; y++) {
    bool any_set = false;
    for (int x = 0; x < width; x++) any_set = any_set || image.get(x, y);
    check(image.row_is_empty(y) == !any_set, "row_is_empty matches the pixels");
  }
}

int main(int argc, char** argv) {
  if (argc > 1 && strcmp(argv[1], "json-diff") == 0) return json_diff_mode();
  long iterations = argc > 1 ? atol(argv[1]) : 2000;
  generator.seed(argc > 2 ? strtoull(argv[2], nullptr, 10) : 1);

  char data_template[] = "/tmp/vacuula-fuzz-XXXXXX";
  const char* data_dir = mkdtemp(data_template);
  if (!data_dir) return 2;
  setenv("VACUULA_DATA", data_dir, 1);
  g_registry.load();
  g_store.init();

  /* A few real runs so the map routes have something to find */
  std::vector<std::string> known_ids;
  for (int run = 0; run < 3; run++) {
    FloorRecord record;
    record.id = to_ps("run-" + std::to_string(run));
    record.robot = "FUZZROBOT";
    record.image_width = 80;
    record.image_height = 80;
    record.base = "[1, 2, 0.5]";
    record.origin = "[-40000, -40000]";
    record.in_maps_list = run == 0;
    std::string error;
    std::string map = zlib_compress(random_pgm(true));
    if (g_store.add(record, map, map, error)) known_ids.push_back(to_std(record.id));
  }

  check_trust_rules();
  check_settings_rules();
  for (long iteration = 0; iteration < iterations; iteration++) {
    fuzz_packets();
    fuzz_json();
    fuzz_base64();
    fuzz_drawing();
    fuzz_bitmap_rows();
    fuzz_settings();
    if (iteration % 10 == 3) fuzz_run_deflater();
    fuzz_api(known_ids);
    if (iteration % 4 == 0) fuzz_maps();
    if (iteration % 4 == 1) fuzz_promote_images();
    if (iteration % 50 == 2) fuzz_store_files(data_dir);
  }

  remove_tree(data_dir);
  printf("fuzz: %ld iterations, %d failed check(s)\n", iterations, failures);
  return failures ? 1 : 0;
}
