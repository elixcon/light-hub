/* Converting another firmware's flash to this project's layout.
 *
 * The way in is the other firmware's own OTA: ESPHome's web_server takes the
 * updater image as it would take any firmware.ota.bin, writes it to its other
 * app slot and boots it there, on trial. So this code runs from an app slot of a
 * partition table it did not write, and has to replace that table, the
 * bootloader and the data partitions without ever writing over itself - and
 * without a serial console, because on a device like a Shelly there is none.
 *
 * The order is chosen so the device stays bootable for as long as possible:
 *
 *   1. copy the updater to the factory address of the new table, and verify it;
 *   2. erase the new data partitions that the old otadata does not overlap;
 *   3. write the bootloader and read it back;          <- a power cut here or
 *   4. write the partition table and read it back;     <- here needs a cable
 *   5. reload the partition list, erase the rest, format NVS and store the
 *      Wi-Fi the person typed in; restart.
 *
 * Until step 3 a power cut boots whatever valid image the old table still
 * points at - this updater, in the worst case. After step 4 the bootloader finds
 * blank otadata and starts the factory app: this updater again, now at home,
 * with no coordinator yet, on the network it was given.
 *
 * Steps 3 and 4 are Espressif's own "unsafe" bootloader and partition table
 * update (examples/system/ota/partitions_ota): the C6 has no recovery bootloader
 * for the ROM to fall back to, so those few seconds cannot be made safe.
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_bootloader_desc.h"
#include "esp_efuse.h"
#include "esp_flash.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "miniz.h"
#include "nvs_flash.h"

#include "convert.h"
#include "wifi_manager.h"

static const char *TAG = "convert";

/* The updater build's own table and bootloader, embedded by main/CMakeLists.txt.
 * The table is byte for byte the coordinator's full table (kept raw so
 * ota_updater_problem() in main/ota.c finds it verbatim). The bootloader is
 * zlib-compressed and inflated via ESP32-C6 ROM miniz when converting. */
extern const uint8_t table_start[]     asm("_binary_partition_table_bin_start");
extern const uint8_t table_end[]       asm("_binary_partition_table_bin_end");
extern const uint8_t boot_zlib_start[] asm("_binary_bootloader_bin_zlib_start");
extern const uint8_t boot_zlib_end[]   asm("_binary_bootloader_bin_zlib_end");

/* >>> host-test region: convert-plan <<< */
#define CV_MAX_PARTS       32
#define CV_MAX_RANGES      8
#define CV_TABLE_OFFSET    0x8000u
#define CV_TABLE_LEN       0xC00u
#define CV_SECTOR          0x1000u
#define CV_TYPE_APP        0x00
#define CV_TYPE_DATA       0x01
#define CV_SUBTYPE_FACTORY 0x00
#define CV_SUBTYPE_OTA_0   0x10
#define CV_SUBTYPE_OTADATA 0x00

typedef struct {
    uint32_t start;
    uint32_t end;   /* exclusive */
} cv_range_t;

typedef struct {
    char     label[17];
    uint8_t  type;
    uint8_t  subtype;
    uint32_t addr;
    uint32_t size;
} cv_part_t;

typedef enum {
    CV_GO = 0,      /* nothing the conversion writes overlaps the running updater */
    CV_MOVE,        /* it does, but the other app slot does not: move there first */
    CV_BLOCKED,
} cv_verdict_t;

typedef struct {
    cv_verdict_t verdict;
    const char  *why;
    cv_range_t   factory_write;                 /* where the updater copy goes */
    cv_range_t   erase_before[CV_MAX_RANGES];   /* new data partitions, before the table switch */
    int          n_before;
    cv_range_t   erase_after[CV_MAX_RANGES];    /* the ones the old otadata overlaps */
    int          n_after;
} cv_plan_t;

static uint32_t cv_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t cv_round_up(uint32_t v)
{
    return (v + CV_SECTOR - 1) & ~(CV_SECTOR - 1);
}

static bool cv_overlap(cv_range_t a, cv_range_t b)
{
    return a.start < a.end && b.start < b.end && a.start < b.end && b.start < a.end;
}

/* The entries of a binary partition table, or -1 when the bytes are not one. The
 * MD5 entry is skipped (the bootloader checked it before starting anything from
 * this table); the table ends at the first erased entry. An entry whose end does
 * not fit in 32 bits makes it no table: every range below is addr + size. */
static int cv_parse_table(const uint8_t *bin, size_t len, cv_part_t *out, int max)
{
    int n = 0;
    for (size_t off = 0; off + 32 <= len; off += 32) {
        const uint8_t *e     = bin + off;
        const uint16_t magic = (uint16_t)(e[0] | e[1] << 8);
        if (magic == 0xFFFF) {
            return n > 0 ? n : -1;
        }
        if (magic == 0xEBEB) {
            continue;
        }
        if (magic != 0x50AA || n >= max) {
            return -1;
        }
        cv_part_t *p = &out[n++];
        p->type      = e[2];
        p->subtype   = e[3];
        p->addr      = cv_rd32(e + 4);
        p->size      = cv_rd32(e + 8);
        if (p->addr > UINT32_MAX - CV_SECTOR || p->size > UINT32_MAX - CV_SECTOR - p->addr) {
            return -1;
        }
        memcpy(p->label, e + 12, 16);
        p->label[16] = '\0';
    }
    return -1;
}

