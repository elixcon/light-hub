/* Which mode a boot runs in, and when Wi-Fi closes again. Modes change by restarting
 * into another boot, so there is no path from one to another to get wrong.
 *
 * A leaf: no ESP-IDF, so test_nodemode drives every row. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NODE_MODE_ZIGBEE = 0,   /* paired, the normal case: Wi-Fi never starts */
    NODE_MODE_STATION,      /* asked for Wi-Fi, with a network to join: Zigbee stays on */
    NODE_MODE_HOTSPOT,      /* the setup hotspot: Zigbee off, for the antenna's sake */
    NODE_MODE_UNPAIRED,     /* Wi-Fi as it can be, and looking for a network to join */
} node_mode_t;

/* The one-shot request a boot finds, erased as it is read. */
typedef enum {
    NODE_ASK_NONE = 0,
    NODE_ASK_WIFI,          /* the hub asked, or an update wants its page back */
    NODE_ASK_HOTSPOT,       /* ten presses, whatever network is stored */
} node_ask_t;

node_mode_t node_mode_decide(bool paired, node_ask_t ask, bool has_network);

/* A node with no network stored opens its hotspot for this long at a time, as a
 * paired one does when asked. */
#define NODE_WIFI_MINUTES_DEFAULT 15
/* Once joined from the unpaired state, Wi-Fi stays for whoever is using the page. */
#define NODE_JOINED_IDLE_US (2 * 60 * 1000000LL)
/* How long the hub gets to look at a node that has just joined. */
#define NODE_INTERVIEW_US (45 * 1000000LL)

/* When Wi-Fi's time is up, so this boot should restart into the next mode. All times
 * are in microseconds since boot; last_use is the last HTTP request or the start of
 * the mode, and joined_at is 0 while unjoined. */
#define NODE_WINDOW_NEVER INT64_MAX
int64_t node_window_end(node_mode_t mode, int64_t last_use, int64_t joined_at, uint8_t minutes);

/* The weakest parent a restart's rejoin will accept, as an LQI, by how many rejoins
 * have found nobody that strong. 0 once it has run out: whoever answers.
 *
 * The numbers belong to the version of esp-zigbee-lib, which works LQI out from the
 * RSSI. 2.1.1: raw = (RSSI + 80) * 255 / 50, held to 0-255, and then
 * LQI = (RSSI + 101) * (raw + 1) * 255 / 27904, so 47 at -57 dBm and 0 from -80 down.
 * 2.0.5 gave 102 at -57 dBm, and with its numbers a node never rejoined on 2.1.1. */
uint8_t node_parent_floor(unsigned failed_rejoins);

#ifdef __cplusplus
}
#endif
