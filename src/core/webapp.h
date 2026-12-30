/*
 * Vacuula ESP32, embedded web app
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * The upstream Vacuula web app (a built copy of app/dist in webapp/) is
 * gzipped and compiled into the firmware by scripts/prebuild.py, which
 * writes src/generated/webapp_assets.h. Serving the files straight from
 * flash keeps them out of RAM and off the LittleFS partition.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct WebAsset {
  const char* path;    /* "/index.html", "/assets/index-C2Be4at5.js", ... */
  const char* mime;
  const uint8_t* gz;   /* gzipped file contents */
  size_t gz_len;
  size_t raw_len;      /* size before compression, for the status page */
};

/* The asset at an exact path, or nullptr. */
const WebAsset* webapp_find(const std::string& path);
size_t webapp_count();
size_t webapp_total_gz_bytes();
/* From webapp/VERSION, or "" */
const char* webapp_version();