/* What converting would take, from nothing but the two tables, where the
 * updater runs, where it could move to, and how big it is.
 *
 * The rule the whole plan rests on: nothing is ever written or erased over the
 * running image, and the old otadata - which is what a power cut before the
 * table switch boots from - is left alone until the new table is in place. */
static cv_plan_t cv_make_plan(const cv_part_t *nt, int n_new, const cv_part_t *ot, int n_old,
                              cv_range_t running, cv_range_t other_slot, uint32_t updater_len,
                              uint32_t flash_size, bool encrypted)
{
    cv_plan_t plan = { .verdict = CV_BLOCKED };

    if (encrypted) {
        plan.why = "flash encryption is on, and a new bootloader would not carry its keys";
        return plan;
    }
    if (n_old <= 0) {
        plan.why = "there is no readable partition table on the flash";
        return plan;
    }
    if (n_new <= 0) {
        plan.why = "the updater carries no valid partition table";
        return plan;
    }
    if (running.end <= running.start) {
        plan.why = "the updater cannot tell where it is running from";
        return plan;
    }

    const cv_part_t *factory   = NULL;
    uint32_t         table_end = 0;
    for (int i = 0; i < n_new; i++) {
        if (nt[i].type == CV_TYPE_APP && nt[i].subtype == CV_SUBTYPE_FACTORY) {
            factory = &nt[i];
        }
        if (nt[i].addr + nt[i].size > table_end) {
            table_end = nt[i].addr + nt[i].size;
        }
    }
    if (!factory) {
        plan.why = "the new partition table has no place for the updater";
        return plan;
    }
    if (table_end > flash_size) {
        plan.why = "the flash is too small for the new layout";
        return plan;
    }
    if (updater_len == 0 || updater_len > factory->size) {
        plan.why = "the updater does not fit its partition";
        return plan;
    }
    plan.factory_write = (cv_range_t){ factory->addr, factory->addr + cv_round_up(updater_len) };

    /* Unless it is already there. A foreign installer that places an app by the
     * name of a row in its own table can only put the updater in that slot -
     * and on a Shelly Gen4 that slot begins exactly where the new table's
     * factory partition does. Then there is nothing to copy, the running image
     * is not in the way of anything, and what would otherwise be a move (into a
     * slot that may be past the flash size this build knows) is a plain go.
     *
     * The image must fit inside the new factory partition, which is checked
     * above, and be wholly inside the partition it is running from. */
    if (running.start == factory->addr && running.end >= plan.factory_write.end) {
        plan.factory_write = (cv_range_t){ 0, 0 };
    }

    cv_range_t forbidden[CV_MAX_RANGES + 2];
    int        n_forbidden  = 0;
    forbidden[n_forbidden++] = (cv_range_t){ 0, CV_TABLE_OFFSET + CV_SECTOR };   /* bootloader and table */
    forbidden[n_forbidden++] = plan.factory_write;

    for (int i = 0; i < n_new; i++) {
        if (nt[i].type != CV_TYPE_DATA) {
            continue;
        }
        const cv_range_t r = { nt[i].addr, nt[i].addr + cv_round_up(nt[i].size) };
        bool under_otadata = false;
        for (int j = 0; j < n_old; j++) {
            const cv_range_t old = { ot[j].addr, ot[j].addr + ot[j].size };
            if (ot[j].type == CV_TYPE_DATA && ot[j].subtype == CV_SUBTYPE_OTADATA && cv_overlap(r, old)) {
                under_otadata = true;
            }
        }
        if (plan.n_before >= CV_MAX_RANGES || plan.n_after >= CV_MAX_RANGES || n_forbidden >= CV_MAX_RANGES + 2) {
            plan.why = "the new partition table has too many data partitions";
            return plan;
        }
        if (under_otadata) {
            plan.erase_after[plan.n_after++] = r;
        } else {
            plan.erase_before[plan.n_before++] = r;
        }
        forbidden[n_forbidden++] = r;
    }

    bool running_clear = true;
    bool other_clear   = other_slot.end > other_slot.start && other_slot.end - other_slot.start >= updater_len;
    for (int i = 0; i < n_forbidden; i++) {
        if (cv_overlap(running, forbidden[i])) {
            running_clear = false;
        }
        if (cv_overlap(other_slot, forbidden[i])) {
            other_clear = false;
        }
    }
    if (running_clear) {
        plan.verdict = CV_GO;
        plan.why     = NULL;
    } else if (other_clear) {
        plan.verdict = CV_MOVE;
        plan.why     = "the updater is running where the new layout needs to write, so it moves to the other app slot first";
    } else {
        plan.why = "the updater is running where the new layout needs to write, and there is no other app slot clear of it";
    }
    return plan;
}

