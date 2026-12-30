/*
 * Vacuula ESP32, web API
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of upstream handlers/{router,app,events,setup}.py and gen4/app.py
 *
 * Design notes:
 *   Response bodies and status codes follow upstream 1.1.1, quirks
 *   included ("OK" is sent unquoted, iterating a dict body yields its
 *   keys). JSON that upstream builds with json.dumps is built here by
 *   hand with python_json_string()/python_float_repr() so the bytes match.
 *
 *   Where this server is stricter than upstream, it is on purpose:
 *   request bodies must be strict JSON (they get forwarded to the robot),
 *   names and boundary lists have size limits, Host and Origin are checked
 *   (request_is_trusted), and no CORS headers are sent. The web app is
 *   served from this same origin, so it never needs CORS.
 */
#include "api.h"

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <new>

#include "config.h"
#include "gen4_server.h"
#include "headroom.h"
#include "jsonx.h"
#include "log.h"
#include "mapconv.h"
#include "platform.h"
#include "promote.h"
#include "registry.h"
#include "settings.h"
#include "sse.h"
#include "store.h"
#include "util.h"
#include "waiting.h"
#include "webapp.h"

static const char* TAG = "api";
static constexpr int KEEPALIVE_S = 15;  /* upstream events.py */
static constexpr int LOG_TAIL_LINES = 500;

/* upstream SERVER_BOOT_ID = f'"{uuid.uuid4().hex[:12]}"', the ETag of
   index.html and other unhashed files until the next restart */
static const std::string& boot_etag() {
  static const std::string etag = [] {
    std::string hex;
    for (char symbol : uuid4())
      if (symbol != '-') hex += symbol;
    return "\"" + hex.substr(0, 12) + "\"";
  }();
  return etag;
}

/* ---- Small helpers --------------------------------------------------------------- */

static HttpResponse make_response(int status, std::string body, const char* content_type = "application/json") {
  HttpResponse response;
  response.status = status;
  response.body = std::move(body);
  response.content_type = content_type;
  return response;
}
/* upstream send_ok(): the default body really is OK without quotes */
static HttpResponse send_ok(std::string json = "OK") { return make_response(200, std::move(json)); }
static HttpResponse send_error(int status, const std::string& message) {
  return make_response(status, "{\"error\": " + python_json_string(message) + "}");
}

static bool starts_with(const std::string& text, const char* prefix) { return text.rfind(prefix, 0) == 0; }

