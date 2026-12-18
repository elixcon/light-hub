/* Matter Generic Switch remotes paired to this box (such as IKEA BILRESA
 * dual button E2489 and scroll wheel E2490 over Thread), persisted to NVS.
 *
 * One row per paired Matter remote node, carrying up to
 * CONFIG_ZBC_MAX_MATTER_SWITCH_EPS (default 12) Generic Switch endpoints.
 * Known everywhere in button_db, buttons.c, and the remote capture ring by
 * its made-up IEEE address `02:5A:42:43:52:00:<id>` (`ZBCR`, see light_math.h)
 * plus its Matter endpoint number, so button rules and gestures work unchanged
 * with zero NVS format bump to button_db. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdkconfig.h"
#include "light_math.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ZBC_MREMOTE_NAME_LEN  32
#define ZBC_MREMOTE_LABEL_LEN 24

#ifdef CONFIG_ZBC_MAX_MATTER_SWITCH_EPS
#define ZBC_MREMOTE_MAX_EPS CONFIG_ZBC_MAX_MATTER_SWITCH_EPS
#else
#define ZBC_MREMOTE_MAX_EPS 12
#endif

/* flags */
#define ZBC_MREMOTE_FLAG_ICD    (1u << 0)   /* ICDManagement cluster present (sleepy remote) */
#define ZBC_MREMOTE_FLAG_THREAD (1u << 1)   /* paired onto light-hub's own local Thread network */

typedef struct {
    uint16_t ep;                         /* Matter endpoint ID (e.g. 1..9) */
    uint32_t feature_map;                /* Switch cluster FeatureMap (LS/MS/MSR/MSL/MSM) */
    uint8_t  positions;                  /* NumberOfPositions */
    uint8_t  multi_press_max;            /* MultiPressMax (2-3 button; >=8 scroll wheel) */
    char     label[ZBC_MREMOTE_LABEL_LEN];
} zbc_mswitch_ep_t;

typedef struct {
    bool             in_use;
    uint16_t         id;                        /* primary key, 1..0xFFFF -> ZBCR:<id> */
    uint64_t         node_id;                   /* Matter operational node id */
    char             name[ZBC_MREMOTE_NAME_LEN];
    char             vendor[ZBC_MREMOTE_NAME_LEN];
    char             product[ZBC_MREMOTE_NAME_LEN];
    uint16_t         vendor_id;
    uint16_t         product_id;
    uint8_t          flags;                     /* ZBC_MREMOTE_FLAG_* */
    uint8_t          lamp_fabric;               /* our fabric index in the remote's table */
    uint8_t          ep_count;                  /* 1..ZBC_MREMOTE_MAX_EPS */
    uint8_t          reserved_pad;
    zbc_mswitch_ep_t eps[ZBC_MREMOTE_MAX_EPS];
    uint8_t          reserved[8];
} zbc_mremote_t;

esp_err_t mremote_db_init(void);

/* Adds a remote, or refreshes an existing row for `in->node_id` while keeping
 * its id and user-assigned name. */
esp_err_t mremote_db_put(const zbc_mremote_t *in, uint16_t *out_id);
esp_err_t mremote_db_rename(uint16_t id, const char *name);
esp_err_t mremote_db_remove(uint16_t id);
/* Persists ZBC_MREMOTE_FLAG_THREAD on `node_id`'s remote row (no-op if already set). */
void      mremote_db_mark_thread(uint64_t node_id);

bool      mremote_db_get(uint16_t id, zbc_mremote_t *out);
uint16_t  mremote_db_find_by_node(uint64_t node_id);
bool      mremote_db_get_by_node(uint64_t node_id, zbc_mremote_t *out);
size_t    mremote_db_snapshot(zbc_mremote_t *buf, size_t max);
size_t    mremote_db_list_ids(uint16_t *out, size_t max);
size_t    mremote_db_count(void);

esp_err_t mremote_db_erase(void);
bool      mremote_db_blob_ok(const void *blob, size_t len);

#ifdef __cplusplus
}
#endif
