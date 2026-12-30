/*
 * Vacuula ESP32, HTTP front end
 *
 * Author: Aigis (P.R_Aigis), 2026
 */
#pragma once

#include <cstdint>

/* Start ESP-IDF's HTTP server on `port`, serving api_handle(). */
bool http_start(uint16_t port);
