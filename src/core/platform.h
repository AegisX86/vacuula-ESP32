/*
 * Vacuula ESP32, platform layer
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Everything in src/core is plain C++17 that also builds on a PC. The few
 * things that differ between the ESP32 and a PC sit behind these functions:
 *   src/esp32/platform_esp32.cpp  the real thing (PSRAM, ROM inflater, LittleFS)
 *   host/platform_host.cpp        Linux stand-ins for testing against a
 *                                 simulated robot (host/fake_robot.py)
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace plat {

/* ---- Memory ----
   big_alloc puts blocks of 4 KB and up in PSRAM: robot packets, map rows,
   drawing canvases. Internal RAM (~300 KB free) is kept for thread
   stacks and Wi-Fi. */
void* big_alloc(size_t size);
void* big_realloc(void* block, size_t size);
void big_free(void* block);
/* Always PSRAM, any size. Used by PsAlloc (psram.h) for the many small
   strings of the run records. */
void* ps_alloc(size_t size);
void ps_free(void* block);

/* Point mbedTLS at PSRAM for everything it allocates: record buffers,
   sessions, keys. Call once at boot before anything uses TLS. False when
   the board has no PSRAM, and on a PC, where it does nothing. */
bool move_tls_memory_to_psram();
/* Whether the call above took effect, for /api/debug/status. */
bool tls_memory_in_psram();

/* Cryptographically strong random bytes (hardware RNG on the ESP32). */
void fill_random(void* buffer, size_t size);

/* Hand one finished, newline-terminated log line to the console. Must not
   block: it is called with the logger's lock held. */
void console_write(const char* line);

/* std::thread takes no stack size, so ESP-IDF reads it from a per-thread
   setting instead. Call this right before constructing a std::thread; it
   applies to the next thread the *calling* thread creates. */
void prepare_thread(const char* name, size_t stack_bytes);

/* PEM text of the TLS certificate and key compiled into the firmware
   (certs/ at build time), empty in a release build. What the server uses
   is settings().tls_certificate, which the settings partition can
   replace (core/settings.h). */
const char* compiled_cert_pem();
const char* compiled_key_pem();

/* The whole settings partition, erased bytes included. False when the
   partition table has none (a board last flashed before 0.4.0, or OTA
   updated since). On a PC: the file named by VACUULA_SETTINGS. */
bool read_settings_area(std::string& out);
/* Erase it, which leaves the compiled-in settings. False on failure. */
bool erase_settings_area();

/* Root directory for robots.json and the run store, no trailing slash. */
std::string data_dir();
/* Size and usage of the storage partition. False if unknown. */
bool fs_space(uint64_t& total_bytes, uint64_t& used_bytes);

/* Decompress just the start of a zlib stream into `out` (up to `capacity`
   bytes). Enough to read a map's header without unpacking all of it.
   Returns the number of bytes produced, 0 on error. */
size_t inflate_prefix(const uint8_t* source, size_t source_size, uint8_t* out, size_t capacity);

/* Decompress a whole zlib stream, handing the output to `sink` in chunks
   of up to 32 KB as it is produced, so nothing ever holds the full 4 MB of
   an unpacked map. Returns false on corrupt input or when the sink returns
   false to stop early. */
using InflateSink = bool (*)(const uint8_t* data, size_t size, void* context);
bool inflate_stream(const uint8_t* source, size_t source_size, InflateSink sink, void* context);

/* The /esp diagnostics page (web/index.html, compiled in). */
const char* web_page();

/* ---- Status lights ----
   Called for every chunk of robot traffic in and out. They only record a
   timestamp, so they are cheap enough for the hot path. The ESP32 build
   flashes the board's RX/TX LEDs with them (src/esp32/status_led.cpp);
   the PC build ignores them. */
void note_robot_receive();
void note_robot_send();

/* ---- Long work ----
   Call often (every row, every chunk) from loops that compute for
   seconds: promote, map conversion. It costs a clock read, and every
   100 ms it gives the CPU away for one tick. A thread that never blocks
   keeps its core's idle task from running, and on core 0 the task
   watchdog then resets the board after 5 seconds (0.3.3, promote).
   Does nothing on a PC. */
void pause_if_busy();

/* ---- Internal RAM ----
   True when internal RAM has at least free_bytes free and one block of at
   least block_bytes. Checked before starting a TLS session or a thread.
   Always true on a PC. */
bool internal_memory_available(size_t free_bytes, size_t block_bytes);
/* Least free stack the calling thread has had so far, in bytes; -1 where
   that can't be measured. */
int stack_unused_bytes();

/* ---- Status figures for /api/debug/status ---- */
int64_t uptime_ms();
uint32_t free_internal_heap();
uint32_t min_free_internal_heap();
uint32_t largest_internal_block();
uint32_t free_psram();
uint32_t largest_psram_block();
int wifi_rssi();
std::string local_ip();

}  // namespace plat
