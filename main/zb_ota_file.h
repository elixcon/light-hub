/* The Zigbee OTA Upgrade file header, HTTP Content-Range parsing, and ZCL 7
 * Chapter 11 OTA Upgrade command parsers and response frame builders.
 *
 * A leaf: nothing but the C library, so test/test_zbota.c compiles it whole.
 * Everything is parsed and encoded byte by byte, little-endian, with no packed
 * structs - the same code runs on the C6 and on the host.
 *
 * ZCL 7 section 11.4: a file is a header (magic 0x0BEEF11E, at least 56 bytes,
 * longer by whichever optional fields its field control announces) followed by
 * sub-elements, and `total_image_size` in the header is the length of the whole
 * file. The coordinator serves the file byte for byte; what is inside the
 * sub-elements is the device's business. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZBC_OTA_FILE_ID  0x0BEEF11Eu
#define ZBC_OTA_HDR_MIN  56u
/* With every optional field: security credential version (1), upgrade file
 * destination (8), minimum and maximum hardware version (2 + 2). */
#define ZBC_OTA_HDR_MAX  (ZBC_OTA_HDR_MIN + 1u + 8u + 4u)
/* Maximum wrapper prefix searched for the OTA magic (matches web/src/lib/zbota.ts). */
#define ZBC_OTA_WRAPPER_MAX 4096u

/* ZCL OTA Upgrade cluster (0x0019) frame control, command IDs and status codes. */
#define ZBC_OTA_ZCL_FC_RSP         0x19u /* cluster-specific, server->client, disable default rsp */
#define ZBC_OTA_ZCL_FC_DEFAULT_RSP 0x18u /* global, server->client, disable default rsp */

#define ZBC_OTA_CMD_IMAGE_NOTIFY   0x00u
#define ZBC_OTA_CMD_QNI_REQ        0x01u
#define ZBC_OTA_CMD_QNI_RSP        0x02u
#define ZBC_OTA_CMD_BLOCK_REQ      0x03u
#define ZBC_OTA_CMD_PAGE_REQ       0x04u
#define ZBC_OTA_CMD_BLOCK_RSP      0x05u
#define ZBC_OTA_CMD_UPGRADE_END    0x06u
#define ZBC_OTA_CMD_UPGRADE_RSP    0x07u
#define ZBC_OTA_CMD_DEFAULT_RSP    0x0Bu

#define ZBC_OTA_STATUS_SUCCESS     0x00u
#define ZBC_OTA_STATUS_MALFORMED   0x80u
#define ZBC_OTA_STATUS_UNSUP_CMD   0x81u
#define ZBC_OTA_STATUS_ABORT       0x95u
#define ZBC_OTA_STATUS_INVALID_IMG 0x96u
#define ZBC_OTA_STATUS_WAIT_DATA   0x97u
#define ZBC_OTA_STATUS_NO_IMAGE    0x98u

/* 3-byte ZCL header + 14-byte ImageBlockResponse header + 64-byte payload = 81 bytes,
 * fitting inside one unfragmented 82-byte APS ASDU (ZCL 7 §11.13.7.2 permits returning
 * fewer bytes than the client's MaximumDataSize). */
#define ZBC_OTA_MAX_BLOCK_DATA 64u
#define ZBC_OTA_MAX_ASDU       (3u + 14u + ZBC_OTA_MAX_BLOCK_DATA)

typedef struct {
    uint16_t hdr_version;
    uint16_t hdr_length;
    uint16_t hdr_fc;
    uint16_t manuf_code;
    uint16_t image_type;
    uint32_t file_version;
    uint16_t stack_version;
    char     hdr_string[33];   /* printable ASCII only, NUL-terminated */
    uint32_t total;            /* the whole file, header included */
    bool     hw_range;
    uint16_t hw_min;
    uint16_t hw_max;
} zbc_ota_hdr_t;

/* Query Next Image Request (client to server, command 0x01). */
typedef struct {
    uint16_t manuf_code;
    uint16_t image_type;
    uint32_t file_version;
    bool     hw_present;
    uint16_t hw_version;
} zbc_ota_qni_t;

