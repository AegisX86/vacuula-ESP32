/*
 * Vacuula ESP32, compile-time configuration
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of Vacuula (https://github.com/vacuula/vacuula) by Philip and Jairo, AGPL-3.0.
 *
 * Every value here can be overridden from include/secrets.h, which is
 * included first. Values that only matter to one module live next to that
 * module's code instead; this file holds what a user might want to change
 * and the limits that protect the server from bad input.
 *
 * Wi-Fi details, names, timezone, OTA password and certificate can also
 * come from the settings partition at run time, which is what a release
 * build relies on (src/core/settings.h).
 */
#pragma once

/* A release build (the *_release envs) is the firmware handed to other
   people. It must never carry the builder's own Wi-Fi password or key, so
   secrets.h is left out even when it exists. */
#if __has_include("secrets.h") && !defined(VACUULA_RELEASE_BUILD)
#include "secrets.h"
#endif

#define FIRMWARE_VERSION "0.4.1"

/* Shown under the server version on the web app's settings page and in
   the header of /esp, so people find this port's documentation and
   updates rather than upstream's, which is about the Docker server. */
#define PORT_CREDIT "ESP32 port by P.R_Aigis"
#define PORT_URL "https://github.com/AegisX86/vacuula-ESP32"

/* Updates over Wi-Fi (ArduinoOTA). Off: they have never been tested on a
   board, and an update port is one more way in. With it off the update
   code isn't built in at all, an OTA password in the settings is ignored,
   and boards are updated over USB with the web flasher. To try it anyway,
   build with -DVACUULA_OTA=1 (see "Updates over Wi-Fi" in the README). */
#ifndef VACUULA_OTA
#define VACUULA_OTA 0
#endif

/* The upstream Vacuula release whose API and web app this firmware matches.
   Reported by /api/server, so the installer and the web app treat this
   board like that server version. */
#define VACUULA_COMPAT_VERSION "1.1.1"
#define VACUULA_MIN_INSTALLER_VERSION "1.1.0-b3"

/* ---- Network names and ports ------------------------------------------ */

#ifndef VACUULA_HOSTNAME
/* Not plain "vacuula", so the board doesn't fight an existing Vacuula
   server on the same network over the mDNS name. */
#define VACUULA_HOSTNAME "vacuula-esp"
#endif

#ifndef WEB_PORT
#define WEB_PORT 80
#endif

#ifndef GEN4_PORT
#define GEN4_PORT 3443  /* same default as upstream */
#endif

/* Extra host names the web API answers to, comma separated, e.g.
   "vacuum.example.com,vacuula.myhome". IP addresses, single-label names
   and names under .local/.lan/.home/.home.arpa/.internal/.localdomain are
   always accepted. Anything else is refused to stop DNS rebinding attacks,
   see request_is_trusted() in src/core/api.cpp. */
#ifndef VACUULA_EXTRA_HOSTS
#define VACUULA_EXTRA_HOSTS ""
#endif

/* ---- Settings button ----------------------------------------------------- */

/* Holding this button for SETTINGS_RESET_HOLD_S seconds while the board
   runs erases the settings partition and restarts (the compiled-in
   settings, if any, then apply). It takes a hand on the board, so nobody
   on the network can knock it offline this way. GPIO 0 is the BOOT button
   on ESP32-S3 boards; -1 means the board has no button for it. */
#ifndef SETTINGS_RESET_PIN
#define SETTINGS_RESET_PIN 0
#endif
#define SETTINGS_RESET_HOLD_S 10

/* ---- Time ---------------------------------------------------------------- */

#ifndef VACUULA_TZ_IANA
#define VACUULA_TZ_IANA "Etc/UTC"  /* sent to the robot */
#endif
#ifndef VACUULA_TZ_POSIX
#define VACUULA_TZ_POSIX "UTC0"  /* used by the ESP32's own clock */
#endif
#ifndef NTP_SERVER_1
#define NTP_SERVER_1 "pool.ntp.org"
#endif
#ifndef NTP_SERVER_2
#define NTP_SERVER_2 "time.google.com"
#endif

/* ---- Robot link (Gen4) ---------------------------------------------------- */

