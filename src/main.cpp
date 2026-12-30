/*
 * Vacuula ESP32
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of Vacuula (https://github.com/vacuula/vacuula) by Philip and Jairo,
 * AGPL-3.0. Vacuula is a local server for Neato robot vacuums after the
 * Neato cloud shut down; this port runs its Gen4 (D8/D9/D10) side on an
 * ESP32-S3 with PSRAM instead of a single-board computer.
 *
 * What runs where:
 *   setup()/loop()          Wi-Fi, clock, mDNS, watchdog-style restarts
 *   core/gen4_server        TLS listener, one thread per robot
 *   esp32/http_esp32        the web app and API on port 80
 *   esp32/status_led        the board's LEDs, if its env declares any
 *   core/store, registry    what is kept on flash
 *
 * Design notes:
 *   Settings come from the settings partition (written by the web
 *   flasher), with include/secrets.h and certs/ as the fallback for people
 *   who build the firmware themselves (core/settings.h). Without Wi-Fi
 *   settings the board waits, its light slowly blinking magenta.
 *   Nothing here blocks for long once services are up; loop() only
 *   watches Wi-Fi and the BOOT button (and OTA, when it is built in).
 *
 *   Updates over Wi-Fi are only built in with VACUULA_OTA=1 (config.h),
 *   and even then only run when an OTA password is set. Without one,
 *   anyone on the network could flash their own firmware to the board.
 *
 * References:
 *   https://github.com/vacuula/vacuula
 *   https://docs.espressif.com/projects/arduino-esp32/en/latest/
 */
#ifdef ARDUINO

#include <Arduino.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <NetBIOS.h>
#include <WiFi.h>

#include <ctime>

#include "nvs.h"

#include "config.h"
#include "core/gen4_server.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/registry.h"
#include "core/settings.h"
#include "core/store.h"
#include "core/util.h"
#include "esp32/http_esp32.h"
#include "esp32/status_led.h"

#if VACUULA_OTA
#include <ArduinoOTA.h>
#endif

#if VACUULA_OTA && defined(OTA_PASSWORD)
/* Compile-time check that the OTA password isn't a placeholder. */
static constexpr bool same_text(const char* left, const char* right) {
  return *left == *right && (*left == '\0' || same_text(left + 1, right + 1));
}
static_assert(sizeof(OTA_PASSWORD) > 8, "OTA_PASSWORD needs at least 8 characters");
static_assert(!same_text(OTA_PASSWORD, "change-me"), "OTA_PASSWORD is still the example value");
#endif

static const char* TAG = "main";

static constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 30000;
static constexpr uint32_t NTP_WAIT_MS = 15000;
/* A board that can't reach Wi-Fi this long restarts, which also clears any
   state the Wi-Fi driver got stuck in. */
static constexpr uint32_t WIFI_DOWN_RESTART_MS = 15UL * 60UL * 1000UL;
static constexpr uint32_t STATUS_LOG_INTERVAL_MS = 5UL * 60UL * 1000UL;
#if VACUULA_OTA
static constexpr uint16_t OTA_PORT = 3232;
static bool ota_enabled = false;
#endif

static bool services_started = false;
static bool wifi_configured = false;
static uint32_t wifi_lost_at_ms = 0;

static void wait_for_serial_monitor() {
  /* Give a USB serial monitor a moment to attach so the boot log isn't
     lost, without hanging when the board runs off a plain charger. */
  uint32_t started_ms = millis();
  while (!Serial && millis() - started_ms < 2000) delay(10);
}

static bool wait_for_wifi(uint32_t timeout_ms) {
  uint32_t started_ms = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started_ms < timeout_ms) delay(250);
  return WiFi.status() == WL_CONNECTED;
}

/* Arduino's WiFi.begin() saves the network name and password in NVS
   unless told not to, where erasing the settings partition wouldn't reach
   them. 0.4.0 tells it not to (WiFi.persistent below), and this removes
   what earlier firmware saved there. It runs once: a marker in the
   "vacuula" NVS namespace records that it has. */