/* Image Block Request (client to server, command 0x03). */
typedef struct {
    uint8_t  fc;
    uint16_t manuf_code;
    uint16_t image_type;
    uint32_t file_version;
    uint32_t file_offset;
    uint8_t  max_data_size;
    bool     has_node_addr;
    uint8_t  node_addr[8];
    bool     has_block_delay;
    uint16_t block_delay;
} zbc_ota_ibr_t;

/* Upgrade End Request (client to server, command 0x06). */
typedef struct {
    uint8_t  status;
    uint16_t manuf_code;
    uint16_t image_type;
    uint32_t file_version;
} zbc_ota_uer_t;

/* Checks the first `have` bytes of a file. NULL when they are a usable header,
 * with `out` filled; otherwise why not. `have` must cover ZBC_OTA_HDR_MIN, and
 * the optional fields the field control announces when there are any.
 * `file_len` is the file's length when known, 0 when not yet. */
const char *zbc_ota_header_check(const uint8_t *hdr, size_t have, uint32_t file_len, zbc_ota_hdr_t *out);

/* Searches the first min(have, ZBC_OTA_WRAPPER_MAX) bytes for a usable OTA file
 * header (stripping vendor wrappers such as IKEA's "NGIS" prefix). `remote_total`
 * is the full underlying file length when known (0 if unknown). NULL on success,
 * filling `*base_offset` and `*out`. */
const char *zbc_ota_find_header(const uint8_t *buf, size_t have, uint32_t remote_total,
                                uint32_t *base_offset, zbc_ota_hdr_t *out);

/* What the zigbee-OTA index says about a file, as far as it was given. */
typedef struct {
    bool     has_manuf;
    uint16_t manuf_code;
    bool     has_type;
    uint16_t image_type;
    bool     has_version;
    uint32_t file_version;
    bool     has_file_size;
    uint32_t file_size;   /* the image's own, from its header: see below */
} zbc_ota_expect_t;

/* NULL when `hdr` is the image the index describes, or what differs. The index's
 * fileSize is the total the header gives, not the length of the download, which
 * is longer by a vendor's wrapper (IKEA's signed files) or by a few bytes behind
 * the image (SalusControls, SDevices). */
const char *zbc_ota_check_expected(const zbc_ota_hdr_t *hdr, const zbc_ota_expect_t *e);

/* Parses an HTTP Content-Range header value ("bytes START-END/TOTAL").
 * Returns true iff syntactically valid with start <= end < total. */
bool zbc_ota_parse_content_range(const char *val, uint32_t *start, uint32_t *end, uint32_t *total);

/* Client-to-server ZCL OTA command payload parsers. */
bool zbc_ota_qni_parse(const uint8_t *p, size_t n, zbc_ota_qni_t *out);
bool zbc_ota_ibr_parse(const uint8_t *p, size_t n, zbc_ota_ibr_t *out);
bool zbc_ota_uer_parse(const uint8_t *p, size_t n, zbc_ota_uer_t *out);

/* Server-to-client ZCL OTA response ASDU builders (including 3-byte ZCL header).
 * Return the number of bytes written to `out`, or 0 on error/insufficient `cap`. */
size_t zbc_ota_build_qni_rsp(uint8_t tsn, uint8_t status, const zbc_ota_hdr_t *hdr, uint8_t *out, size_t cap);
size_t zbc_ota_build_block_rsp_data(uint8_t tsn, const zbc_ota_hdr_t *hdr, uint32_t offset,
                                    const uint8_t *data, uint8_t data_len, uint8_t *out, size_t cap);
size_t zbc_ota_build_block_rsp_wait(uint8_t tsn, uint32_t current_time, uint32_t request_time,
                                    uint16_t min_block_period, uint8_t *out, size_t cap);
size_t zbc_ota_build_block_rsp_status(uint8_t tsn, uint8_t status, uint8_t *out, size_t cap);
size_t zbc_ota_build_upgrade_end_rsp(uint8_t tsn, const zbc_ota_hdr_t *hdr, uint32_t current_time,
                                     uint32_t upgrade_time, uint8_t *out, size_t cap);
size_t zbc_ota_build_default_rsp(uint8_t tsn, uint8_t req_cmd_id, uint8_t status, uint8_t *out, size_t cap);

#ifdef __cplusplus
}
#endif
