/* The node's modes, from outside node_main.c. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "node_mode.h"

#ifdef __cplusplus
extern "C" {
#endif

node_mode_t node_mode(void);

/* The page should look again, and the hub has nothing new to hear: a pin's live
 * reading. zbc_state_bump is for all the rest. Any task. */
void node_state_page_changed(void);

/* The page was used: Wi-Fi's time starts again. */
void node_touch(void);

/* Seconds until Wi-Fi closes and this boot restarts into Zigbee alone; -1 when it does
 * not. */
int  node_window_left_s(void);

/* The hub asked for Wi-Fi while it is open: its time starts again, at `minutes`, and
 * the hub is told where it is. False when Wi-Fi is not open on a network. */
bool node_wifi_extend(uint8_t minutes);

/* Restarts into the mode `ask` leads to, with every light coming back as it is now.
 * Takes NVS and blocks: never from an esp_timer callback or a Zigbee callback. */
void node_restart_into(node_ask_t ask, uint8_t minutes);

#ifdef __cplusplus
}
#endif
