/*
 * Vacuula ESP32, web API
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of upstream handlers/{router,app,events,setup}.py and the Gen4
 * routes of gen4/app.py (Vacuula 1.1.1).
 *
 * Everything the web app and the /esp page talk to goes through
 * api_handle(). It knows nothing about sockets: the ESP32 adapter
 * (src/esp32/http_esp32.cpp) and the PC test server (host/main_host.cpp)
 * turn HTTP into an HttpRequest and send back the HttpResponse.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

struct HttpRequest {
  std::string method;  /* GET, POST, ... */
  std::string path;    /* without the query string */
  std::string query;   /* without the '?' */
  std::string body;
  /* Lower-case names. Adapters fill at least host, origin, sec-fetch-site
     and if-none-match. */
  std::map<std::string, std::string> headers;
  std::string header(const char* name) const {
    auto found = headers.find(name);
    return found == headers.end() ? std::string() : found->second;
  }
};

/* Writes a piece of a streamed body; false once the client has gone. */
using StreamWrite = std::function<bool(const char* data, size_t length)>;
/* Cheap check, without writing anything, that the client is still there.
   Event streams use it to notice a closed browser tab within a second
   instead of at the next keepalive. */
using StreamProbe = std::function<bool()>;

struct WaitingResponse;  /* core/waiting.h */

struct HttpResponse {
  int status = 200;
  std::string content_type = "application/json";
  std::string body;
  std::vector<std::pair<std::string, std::string>> headers;
  /* At most one of these replaces `body`: */
  std::string file_path;                           /* a file on flash */
  const uint8_t* static_data = nullptr;            /* constant data (web app assets) */
  size_t static_length = 0;
  std::function<void(const StreamWrite&, const StreamProbe&)> stream;  /* generated or event stream; may throw */
  /* Set instead of all the above for a robot command: the command has
     gone to the robot and the response comes once it answers. Adapters
     park the request with park_until_answered() (core/waiting.h). */
  std::shared_ptr<WaitingResponse> waiting;
};

/* How long a request may take. Adapters run the slow ones and the event
   streams on worker threads so the server keeps answering. Robot
   commands count as fast: they return a WaitingResponse right away. */
enum class RouteKind { Fast, Slow, EventStream };
RouteKind api_route_kind(const HttpRequest& request);

/* Largest body this request may carry, known from the request line alone
   so adapters can refuse an oversized upload before reading it. */
size_t api_max_body_bytes(const HttpRequest& request);

/* The request handler. Never throws; errors become 4xx/5xx responses. */
HttpResponse api_handle(const HttpRequest& request);

/* Security checks applied by api_handle() before routing, exposed for
   tests. False (and a reason) when the request must be refused:
   - the Host header names something this server doesn't answer to, which
     is how DNS rebinding attacks show up;
   - a request that changes something comes from a page on another site
     (its Origin isn't this server), which is how CSRF shows up. */
bool request_is_trusted(const HttpRequest& request, std::string& reason);

std::string query_param(const std::string& query, const std::string& key);