typedef struct {
    bool     ok;
    uint32_t old_app_addr;
    uint32_t old_app_size;
    uint32_t new_app_addr;
    uint32_t new_app_size;
    uint32_t new_upd_addr;
    uint32_t new_upd_size;
} cv_relayout_t;

/* Whether the table on the flash is this project's own older one, and how `app`
 * changes between them. Covers every older layout this project has shipped:
 *
 *  - a `zb_ota` partition (type 0x40, 512 KiB or 32 KiB) cut from behind `app`;
 *  - a larger `updater` partition (e.g. 1 MiB -> 704 KiB), moving `app` earlier;
 *  - or both at once.
 *
 * Every data partition keeps its exact label, type, subtype, offset and size,
 * and `updater` stays at the same offset (0x20000) and only shrinks or stays
 * the same size. `app` starts right behind `updater` in both tables, reaches
 * the same end of flash (taking any removed `zb_ota`), and strictly grows.
 * Anything else is not ours to rewrite this way. */
static cv_relayout_t cv_relayout_plan(const cv_part_t *nt, int n_new, const cv_part_t *ot, int n_old)
{
    cv_relayout_t r = { 0 };
    if (n_new <= 0 || n_old <= 0 || (n_old != n_new && n_old != n_new + 1)) {
        return r;
    }

    const cv_part_t *zb_ota = NULL;
    if (n_old == n_new + 1) {
        for (int i = 0; i < n_old; i++) {
            if (strcmp(ot[i].label, "zb_ota") == 0 && ot[i].type == 0x40 && ot[i].subtype == 0x00) {
                if (zb_ota) {
                    return r;
                }
                zb_ota = &ot[i];
            }
        }
        if (!zb_ota || zb_ota->size == 0) {
            return r;
        }
    }

    const cv_part_t *old_upd = NULL, *new_upd = NULL;
    const cv_part_t *old_app = NULL, *new_app = NULL;
    uint32_t         used = 0;   /* bitmask of matched ot[] rows (n_old <= CV_MAX_PARTS = 32) */
    if (n_old > CV_MAX_PARTS) {
        return r;
    }

    for (int j = 0; j < n_new; j++) {
        const cv_part_t *match = NULL;
        int              mi    = -1;
        for (int i = 0; i < n_old; i++) {
            if (&ot[i] != zb_ota && !(used & (1u << i)) && strcmp(ot[i].label, nt[j].label) == 0) {
                match = &ot[i];
                mi    = i;
                break;
            }
        }
        if (!match || match->type != nt[j].type || match->subtype != nt[j].subtype) {
            return r;
        }
        used |= (1u << mi);

        const bool is_upd = nt[j].type == CV_TYPE_APP && nt[j].subtype == CV_SUBTYPE_FACTORY &&
                            strcmp(nt[j].label, "updater") == 0;
        const bool is_app = nt[j].type == CV_TYPE_APP && nt[j].subtype == CV_SUBTYPE_OTA_0 &&
                            strcmp(nt[j].label, "app") == 0;
        if (is_upd) {
            if (new_upd || match->addr != nt[j].addr || nt[j].size == 0 || nt[j].size > match->size) {
                return r;
            }
            old_upd = match;
            new_upd = &nt[j];
        } else if (is_app) {
            if (new_app) {
                return r;
            }
            old_app = match;
            new_app = &nt[j];
        } else {
            if (match->addr != nt[j].addr || match->size != nt[j].size) {
                return r;
            }
        }
    }

    if (!old_upd || !new_upd || !old_app || !new_app) {
        return r;
    }
    if (old_app->addr != old_upd->addr + old_upd->size || new_app->addr != new_upd->addr + new_upd->size) {
        return r;
    }
    if (zb_ota && zb_ota->addr != old_app->addr + old_app->size) {
        return r;
    }
    const uint32_t old_end = old_app->addr + old_app->size + (zb_ota ? zb_ota->size : 0);
    const uint32_t new_end = new_app->addr + new_app->size;
    if (new_end != old_end || new_app->size <= old_app->size || new_app->addr > old_app->addr) {
        return r;
    }
    if (((old_app->addr - new_app->addr) & (CV_SECTOR - 1)) != 0) {
        return r;
    }

    r.ok           = true;
    r.old_app_addr = old_app->addr;
    r.old_app_size = old_app->size;
    r.new_app_addr = new_app->addr;
    r.new_app_size = new_app->size;
    r.new_upd_addr = new_upd->addr;
    r.new_upd_size = new_upd->size;
    return r;
}

static inline bool cv_is_older_table(const cv_part_t *nt, int n_new, const cv_part_t *ot, int n_old)
{
    return cv_relayout_plan(nt, n_new, ot, n_old).ok;
}
/* >>> end host-test region: convert-plan <<< */

