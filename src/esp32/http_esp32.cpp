/*
 * Vacuula ESP32, HTTP front end
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Wraps the portable web API (src/core/api.cpp) in ESP-IDF's
 * esp_http_server. One catch-all handler per method turns each request
 * into an HttpRequest and sends the HttpResponse back.
 *
 * Design notes:
 *   esp_http_server runs every handler on its single server task. Map
 *   conversion and promote take seconds and an event stream stays open for
 *   as long as the browser tab does, so those are detached with
 *   httpd_req_async_handler_begin() and finished on worker threads. The
 *   number of workers and of event streams is capped (config.h); past the
 *   cap a request gets 503 instead of a thread. A robot command is
 *   detached too but gets no thread: it is parked until the robot answers
 *   (core/waiting.h).
 *
 *   Bodies are checked against api_max_body_bytes() before any of it is
 *   read, and a client that stops sending mid-body is dropped after a few
 *   receive timeouts instead of holding the server task forever.
 */
#ifdef ARDUINO

#include <Arduino.h>  /* before any lwIP header, see gen4_server.cpp */

#include "http_esp32.h"

#include <esp_http_server.h>
#include <sys/socket.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <thread>

#include "../core/api.h"
#include "../core/headroom.h"
#include "../core/log.h"
#include "../core/platform.h"
#include "../core/waiting.h"
#include "config.h"

static const char* TAG = "http";
static httpd_handle_t server_handle = nullptr;
static std::atomic<int> slow_workers{0};
static std::atomic<int> event_streams{0};

/* Receive timeouts in a row before a slow upload is given up on. With
   recv_wait_timeout at 10 s that is 30 s of silence. */
static constexpr int MAX_RECEIVE_TIMEOUTS = 3;
static constexpr size_t MAX_HEADER_VALUE_BYTES = 512;
static constexpr size_t FILE_CHUNK_BYTES = 4096;

static const char* status_line(int status) {
  switch (status) {
    case 200: return "200 OK";
    case 201: return "201 Created";
    case 202: return "202 Accepted";
    case 204: return "204 No Content";
    case 301: return "301 Moved Permanently";
    case 304: return "304 Not Modified";
    case 400: return "400 Bad Request";
    case 401: return "401 Unauthorized";
    case 403: return "403 Forbidden";
    case 404: return "404 Not Found";
    case 405: return "405 Method Not Allowed";
    case 409: return "409 Conflict";
    case 413: return "413 Payload Too Large";
    case 422: return "422 Unprocessable Entity";
    case 429: return "429 Too Many Requests";
    case 500: return "500 Internal Server Error";
    case 501: return "501 Not Implemented";
    case 502: return "502 Bad Gateway";
    case 503: return "503 Service Unavailable";
    case 504: return "504 Gateway Timeout";
    /* A robot can answer a command with any code; keep its class */
    default: return status < 300 ? "200 OK" : (status < 500 ? "400 Bad Request" : "500 Internal Server Error");
  }
}

static const char* method_name(int method) {
  switch (method) {
    case HTTP_GET: return "GET";
    case HTTP_POST: return "POST";
    case HTTP_PUT: return "PUT";
    case HTTP_DELETE: return "DELETE";
    case HTTP_OPTIONS: return "OPTIONS";
    default: return "OTHER";
  }
}

static void send_file(httpd_req_t* request, const std::string& path) {
  FILE* file = fopen(path.c_str(), "rb");
  if (!file) {
    httpd_resp_set_status(request, "404 Not Found");
    httpd_resp_sendstr(request, "{\"error\": \"Not Found\"}");
    return;
  }
  char* chunk = static_cast<char*>(malloc(FILE_CHUNK_BYTES));
  size_t got;
  while (chunk && (got = fread(chunk, 1, FILE_CHUNK_BYTES, file)) > 0) {
    if (httpd_resp_send_chunk(request, chunk, static_cast<ssize_t>(got)) != ESP_OK) break;
  }
  free(chunk);
  fclose(file);
  httpd_resp_send_chunk(request, nullptr, 0);
}