static void forget_wifi_saved_by_older_firmware() {
  nvs_handle_t marker;
  if (nvs_open("vacuula", NVS_READWRITE, &marker) != ESP_OK) return;
  uint8_t done = 0;
  if (nvs_get_u8(marker, "wifi_forgotten", &done) != ESP_OK || !done) {
    nvs_handle_t wifi;
    if (nvs_open("nvs.net80211", NVS_READWRITE, &wifi) == ESP_OK) {
      nvs_erase_all(wifi);
      nvs_commit(wifi);
      nvs_close(wifi);
      VLOGI(TAG, "removed the Wi-Fi details that older firmware had saved in NVS");
    }
    nvs_set_u8(marker, "wifi_forgotten", 1);
    nvs_commit(marker);
  }
  nvs_close(marker);
}

static IPAddress address_from(const std::string& text) {
  IPAddress address;
  address.fromString(text.c_str());
  return address;
}

static void start_wifi() {
  const Settings& current = settings();
  WiFi.persistent(false);  /* before mode(): keep the password out of NVS */
  /* Also before mode(): core 3.x creates the network interface in mode(),
     with the name set at that moment. Set after, the router is told the
     chip's default name (esp32s3-XXXXXX) instead of ours. */
  WiFi.setHostname(current.hostname.c_str());
  WiFi.mode(WIFI_STA);
  if (!current.static_ip.empty()) {
    const std::string& dns = current.dns.empty() ? current.gateway : current.dns;
    if (!WiFi.config(address_from(current.static_ip), address_from(current.gateway), address_from(current.subnet),
                     address_from(dns)))
      VLOGE(TAG, "static IP configuration failed");
  }
  WiFi.setAutoReconnect(true);
  WiFi.begin(current.wifi_ssid.c_str(), current.wifi_password.c_str());
  /* Modem sleep adds latency and makes the robots' long-lived TLS links
     flaky; a server should stay awake. */
  WiFi.setSleep(false);
  VLOGI(TAG, "connecting to Wi-Fi '%s'...", current.wifi_ssid.c_str());
}

static void sync_clock() {
  configTzTime(settings().timezone_posix.c_str(), NTP_SERVER_1, NTP_SERVER_2);
  uint32_t started_ms = millis();
  while (!clock_is_set() && millis() - started_ms < NTP_WAIT_MS) delay(200);
  if (clock_is_set()) {
    VLOGI(TAG, "clock synced: %s (%s)", now_iso_utc().c_str(), settings().timezone.c_str());
  } else {
    VLOGW(TAG, "clock not synced yet (NTP unreachable?), it keeps trying in the background");
  }
}

static void start_mdns() {
  const char* hostname = settings().hostname.c_str();
  if (!MDNS.begin(hostname)) {
    VLOGE(TAG, "mDNS failed to start");
    return;
  }
  /* The same service record upstream's server announces, so tools that
     look for a Vacuula server find this one */
  MDNS.setInstanceName("Vacuula Server (ESP32)");
  MDNS.addService("vacuula", "tcp", WEB_PORT);
  MDNS.addServiceTxt("vacuula", "tcp", "version", VACUULA_COMPAT_VERSION);
  MDNS.addServiceTxt("vacuula", "tcp", "cert-path", "/api/cert");
  MDNS.addServiceTxt("vacuula", "tcp", "protocol", "http");
  String url = String("http://") + hostname + ".local";
  if (WEB_PORT != 80) url += ":" + String(WEB_PORT);
  MDNS.addServiceTxt("vacuula", "tcp", "url", url.c_str());
  MDNS.addService("http", "tcp", WEB_PORT);
  VLOGI(TAG, "mDNS: %s", url.c_str());
  /* For Windows and networks that drop mDNS multicast: http://vacuula-esp/ */
  if (NBNS.begin(hostname)) VLOGI(TAG, "NetBIOS name: %s", hostname);
}