_Static_assert(CONFIG_PARTITION_TABLE_OFFSET == CV_TABLE_OFFSET, "convert-plan assumes the table at 0x8000");

typedef enum {
    PH_IDLE = 0,
    PH_MOVING,
    PH_MOVED,
    PH_UPDATER,
    PH_DATA,
    PH_BOOTLOADER,
    PH_TABLE,
    PH_SETTINGS,
    PH_DONE,
    PH_FAILED,
} phase_t;

static const char *const PHASE_NAMES[] = {
    "idle", "moving", "moved", "updater", "data", "bootloader", "table", "settings", "done", "failed",
};

static bool                   s_foreign;
static cv_part_t              s_new[CV_MAX_PARTS];
static cv_part_t              s_old[CV_MAX_PARTS];
static int                    s_n_new;
static int                    s_n_old;
static const esp_partition_t *s_running;
static const esp_partition_t *s_other;
static uint32_t               s_updater_len;
static uint32_t               s_flash_size;
static cv_plan_t              s_plan;
static volatile phase_t       s_phase;
static const char            *s_error;
static char                   s_ssid[33];
static char                   s_pass[65];
static char                   s_boot_idf[33];
static char                   s_running_label[17];   /* kept: the partition list is freed in step 5 */
static uint32_t               s_running_addr;
static bool                   s_table_lost;

static cv_range_t range_of(const esp_partition_t *p)
{
    return p ? (cv_range_t){ p->address, p->address + p->size } : (cv_range_t){ 0, 0 };
}

static bool write_verified(uint32_t addr, const uint8_t *data, size_t len);

/* Verifies that a raw flash range holds a valid non-updater application image. */
static bool verify_non_updater_app(uint32_t addr, uint32_t size, uint32_t *out_len)
{
    const esp_partition_pos_t pos = { .offset = addr, .size = size };
    esp_image_metadata_t      meta;
    if (esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta) != ESP_OK || meta.image_len == 0) {
        return false;
    }
    esp_app_desc_t desc;
    if (esp_flash_read(esp_flash_default_chip, &desc, addr + 32u, sizeof(desc)) != ESP_OK ||
        desc.magic_word != ESP_APP_DESC_MAGIC_WORD ||
        strncmp(desc.project_name, esp_app_get_description()->project_name, sizeof(desc.project_name)) == 0) {
        return false;
    }
    if (out_len) {
        *out_len = meta.image_len;
    }
    return true;
}

/* Copies `len` bytes downward from `src` to `dst` (`dst < src`) in chunks no
 * larger than `src - dst`, so each erased block lies strictly below all unread
 * source bytes. Yields briefly after each chunk to keep the task WDT happy. */
static bool relocate_app_downward(uint32_t src, uint32_t dst, uint32_t len, uint32_t dst_part_size)
{
    const uint32_t delta       = src - dst;
    const uint32_t erase_chunk = delta < 0x10000u ? delta : 0x10000u;
    uint8_t       *buf         = malloc(CV_SECTOR);
    if (!buf) {
        return false;
    }
    bool ok = true;
    for (uint32_t off = 0; ok && off < len; off += erase_chunk) {
        uint32_t span = len - off;
        if (span > erase_chunk) {
            span = erase_chunk;
        }
        const uint32_t esize = cv_round_up(span);
        ok = esp_flash_erase_region(esp_flash_default_chip, dst + off, esize) == ESP_OK;
        for (uint32_t i = 0; ok && i < span; i += CV_SECTOR) {
            uint32_t n = span - i < CV_SECTOR ? span - i : CV_SECTOR;
            ok = esp_flash_read(esp_flash_default_chip, buf, src + off + i, n) == ESP_OK &&
                 esp_flash_write(esp_flash_default_chip, buf, dst + off + i, n) == ESP_OK;
        }
        vTaskDelay(1);
    }
    free(buf);
    if (!ok) {
        return false;
    }
    uint32_t new_len = 0;
    return verify_non_updater_app(dst, dst_part_size, &new_len) && new_len == len;
}

/* This project's own older table: bring it up to date, relocating a valid `app`
 * downward in-place when `updater` shrank and moved `app` earlier, then write
 * the new table at 0x8000 and restart onto it. See cv_relayout_plan.
 *
 * Returns only when the table was not rewritten; returns false when neither
 * table could be written (next restart would find no table, so stay here). */
