/*
 * Vacuula ESP32, stack headroom tracking
 *
 * Author: Aigis (P.R_Aigis), 2026
 */
#include "headroom.h"

#include <atomic>
#include <climits>

#include "config.h"
#include "platform.h"

namespace {

struct ThreadInfo {
  const char* name;
  int stack_bytes;
};

/* Same order as ThreadKind */
const ThreadInfo thread_info[] = {
    {"robot_link", GEN4_SESSION_STACK_BYTES},
    {"http_server", HTTP_SERVER_STACK_BYTES},
    {"slow_request", HTTP_SLOW_STACK_BYTES},
    {"event_stream", HTTP_STREAM_STACK_BYTES},
    {"command_answers", HTTP_ANSWER_STACK_BYTES},
};
static_assert(sizeof(thread_info) / sizeof(thread_info[0]) == static_cast<size_t>(ThreadKind::Count),
              "one entry per ThreadKind");

std::atomic<int> least_unused[static_cast<size_t>(ThreadKind::Count)] = {{INT_MAX}, {INT_MAX}, {INT_MAX}, {INT_MAX}, {INT_MAX}};

}  // namespace

void note_stack_headroom(ThreadKind kind) {
  int unused = plat::stack_unused_bytes();
  if (unused < 0) return;  /* not measurable here */
  std::atomic<int>& lowest = least_unused[static_cast<size_t>(kind)];
  int seen = lowest.load();
  while (unused < seen && !lowest.compare_exchange_weak(seen, unused)) {
  }
}

std::string stack_headroom_json() {
  std::string out = "{";
  for (size_t index = 0; index < static_cast<size_t>(ThreadKind::Count); index++) {
    if (index) out += ", ";
    int unused = least_unused[index].load();
    out += "\"" + std::string(thread_info[index].name) + "\": {\"stack\": " +
           std::to_string(thread_info[index].stack_bytes) +
           ", \"least_unused\": " + (unused == INT_MAX ? std::string("null") : std::to_string(unused)) + "}";
  }
  return out + "}";
}