#if VACUULA_OTA
static void start_ota() {
  const Settings& current = settings();
  if (current.ota_password.empty()) {
    VLOGI(TAG, "OTA updates disabled: set an OTA password to enable them");
    return;
  }
  ArduinoOTA.setHostname(current.hostname.c_str());
  ArduinoOTA.setPort(OTA_PORT);
  ArduinoOTA.setMdnsEnabled(false);  /* mDNS is ours, see start_mdns() */
  ArduinoOTA.setPassword(current.ota_password.c_str());
  ArduinoOTA.onStart([]() { VLOGI("ota", "update starting"); });
  ArduinoOTA.onError([](ota_error_t error) { VLOGE("ota", "update failed: %d", static_cast<int>(error)); });
  ArduinoOTA.begin();
  MDNS.enableArduino(OTA_PORT, true);
  ota_enabled = true;
  VLOGI(TAG, "OTA updates enabled (password protected)");
}
#else
/* Built without updates over Wi-Fi. A password in the settings would
   suggest otherwise, so the log says why nothing listens for one. */
static void start_ota() {
  if (!settings().ota_password.empty()) {
    VLOGW(TAG, "an OTA password is set, but this firmware has no updates over Wi-Fi; update it over USB");
  }
}
#endif

static void start_services() {
  VLOGI(TAG, "Wi-Fi up: ip %s, rssi %d dBm", WiFi.localIP().toString().c_str(), WiFi.RSSI());
  sync_clock();
  start_mdns();
  start_ota();
  if (settings().tls_certificate.empty()) {
    VLOGE(TAG, "no TLS certificate: robots can't connect until one is written with the web flasher");
  } else if (!gen4::start(GEN4_PORT)) {
    VLOGE(TAG, "Gen4 listener failed to start");
  }
  if (!http_start(WEB_PORT)) VLOGE(TAG, "HTTP server failed to start");
  VLOGI(TAG, "ready: point your robot at %s port %d, web UI at http://%s/", WiFi.localIP().toString().c_str(),
        GEN4_PORT, WiFi.localIP().toString().c_str());
  services_started = true;
}

/* Hold BOOT for SETTINGS_RESET_HOLD_S seconds to erase the settings
   partition. The light turns fast white after a second, so the person
   holding it knows it took; letting go earlier changes nothing. */
static void watch_settings_button() {
#if SETTINGS_RESET_PIN >= 0
  static uint32_t pressed_since_ms = 0;
  static bool announced = false;
  if (digitalRead(SETTINGS_RESET_PIN) != LOW) {
    if (announced) VLOGI(TAG, "BOOT released, settings kept");
    pressed_since_ms = 0;
    announced = false;
    status_led_set_erase_warning(false);
    return;
  }
  if (pressed_since_ms == 0) pressed_since_ms = millis() | 1;  /* 0 means "not pressed" */
  const uint32_t held_ms = millis() - pressed_since_ms;
  if (held_ms > 1000 && !announced) {
    VLOGW(TAG, "BOOT held: keep holding for %d seconds to erase the settings", SETTINGS_RESET_HOLD_S);
    status_led_set_erase_warning(true);
    announced = true;
  }
  if (held_ms >= SETTINGS_RESET_HOLD_S * 1000UL) {
    const bool erased = plat::erase_settings_area();
    VLOGW(TAG, "%s", erased ? "settings erased, restarting" : "could not erase the settings, restarting anyway");
    delay(300);
    ESP.restart();
  }
#endif
}