static bool relayout_older_table(const cv_relayout_t *rel, size_t embedded_len,
                                 const uint8_t *old_table, size_t old_len)
{
    if (rel->new_app_addr < rel->old_app_addr) {
        const esp_partition_t *run = esp_ota_get_running_partition();
        esp_image_metadata_t   upd_meta;
        if (!run || run->address != rel->new_upd_addr) {
            ESP_LOGE(TAG, "Relayout refused: updater not running at 0x%06" PRIx32, rel->new_upd_addr);
            return true;
        }
        const esp_partition_pos_t upd_pos = { .offset = run->address, .size = run->size };
        if (esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &upd_pos, &upd_meta) != ESP_OK ||
            upd_meta.image_len == 0 || cv_round_up(upd_meta.image_len) > rel->new_upd_size) {
            ESP_LOGE(TAG, "Relayout refused: running updater does not fit 0x%" PRIx32, rel->new_upd_size);
            return true;
        }

        uint32_t app_len = 0;
        if (verify_non_updater_app(rel->old_app_addr, rel->old_app_size, &app_len) && app_len <= rel->new_app_size) {
            ESP_LOGW(TAG, "Relocating app (%" PRIu32 " bytes) from 0x%06" PRIx32 " to 0x%06" PRIx32,
                     app_len, rel->old_app_addr, rel->new_app_addr);
            if (!relocate_app_downward(rel->old_app_addr, rel->new_app_addr, app_len, rel->new_app_size)) {
                ESP_LOGE(TAG, "App relocation failed");
                esp_flash_erase_region(esp_flash_default_chip, rel->new_app_addr, CV_SECTOR);
                if (verify_non_updater_app(rel->old_app_addr, rel->old_app_size, NULL)) {
                    return true;   /* old app survived; keep old table */
                }
                /* Old app was already overwritten past delta; continue to write
                 * the new table so the updater stays reachable for a clean upload. */
            }
        } else {
            /* No valid app at the old offset: clear the first sector at the new
             * offset so stale bytes cannot look like an app header. */
            esp_flash_erase_region(esp_flash_default_chip, rel->new_app_addr, CV_SECTOR);
        }
    }

    ESP_LOGW(TAG, "This project's older partition layout; writing the new table");
    for (int attempt = 0; attempt < 3; attempt++) {
        if (write_verified(CV_TABLE_OFFSET, table_start, embedded_len)) {
            ESP_LOGW(TAG, "Partition table updated; restarting onto it");
            vTaskDelay(pdMS_TO_TICKS(100));
            esp_restart();
        }
        ESP_LOGE(TAG, "Writing the partition table failed (attempt %d)", attempt + 1);
    }
    /* Whatever is at 0x8000 now, the partition list in RAM is still the old
     * one, and it is the only thing left to run on. Put the old table back, so
     * that a restart finds it. */
    for (int attempt = 0; attempt < 3; attempt++) {
        if (write_verified(CV_TABLE_OFFSET, old_table, old_len)) {
            ESP_LOGE(TAG, "Could not write the new partition table; the old one is back in place");
            return true;
        }
    }
    ESP_LOGE(TAG, "Could not write any partition table; staying here, as the next boot may need a cable");
    return false;
}

void convert_init(void)
{
    static uint8_t flash_table[CV_TABLE_LEN];
    const size_t   embedded_len = (size_t)(table_end - table_start);

    s_n_new = cv_parse_table(table_start, embedded_len, s_new, CV_MAX_PARTS);
    const bool read_ok =
        esp_flash_read(esp_flash_default_chip, flash_table, CV_TABLE_OFFSET, sizeof(flash_table)) == ESP_OK;
    s_n_old   = read_ok ? cv_parse_table(flash_table, sizeof(flash_table), s_old, CV_MAX_PARTS) : -1;
    s_foreign = !(read_ok && embedded_len <= sizeof(flash_table) &&
                  memcmp(flash_table, table_start, embedded_len) == 0);
    if (!s_foreign) {
        return;
    }
    const cv_relayout_t rel = cv_relayout_plan(s_new, s_n_new, s_old, s_n_old);
    if (rel.ok) {
        s_table_lost = !relayout_older_table(&rel, embedded_len, flash_table, sizeof(flash_table));
        s_foreign    = false;
        return;
    }

    s_running = esp_ota_get_running_partition();
    s_other   = esp_ota_get_next_update_partition(NULL);
    if (s_other == s_running) {
        s_other = NULL;
    }
    if (s_running) {
        strlcpy(s_running_label, s_running->label, sizeof(s_running_label));
        s_running_addr = s_running->address;
        const esp_partition_pos_t pos = { .offset = s_running->address, .size = s_running->size };
        esp_image_metadata_t      meta;
        if (esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta) == ESP_OK) {
            s_updater_len = meta.image_len;
        }
    }
    esp_flash_get_size(esp_flash_default_chip, &s_flash_size);

    esp_bootloader_desc_t desc;
    if (esp_ota_get_bootloader_description(NULL, &desc) == ESP_OK) {
        strlcpy(s_boot_idf, desc.idf_ver, sizeof(s_boot_idf));
    }

    s_plan = cv_make_plan(s_new, s_n_new, s_old, s_n_old, range_of(s_running), range_of(s_other),
                          s_updater_len, s_flash_size, esp_efuse_is_flash_encryption_enabled());

    ESP_LOGW(TAG, "Another firmware's partition layout: running from '%s' at 0x%06" PRIx32 ", %" PRIu32
                  " MB flash, verdict %d%s%s",
             s_running ? s_running->label : "?", s_running ? s_running->address : 0, s_flash_size >> 20,
             s_plan.verdict, s_plan.why ? ": " : "", s_plan.why ? s_plan.why : "");
    for (int i = 0; i < s_n_old; i++) {
        ESP_LOGI(TAG, "  %-16s type %02x/%02x at 0x%06" PRIx32 ", 0x%06" PRIx32 " bytes", s_old[i].label,
                 s_old[i].type, s_old[i].subtype, s_old[i].addr, s_old[i].size);
    }
}