/* A peek that doesn't block: 0 bytes means the browser closed its end. */
static bool client_still_connected(httpd_req_t* request) {
  int socket_fd = httpd_req_to_sockfd(request);
  if (socket_fd < 0) return false;
  char byte;
  int got = recv(socket_fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
  if (got > 0) return true;
  if (got == 0) return false;
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

/* Send a response. Header values must stay alive until the first send,
   which they do: they live in `response` for the whole call. */
static void send_response(httpd_req_t* request, const HttpResponse& response) {
  httpd_resp_set_status(request, status_line(response.status));
  if (!response.content_type.empty()) httpd_resp_set_type(request, response.content_type.c_str());
  for (const auto& header : response.headers)
    httpd_resp_set_hdr(request, header.first.c_str(), header.second.c_str());

  if (response.stream) {
    response.stream(
        [request](const char* data, size_t length) {
          return httpd_resp_send_chunk(request, data, static_cast<ssize_t>(length)) == ESP_OK;
        },
        [request]() { return client_still_connected(request); });
    httpd_resp_send_chunk(request, nullptr, 0);
    return;
  }
  if (response.static_data) {
    httpd_resp_send(request, reinterpret_cast<const char*>(response.static_data),
                    static_cast<ssize_t>(response.static_length));
    return;
  }
  if (!response.file_path.empty()) {
    send_file(request, response.file_path);
    return;
  }
  httpd_resp_send(request, response.body.data(), static_cast<ssize_t>(response.body.size()));
}

/* Read the whole body. False if the client stalls or disconnects. */
static bool read_body(httpd_req_t* request, std::string& body) {
  const size_t length = request->content_len;
  body.resize(length);
  size_t received = 0;
  int timeouts_in_a_row = 0;
  while (received < length) {
    int got = httpd_req_recv(request, &body[received], length - received);
    if (got == HTTPD_SOCK_ERR_TIMEOUT) {
      if (++timeouts_in_a_row >= MAX_RECEIVE_TIMEOUTS) return false;
      continue;
    }
    if (got <= 0) return false;
    timeouts_in_a_row = 0;
    received += static_cast<size_t>(got);
  }
  return true;
}

static void copy_header(httpd_req_t* request, const char* name, const char* key, HttpRequest& out) {
  size_t length = httpd_req_get_hdr_value_len(request, name);
  if (length == 0 || length > MAX_HEADER_VALUE_BYTES) return;
  std::string value(length + 1, '\0');
  if (httpd_req_get_hdr_value_str(request, name, &value[0], length + 1) == ESP_OK) {
    value.resize(length);
    out.headers[key] = value;
  }
}

static void reply_error(httpd_req_t* request, int status, const char* message) {
  HttpResponse error;
  error.status = status;
  error.body = std::string("{\"error\": \"") + message + "\"}";
  send_response(request, error);
}

/* A robot command: its response comes when the robot answers. The
   request is detached from the server task and parked (core/waiting.h);
   the answer thread sends the response and completes it. */
static void answer_later(httpd_req_t* request, const std::shared_ptr<WaitingResponse>& waiting) {
  httpd_req_t* detached = nullptr;
  if (httpd_req_async_handler_begin(request, &detached) != ESP_OK) {
    waiting->cancel();
    reply_error(request, 503, "Server busy, try again");
    return;
  }
  auto send_and_complete = [detached](const HttpResponse& response) {
    try {
      send_response(detached, response);
    } catch (...) {
      /* the client may be gone; the request is completed either way */
    }
    httpd_req_async_handler_complete(detached);
  };
  if (!park_until_answered(waiting, send_and_complete)) {
    waiting->cancel();
    reply_error(detached, 503, "Server busy, try again");
    httpd_req_async_handler_complete(detached);
  }
}

/* api_handle() itself never throws, but a stream callback or an
   allocation while sending can. An uncaught exception would reboot the
   board, so every path into the core goes through here.
   `on_server_task` says whether this may park a robot command; a worker
   thread can just wait for the answer itself. */
static void handle_safely(httpd_req_t* request, const HttpRequest& parsed, bool on_server_task) {
  try {
    HttpResponse response = api_handle(parsed);
    if (response.waiting) {
      if (on_server_task) {
        answer_later(request, response.waiting);
        return;
      }
      response = wait_until_answered(*response.waiting);
    }
    send_response(request, response);
  } catch (const std::bad_alloc&) {
    VLOGE(TAG, "out of memory while answering %s", parsed.path.c_str());
  } catch (const std::exception& error) {
    VLOGE(TAG, "error while answering %s: %s", parsed.path.c_str(), error.what());
  } catch (...) {
    VLOGE(TAG, "unknown error while answering %s", parsed.path.c_str());
  }
}

static esp_err_t handle_any(httpd_req_t* request) {
  HttpRequest parsed;
  try {
    parsed.method = method_name(request->method);
    std::string uri = request->uri;
    size_t question = uri.find('?');
    parsed.path = uri.substr(0, question);
    if (question != std::string::npos) parsed.query = uri.substr(question + 1);
    copy_header(request, "Host", "host", parsed);
    copy_header(request, "Origin", "origin", parsed);
    copy_header(request, "Sec-Fetch-Site", "sec-fetch-site", parsed);
    copy_header(request, "If-None-Match", "if-none-match", parsed);

    if (request->content_len > api_max_body_bytes(parsed)) {
      reply_error(request, 413, "Body too large");
      /* ESP_FAIL closes the connection instead of draining the rest */
      return ESP_FAIL;
    }
    if (!read_body(request, parsed.body)) {
      reply_error(request, 400, "Body unreadable");
      return ESP_FAIL;
    }
  } catch (...) {
    reply_error(request, 503, "Out of memory");
    return ESP_FAIL;
  }

  RouteKind kind = api_route_kind(parsed);
  if (kind == RouteKind::Fast) {
    handle_safely(request, parsed, true);
    note_stack_headroom(ThreadKind::HttpServer);
    return ESP_OK;
  }

  /* Slow request or event stream: finish it on a worker thread */
  std::atomic<int>& counter = kind == RouteKind::EventStream ? event_streams : slow_workers;
  const int limit = kind == RouteKind::EventStream ? HTTP_MAX_EVENT_STREAM_THREADS : HTTP_MAX_ASYNC_WORKERS;
  if (counter.fetch_add(1) >= limit) {
    counter.fetch_sub(1);
    reply_error(request, 503, "Server busy, try again");
    return ESP_OK;
  }
  /* The worker's stack comes from internal RAM. When that is low, a "try
     again" now beats a board that runs out. */
  const size_t free_needed =
      kind == RouteKind::EventStream ? MIN_FREE_INTERNAL_FOR_STREAM : MIN_FREE_INTERNAL_FOR_REQUEST;
  if (!plat::internal_memory_available(free_needed, MIN_INTERNAL_BLOCK)) {
    counter.fetch_sub(1);
    VLOGW(TAG, "turning away %s: internal RAM low (%u free)", parsed.path.c_str(),
          static_cast<unsigned>(plat::free_internal_heap()));
    reply_error(request, 503, "Server busy, try again");
    return ESP_OK;
  }
  httpd_req_t* detached = nullptr;
  if (httpd_req_async_handler_begin(request, &detached) != ESP_OK) {
    counter.fetch_sub(1);
    reply_error(request, 500, "Could not start a worker");
    return ESP_OK;
  }
  plat::prepare_thread(kind == RouteKind::EventStream ? "http-sse" : "http-slow",
                       kind == RouteKind::EventStream ? HTTP_STREAM_STACK_BYTES : HTTP_SLOW_STACK_BYTES);
  try {
    const ThreadKind thread_kind = kind == RouteKind::EventStream ? ThreadKind::EventStream : ThreadKind::SlowRequest;
    std::thread([detached, parsed, &counter, thread_kind]() {
      handle_safely(detached, parsed, false);
      note_stack_headroom(thread_kind);
      httpd_req_async_handler_complete(detached);
      counter.fetch_sub(1);
    }).detach();
  } catch (...) {
    counter.fetch_sub(1);
    reply_error(detached, 503, "Could not start a worker");
    httpd_req_async_handler_complete(detached);
  }
  return ESP_OK;
}

bool http_start(uint16_t port) {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = port;
  config.stack_size = HTTP_SERVER_STACK_BYTES;
  config.max_uri_handlers = 6;
  /* lwIP has 16 sockets: 3 robots and their listener, OTA (if built in), and the 3 the
     HTTP server keeps for itself leave 8. The web app holds 2 event
     streams per tab, so 4 streams plus 3 for ordinary requests. A robot
     command waiting for its answer keeps its socket too. */
  config.max_open_sockets = 7;
  config.lru_purge_enable = true;  /* reuse the oldest idle socket when full */
  config.recv_wait_timeout = 10;
  config.send_wait_timeout = 10;
  config.uri_match_fn = httpd_uri_match_wildcard;

  if (httpd_start(&server_handle, &config) != ESP_OK) {
    VLOGE(TAG, "failed to start the HTTP server on port %u", port);
    return false;
  }
  const httpd_method_t methods[] = {HTTP_GET, HTTP_POST, HTTP_PUT, HTTP_DELETE, HTTP_OPTIONS};
  for (httpd_method_t method : methods) {
    httpd_uri_t handler = {};
    handler.uri = "/*";
    handler.method = method;
    handler.handler = handle_any;
    handler.user_ctx = nullptr;
    httpd_register_uri_handler(server_handle, &handler);
  }
  VLOGI(TAG, "HTTP listening on port %u", port);
  return true;
}

#endif  /* ARDUINO */
