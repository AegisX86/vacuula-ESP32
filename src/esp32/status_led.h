/*
 * Vacuula ESP32, status lights
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Drives whatever LEDs the board's PlatformIO env declares (see the
 * "Status lights" section of include/config.h). On a board with none of
 * them, every function here does nothing.
 */
#pragma once

/* What the board is doing, in order of boot */
enum class LedStatus {
  Booting,          /* before Wi-Fi is started */
  ConnectingWifi,   /* first connection after power-up */
  WaitingForRobot,  /* Wi-Fi up, no robot logged in */
  RobotConnected,   /* at least one robot logged in */
  WifiLost,         /* was connected, the network dropped */
  NeedsSettings,    /* no Wi-Fi settings yet: run the web flasher */
};

/* Configure the pins and start the thread that animates the lights. */
void status_led_begin();
void status_led_set(LedStatus status);
/* Something is wrong that needs attention (no PSRAM, flash unreadable).
   Overrides every other status until the next restart. */
void status_led_set_fault();
/* The BOOT button is being held to erase the settings. Overrides
   everything while true, so the person holding it sees it took. */
void status_led_set_erase_warning(bool holding);