bool convert_needed(void)
{
    return s_foreign;
}

bool convert_table_lost(void)
{
    return s_table_lost;
}

bool convert_busy(void)
{
    return s_phase != PH_IDLE && s_phase != PH_FAILED;
}

/* ------------------------------------------------------------ flash writing */

static void fail(const char *why)
{
    ESP_LOGE(TAG, "Conversion failed: %s", why);
    s_error = why;
    s_phase = PH_FAILED;
}

/* Erases, writes and reads back. The data is copied into RAM first: it comes
 * from this image's rodata, which is mapped from flash, and nothing mapped from
 * flash can be read while the flash is being written. */
static bool write_verified(uint32_t addr, const uint8_t *data, size_t len)
{
    uint8_t *copy = malloc(len);
    uint8_t *back = malloc(CV_SECTOR);
    bool     ok   = copy && back;
    if (ok) {
        memcpy(copy, data, len);
        ok = esp_flash_erase_region(esp_flash_default_chip, addr, cv_round_up((uint32_t)len)) == ESP_OK &&
             esp_flash_write(esp_flash_default_chip, copy, addr, (uint32_t)len) == ESP_OK;
    }
    for (size_t off = 0; ok && off < len; off += CV_SECTOR) {
        size_t n = len - off < CV_SECTOR ? len - off : CV_SECTOR;
        ok       = esp_flash_read(esp_flash_default_chip, back, addr + off, (uint32_t)n) == ESP_OK &&
             memcmp(back, copy + off, n) == 0;
    }
    free(copy);
    free(back);
    return ok;
}

static bool flash_equals(uint32_t addr, const uint8_t *data, size_t len)
{
    uint8_t *back = malloc(CV_SECTOR);
    bool     same = back != NULL;
    for (size_t off = 0; same && off < len; off += CV_SECTOR) {
        size_t n = len - off < CV_SECTOR ? len - off : CV_SECTOR;
        same     = esp_flash_read(esp_flash_default_chip, back, addr + off, (uint32_t)n) == ESP_OK &&
               memcmp(back, data + off, n) == 0;
    }
    free(back);
    return same;
}

/* The running image, copied to `to` and verified there as an image. */
static bool copy_self(uint32_t to, uint32_t part_size)
{
    uint8_t *buf = malloc(CV_SECTOR);
    bool     ok  = buf && esp_flash_erase_region(esp_flash_default_chip, to, cv_round_up(s_updater_len)) == ESP_OK;
    for (uint32_t off = 0; ok && off < s_updater_len; off += CV_SECTOR) {
        uint32_t n = s_updater_len - off < CV_SECTOR ? s_updater_len - off : CV_SECTOR;
        ok         = esp_partition_read(s_running, off, buf, n) == ESP_OK &&
             esp_flash_write(esp_flash_default_chip, buf, to + off, n) == ESP_OK;
    }
    free(buf);
    if (!ok) {
        return false;
    }
    const esp_partition_pos_t pos = { .offset = to, .size = part_size };
    esp_image_metadata_t      meta;
    return esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta) == ESP_OK;
}

/* Through the ordinary OTA calls, so the old bootloader boots the copy. */
static bool move_to_other_slot(void)
{
    esp_ota_handle_t h;
    uint8_t         *buf = malloc(CV_SECTOR);
    bool             ok  = buf && esp_ota_begin(s_other, OTA_WITH_SEQUENTIAL_WRITES, &h) == ESP_OK;
    bool             begun = ok;
    for (uint32_t off = 0; ok && off < s_updater_len; off += CV_SECTOR) {
        uint32_t n = s_updater_len - off < CV_SECTOR ? s_updater_len - off : CV_SECTOR;
        ok         = esp_partition_read(s_running, off, buf, n) == ESP_OK && esp_ota_write(h, buf, n) == ESP_OK;
    }
    free(buf);
    if (begun && !ok) {
        esp_ota_abort(h);
    }
    return ok && esp_ota_end(h) == ESP_OK && esp_ota_set_boot_partition(s_other) == ESP_OK;
}

