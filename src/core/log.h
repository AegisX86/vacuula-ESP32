/*
 * Vacuula ESP32, logging
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Log lines go to the serial console and into a ring buffer in PSRAM, so
 * /api/log can show recent history without a serial cable. Each line is
 * "HH:MM:SS L tag: message" once the clock is set, "+seconds" before that.
 */
#pragma once

#include <string>

/* printf-style; level is one of 'E', 'W', 'I', 'D'. */
void vlog(char level, const char* tag, const char* format, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

/* Copy of the ring buffer, oldest line first. */
std::string log_tail();

#define VLOGE(tag, ...) vlog('E', tag, __VA_ARGS__)
#define VLOGW(tag, ...) vlog('W', tag, __VA_ARGS__)
#define VLOGI(tag, ...) vlog('I', tag, __VA_ARGS__)
/* Debug lines (every heartbeat, every map conversion) are compiled in but
   dropped unless the build sets -DVACUULA_LOG_DEBUG. */
#define VLOGD(tag, ...) vlog('D', tag, __VA_ARGS__)
