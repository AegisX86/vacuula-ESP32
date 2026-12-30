/*
 * Vacuula ESP32, status lights
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * What the lights mean:
 *
 *   RGB LED (STATUS_RGB_PIN)
 *     dim white          starting up
 *     blue, blinking     connecting to Wi-Fi, or Wi-Fi lost
 *     amber              ready, but no robot is connected
 *     green              at least one robot is connected
 *     red, blinking      fault: no PSRAM or the flash can't be mounted
 *     magenta, slow      no settings yet: write them with the web flasher
 *     white, fast        BOOT is held: keep holding to erase the settings
 *     cyan blip          robot traffic, on boards without RX/TX LEDs
 *
 *   RX and TX LEDs (STATUS_RX_LED_PIN, STATUS_TX_LED_PIN)
 *     flash while data comes from (RX) or goes to (TX) a robot. With a
 *     robot connected they blink at least every 30 seconds, from the
 *     heartbeats, which shows the link is alive. A board with only one of
 *     the two shows traffic both ways on it.
 *
 *   Single LED (STATUS_LED_PIN, the XIAO's user LED)
 *     on                 starting up
 *     slow blink         connecting to Wi-Fi, or Wi-Fi lost
 *     blip every 2 s     ready, no robot connected
 *     blips on traffic   robot connected (dark otherwise, so it isn't a
 *                        night light)
 *     fast blink         fault
 *     long blinks        no settings yet
 *     very fast blink    BOOT is held to erase the settings
 *
 * Design notes:
 *   On boards with a USB-serial chip, GPIO44 (U0RXD) is also driven by that
 *   chip, so lighting an LED there briefly pulls the line against it. The
 *   flashes are short, but leaving STATUS_RX_LED_PIN out avoids it entirely.
 *
 *   Other threads only store a status or a timestamp in atomics. One small
 *   thread reads them 50 times a second and writes the pins, and only when
 *   something changed, so the RMT peripheral behind the WS2812 is never
 *   used from two threads at once.
 *
 *   The thread starts in setup(), before Wi-Fi, so the lights already work
 *   while setup() is still waiting for the network.
 *
 * References:
 *   https://docs.espressif.com/projects/arduino-esp32/en/latest/api/gpio.html
 */
#ifdef ARDUINO

#include <Arduino.h>

#include "status_led.h"

#include <atomic>
#include <cstdint>
#include <thread>

#include "../core/log.h"
#include "../core/platform.h"
#include "config.h"

static const char* TAG = "led";

/* ---- Which LEDs this build has ------------------------------------------------ */

#if STATUS_LIGHTS && defined(STATUS_RGB_PIN)
#define HAVE_RGB_LED 1
#else
#define HAVE_RGB_LED 0
#endif
#if STATUS_LIGHTS && defined(STATUS_RX_LED_PIN)
#define HAVE_RX_LED 1
#else
#define HAVE_RX_LED 0
#endif
#if STATUS_LIGHTS && defined(STATUS_TX_LED_PIN)
#define HAVE_TX_LED 1
#else
#define HAVE_TX_LED 0
#endif
#define HAVE_ACTIVITY_LEDS (HAVE_RX_LED || HAVE_TX_LED)
/* With only one of the two, it shows traffic both ways */
#define SPLIT_ACTIVITY_LEDS (HAVE_RX_LED && HAVE_TX_LED)
#if STATUS_LIGHTS && defined(STATUS_LED_PIN)
#define HAVE_SINGLE_LED 1
#else
#define HAVE_SINGLE_LED 0
#endif

/* GPIO 43 and 44 are the UART0 pins behind the board's "COM" USB port.
   They are free only when the serial console runs over native USB. */
#if !ARDUINO_USB_CDC_ON_BOOT && ((HAVE_RX_LED && (STATUS_RX_LED_PIN == 43 || STATUS_RX_LED_PIN == 44)) || \
                                 (HAVE_TX_LED && (STATUS_TX_LED_PIN == 43 || STATUS_TX_LED_PIN == 44)))
#error "GPIO 43/44 carry the serial console when ARDUINO_USB_CDC_ON_BOOT is 0. Drop the RX/TX LED pins or turn CDC back on."
#endif

/* Pins an LED must never be put on: USB (19, 20), the flash and octal
   PSRAM bus (26 to 37), and numbers the ESP32-S3 doesn't have. Driving
   any of these would break USB or crash the chip. */