static uint8_t *unpack_bootloader(size_t *out_len)
{
    const size_t        cap = CONFIG_PARTITION_TABLE_OFFSET - CONFIG_BOOTLOADER_OFFSET_IN_FLASH;
    tinfl_decompressor *dec = calloc(1, sizeof(*dec));
    uint8_t            *buf = malloc(cap);
    if (!dec || !buf) {
        free(dec);
        free(buf);
        return NULL;
    }
    tinfl_init(dec);
    size_t       in_sz  = (size_t)(boot_zlib_end - boot_zlib_start);
    size_t       out_sz = cap;
    tinfl_status st     = tinfl_decompress(dec, boot_zlib_start, &in_sz, buf, buf, &out_sz,
                                           TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF |
                                               TINFL_FLAG_COMPUTE_ADLER32);
    free(dec);
    if (st != TINFL_STATUS_DONE || out_sz == 0 || out_sz > cap || buf[0] != ESP_IMAGE_HEADER_MAGIC) {
        free(buf);
        return NULL;
    }
    *out_len = out_sz;
    return buf;
}

static void convert_task(void *arg)
{
    (void)arg;

    /* From here on the old firmware is not coming back: a rollback would land on
     * a half-converted flash, and esp_ota_begin() refuses to start while the
     * running image is still on trial. */
    esp_ota_mark_app_valid_cancel_rollback();

    if (s_plan.verdict == CV_MOVE) {
        s_phase = PH_MOVING;
        ESP_LOGW(TAG, "Moving the updater to '%s' before converting", s_other->label);
        if (!move_to_other_slot()) {
            fail("could not move the updater to the other app slot");
            vTaskDelete(NULL);
            return;
        }
        s_phase = PH_MOVED;
        vTaskDelay(pdMS_TO_TICKS(3000));
        esp_restart();
    }

    /* Nothing in the updater touches NVS again before step 5, and its partition
     * may be about to be erased from under the library. */
    nvs_flash_deinit();

    const cv_part_t *factory = NULL;
    for (int i = 0; i < s_n_new; i++) {
        if (s_new[i].type == CV_TYPE_APP && s_new[i].subtype == CV_SUBTYPE_FACTORY) {
            factory = &s_new[i];
        }
    }

    s_phase = PH_UPDATER;
    if (s_plan.factory_write.end <= s_plan.factory_write.start) {
        ESP_LOGW(TAG, "1/5 The updater is already at 0x%06" PRIx32, factory->addr);
    } else {
        ESP_LOGW(TAG, "1/5 Copying the updater to 0x%06" PRIx32, factory->addr);
        if (!copy_self(factory->addr, factory->size)) {
            fail("could not copy the updater to its new address");
            goto out;
        }
    }

    s_phase = PH_DATA;
    ESP_LOGW(TAG, "2/5 Erasing %d data partition(s)", s_plan.n_before);
    for (int i = 0; i < s_plan.n_before; i++) {
        if (esp_flash_erase_region(esp_flash_default_chip, s_plan.erase_before[i].start,
                                   s_plan.erase_before[i].end - s_plan.erase_before[i].start) != ESP_OK) {
            fail("could not erase the new data partitions");
            goto out;
        }
    }

    s_phase = PH_BOOTLOADER;
    size_t   boot_len = 0;
    uint8_t *boot_buf = unpack_bootloader(&boot_len);
    if (!boot_buf) {
        fail("could not unpack the embedded bootloader");
        goto out;
    }
    if (flash_equals(CONFIG_BOOTLOADER_OFFSET_IN_FLASH, boot_buf, boot_len)) {
        ESP_LOGW(TAG, "3/5 The bootloader is already this one");
    } else {
        ESP_LOGW(TAG, "3/5 Writing the bootloader (%u bytes) - do not cut the power", (unsigned)boot_len);
        if (!write_verified(CONFIG_BOOTLOADER_OFFSET_IN_FLASH, boot_buf, boot_len)) {
            free(boot_buf);
            fail("the bootloader did not read back as written - the device may not start again");
            goto out;
        }
    }
    free(boot_buf);

    s_phase = PH_TABLE;
    ESP_LOGW(TAG, "4/5 Writing the partition table - do not cut the power");
    if (!write_verified(CV_TABLE_OFFSET, table_start, (size_t)(table_end - table_start))) {
        fail("the partition table did not read back as written - the device may not start again");
        goto out;
    }

    s_phase = PH_SETTINGS;
    ESP_LOGW(TAG, "5/5 The new layout is in place; preparing its data partitions");
    /* Every esp_partition_t pointer handed out so far describes the old table;
     * nothing may use one after this, and unloading frees them while the status
     * route may still be asked about s_running. */
    const cv_range_t running = range_of(s_running);
    s_running = NULL;
    s_other   = NULL;
    esp_partition_unload_all();
    /* Whatever the old layout kept where the new app partition begins is not a
     * coordinator: another firmware, or the updater's own image if it ran from
     * there. Either would verify and be started in place of the updater. The
     * one case where that sector is the running image is the second, which the
     * updater recognises by its own project name. */
    for (int i = 0; i < s_n_new; i++) {
        if (s_new[i].type == CV_TYPE_APP && s_new[i].subtype == CV_SUBTYPE_OTA_0) {
            const cv_range_t head = { s_new[i].addr, s_new[i].addr + CV_SECTOR };
            if (!cv_overlap(head, running)) {
                esp_flash_erase_region(esp_flash_default_chip, head.start, CV_SECTOR);
            }
        }
    }
    for (int i = 0; i < s_plan.n_after; i++) {
        /* Too late to stop for: the table is written. A partition left
         * unerased only fails to mount, and the updater formats an NVS that
         * will not mount on a flash with no coordinator. */
        if (esp_flash_erase_region(esp_flash_default_chip, s_plan.erase_after[i].start,
                                   s_plan.erase_after[i].end - s_plan.erase_after[i].start) != ESP_OK) {
            ESP_LOGE(TAG, "Could not erase 0x%06" PRIx32 "-0x%06" PRIx32, s_plan.erase_after[i].start,
                     s_plan.erase_after[i].end);
        }
    }
    if (nvs_flash_init() == ESP_OK && s_ssid[0]) {
        if (wifi_manager_set_credentials(s_ssid, s_pass) == ESP_OK) {
            ESP_LOGI(TAG, "Stored the Wi-Fi network \"%s\"", s_ssid);
        } else {
            ESP_LOGE(TAG, "Could not store the Wi-Fi network; the device opens its setup hotspot");
        }
    }

    s_phase = PH_DONE;
    ESP_LOGW(TAG, "Converted. Restarting into the updater");
    vTaskDelay(pdMS_TO_TICKS(3000));
    esp_restart();

out:
    vTaskDelete(NULL);
}

