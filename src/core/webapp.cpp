/*
 * Vacuula ESP32, embedded web app
 *
 * Author: Aigis (P.R_Aigis), 2026
 */
#include "webapp.h"

#include <cstring>

#if __has_include("../generated/webapp_assets.h")
#include "../generated/webapp_assets.h"
#else
/* Not generated yet (run scripts/prebuild.py): serve nothing. */
static const WebAsset kWebAssets[] = {{nullptr, nullptr, nullptr, 0, 0}};
static const size_t kWebAssetCount = 0;
static const char kWebAppVersion[] = "";
#endif

const WebAsset* webapp_find(const std::string& path) {
  /* A linear search is fine: the app has about a dozen files. */
  for (size_t index = 0; index < kWebAssetCount; index++)
    if (path == kWebAssets[index].path) return &kWebAssets[index];
  return nullptr;
}

size_t webapp_count() { return kWebAssetCount; }

size_t webapp_total_gz_bytes() {
  size_t total = 0;
  for (size_t index = 0; index < kWebAssetCount; index++) total += kWebAssets[index].gz_len;
  return total;
}

const char* webapp_version() { return kWebAppVersion; }