static constexpr bool pin_is_usable(int pin) {
  return pin >= 0 && pin <= 48 && !(pin >= 19 && pin <= 20) && !(pin >= 22 && pin <= 37);
}
#if HAVE_RGB_LED
static_assert(pin_is_usable(STATUS_RGB_PIN), "STATUS_RGB_PIN is a pin the board needs for something else");
#endif
#if HAVE_RX_LED
static_assert(pin_is_usable(STATUS_RX_LED_PIN), "STATUS_RX_LED_PIN is a pin the board needs for something else");
#endif
#if HAVE_TX_LED
static_assert(pin_is_usable(STATUS_TX_LED_PIN), "STATUS_TX_LED_PIN is a pin the board needs for something else");
#endif
#if HAVE_SINGLE_LED
static_assert(pin_is_usable(STATUS_LED_PIN), "STATUS_LED_PIN is a pin the board needs for something else");
#endif

/* ---- Shared state ---------------------------------------------------------------- */

static std::atomic<int> current_status{static_cast<int>(LedStatus::Booting)};
static std::atomic<bool> fault{false};
static std::atomic<bool> erase_warning{false};
/* uptime in ms, truncated to 32 bits; compared with wrap-safe subtraction */
static std::atomic<uint32_t> last_receive_ms{0};
static std::atomic<uint32_t> last_send_ms{0};
static std::atomic<bool> any_traffic_yet{false};

static constexpr uint32_t ACTIVITY_FLASH_MS = 40;  /* long enough to see a single heartbeat */
static constexpr uint32_t TICK_MS = 20;

static uint32_t now_ms() { return static_cast<uint32_t>(plat::uptime_ms()); }

[[maybe_unused]] static bool recent(const std::atomic<uint32_t>& timestamp, uint32_t now) {
  return any_traffic_yet.load() && now - timestamp.load() < ACTIVITY_FLASH_MS;
}

namespace plat {
void note_robot_receive() {
  last_receive_ms = now_ms();
  any_traffic_yet = true;
}
void note_robot_send() {
  last_send_ms = now_ms();
  any_traffic_yet = true;
}
}  // namespace plat

void status_led_set(LedStatus status) { current_status = static_cast<int>(status); }

void status_led_set_fault() { fault = true; }
void status_led_set_erase_warning(bool holding) { erase_warning = holding; }

/* ---- Patterns ---------------------------------------------------------------------- */

/* On for the first `on_ms` of every `period_ms` */
[[maybe_unused]] static bool blink(uint32_t now, uint32_t period_ms, uint32_t on_ms) { return now % period_ms < on_ms; }

struct Color {
  uint8_t red, green, blue;
  bool operator!=(const Color& other) const {
    return red != other.red || green != other.green || blue != other.blue;
  }
};

/* Scale a full-strength colour down to STATUS_LED_BRIGHTNESS */
[[maybe_unused]] static Color dimmed(uint8_t red, uint8_t green, uint8_t blue) {
  auto scale = [](uint8_t value) { return static_cast<uint8_t>(value * STATUS_LED_BRIGHTNESS / 255); };
  return {scale(red), scale(green), scale(blue)};
}

#if HAVE_RGB_LED
static Color rgb_color(LedStatus status, uint32_t now) {
  static const Color off = {0, 0, 0};
  if (erase_warning) return blink(now, 200, 100) ? dimmed(255, 255, 255) : off;
  if (fault) return blink(now, 500, 250) ? dimmed(255, 0, 0) : off;
  if (!HAVE_ACTIVITY_LEDS && (recent(last_receive_ms, now) || recent(last_send_ms, now))) return dimmed(0, 200, 255);
  switch (status) {
    case LedStatus::Booting: return dimmed(160, 160, 160);
    case LedStatus::ConnectingWifi:
    case LedStatus::WifiLost: return blink(now, 1000, 500) ? dimmed(0, 0, 255) : off;
    case LedStatus::WaitingForRobot: return dimmed(255, 110, 0);
    case LedStatus::RobotConnected: return dimmed(0, 255, 0);
    case LedStatus::NeedsSettings: return blink(now, 2000, 1000) ? dimmed(255, 0, 255) : off;
  }
  return off;
}
#endif

