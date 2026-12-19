/* The antenna switch some boards put between the chip and its antennas.
 *
 * On Seeed's XIAO ESP32-C6, GPIO 3 low powers the switch and GPIO 14 picks the
 * antenna: low the one on the board, high the U.FL socket. Left alone the switch
 * has no power, and the radio works through what leaks across it: -37 dBm where
 * the same board gives -23 with GPIO 3 low. Wi-Fi and Zigbee share the antenna,
 * so both lose it.
 *
 * Which board it is cannot be read from the chip, and other boards have other
 * things on these pins (a Shelly its overheat sensor, on GPIO 3), so it is a
 * setting, settings_antenna(), off until somebody picks the board. The updater
 * reads the same one, or an update would run on the weak signal. */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Drives the switch as the setting says, or lets its pins go. At boot after
 * settings_init and before either radio starts, and after the setting changed,
 * which takes effect at once. */
void antenna_apply(void);

/* Whether the switch owns this pin: while the setting is on, nothing else may. */
bool antenna_pin(int gpio);

#ifdef __cplusplus
}
#endif
