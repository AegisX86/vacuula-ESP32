/*
 * Vacuula ESP32, platform layer for the ESP32-S3
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * The real implementation of src/core/platform.h: PSRAM allocation, the
 * hardware random number generator, LittleFS, and the inflater in the
 * chip's ROM (miniz tinfl), which saves bundling zlib. Compressing is done
 * by core/rle_deflate, which is much faster on these maps.
 */
#ifdef ARDUINO

#include <Arduino.h>
#include <LittleFS.h>
#include <WiFi.h>

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <thread>

#include "../core/platform.h"
#include "../core/psram.h"
#include "../generated/cert_data.h"
#include "../generated/web_page.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_pthread.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/platform.h"

#if __has_include(<miniz.h>)
#include <miniz.h>  /* the ESP32-S3 ROM inflater */
#define VACUULA_HAVE_ROM_MINIZ 1
#endif

namespace plat {

/* heap_caps_malloc_prefer() tries PSRAM first and falls back to any RAM */
static constexpr uint32_t PSRAM_CAPS = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
static constexpr uint32_t ANY_CAPS = MALLOC_CAP_DEFAULT | MALLOC_CAP_8BIT;
/* Below this, Arduino's malloc picks the heap itself (small blocks are
   faster in internal RAM). */
static constexpr size_t BIG_BLOCK_BYTES = 4096;

void* big_alloc(size_t size) {
  if (size < BIG_BLOCK_BYTES) return malloc(size);
  return heap_caps_malloc_prefer(size, 2, PSRAM_CAPS, ANY_CAPS);
}

void* big_realloc(void* block, size_t size) {
  if (!block) return big_alloc(size);
  return heap_caps_realloc_prefer(block, size, 2, PSRAM_CAPS, ANY_CAPS);
}

void big_free(void* block) { free(block); }  /* free() works for every heap_caps block */

void* ps_alloc(size_t size) { return heap_caps_malloc_prefer(size ? size : 1, 2, PSRAM_CAPS, ANY_CAPS); }
void ps_free(void* block) { free(block); }

/* ---- TLS memory ----
   The Arduino core's mbedTLS takes its memory from internal RAM only. A
   robot link keeps about 45 KB of it (record buffers, session, keys) and
   a handshake needs more for a moment, so two robots used half of what
   was free and the extra connections they open at boot ran out (0.3.2
   logs: "ssl_setup: -0x7F00"). ESP-IDF builds mbedTLS with
   MBEDTLS_PLATFORM_MEMORY, which lets the allocator be replaced while
   running. This one tries PSRAM first and falls back to internal RAM,
   the same placement as IDF's own "External SPIRAM" build option.

   Session keys then sit in PSRAM instead of internal RAM. Reading them
   there takes probes on the board's memory chip, which is no easier
   than reading the TLS key from its flash chip, so this changes nothing
   for someone with the board in hand and nothing for anyone without. */
static bool tls_in_psram = false;

static void* tls_calloc(size_t count, size_t size) {
  if (size != 0 && count > SIZE_MAX / size) return nullptr;
  return heap_caps_calloc_prefer(count, size, 2, PSRAM_CAPS, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

/* heap_caps_free() takes blocks from either heap, including any mbedTLS
   allocated before the switch */
static void tls_free(void* block) { heap_caps_free(block); }

bool move_tls_memory_to_psram() {
  if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0) return false;
  tls_in_psram = mbedtls_platform_set_calloc_free(tls_calloc, tls_free) == 0;
  return tls_in_psram;
}

bool tls_memory_in_psram() { return tls_in_psram; }

/* With Wi-Fi running, the RNG is fed by RF noise and is cryptographically strong */
void fill_random(void* buffer, size_t size) { esp_fill_random(buffer, size); }

/* ---- Console ----
   Writing to a USB serial port blocks when the port is open on the PC but
   nothing reads it, and the logger calls this while holding its lock. A
   blocked write therefore stalled every thread that logged, robot links
   included. Lines now go into a bounded queue in PSRAM, and a thread of
   their own writes them out. If the port can't keep up the queue drops
   lines and says how many; /api/log still has them all. */
namespace {
constexpr size_t CONSOLE_QUEUE_BYTES = 16 * 1024;
std::mutex console_mutex;
std::condition_variable console_has_lines;
pstring console_pending;
size_t console_dropped_bytes = 0;
std::once_flag console_thread_started;

void console_thread() {
  pstring chunk;
  for (;;) {
    size_t dropped_bytes;
    {
      std::unique_lock<std::mutex> lock(console_mutex);
      console_has_lines.wait(lock, [] { return !console_pending.empty(); });
      chunk.swap(console_pending);
      dropped_bytes = console_dropped_bytes;
      console_dropped_bytes = 0;
    }
    if (dropped_bytes) {
      char notice[80];
      snprintf(notice, sizeof(notice), "[console was not keeping up, %u bytes of log skipped]\n",
               static_cast<unsigned>(dropped_bytes));
      Serial.print(notice);
    }
    Serial.write(reinterpret_cast<const uint8_t*>(chunk.data()), chunk.size());
    chunk.clear();
  }
}
}  // namespace

void console_write(const char* line) {
  std::call_once(console_thread_started, [] {
    prepare_thread("console", 4 * 1024);
    try {
      std::thread(console_thread).detach();
    } catch (...) {
      /* No thread: lines pile up to the limit and are then dropped.
         /api/log keeps working either way. */
    }
  });
  const size_t length = strlen(line);
  {
    std::lock_guard<std::mutex> lock(console_mutex);
    if (console_pending.size() + length > CONSOLE_QUEUE_BYTES) {
      console_dropped_bytes += length;
      return;
    }
    console_pending.append(line, length);
  }
  console_has_lines.notify_one();
}

/* How long a thread may compute before pause_if_busy() lets the others
   run. Far below the task watchdog's 5 s, and a 1 ms pause per 100 ms
   slows the work by 1%. */
static constexpr int64_t BUSY_SLICE_US = 100 * 1000;

void pause_if_busy() {
  /* Per thread: each long job counts its own time */
  static thread_local int64_t last_pause_us = 0;
  const int64_t now_us = esp_timer_get_time();
  if (now_us - last_pause_us < BUSY_SLICE_US) return;
  vTaskDelay(1);  /* one tick, 1 ms: the idle task runs and feeds the watchdog */
  last_pause_us = esp_timer_get_time();
}

void prepare_thread(const char* name, size_t stack_bytes) {
  esp_pthread_cfg_t config = esp_pthread_get_default_config();
  config.stack_size = stack_bytes;
  config.thread_name = name;
  config.prio = 5;
  config.inherit_cfg = false;
  esp_pthread_set_cfg(&config);
}

const char* compiled_cert_pem() { return VACUULA_CERT_PEM; }
const char* compiled_key_pem() { return VACUULA_KEY_PEM; }

/* ---- Settings partition ----
   Named "settings" in the partitions/ tables, a data partition of custom
   subtype 0x40. Read once at boot, erased only from the BOOT button. */
static const esp_partition_t* settings_partition() {
  return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, static_cast<esp_partition_subtype_t>(0x40), "settings");
}

bool read_settings_area(std::string& out) {
  const esp_partition_t* partition = settings_partition();
  if (!partition) return false;
  try {
    out.assign(partition->size, '\xFF');
  } catch (...) {
    return false;
  }
  return esp_partition_read(partition, 0, &out[0], partition->size) == ESP_OK;
}

bool erase_settings_area() {
  const esp_partition_t* partition = settings_partition();
  return partition && esp_partition_erase_range(partition, 0, partition->size) == ESP_OK;
}
const char* web_page() { return VACUULA_WEB_PAGE; }

std::string data_dir() { return "/littlefs"; }

bool fs_space(uint64_t& total_bytes, uint64_t& used_bytes) {
  total_bytes = LittleFS.totalBytes();
  used_bytes = LittleFS.usedBytes();
  return total_bytes > 0;
}

size_t inflate_prefix(const uint8_t* source, size_t source_size, uint8_t* out, size_t capacity) {
#ifdef VACUULA_HAVE_ROM_MINIZ
  auto* decompressor = static_cast<tinfl_decompressor*>(malloc(sizeof(tinfl_decompressor)));
  if (!decompressor) return 0;
  tinfl_init(decompressor);
  size_t input_size = source_size;
  size_t output_size = capacity;
  /* The output buffer is smaller than the image, so tinfl stops with
     HAS_MORE_OUTPUT once it is full. The start is all we need. */
  tinfl_decompress(decompressor, source, &input_size, out, out, &output_size,
                   TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  free(decompressor);
  return output_size;
#else
  (void)source;
  (void)source_size;
  (void)out;
  (void)capacity;
  return 0;
#endif
}

bool inflate_stream(const uint8_t* source, size_t source_size, InflateSink sink, void* context) {
#ifdef VACUULA_HAVE_ROM_MINIZ
  /* The same loop as miniz's tinfl_decompress_mem_to_callback(), with the
     decompressor and its 32 KB window on the heap instead of the stack. */
  auto* decompressor = static_cast<tinfl_decompressor*>(malloc(sizeof(tinfl_decompressor)));
  auto* window = static_cast<uint8_t*>(big_alloc(TINFL_LZ_DICT_SIZE));
  if (!decompressor || !window) {
    free(decompressor);
    big_free(window);
    return false;
  }
  tinfl_init(decompressor);
  size_t input_offset = 0, window_offset = 0;
  bool completed = false;
  for (;;) {
    pause_if_busy();  /* a whole map is over a hundred of these chunks */
    size_t input_size = source_size - input_offset;
    size_t output_size = TINFL_LZ_DICT_SIZE - window_offset;
    tinfl_status status = tinfl_decompress(decompressor, source + input_offset, &input_size, window,
                                           window + window_offset, &output_size, TINFL_FLAG_PARSE_ZLIB_HEADER);
    input_offset += input_size;
    if (output_size && !sink(window + window_offset, output_size, context)) break;
    if (status != TINFL_STATUS_HAS_MORE_OUTPUT) {
      completed = status == TINFL_STATUS_DONE;
      break;
    }
    window_offset = (window_offset + output_size) & (TINFL_LZ_DICT_SIZE - 1);
  }
  free(decompressor);
  big_free(window);
  return completed;
#else
  (void)source;
  (void)source_size;
  (void)sink;
  (void)context;
  return false;
#endif
}

int64_t uptime_ms() { return esp_timer_get_time() / 1000; }
uint32_t free_internal_heap() { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }
uint32_t min_free_internal_heap() { return heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }
uint32_t largest_internal_block() { return heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }

bool internal_memory_available(size_t free_bytes, size_t block_bytes) {
  return free_internal_heap() >= free_bytes && largest_internal_block() >= block_bytes;
}

/* On ESP-IDF the high-water mark is in bytes (StackType_t is a byte) */
int stack_unused_bytes() { return static_cast<int>(uxTaskGetStackHighWaterMark(nullptr)); }
uint32_t free_psram() { return heap_caps_get_free_size(MALLOC_CAP_SPIRAM); }
uint32_t largest_psram_block() { return heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM); }
int wifi_rssi() { return WiFi.isConnected() ? WiFi.RSSI() : 0; }
std::string local_ip() { return WiFi.localIP().toString().c_str(); }

}  // namespace plat

#endif  /* ARDUINO */