#if HAVE_SINGLE_LED
static bool single_led_on(LedStatus status, uint32_t now) {
  if (erase_warning) return blink(now, 100, 50);
  if (fault) return blink(now, 200, 100);
  switch (status) {
    case LedStatus::Booting: return true;
    case LedStatus::ConnectingWifi:
    case LedStatus::WifiLost: return blink(now, 1000, 500);
    case LedStatus::WaitingForRobot: return blink(now, 2000, 80);
    case LedStatus::RobotConnected: return recent(last_receive_ms, now) || recent(last_send_ms, now);
    case LedStatus::NeedsSettings: return blink(now, 2000, 1000);
  }
  return false;
}
#endif

/* ---- Output ------------------------------------------------------------------------- */

#if HAVE_ACTIVITY_LEDS || HAVE_SINGLE_LED
static void write_plain_led(int pin, bool on, bool active_low) { digitalWrite(pin, on != active_low ? HIGH : LOW); }
#endif

/* The animation thread. Each light remembers what it last showed and is
   only written when that changes. */
static void animate() {
#if HAVE_RGB_LED
  Color shown_color = {1, 1, 1};  /* no pattern produces this, so the first tick writes */
#endif
#if HAVE_RX_LED
  int shown_receive = -1;
#endif
#if HAVE_TX_LED
  int shown_send = -1;
#endif
#if HAVE_SINGLE_LED
  int shown_single = -1;
#endif
  for (;;) {
    [[maybe_unused]] const uint32_t now = now_ms();
    [[maybe_unused]] const auto status = static_cast<LedStatus>(current_status.load());
#if HAVE_RGB_LED
    Color color = rgb_color(status, now);
    if (color != shown_color) {
      rgbLedWrite(STATUS_RGB_PIN, color.red, color.green, color.blue);
      shown_color = color;
    }
#endif
#if HAVE_ACTIVITY_LEDS
    int receive_on = recent(last_receive_ms, now) ? 1 : 0;
    int send_on = recent(last_send_ms, now) ? 1 : 0;
    if (!SPLIT_ACTIVITY_LEDS) receive_on = send_on = receive_on | send_on;
#endif
#if HAVE_RX_LED
    if (receive_on != shown_receive) write_plain_led(STATUS_RX_LED_PIN, receive_on, STATUS_ACTIVITY_LEDS_ACTIVE_LOW);
    shown_receive = receive_on;
#endif
#if HAVE_TX_LED
    if (send_on != shown_send) write_plain_led(STATUS_TX_LED_PIN, send_on, STATUS_ACTIVITY_LEDS_ACTIVE_LOW);
    shown_send = send_on;
#endif
#if HAVE_SINGLE_LED
    int single_on = single_led_on(status, now) ? 1 : 0;
    if (single_on != shown_single) write_plain_led(STATUS_LED_PIN, single_on, STATUS_LED_ACTIVE_LOW);
    shown_single = single_on;
#endif
    delay(TICK_MS);
  }
}

void status_led_begin() {
  if (!HAVE_RGB_LED && !HAVE_ACTIVITY_LEDS && !HAVE_SINGLE_LED) return;  /* nothing to drive */
#if HAVE_RX_LED
  pinMode(STATUS_RX_LED_PIN, OUTPUT);
  write_plain_led(STATUS_RX_LED_PIN, false, STATUS_ACTIVITY_LEDS_ACTIVE_LOW);
#endif
#if HAVE_TX_LED
  pinMode(STATUS_TX_LED_PIN, OUTPUT);
  write_plain_led(STATUS_TX_LED_PIN, false, STATUS_ACTIVITY_LEDS_ACTIVE_LOW);
#endif
#if HAVE_SINGLE_LED
  pinMode(STATUS_LED_PIN, OUTPUT);
#endif
  plat::prepare_thread("status-led", 4 * 1024);
  try {
    std::thread(animate).detach();
  } catch (...) {
    VLOGE(TAG, "could not start the status light thread");
    return;
  }
  VLOGI(TAG, "status lights on:%s%s%s%s", HAVE_RGB_LED ? " RGB" : "", HAVE_RX_LED ? " RX" : "",
        HAVE_TX_LED ? " TX" : "", HAVE_SINGLE_LED ? " LED" : "");
}

#endif  /* ARDUINO */