/* Largest packet a logged-in robot may send. maps.create carries both maps
   base64 encoded in one JSON packet; a real one for a small apartment is
   about 27 KB. Upstream allows 10 MB, but 8 MB of PSRAM can't hold that. */
#ifndef GEN4_MAX_PACKET_BYTES
#define GEN4_MAX_PACKET_BYTES (6u * 1024u * 1024u)
#endif
/* Until a connection has logged in it is just "some device on the network",
   so it gets a much smaller packet limit and a deadline to log in. */
#define GEN4_PRELOGIN_MAX_PACKET_BYTES (16u * 1024u)
#define GEN4_LOGIN_TIMEOUT_S 30
/* Packets bigger than this are parsed with a filter that skips the map
   blobs instead of copying them into the JSON document. */
#define GEN4_BIG_JSON_BYTES (256u * 1024u)
#define GEN4_HEARTBEAT_INTERVAL_S 30  /* same as upstream */
/* Drop a robot we haven't heard from in this long. Robots send their own
   heartbeats, so this only trips on dead links. */
#ifndef GEN4_IDLE_TIMEOUT_S
#define GEN4_IDLE_TIMEOUT_S 180
#endif
#define GEN4_HANDSHAKE_TIMEOUT_S 20
#define GEN4_INFO_ROBOT_TIMEOUT_S 15  /* same as upstream */
#ifndef GEN4_MAX_ROBOTS
#define GEN4_MAX_ROBOTS 3
#endif
/* A robot link's thread. 0.3.2 on a D9 and a D10 used at most 4.9 KB of
   it over a whole clean (/api/debug/status, stack_headroom). */
#define GEN4_SESSION_STACK_BYTES (8 * 1024)
/* Longest serial number / label we accept from a robot. Real ones are
   under 20 characters; the limit keeps junk out of logs and file names. */
#define GEN4_MAX_SERIAL_LENGTH 64
/* Robots remembered in robots.json. Upstream has no limit, but anything on
   the network can log in with a made-up serial, and each one would stay
   in the list forever. */
#define GEN4_MAX_STORED_ROBOTS 16
/* Messages waiting to go out to one robot. Commands are answered one at a
   time, so this only fills up if the link has stalled. */
#define GEN4_SEND_QUEUE_MAX 32

/* ---- Web API ---------------------------------------------------------------- */

#define COMMAND_TIMEOUT_S 30  /* same as upstream */
/* Request bodies: commands, names and boundaries are small. The map
   converter check (POST /api/debug/convert) takes a whole map file. */
#define HTTP_MAX_BODY_BYTES (64 * 1024)
#define HTTP_MAX_CONVERT_BODY_BYTES (512 * 1024)
/* Worker threads for slow requests (robot commands, map conversion,
   promote), each with its own stack. */
#define HTTP_MAX_ASYNC_WORKERS 3
/* Open event streams. The upstream app keeps two per browser tab, and each
   one holds a socket for as long as the tab is open. A new stream beyond
   the limit closes the oldest one (see event_stream() in api.cpp). The
   thread cap is a little higher so a page reload never has to wait for
   the old streams' threads to finish. */
#define HTTP_MAX_EVENT_STREAMS 4
#define HTTP_MAX_EVENT_STREAM_THREADS (HTTP_MAX_EVENT_STREAMS + 2)
/* Thread stacks, all in internal RAM. /api/debug/status reports how much
   of each is really used (see core/headroom.h). Measured on 0.3.2: the
   server task 5.7 KB, slow requests 9.6 KB (promote), event streams
   2.6 KB. Streams keep more than 2 KB spare because their rare paths (a
   thrown exception, the log line when the oldest stream is closed) may
   not have run while that was measured. */
#define HTTP_SERVER_STACK_BYTES (8 * 1024)
#define HTTP_SLOW_STACK_BYTES (12 * 1024)
#define HTTP_STREAM_STACK_BYTES (5 * 1024)
/* Robot commands don't get a worker thread: a command is sent and its
   request parked until the robot answers or COMMAND_TIMEOUT_S passes. One
   thread sends every parked answer (see core/waiting.h). This caps how
   many can be parked; each also holds a browser connection, and the
   socket limit in http_esp32.cpp runs out first in practice. */
