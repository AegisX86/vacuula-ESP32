/*
 * Vacuula ESP32, logging
 *
 * Author: Aigis (P.R_Aigis), 2026
 */
#include "log.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>

#include "config.h"
#include "platform.h"

namespace {

/* One lock for the console and the ring, so lines from different threads
   never interleave halfway. */
std::mutex log_mutex;

/* The ring is allocated on first use rather than statically, because
   static buffers land in internal RAM and 32 KB of that is precious. */
char* ring_buffer = nullptr;
size_t ring_write_position = 0;
bool ring_has_wrapped = false;

void ring_append(const char* text, size_t length) {
  if (!ring_buffer) {
    ring_buffer = static_cast<char*>(plat::big_alloc(LOG_RING_BYTES));
    if (!ring_buffer) return;  /* no PSRAM: console only */
  }
  for (size_t index = 0; index < length; index++) {
    ring_buffer[ring_write_position++] = text[index];
    if (ring_write_position == LOG_RING_BYTES) {
      ring_write_position = 0;
      ring_has_wrapped = true;
    }
  }
}

}  // namespace

void vlog(char level, const char* tag, const char* format, ...) {
#ifndef VACUULA_LOG_DEBUG
  if (level == 'D') return;
#endif
  char line[512];
  int prefix_length;

  /* Wall-clock time once NTP has set it (anything after 2023 counts),
     otherwise seconds since boot. */
  time_t now = time(nullptr);
  if (now > 1700000000) {
    struct tm local_time;
    localtime_r(&now, &local_time);
    prefix_length = snprintf(line, sizeof(line), "%02d:%02d:%02d %c %s: ", local_time.tm_hour, local_time.tm_min,
                             local_time.tm_sec, level, tag);
  } else {
    int64_t uptime = plat::uptime_ms();
    prefix_length = snprintf(line, sizeof(line), "+%lld.%03llds %c %s: ", (long long)(uptime / 1000),
                             (long long)(uptime % 1000), level, tag);
  }
  if (prefix_length < 0) return;
  if (prefix_length > (int)sizeof(line) - 2) prefix_length = sizeof(line) - 2;

  va_list arguments;
  va_start(arguments, format);
  vsnprintf(line + prefix_length, sizeof(line) - prefix_length - 1, format, arguments);
  va_end(arguments);

  /* Long messages are cut at 510 characters; always end in a newline. */
  size_t length = strnlen(line, sizeof(line) - 2);
  line[length++] = '\n';
  line[length] = 0;

  std::lock_guard<std::mutex> lock(log_mutex);
  plat::console_write(line);
  ring_append(line, length);
}

std::string log_tail() {
  std::lock_guard<std::mutex> lock(log_mutex);
  if (!ring_buffer) return {};
  if (!ring_has_wrapped) return std::string(ring_buffer, ring_write_position);

  /* Oldest data starts right after the write position. */
  std::string text(ring_buffer + ring_write_position, LOG_RING_BYTES - ring_write_position);
  text.append(ring_buffer, ring_write_position);
  /* The first line was partly overwritten; drop what's left of it. */
  size_t first_newline = text.find('\n');
  if (first_newline != std::string::npos) text.erase(0, first_newline + 1);
  return text;
}
