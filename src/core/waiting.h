/*
 * Vacuula ESP32, web requests parked while a robot answers
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * A robot command used to take a worker thread with a 12 KB stack for
 * as long as the robot took to answer, up to COMMAND_TIMEOUT_S. Only three
 * such workers fit, and the web app easily sends more commands than that
 * at once, so the rest got "Server busy".
 *
 * Now api_handle() sends the command and returns at once with a
 * WaitingResponse instead of a finished response. The adapter parks the
 * request here, and one thread sends each parked request its response
 * when the robot answers or the deadline passes, whichever comes first.
 * Parking costs a few hundred bytes instead of a stack.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

#include "api.h"
#include "registry.h"

/* What api_handle() returns in HttpResponse::waiting for a robot command */
struct WaitingResponse {
  std::shared_ptr<PendingReply> pending;  /* done once the robot answers */
  int64_t deadline_ms = 0;                /* plat::uptime_ms() to give up at */
  /* Builds the response, answered or not. Called once, on whichever
     thread finishes the request. */
  std::function<HttpResponse()> finish;
  /* For a request that is dropped instead of finished (no room to park
     it): forgets the command, so a late answer is ignored quietly. */
  std::function<void()> cancel;
};

/* Hands a finished response to the client and closes off the request.
   Runs on the answer thread; it must not take long, since the other
   parked requests wait behind it. */
using SendParkedResponse = std::function<void(const HttpResponse& response)>;

/* Whether another request can be parked right now. Checked before a
   command goes to the robot, so a full queue means "Server busy" instead
   of a command the robot runs while nobody waits for its answer. */
bool waiting_has_room();

/* Park a request. False when there is no room or the answer thread can't
   start; the caller then answers it itself and calls `cancel`. */
bool park_until_answered(const std::shared_ptr<WaitingResponse>& waiting, SendParkedResponse send);

/* For callers without parking (the fuzz harness): block until the answer
   or the deadline, then return the response. */
HttpResponse wait_until_answered(const WaitingResponse& waiting);

/* Requests parked right now, for /api/debug/status */
size_t parked_request_count();