#define HTTP_MAX_WAITING_COMMANDS 12
/* Measured on 0.3.4: 2.3 KB used */
#define HTTP_ANSWER_STACK_BYTES (5 * 1024)

/* ---- Internal RAM reserve ----
   The ESP32-S3 has about 320 KB of internal RAM for everything, Wi-Fi
   included; PSRAM can't hold thread stacks or the Wi-Fi driver's buffers.
   New work is turned away when internal RAM would get too low, because
   refusing is recoverable (a robot retries, a page reloads) and running
   out may not be. Each figure is the free internal RAM required before
   starting that work: its own cost plus a margin left for Wi-Fi. */
#define MIN_FREE_INTERNAL_FOR_ROBOT (56 * 1024)   /* its thread, and the TLS session if PSRAM is full */
#define MIN_FREE_INTERNAL_FOR_REQUEST (32 * 1024) /* a slow request's thread */
#define MIN_FREE_INTERNAL_FOR_STREAM (24 * 1024)  /* an event stream's thread */
/* Largest piece needed in one block. The biggest is mbedTLS's 16 KB
   receive buffer plus its header, when it has to come from internal RAM. */
#define MIN_INTERNAL_BLOCK (20 * 1024)

/* Robot and map names typed in the web app */
#define MAX_NAME_LENGTH 128
/* No-go lines and cleaning zones per floor plan, and corners per shape.
   The web app draws them by hand, so real plans have a handful of each. */
#define MAX_BOUNDARIES 64
#define MAX_BOUNDARY_POINTS 512

/* ---- Maps and storage -------------------------------------------------------- */

/* Largest map we process. Neato maps are 2000 x 2000; the limit keeps a
   corrupt or hostile header from asking for absurd amounts of memory or
   minutes of CPU time. */
#define MAP_MAX_DIMENSION 4096
/* Largest compressed map file accepted from a robot. Real ones are 20 to
   80 KB; this leaves plenty of room while keeping a run that could never
   be converted or promoted out of flash. */
#define MAP_MAX_COMPRESSED_BYTES (1024u * 1024u)
/* Keep this much flash free when saving runs. The oldest runs that aren't
   promoted or in the maps list are pruned first. */
#define STORAGE_RESERVE_BYTES (128u * 1024u)

/* ---- Status lights ----------------------------------------------------------
   Which LEDs a board has is set per env in platformio.ini, because software
   can't tell whether an LED is soldered to a pin. A pin that isn't defined
   means the board doesn't have that LED. See src/esp32/status_led.cpp for
   what the colours and blinks mean.
     STATUS_RGB_PIN          WS2812 RGB LED
     STATUS_RX_LED_PIN       LED that flashes on traffic from a robot
     STATUS_TX_LED_PIN       LED that flashes on traffic to a robot
     STATUS_LED_PIN          single plain LED (XIAO), shows everything by blinking
   Set STATUS_LIGHTS to 0 in secrets.h to keep them all dark. */
#ifndef STATUS_LIGHTS
#define STATUS_LIGHTS 1
#endif
#ifndef STATUS_LED_BRIGHTNESS
#define STATUS_LED_BRIGHTNESS 20  /* RGB LED, 0..255; WS2812s are blinding above ~40 */
#endif
#ifndef STATUS_LED_ACTIVE_LOW
#define STATUS_LED_ACTIVE_LOW 0  /* 1: the LED lights when its pin is LOW */
#endif
#ifndef STATUS_ACTIVITY_LEDS_ACTIVE_LOW
#define STATUS_ACTIVITY_LEDS_ACTIVE_LOW 0
#endif

/* ---- Diagnostics ---------------------------------------------------------- */

#define EVENT_RING_SIZE 64           /* robot events kept for the /esp page */
#define EVENT_MAX_BYTES 4096         /* larger events are noted, not kept */
#define ROBOT_EVENT_MAX_FORWARD_BYTES (16 * 1024)  /* larger ones aren't streamed */
#define LOG_RING_BYTES (32 * 1024)