esp_err_t convert_start(const char *ssid, const char *password)
{
    if (!s_foreign || s_plan.verdict == CV_BLOCKED || convert_busy()) {
        return ESP_ERR_INVALID_STATE;
    }
    strlcpy(s_ssid, ssid ? ssid : "", sizeof(s_ssid));
    strlcpy(s_pass, password ? password : "", sizeof(s_pass));
    s_error = NULL;
    s_phase = s_plan.verdict == CV_MOVE ? PH_MOVING : PH_UPDATER;
    if (xTaskCreate(convert_task, "convert", 6144, NULL, 5, NULL) != pdPASS) {
        s_phase = PH_IDLE;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ status */

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} jbuf_t;

static void jb(jbuf_t *b, const char *fmt, ...)
{
    if (b->len + 1 >= b->cap) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->buf + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        b->len += (size_t)n;
        if (b->len >= b->cap) {
            b->len = b->cap - 1;
        }
    }
}

/* Labels and messages are ours or come from a partition table; either way
 * nothing in them needs escaping, so anything that would is replaced. */
static const char *safe(const char *in, char *out, size_t cap)
{
    size_t i = 0;
    for (; in && in[i] && i + 1 < cap; i++) {
        const char c = in[i];
        out[i]       = (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') ? c : '?';
    }
    out[i] = '\0';
    return out;
}

void convert_status_json(char *buf, size_t cap)
{
    static const char *const VERDICTS[] = { "go", "move", "blocked" };
    jbuf_t b = { .buf = buf, .cap = cap, .len = 0 };
    char   s1[96], s2[200];
    buf[0] = '\0';

    jb(&b, "{\"needed\":%s", s_foreign ? "true" : "false");
    if (!s_foreign) {
        jb(&b, "}");
        return;
    }
    jb(&b, ",\"verdict\":\"%s\",\"why\":", VERDICTS[s_plan.verdict]);
    if (s_plan.why) {
        jb(&b, "\"%s\"", safe(s_plan.why, s2, sizeof(s2)));
    } else {
        jb(&b, "null");
    }
    jb(&b, ",\"flash_mb\":%" PRIu32 ",\"running\":\"%s\",\"running_address\":%" PRIu32
           ",\"updater_bytes\":%" PRIu32 ",\"bootloader_idf\":\"%s\",\"partitions\":[",
       s_flash_size >> 20, safe(s_running_label[0] ? s_running_label : "?", s1, sizeof(s1)),
       s_running_addr, s_updater_len, safe(s_boot_idf, s2, 33));
    for (int i = 0; i < s_n_old; i++) {
        jb(&b, "%s{\"label\":\"%s\",\"type\":%u,\"subtype\":%u,\"address\":%" PRIu32 ",\"size\":%" PRIu32 "}",
           i ? "," : "", safe(s_old[i].label, s1, sizeof(s1)), s_old[i].type, s_old[i].subtype, s_old[i].addr,
           s_old[i].size);
    }
    jb(&b, "],\"phase\":\"%s\",\"error\":", PHASE_NAMES[s_phase]);
    if (s_error) {
        jb(&b, "\"%s\"}", safe(s_error, s2, sizeof(s2)));
    } else {
        jb(&b, "null}");
    }
}