static bool ends_with(const std::string& text, const std::string& suffix) {
  return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static std::string to_lower(std::string text) {
  for (char& symbol : text) symbol = static_cast<char>(tolower(static_cast<unsigned char>(symbol)));
  return text;
}

static std::vector<std::string> split_path(const std::string& path) {
  std::vector<std::string> parts;
  size_t position = 0;
  while (position < path.size()) {
    size_t slash = path.find('/', position);
    if (slash == std::string::npos) slash = path.size();
    if (slash > position) parts.push_back(path.substr(position, slash - position));
    position = slash + 1;
  }
  return parts;
}

static int hex_digit_value(char symbol) {
  if (symbol >= '0' && symbol <= '9') return symbol - '0';
  if (symbol >= 'a' && symbol <= 'f') return symbol - 'a' + 10;
  if (symbol >= 'A' && symbol <= 'F') return symbol - 'A' + 10;
  return -1;
}

/* Percent-decoding as Python's unquote_plus does it: a '%' not followed
   by two hex digits stays as it is. */
static std::string url_decode(const std::string& text) {
  std::string out;
  for (size_t position = 0; position < text.size(); position++) {
    if (text[position] == '%' && position + 2 < text.size()) {
      int high = hex_digit_value(text[position + 1]);
      int low = hex_digit_value(text[position + 2]);
      if (high >= 0 && low >= 0) {
        out += static_cast<char>(high * 16 + low);
        position += 2;
        continue;
      }
    }
    out += text[position] == '+' ? ' ' : text[position];
  }
  return out;
}

std::string query_param(const std::string& query, const std::string& key) {
  size_t position = 0;
  while (position <= query.size()) {
    size_t separator = query.find('&', position);
    if (separator == std::string::npos) separator = query.size();
    std::string pair = query.substr(position, separator - position);
    size_t equals = pair.find('=');
    if (equals != std::string::npos && pair.substr(0, equals) == key) return url_decode(pair.substr(equals + 1));
    position = separator + 1;
  }
  return {};
}

/* upstream read_json(): an empty or unparsable body answers 400 "Invalid
   JSON body". Strict parsing here, because command bodies go to the robot
   as they are. `compact` keeps the parsed text alive for the spans. */
static bool read_json(const HttpRequest& request, std::string& compact, JsonSpan& out, HttpResponse& error) {
  if (request.body.empty() || !json_validate(request.body.data(), request.body.size(), &compact)) {
    error = send_error(400, "Invalid JSON body");
    return false;
  }
  out = json_span(compact.data(), compact.size());
  return out.ok();
}

/* Python truthiness of the parsed body ("if not (data := req.read_json())") */
static bool json_truthy(JsonSpan value) {
  if (!value.ok() || json_is_null(value)) return false;
  if (json_is_bool(value)) return json_bool(value);
  if (json_is_number(value)) return json_number(value) != 0;
  if (json_is_string(value)) return value.length > 2;
  if (json_is_object(value)) return !json_members(value).empty();
  if (json_is_array(value)) return !json_items(value).empty();
  return true;
}

/* A name as upstream stores it: strings unescaped, anything else as its
   JSON text (str() of whatever was posted). */
static std::string name_value(JsonSpan value) { return json_is_string(value) ? json_string(value) : value.str(); }

/* ---- Request checks ------------------------------------------------------------------ */

/* Host names this server answers to. Browsers send the name from the
   address bar, so a public name here means the page came through someone
   else's DNS: a rebinding attack. Local names and IP addresses pass. */
static bool host_is_allowed(const std::string& host_header) {
  if (host_header.empty()) return true;  /* HTTP/1.0 tools; every browser sends Host */
  std::string host = to_lower(host_header);

  if (host[0] == '[') {  /* IPv6 literal, [addr] or [addr]:port */
    size_t closing = host.find(']');
    if (closing == std::string::npos) return false;
    std::string rest = host.substr(closing + 1);
    if (rest.empty()) return true;
    if (rest[0] != ':' || rest.size() < 2) return false;
    for (size_t digit_index = 1; digit_index < rest.size(); digit_index++)
      if (!isdigit(static_cast<unsigned char>(rest[digit_index]))) return false;
    return true;
  }

  size_t colon = host.find(':');
  if (colon != std::string::npos) {
    std::string port = host.substr(colon + 1);
    if (port.empty() || port.size() > 5) return false;
    for (char symbol : port)
      if (!isdigit(static_cast<unsigned char>(symbol))) return false;
    host = host.substr(0, colon);
  }
  if (!host.empty() && host.back() == '.') host.pop_back();  /* "vacuula-esp.local." is the same name */
  if (host.empty() || host.size() > 253) return false;
  for (char symbol : host)
    if (!(isalnum(static_cast<unsigned char>(symbol)) || symbol == '.' || symbol == '-')) return false;

  bool only_digits_and_dots = true;
  for (char symbol : host) only_digits_and_dots &= isdigit(static_cast<unsigned char>(symbol)) || symbol == '.';
  if (only_digits_and_dots) return true;              /* IPv4 address */
  if (host.find('.') == std::string::npos) return true;  /* single label: vacuula-esp, localhost */

  static const char* const local_suffixes[] = {".local", ".lan", ".home", ".home.arpa", ".internal",
                                               ".localdomain", ".localhost"};
  for (const char* suffix : local_suffixes)
    if (ends_with(host, suffix)) return true;

  /* Names the user added (settings, or secrets.h) */
  std::string extra_hosts = to_lower(settings().extra_hosts);
  size_t position = 0;
  while (position <= extra_hosts.size()) {
    size_t comma = extra_hosts.find(',', position);
    if (comma == std::string::npos) comma = extra_hosts.size();
    std::string entry = extra_hosts.substr(position, comma - position);
    while (!entry.empty() && entry.front() == ' ') entry.erase(entry.begin());
    while (!entry.empty() && entry.back() == ' ') entry.pop_back();
    if (!entry.empty() && entry == host) return true;
    position = comma + 1;
  }
  return false;
}

/* The "host[:port]" part of an Origin header, or "" if it isn't http(s). */
static std::string origin_authority(const std::string& origin) {
  std::string lowered = to_lower(origin);
  for (const char* scheme : {"http://", "https://"}) {
    if (starts_with(lowered, scheme)) {
      std::string authority = lowered.substr(strlen(scheme));
      if (authority.find('/') != std::string::npos) return {};
      return authority;
    }
  }
  return {};
}

bool request_is_trusted(const HttpRequest& request, std::string& reason) {
  const std::string host = request.header("host");
  if (!host_is_allowed(host)) {
    reason = "Host not allowed";
    return false;
  }

  /* Reading is allowed from anywhere (without CORS headers a foreign page
     can't see the answer anyway). Changing things isn't. */
  const std::string& method = request.method;
  if (method == "GET" || method == "HEAD" || method == "OPTIONS") return true;

  if (to_lower(request.header("sec-fetch-site")) == "cross-site") {
    reason = "Cross-site request refused";
    return false;
  }
  const std::string origin = request.header("origin");
  if (origin.empty()) return true;  /* curl, scripts, the installer: not a browser page */
  std::string authority = origin_authority(origin);
  bool same_origin = !authority.empty() && (host.empty() ? host_is_allowed(authority) : authority == to_lower(host));
  if (!same_origin) {
    reason = "Cross-site request refused";
    return false;
  }
  return true;
}

/* ---- /api/server, /api/cert, /api/log -------------------------------------------------- */

static HttpResponse get_server_info() {
  std::string out = "{\"version\": " + python_json_string(VACUULA_COMPAT_VERSION) +
                    ", \"min_installer_version\": " + python_json_string(VACUULA_MIN_INSTALLER_VERSION) +
                    ", \"gen3_port\": 335, \"gen4_port\": " + std::to_string(GEN4_PORT) +
                    ", \"ha_ingress\": false, \"timezone\": " + python_json_string(settings().timezone) +
                    ", \"utc_offset_minutes\": " + std::to_string(utc_offset_minutes()) + "}";
  return send_ok(out);
}

static HttpResponse get_certificate() {
  if (settings().tls_certificate.empty()) return send_error(404, "No certificate yet; write the settings first");
  HttpResponse response = make_response(200, settings().tls_certificate, "application/x-x509-ca-cert");
  response.headers.push_back({"Content-Disposition", "attachment; filename=\"vacuula-ca.crt\""});
  return response;
}

static HttpResponse get_log(const HttpRequest& request, bool full) {
  std::string text = log_tail();
  if (!full) {
    /* the last LOG_TAIL_LINES lines (a final newline doesn't start a line) */
    size_t line_count = 0, position = text.size();
    while (position > 0) {
      size_t newline = text.rfind('\n', position - 1);
      if (newline == std::string::npos) {
        position = 0;
        break;
      }
      if (newline != text.size() - 1 && ++line_count > LOG_TAIL_LINES) {
        position = newline + 1;
        break;
      }
      position = newline;
    }
    text = text.substr(position);
  }
  HttpResponse response = make_response(200, text, "text/plain; charset=utf-8");
  if (query_param(request.query, "download") == "true") {
    response.headers.push_back({"Content-Disposition", "attachment; filename=\"vacuula.log\""});
  } else {
    response.headers.push_back({"Cache-Control", "no-store"});
  }
  return response;
}

/* ---- Event streams ----------------------------------------------------------------------- */

static HttpResponse event_stream(const std::string& serial) {
  HttpResponse response;
  response.content_type = "text/event-stream";
  response.headers.push_back({"Cache-Control", "no-cache"});
  response.headers.push_back({"Connection", "keep-alive"});
  response.stream = [serial](const StreamWrite& write, const StreamProbe& still_connected) {
    /* Over the limit, the oldest stream is closed to make room. Refusing
       the new one instead would be worse: a browser's EventSource gives up
       for good on an error status, so the page that was just opened would
       never get live updates. */
    auto client = g_sse.subscribe(serial, HTTP_MAX_EVENT_STREAMS);
    /* Unsubscribe however this ends, including an exception from write() */
    struct Unsubscribe {
      std::shared_ptr<SseClient> client;
      ~Unsubscribe() { g_sse.unsubscribe(client); }
    } unsubscribe_on_exit{client};

    static const char keepalive[] = ": keepalive\n\n";
    bool connected;
    if (serial.empty()) {
      std::string first = "event: robots\ndata: " + g_registry.snapshot_json() + "\n\n";
      connected = write(first.data(), first.size());
    } else {
      connected = write(keepalive, sizeof(keepalive) - 1);
    }
    int64_t last_write_ms = plat::uptime_ms();
    std::string frame;
    while (connected) {
      if (client->pop(frame, 1000)) {
        connected = write(frame.data(), frame.size());
        last_write_ms = plat::uptime_ms();
        continue;
      }
      /* Nothing new this second: closed to make room, or the tab is gone? */
      if (client->evicted() || !still_connected()) break;
      if (plat::uptime_ms() - last_write_ms >= KEEPALIVE_S * 1000) {
        connected = write(keepalive, sizeof(keepalive) - 1);
        last_write_ms = plat::uptime_ms();
      }
    }
  };
  return response;
}

/* ---- Robots ---------------------------------------------------------------------------- */

static HttpResponse post_robot(const HttpRequest& request, const std::string& serial) {
  std::string compact;
  JsonSpan data;
  HttpResponse error;
  if (!read_json(request, compact, data, error)) return error;
  if (!json_truthy(data)) return send_error(400, "Invalid JSON body");
  JsonSpan name = json_member(data, "name");
  if (!name.ok() || json_is_null(name)) return send_error(400, "name is required");
  std::string new_name = name_value(name);
  if (new_name.size() > MAX_NAME_LENGTH) return send_error(400, "name is too long");
  g_registry.rename(serial, new_name);
  notify_robots_changed();
  return send_ok();
}

static HttpResponse post_robot_command(const HttpRequest& request, const std::string& serial) {
  std::string compact;
  JsonSpan data;
  HttpResponse error;
  if (!read_json(request, compact, data, error)) return error;
  if (!json_truthy(data)) return send_error(400, "Invalid JSON body");
  if (!g_registry.known(serial)) return send_error(404, "Robot not found");
  auto session = g_registry.session(serial);
  if (!session) return send_error(400, "Robot not connected");

  /* Checked before sending: a command the robot runs while nobody waits
     for its answer is worse than "busy, try again" */
  if (!waiting_has_room()) return send_error(503, "Too many commands waiting for robots, try again");

  const std::string request_id = uuid4();
  auto pending = g_registry.add_pending(request_id);
  std::string message = "{\"type\": \"request\", \"id\": \"" + request_id +
                        "\", \"to\": {\"service\": \"robot\"}, \"body\": " + compact + "}";
  if (!session->enqueue(std::move(message))) {
    g_registry.remove_pending(request_id);
    return send_error(502, "Failed to send command to robot");
  }

  auto waiting = std::make_shared<WaitingResponse>();
  waiting->pending = pending;
  waiting->deadline_ms = plat::uptime_ms() + COMMAND_TIMEOUT_S * 1000LL;
  waiting->finish = [pending, request_id, serial]() {
    {
      std::lock_guard<std::mutex> lock(pending->mutex);
      if (pending->done) {
        int status = pending->code;
        if (status < 100 || status > 599) status = 502;  /* not something HTTP can carry */
        return make_response(status, pending->content);
      }
    }
    g_registry.remove_pending(request_id);
    VLOGW(TAG, "robot %s did not answer in %d s", serial.c_str(), COMMAND_TIMEOUT_S);
    return send_error(504, "Robot did not answer in time");
  };
  waiting->cancel = [request_id]() {
    g_registry.remove_pending(request_id);
    g_registry.ignore_reply(request_id);
  };
  HttpResponse response;
  response.waiting = std::move(waiting);
  return response;
}

/* ---- Maps and runs ------------------------------------------------------------------------- */

/* Raw JSON stored as text; empty becomes `fallback` so the output stays valid. */
static std::string raw_or(const pstring& value, const char* fallback) {
  return value.empty() ? std::string(fallback) : to_std(value);
}

static std::string floorplan_json(const FloorRecord& record) {
  /* {column.name: value} for gen4__floor_plan, in column order */
  return "{\"id\": " + python_json_string(to_std(record.id)) + ", \"robot\": " + python_json_string(to_std(record.robot)) +
         ", \"name\": " + python_json_string(to_std(record.name)) +
         ", \"promoted\": " + (record.promoted ? "true" : "false") +
         ", \"in_maps_list\": " + (record.in_maps_list ? "true" : "false") + ", \"base\": " + raw_or(record.base, "null") +
         ", \"origin\": " + raw_or(record.origin, "null") + ", \"resolution\": " + python_float_repr(record.resolution) +
         ", \"alignment\": " + python_float_repr(record.alignment) + ", \"imgsize\": [" +
         std::to_string(record.image_width) + ", " + std::to_string(record.image_height) +
         "], \"created_at\": " + python_json_string(to_std(record.created_at)) + "}";
}

static std::string run_json(const FloorRecord& record) {
  /* gen4__run columns */
  return "{\"id\": " + python_json_string(to_std(record.id)) + ", \"robot\": " + python_json_string(to_std(record.robot)) +
         ", \"floorplan\": " + python_json_string(to_std(record.id)) +
         ", \"started_by\": " + python_json_string(to_std(record.started_by)) +
         ", \"battery_consumed\": " + raw_or(record.battery_consumed, "0") +
         ", \"cleaning_complete\": " + (record.cleaning_complete ? "true" : "false") +
         ", \"timing\": " + raw_or(record.timing, "null") + ", \"runs\": " + raw_or(record.runs, "[]") + "}";
}

/* Gen3 serials contain a dash; this server only speaks Gen4. */
static bool is_gen3_serial(const std::string& serial) { return serial.find('-') != std::string::npos; }

static HttpResponse get_maps(const std::string& serial) {
  if (is_gen3_serial(serial)) return send_ok("[]");
  std::string out = "[";
  bool first = true;
  for (auto& record : g_store.records(serial)) {
    if (!record.in_maps_list) continue;
    if (!first) out += ", ";
    first = false;
    out += floorplan_json(record);
  }
  return send_ok(out + "]");
}

static HttpResponse get_runs(const std::string& serial) {
  if (is_gen3_serial(serial)) return send_ok("[]");
  std::string out = "[";
  bool first = true;
  for (auto& record : g_store.records(serial)) {
    if (!first) out += ", ";
    first = false;
    out += run_json(record);
  }
  return send_ok(out + "]");
}

/* GET /maps/<id> (floor) and /run/<id> (path), converted while streaming */
static HttpResponse map_json_response(const std::string& serial, const std::string& id, bool floor) {
  auto compressed = std::make_shared<std::string>();
  if (!g_store.read_map(serial, id, floor ? Store::MapFile::Floor : Store::MapFile::Path, *compressed))
    return send_error(404, "Map not found");
  std::string tail;
  if (floor) {
    FloorRecord floor_plan;
    if (!g_store.get_by_id(id, floor_plan)) return send_error(404, "Map not found");
    /* upstream get_map() adds these two to the converted map */
    tail = std::string(", \"in_maps_list\": ") + (floor_plan.in_maps_list ? "true" : "false") +
           ", \"base\": " + raw_or(floor_plan.base, "null");
  }
  HttpResponse response;
  response.stream = [compressed, tail, floor, id](const StreamWrite& write, const StreamProbe&) {
    std::string error;
    const int64_t started_ms = plat::uptime_ms();
    bool converted = map_to_json(floor ? MapKind::Floor : MapKind::Path,
                                 reinterpret_cast<const uint8_t*>(compressed->data()), compressed->size(),
                                 [&](const char* data, size_t length) { return write(data, length); }, tail, &error);
    if (converted) {
      VLOGD(TAG, "map %s converted in %lld ms", id.c_str(), static_cast<long long>(plat::uptime_ms() - started_ms));
    } else {
      VLOGE(TAG, "map %s: %s", id.c_str(), error.c_str());
    }
  };
  return response;
}

static HttpResponse post_map(const HttpRequest& request, const std::string& serial, const std::string& id) {
  std::string compact;
  JsonSpan data;
  HttpResponse error;
  if (!read_json(request, compact, data, error)) return error;
  if (!json_truthy(data)) return send_error(400, "Invalid JSON body");
  JsonSpan name = json_member(data, "name"), enabled = json_member(data, "enabled");
  if (!name.ok() || json_is_null(name) || !enabled.ok() || json_is_null(enabled))
    return send_error(400, "name and enabled are required");
  std::string new_name = name_value(name);
  if (new_name.size() > MAX_NAME_LENGTH) return send_error(400, "name is too long");
  g_store.update(serial, id, [&](FloorRecord& record) { record.name = to_ps(new_name); });
  return send_ok();
}

static HttpResponse set_in_maps_list(const std::string& id, bool value) {
  g_store.update_by_id(id, [&](FloorRecord& record) { record.in_maps_list = value; });
  return send_ok();
}

static HttpResponse get_boundaries(const std::string& id) { return send_ok(boundaries_json(g_store.boundaries(id))); }

/* Corners must be [x, y] pairs of numbers for promote to draw them. */
static bool vertices_are_valid(JsonSpan vertices) {
  if (!json_is_array(vertices)) return false;
  auto points = json_items(vertices);
  if (points.size() > MAX_BOUNDARY_POINTS) return false;
  for (JsonSpan point : points) {
    auto coordinates = json_items(point);
    if (coordinates.size() != 2 || !json_is_number(coordinates[0]) || !json_is_number(coordinates[1])) return false;
  }
  return true;
}

static HttpResponse post_boundaries(const HttpRequest& request, const std::string& id) {
  std::string compact;
  JsonSpan data;
  HttpResponse error;
  if (!read_json(request, compact, data, error)) return error;
  static const char* const required_keys[] = {"id", "name", "color", "type", "vertices", "enabled", "function"};

  std::vector<JsonSpan> items;
  if (json_is_array(data)) {
    items = json_items(data);
  } else if (json_is_object(data)) {
    /* upstream iterates the body; iterating a dict yields its keys, which
       never have the required keys, and an empty dict is an empty list */
    if (!json_members(data).empty()) return send_error(400, "not all required keys");
  } else {
    return send_error(400, "not all required keys");
  }
  if (items.size() > MAX_BOUNDARIES) return send_error(400, "too many boundaries");

  for (JsonSpan item : items) {
    if (!json_is_object(item)) return send_error(400, "not all required keys");
    std::vector<std::string> keys;
    for (auto& member : json_members(item)) {
      bool duplicate = false;
      for (auto& key : keys) duplicate |= key == member.first;
      if (!duplicate) keys.push_back(member.first);
    }
    if (keys.size() != 7) return send_error(400, "not all required keys");
    for (const char* required : required_keys) {
      bool found = false;
      for (auto& key : keys) found |= key == required;
      if (!found) return send_error(400, "not all required keys");
    }
    if (!vertices_are_valid(json_member(item, "vertices"))) return send_error(400, "invalid vertices");
    for (const char* text_key : {"id", "name", "color", "type", "function"})
      if (name_value(json_member(item, text_key)).size() > MAX_NAME_LENGTH)
        return send_error(400, std::string(text_key) + " is too long");
  }
  if (!g_store.exists(id)) return send_error(404, "Map not found");

  pvector<Boundary> incoming;
  for (JsonSpan item : items) {
    Boundary boundary;
    boundary.id = to_ps(name_value(json_member(item, "id")));
    boundary.name = to_ps(name_value(json_member(item, "name")));
    boundary.color = to_ps(name_value(json_member(item, "color")));
    boundary.type = to_ps(name_value(json_member(item, "type")));
    boundary.function = to_ps(name_value(json_member(item, "function")));
    boundary.vertices = to_ps(json_member(item, "vertices").str());
    JsonSpan enabled = json_member(item, "enabled");
    boundary.enabled = json_bool(enabled, json_truthy(enabled));
    incoming.push_back(std::move(boundary));
  }

  /* Replace the list, keeping the stored order for ids we already had and
     appending new ones, like upstream's update loop. */
  pvector<Boundary> result;
  for (auto& stored : g_store.boundaries(id)) {
    for (auto& boundary : incoming) {
      if (boundary.id == stored.id) {
        result.push_back(boundary);
        break;
      }
    }
  }
  for (auto& boundary : incoming) {
    bool already_added = false;
    for (auto& added : result) already_added |= added.id == boundary.id;
    if (!already_added) result.push_back(boundary);
  }
  if (!g_store.set_boundaries(id, result)) return send_error(500, "Internal Server Error");
  return send_ok();
}

static HttpResponse post_promote(const std::string& serial, const std::string& id) {
  PromoteResult result = promote_floorplan(serial, id);
  return make_response(result.status, result.body);
}

/* upstream 1.1.1 delete_floorplan(): Gen4 floor plans are demoted on the
   robot; Gen3 maps are taken off the maps list. This server stores no Gen3
   maps, so for a Gen3 serial there is nothing to change and it answers OK,
   as upstream would for a map it doesn't have. */
static HttpResponse delete_floorplan(const std::string& serial, const std::string& id) {
  if (is_gen3_serial(serial)) return send_ok();
  std::string message;
  if (!demote_floorplan(serial, id, message)) return send_error(400, message);
  return send_ok();
}

/* upstream 1.1.1 restore_floorplan(): puts a Gen3 map that is still on the
   robot back on the maps list, and refuses Gen4 serials. Same answers here;
   as above there are no Gen3 maps to change. */
static HttpResponse restore_floorplan(const std::string& serial, const std::string&) {
  if (!is_gen3_serial(serial)) return send_error(400, "Bad Request");
  return send_ok();
}

/* ---- The web app (upstream RouterHandler.serve_web) ---------------------------------------- */

/* Resolve "." and ".." in a request path. `escaped` is set when ".."
   would climb above the root. */
static std::string normalize_web_path(const std::string& relative, bool& escaped) {
  std::vector<std::string> parts;
  escaped = false;
  for (auto& part : split_path(relative)) {
    if (part == ".") continue;
    if (part == "..") {
      if (parts.empty()) {
        escaped = true;
        return {};
      }
      parts.pop_back();
      continue;
    }
    parts.push_back(part);
  }
  std::string out;
  for (auto& part : parts) out += "/" + part;
  return out.empty() ? "/" : out;
}

/* True when the last path segment has a file extension ("app.js") */
static bool has_suffix(const std::string& path) {
  size_t slash = path.rfind('/');
  std::string last = slash == std::string::npos ? path : path.substr(slash + 1);
  size_t dot = last.rfind('.');
  return dot != std::string::npos && dot > 0 && dot + 1 < last.size();
}

static bool if_none_match_hits(const std::string& header_value) {
  size_t position = 0;
  while (position <= header_value.size()) {
    size_t comma = header_value.find(',', position);
    if (comma == std::string::npos) comma = header_value.size();
    std::string tag = header_value.substr(position, comma - position);
    while (!tag.empty() && tag.front() == ' ') tag.erase(tag.begin());
    while (!tag.empty() && tag.back() == ' ') tag.pop_back();
    if (tag == boot_etag()) return true;
    position = comma + 1;
  }
  return false;
}

static HttpResponse serve_web(const HttpRequest& request) {
  bool escaped = false;
  std::string path = normalize_web_path(url_decode(request.path), escaped);
  if (escaped) return send_error(404, "Not Found");
  const WebAsset* asset = webapp_find(path);
  if (!asset) {
    /* client-side routes (/robot/...) get index.html, missing files a 404 */
    if (has_suffix(request.path)) return send_error(404, "Not Found");
    asset = webapp_find("/index.html");
    if (!asset) return send_error(500, "Was not able to read files for webserver, did you build the frontend?");
    path = "/index.html";
  }

  HttpResponse response;
  bool hashed_asset = starts_with(path, "/assets/") && split_path(path).size() > 1;
  if (hashed_asset) {
    response.headers.push_back({"Cache-Control", "public, max-age=31536000, immutable"});
  } else {
    if (if_none_match_hits(request.header("if-none-match"))) {
      HttpResponse not_modified;
      not_modified.status = 304;
      not_modified.content_type = "";
      not_modified.headers.push_back({"ETag", boot_etag()});
      not_modified.headers.push_back({"Cache-Control", "no-cache"});
      return not_modified;
    }
    response.headers.push_back({"Cache-Control", "no-cache"});
  }
  response.content_type = asset->mime;
  response.headers.push_back({"ETag", boot_etag()});
  /* Assets are only stored gzipped; every browser accepts that. */
  response.headers.push_back({"Content-Encoding", "gzip"});
  response.headers.push_back({"Vary", "Accept-Encoding"});
  response.static_data = asset->gz;
  response.static_length = asset->gz_len;
  return response;
}

/* ---- /esp and /api/debug (not in upstream) ---------------------------------------------- */

static HttpResponse get_debug_status() {
  JsonDocument status;
  status["firmware"] = FIRMWARE_VERSION;
  status["compat_version"] = VACUULA_COMPAT_VERSION;
  status["port_credit"] = PORT_CREDIT;
  status["port_url"] = PORT_URL;
  status["webapp"] = webapp_version();
  status["webapp_bytes"] = webapp_total_gz_bytes();
  status["uptime_s"] = plat::uptime_ms() / 1000;
  status["time"] = now_iso_utc();
  status["clock_set"] = clock_is_set();
  status["timezone"] = settings().timezone;
  status["settings_source"] = settings_source() == SettingsSource::Partition ? "partition" : "compiled";
  status["settings_problem"] = settings_problem();
  status["heap_free"] = plat::free_internal_heap();
  status["heap_min_free"] = plat::min_free_internal_heap();
  status["heap_largest_block"] = plat::largest_internal_block();
  status["psram_free"] = plat::free_psram();
  status["psram_largest_block"] = plat::largest_psram_block();
  status["tls_memory"] = plat::tls_memory_in_psram() ? "psram" : "internal";
  uint64_t total = 0, used = 0;
  if (plat::fs_space(total, used)) {
    status["fs_total"] = total;
    status["fs_used"] = used;
  }
  status["wifi_rssi"] = plat::wifi_rssi();
  status["ip"] = plat::local_ip();
  status["gen4_port"] = GEN4_PORT;
  status["robot_sessions"] = gen4::active_sessions();
  status["event_streams"] = g_sse.client_count();
  status["commands_waiting"] = parked_request_count();
  status["stack_headroom"] = serialized(stack_headroom_json());
  std::string text;
  serializeJson(status, text);
  return send_ok(text);
}

/* Lets tools/check_maps.py run this board's converter on a map file and
   compare the result with upstream's locally. Nothing is stored. */
static HttpResponse post_debug_convert(const HttpRequest& request) {
  std::string kind = query_param(request.query, "kind");
  if (kind != "floor" && kind != "path") return send_error(400, "kind must be floor or path");
  auto compressed = std::make_shared<std::string>(request.body);
  HttpResponse response;
  response.stream = [compressed, kind](const StreamWrite& write, const StreamProbe&) {
    std::string error;
    map_to_json(kind == "floor" ? MapKind::Floor : MapKind::Path, reinterpret_cast<const uint8_t*>(compressed->data()),
                compressed->size(), [&](const char* data, size_t length) { return write(data, length); }, "", &error);
  };
  return response;
}

static HttpResponse get_debug_mapfile(const std::string& serial, const std::string& id, const std::string& kind) {
  if (kind != "floor" && kind != "path") return send_error(404, "Not Found");
  bool floor = kind == "floor";
  std::string path = g_store.map_path(serial, id, floor ? Store::MapFile::Floor : Store::MapFile::Path);
  if (path.empty()) return send_error(404, "Not Found");
  HttpResponse response;
  response.content_type = "application/octet-stream";
  response.file_path = path;
  response.headers.push_back({"Content-Disposition", "attachment; filename=\"" + safe_path_component(id) +
                                                         (floor ? "_rank_binary.pgm.nz\"" : "_real_binary.pgm.nz\"")});
  return response;
}

/* ---- Router ---------------------------------------------------------------------------------- */

RouteKind api_route_kind(const HttpRequest& request) {
  const std::string& path = request.path;
  const std::string& method = request.method;
  if (method == "GET" && path == "/api/events") return RouteKind::EventStream;
  auto parts = split_path(path);
  if (parts.size() >= 2 && parts[0] == "api" && parts[1] == "robot") {
    if (method == "GET" && parts.size() == 4 && parts[3] == "connect") return RouteKind::EventStream;
    /* POST .../command is fast: see post_robot_command() */
    if (method == "POST" && parts.size() == 6 && parts[5] == "promote") return RouteKind::Slow;
    if (method == "GET" && parts.size() == 5 && parts[3] == "maps") return RouteKind::Slow;  /* map conversion */
    if (method == "GET" && parts.size() == 5 && parts[3] == "run") return RouteKind::Slow;
  }
  if (method == "POST" && path == "/api/debug/convert") return RouteKind::Slow;
  return RouteKind::Fast;
}

size_t api_max_body_bytes(const HttpRequest& request) {
  if (request.method == "POST" && request.path == "/api/debug/convert") return HTTP_MAX_CONVERT_BODY_BYTES;
  return HTTP_MAX_BODY_BYTES;
}

static HttpResponse route(const HttpRequest& request) {
  const std::string& path = request.path;
  const std::string& method = request.method;

  if (method == "OPTIONS") return send_ok();  /* preflight; no CORS headers, see the design notes */

  if (starts_with(path, "/api/")) {
    auto parts = split_path(path);
    for (auto& part : parts) part = url_decode(part);
    const size_t part_count = parts.size();

    if (method == "GET") {
      if (path == "/api/cert") return get_certificate();
      if (path == "/api/log") return get_log(request, false);
      if (path == "/api/log/full") return get_log(request, true);
      if (path == "/api/server") return get_server_info();
      if (path == "/api/robots") return send_ok(g_registry.snapshot_json());
      if (path == "/api/events") return event_stream("");
      if (path == "/api/debug/status") return get_debug_status();
      if (path == "/api/debug/robots") return send_ok(g_registry.debug_snapshot_json());
      if (path == "/api/debug/store") return send_ok(g_store.debug_json());
      if (path == "/api/debug/events") {
        unsigned long since = strtoul(query_param(request.query, "since").c_str(), nullptr, 10);
        return send_ok(g_events.since_json(static_cast<uint32_t>(since > UINT32_MAX ? UINT32_MAX : since)));
      }
      if (part_count == 6 && parts[1] == "debug" && parts[2] == "mapfile")
        return get_debug_mapfile(parts[3], parts[4], parts[5]);
      if (part_count >= 4 && parts[1] == "robot") {
        const std::string& serial = parts[2];
        if (part_count == 4 && parts[3] == "connect") {
          if (!g_registry.known(serial)) return send_error(404, "Robot not found");
          return event_stream(serial);
        }
        if (part_count == 4 && parts[3] == "maps") return get_maps(serial);
        if (part_count == 5 && parts[3] == "run") return map_json_response(serial, parts[4], false);
        if (part_count == 4 && parts[3] == "runs") return get_runs(serial);
        if (part_count == 6 && parts[3] == "maps" && parts[5] == "boundaries") return get_boundaries(parts[4]);
        if (part_count == 5 && parts[3] == "maps") return map_json_response(serial, parts[4], true);
      }
    }
    if (method == "POST") {
      if (path == "/api/debug/convert") return post_debug_convert(request);
      if (part_count >= 3 && parts[1] == "robot") {
        const std::string& serial = parts[2];
        if (part_count == 6 && parts[3] == "maps" && parts[5] == "promote") return post_promote(serial, parts[4]);
        if (part_count == 6 && parts[3] == "maps" && parts[5] == "boundaries") return post_boundaries(request, parts[4]);
        if (part_count == 6 && parts[3] == "maps" && parts[5] == "use") return set_in_maps_list(parts[4], true);
        if (part_count == 6 && parts[3] == "maps" && parts[5] == "unuse") return set_in_maps_list(parts[4], false);
        if (part_count == 5 && parts[3] == "maps") return post_map(request, serial, parts[4]);
        if (part_count == 4 && parts[3] == "command") return post_robot_command(request, serial);
        if (part_count == 3) return post_robot(request, serial);
      }
    }
    if (method == "DELETE" && part_count == 5 && parts[1] == "robot" && parts[3] == "maps")
      return delete_floorplan(parts[2], parts[4]);
    if (method == "PUT" && part_count == 5 && parts[1] == "robot" && parts[3] == "maps")
      return restore_floorplan(parts[2], parts[4]);

    VLOGW(TAG, "no handler for %s %s", method.c_str(), path.c_str());
    return send_error(404, "Not Found");
  }

  if (path == "/web" || starts_with(path, "/web/")) {
    HttpResponse redirect;
    redirect.status = 301;
    redirect.content_type = "";
    redirect.headers.push_back({"Location", "/"});
    return redirect;
  }
  if (path == "/esp" || path == "/esp/") {
    HttpResponse response = make_response(200, plat::web_page(), "text/html; charset=utf-8");
    response.headers.push_back({"Cache-Control", "no-cache"});
    return response;
  }
  return serve_web(request);
}

HttpResponse api_handle(const HttpRequest& request) {
  std::string reason;
  if (!request_is_trusted(request, reason)) {
    VLOGW(TAG, "refused %s %s (Host \"%s\", Origin \"%s\"): %s", request.method.c_str(), request.path.c_str(),
          request.header("host").c_str(), request.header("origin").c_str(), reason.c_str());
    return send_error(403, reason);
  }
  try {
    return route(request);
  } catch (const std::bad_alloc&) {
    VLOGE(TAG, "out of memory handling %s %s", request.method.c_str(), request.path.c_str());
    return send_error(503, "Out of memory, try again");
  } catch (const std::exception& error) {
    VLOGE(TAG, "error handling %s %s: %s", request.method.c_str(), request.path.c_str(), error.what());
    return send_error(500, "Internal Server Error");
  }
}
