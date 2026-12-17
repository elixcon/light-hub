/* Matter OTA Software Update image header parser (Matter Core Spec §11.20.2.2)
 * and CSA Distributed Compliance Ledger (DCL) candidate eligibility helpers.
 *
 * A leaf: nothing but the C library, so test/test_thread_ota.c compiles it whole.
 * Everything is parsed byte by byte, little-endian, with no packed structs and
 * no heap allocation - the same code runs on the ESP32-C6 and on the host.
 *
 * A Matter .ota file starts with a 16-byte fixed prefix:
 *   0..3   FileIdentifier (uint32 LE) == 0x1BEEF11E
 *   4..11  TotalSize      (uint64 LE) == total length of the entire .ota file
 *   12..15 HeaderSize     (uint32 LE) == length of the TLV header (<= 1024 B)
 * followed immediately by `HeaderSize` bytes of an anonymous Matter TLV structure
 * (tags 0..9) and then `PayloadSize` bytes of vendor firmware payload. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZBC_MOTA_FILE_ID         0x1BEEF11Eu
#define ZBC_MOTA_FIXED_LEN       16u
#define ZBC_MOTA_TLV_MAX         1024u
#define ZBC_MOTA_HDR_MAX         (ZBC_MOTA_FIXED_LEN + ZBC_MOTA_TLV_MAX)
#define ZBC_MOTA_VER_STR_MAX     64u
#define ZBC_MOTA_NOTES_URL_MAX   256u
#define ZBC_MOTA_DIGEST_MAX      64u
#define ZBC_MOTA_URL_MAX         512u

typedef struct {
    uint16_t vendor_id;
    uint16_t product_id;
    uint32_t sw_version;
    char     sw_version_str[ZBC_MOTA_VER_STR_MAX + 1u];
    uint32_t hdr_size;          /* 16 + TLV header size */
    uint32_t payload_size;
    uint32_t total_size;        /* hdr_size + payload_size */
    bool     has_min_applicable;
    uint32_t min_applicable;
    bool     has_max_applicable;
    uint32_t max_applicable;
    char     release_notes_url[ZBC_MOTA_NOTES_URL_MAX + 1u];
    uint8_t  digest_type;       /* OTAImageDigestType (1..12) */
    uint8_t  digest_len;
    uint8_t  digest[ZBC_MOTA_DIGEST_MAX];
} zbc_mota_hdr_t;

/* Parses and validates a Matter .ota file header from the first `have` bytes.
 * `remote_total` is the full file size when known (0 when unknown, e.g. stream
 * header-only validation). Returns NULL on success with `*out` filled, or a
 * human-readable error message. */
const char *zbc_mota_header_parse(const uint8_t *buf, size_t have, uint32_t remote_total, zbc_mota_hdr_t *out);

/* Expected metadata from CSA DCL and/or the target device. */
typedef struct {
    bool     has_vendor;
    uint16_t vendor_id;
    bool     has_product;
    uint16_t product_id;
    bool     has_version;
    uint32_t sw_version;
    bool     has_file_size;
    uint32_t file_size;
    bool     has_current_version;
    uint32_t current_version;
} zbc_mota_expect_t;

/* Validates a parsed Matter .ota header against expected DCL/device metadata.
 * Returns NULL when compatible, or a human-readable reason. */
const char *zbc_mota_check_expected(const zbc_mota_hdr_t *hdr, const zbc_mota_expect_t *exp);

/* One candidate modelVersion record decoded from CSA MainNet DCL. */
typedef struct {
    uint16_t vendor_id;
    uint16_t product_id;
    uint32_t sw_version;
    char     sw_version_str[ZBC_MOTA_VER_STR_MAX + 1u];
    bool     valid;
    bool     has_min_applicable;
    uint32_t min_applicable;
    bool     has_max_applicable;
    uint32_t max_applicable;
    uint32_t file_size;
    char     ota_url[ZBC_MOTA_URL_MAX];
    char     release_notes_url[ZBC_MOTA_NOTES_URL_MAX + 1u];
} zbc_mota_dcl_ver_t;

/* True iff a CSA DCL modelVersion entry is a valid upgrade for `(vid, pid, current_ver)`. */
bool zbc_mota_dcl_applies(const zbc_mota_dcl_ver_t *cand, uint16_t vid, uint16_t pid, uint32_t current_ver);

/* Filters `versions[0..count)` to entries strictly greater than `current_ver` and
 * sorts them in descending order in place. Returns the number of kept entries. */
size_t zbc_mota_dcl_sort_candidates(uint32_t *versions, size_t count, uint32_t current_ver);

/* Parses a non-negative decimal integer string (e.g. Cosmos/Protobuf-JSON
 * uint64 `otaFileSize`) into a uint32_t. Rejects empty, non-digit, or overflow. */
bool zbc_mota_parse_u32_str(const char *s, uint32_t *out);

#ifdef __cplusplus
}
#endif