void setup() {
  /* Timezone first, from the compiled-in rule until the settings are
     read: the chip's clock survives a restart, so even the very first
     log lines can show local time. */
  setenv("TZ", VACUULA_TZ_POSIX, 1);
  tzset();
  Serial.begin(115200);
  status_led_begin();
#if SETTINGS_RESET_PIN >= 0
  pinMode(SETTINGS_RESET_PIN, INPUT_PULLUP);
#endif
  wait_for_serial_monitor();
  VLOGI(TAG, "Vacuula ESP32 %s (Gen4 robots), compatible with Vacuula %s", FIRMWARE_VERSION,
        VACUULA_COMPAT_VERSION);

  settings_init();
  setenv("TZ", settings().timezone_posix.c_str(), 1);
  tzset();
  forget_wifi_saved_by_older_firmware();

  if (psramFound()) {
    VLOGI(TAG, "PSRAM: %u bytes free", static_cast<unsigned>(ESP.getFreePsram()));
    /* Before Wi-Fi starts: its WPA code uses mbedTLS too */
    if (plat::move_tls_memory_to_psram()) {
      VLOGI(TAG, "TLS memory: PSRAM first, internal RAM as fallback");
    } else {
      VLOGW(TAG, "TLS memory: could not move it to PSRAM, it stays in internal RAM");
    }
  } else {
    VLOGE(TAG, "no PSRAM found! Map uploads will fail. Check the board and its memory_type setting.");
    status_led_set_fault();
  }


  /* true: format the partition if it can't be mounted (first boot) */
  if (!LittleFS.begin(true, "/littlefs", 10, "spiffs")) {
    VLOGE(TAG, "LittleFS mount failed, robots and runs won't be saved");
    status_led_set_fault();
  } else {
    VLOGI(TAG, "LittleFS: %u of %u bytes used", static_cast<unsigned>(LittleFS.usedBytes()),
          static_cast<unsigned>(LittleFS.totalBytes()));
  }
  g_registry.load();
  g_store.init();

  if (settings().wifi_ssid.empty()) {
    VLOGE(TAG, "no Wi-Fi settings. Write them with the web flasher, or build with include/secrets.h.");
    status_led_set(LedStatus::NeedsSettings);
    return;
  }
  wifi_configured = true;
  status_led_set(LedStatus::ConnectingWifi);
  start_wifi();
  if (wait_for_wifi(WIFI_CONNECT_TIMEOUT_MS)) {
    start_services();
  } else {
    VLOGW(TAG, "Wi-Fi not connected yet, still trying");
  }
}

void loop() {
  static uint32_t last_status_ms = 0;

  watch_settings_button();
  if (!wifi_configured) {
    delay(20);
    return;
  }
  if (WiFi.status() == WL_CONNECTED) {
    wifi_lost_at_ms = 0;
    if (!services_started) start_services();
#if VACUULA_OTA
    if (ota_enabled) ArduinoOTA.handle();
#endif
    status_led_set(g_registry.connected_count() > 0 ? LedStatus::RobotConnected : LedStatus::WaitingForRobot);
  } else {
    status_led_set(services_started ? LedStatus::WifiLost : LedStatus::ConnectingWifi);
    if (wifi_lost_at_ms == 0) {
      wifi_lost_at_ms = millis();
      VLOGW(TAG, "Wi-Fi lost");
    } else if (millis() - wifi_lost_at_ms > WIFI_DOWN_RESTART_MS) {
      VLOGE(TAG, "Wi-Fi down for 15 minutes, restarting");
      delay(200);
      ESP.restart();
    }
  }

  if (millis() - last_status_ms > STATUS_LOG_INTERVAL_MS) {
    last_status_ms = millis();
    VLOGI(TAG, "status: RAM %u free (lowest %u, largest block %u), PSRAM %u free, robots %d, rssi %d",
          static_cast<unsigned>(plat::free_internal_heap()), static_cast<unsigned>(plat::min_free_internal_heap()),
          static_cast<unsigned>(plat::largest_internal_block()), static_cast<unsigned>(plat::free_psram()),
          gen4::active_sessions(), plat::wifi_rssi());
  }
  delay(20);
}

#endif  /* ARDUINO */
