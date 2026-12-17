/* See zb_ota_file.h. A leaf: no ESP-IDF, compiled whole by test/test_zbota.c. */
#include "zb_ota_file.h"

#include <string.h>

/* Field control bits of the OTA header. */
#define FC_SECURITY_VERSION (1u << 0)
#define FC_DESTINATION      (1u << 1)
#define FC_HW_VERSIONS      (1u << 2)

/* Image types from 0xFFC0 are security credentials, configuration and logs,
 * and 0xFFFF is the wildcard; none of them is firmware. */
#define IMAGE_TYPE_FIRST_SPECIAL 0xFFC0u

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

const char *zbc_ota_header_check(const uint8_t *hdr, size_t have, uint32_t file_len, zbc_ota_hdr_t *out)
{
    if (!hdr || !out || have < ZBC_OTA_HDR_MIN) {
        return "too short to be a Zigbee OTA file";
    }
    if (rd32(hdr) != ZBC_OTA_FILE_ID) {
        return "not a Zigbee OTA file (no 0x0BEEF11E header)";
    }
    memset(out, 0, sizeof(*out));
    out->hdr_version   = rd16(hdr + 4);
    out->hdr_length    = rd16(hdr + 6);
    out->hdr_fc        = rd16(hdr + 8);
    out->manuf_code    = rd16(hdr + 10);
    out->image_type    = rd16(hdr + 12);
    out->file_version  = rd32(hdr + 14);
    out->stack_version = rd16(hdr + 18);
    out->total         = rd32(hdr + 52);

    if (out->hdr_version != 0x0100) {
        return "unsupported OTA header version";
    }
    size_t need = ZBC_OTA_HDR_MIN;
    need += (out->hdr_fc & FC_SECURITY_VERSION) ? 1 : 0;
    need += (out->hdr_fc & FC_DESTINATION) ? 8 : 0;
    const size_t hw_at = need;
    need += (out->hdr_fc & FC_HW_VERSIONS) ? 4 : 0;

    if (out->hdr_length < need) {
        return "the OTA header is shorter than its own fields";
    }
    if (out->total < out->hdr_length) {
        return "the OTA header says the file is shorter than the header";
    }
    if (file_len != 0 && out->total != file_len) {
        return "the file is not the length its OTA header says";
    }
    if (out->manuf_code == 0xFFFF) {
        return "the OTA header has no manufacturer code";
    }
    if (out->image_type >= IMAGE_TYPE_FIRST_SPECIAL) {
        return "not a firmware image (special OTA image type)";
    }
    if (have < need) {
        return "too short to be a Zigbee OTA file";
    }
    if (out->hdr_fc & FC_HW_VERSIONS) {
        out->hw_range = true;
        out->hw_min   = rd16(hdr + hw_at);
        out->hw_max   = rd16(hdr + hw_at + 2);
    }

    /* 32 bytes, zero-padded or not terminated at all. Only printable ASCII is
     * kept, so the string can go into JSON and a log line as it is. */
    size_t n = 0;
    for (; n < 32 && hdr[20 + n] != '\0'; n++) {
        const uint8_t c   = hdr[20 + n];
        out->hdr_string[n] = (c >= 0x20 && c < 0x7F) ? (char)c : '.';
    }
    out->hdr_string[n] = '\0';
    return NULL;
}

bool zbc_ota_qni_parse(const uint8_t *p, size_t n, zbc_ota_qni_t *out)
{
    if (!p || !out || n < 9) {
        return false;
    }
    const bool hw = (p[0] & 0x01) != 0;
    if (p[0] & ~0x01u) {
        return false;   /* no other field control bit is defined */
    }
    if (n < (hw ? 11u : 9u)) {
        return false;
    }
    out->manuf_code   = rd16(p + 1);
    out->image_type   = rd16(p + 3);
    out->file_version = rd32(p + 5);
    out->hw_present   = hw;
    out->hw_version   = hw ? rd16(p + 9) : 0;
    return true;
}

const char *zbc_ota_find_header(const uint8_t *buf, size_t have, uint32_t remote_total,
                                uint32_t *base_offset, zbc_ota_hdr_t *out)
{
    if (!buf || !base_offset || !out || have < ZBC_OTA_HDR_MIN) {
        return "too short to be a Zigbee OTA file";
    }
    size_t limit = have - ZBC_OTA_HDR_MIN;
    if (limit > ZBC_OTA_WRAPPER_MAX) {
        limit = ZBC_OTA_WRAPPER_MAX;
    }
    const char *first_err = NULL;
    for (size_t off = 0; off <= limit; off++) {
        if (rd32(buf + off) != ZBC_OTA_FILE_ID) {
            continue;
        }
        /* Skip false magic numbers inside a wrapper (e.g. wrong version). */
        if (off > 0 && rd16(buf + off + 4) != 0x0100) {
            continue;
        }
        zbc_ota_hdr_t hdr;
        const char   *why = zbc_ota_header_check(buf + off, have - off, 0, &hdr);
        if (why) {
            if (!first_err && off == 0) {
                first_err = why;
            }
            continue;
        }
        if (remote_total != 0 && ((uint64_t)off + (uint64_t)hdr.total > (uint64_t)remote_total)) {
            return "the file is shorter than its OTA header says";
        }
        *base_offset = (uint32_t)off;
        *out         = hdr;
        return NULL;
    }
    return first_err ? first_err : "not a Zigbee OTA file (no 0x0BEEF11E header)";
}

const char *zbc_ota_check_expected(const zbc_ota_hdr_t *hdr, const zbc_ota_expect_t *e)
{
    if (e->has_manuf && hdr->manuf_code != e->manuf_code) {
        return "the file is for another manufacturer than the index says";
    }
    if (e->has_type && hdr->image_type != e->image_type) {
        return "the file is for another image type than the index says";
    }
    if (e->has_version && hdr->file_version != e->file_version) {
        return "the file is another version than the index says";
    }
    if (e->has_file_size && hdr->total != e->file_size) {
        return "the image size differs from what the index says";
    }
    return NULL;
}

static bool parse_u32_dec(const char **pp, uint32_t *out)
{
    const char *p = *pp;
    if (*p < '0' || *p > '9') {
        return false;
    }
    uint64_t v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10u + (uint64_t)(*p - '0');
        if (v > UINT32_MAX) {
            return false;
        }
        p++;
    }
    *pp  = p;
    *out = (uint32_t)v;
    return true;
}

bool zbc_ota_parse_content_range(const char *val, uint32_t *start, uint32_t *end, uint32_t *total)
{
    if (!val || !start || !end || !total) {
        return false;
    }
    while (*val == ' ' || *val == '\t') {
        val++;
    }
    /* Case-insensitive "bytes " prefix. */
    static const char PFX[] = "bytes";
    for (size_t i = 0; i < 5; i++) {
        char c = val[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != PFX[i]) {
            return false;
        }
    }
    val += 5;
    if (*val != ' ' && *val != '\t') {
        return false;
    }
    while (*val == ' ' || *val == '\t') {
        val++;
    }
    uint32_t s = 0, e = 0, t = 0;
    if (!parse_u32_dec(&val, &s) || *val != '-') {
        return false;
    }
    val++;
    if (!parse_u32_dec(&val, &e) || *val != '/') {
        return false;
    }
    val++;
    if (!parse_u32_dec(&val, &t)) {
        return false;
    }
    while (*val == ' ' || *val == '\t' || *val == '\r' || *val == '\n') {
        val++;
    }
    if (*val != '\0' || s > e || e >= t) {
        return false;
    }
    *start = s;
    *end   = e;
    *total = t;
    return true;
}

bool zbc_ota_ibr_parse(const uint8_t *p, size_t n, zbc_ota_ibr_t *out)
{
    if (!p || !out || n < 14) {
        return false;
    }
    const uint8_t fc        = p[0];
    if (fc & ~0x03u) {
        return false;
    }
    const bool    has_node  = (fc & 0x01u) != 0;
    const bool    has_delay = (fc & 0x02u) != 0;
    const size_t  need      = 14u + (has_node ? 8u : 0u) + (has_delay ? 2u : 0u);
    if (n < need) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->fc              = fc;
    out->manuf_code      = rd16(p + 1);
    out->image_type      = rd16(p + 3);
    out->file_version    = rd32(p + 5);
    out->file_offset     = rd32(p + 9);
    out->max_data_size   = p[13];
    out->has_node_addr   = has_node;
    out->has_block_delay = has_delay;
    size_t at            = 14u;
    if (has_node) {
        memcpy(out->node_addr, p + at, 8);
        at += 8u;
    }
    if (has_delay) {
        out->block_delay = rd16(p + at);
    }
    return true;
}

bool zbc_ota_uer_parse(const uint8_t *p, size_t n, zbc_ota_uer_t *out)
{
    if (!p || !out || n < 9) {
        return false;
    }
    out->status       = p[0];
    out->manuf_code   = rd16(p + 1);
    out->image_type   = rd16(p + 3);
    out->file_version = rd32(p + 5);
    return true;
}

size_t zbc_ota_build_qni_rsp(uint8_t tsn, uint8_t status, const zbc_ota_hdr_t *hdr, uint8_t *out, size_t cap)
{
    if (!out) {
        return 0;
    }
    if (status == ZBC_OTA_STATUS_SUCCESS) {
        if (!hdr || cap < 16u) {
            return 0;
        }
        out[0] = ZBC_OTA_ZCL_FC_RSP;
        out[1] = tsn;
        out[2] = ZBC_OTA_CMD_QNI_RSP;
        out[3] = ZBC_OTA_STATUS_SUCCESS;
        wr16(out + 4, hdr->manuf_code);
        wr16(out + 6, hdr->image_type);
        wr32(out + 8, hdr->file_version);
        wr32(out + 12, hdr->total);
        return 16u;
    }
    if (cap < 4u) {
        return 0;
    }
    out[0] = ZBC_OTA_ZCL_FC_RSP;
    out[1] = tsn;
    out[2] = ZBC_OTA_CMD_QNI_RSP;
    out[3] = status;
    return 4u;
}

size_t zbc_ota_build_block_rsp_data(uint8_t tsn, const zbc_ota_hdr_t *hdr, uint32_t offset,
                                    const uint8_t *data, uint8_t data_len, uint8_t *out, size_t cap)
{
    if (!out || !hdr || (data_len > 0 && !data) || cap < (size_t)17u + data_len) {
        return 0;
    }
    out[0] = ZBC_OTA_ZCL_FC_RSP;
    out[1] = tsn;
    out[2] = ZBC_OTA_CMD_BLOCK_RSP;
    out[3] = ZBC_OTA_STATUS_SUCCESS;
    wr16(out + 4, hdr->manuf_code);
    wr16(out + 6, hdr->image_type);
    wr32(out + 8, hdr->file_version);
    wr32(out + 12, offset);
    out[16] = data_len;
    if (data_len > 0) {
        memcpy(out + 17, data, data_len);
    }
    return (size_t)17u + data_len;
}

size_t zbc_ota_build_block_rsp_wait(uint8_t tsn, uint32_t current_time, uint32_t request_time,
                                    uint16_t min_block_period, uint8_t *out, size_t cap)
{
    if (!out || cap < 14u) {
        return 0;
    }
    out[0] = ZBC_OTA_ZCL_FC_RSP;
    out[1] = tsn;
    out[2] = ZBC_OTA_CMD_BLOCK_RSP;
    out[3] = ZBC_OTA_STATUS_WAIT_DATA;
    wr32(out + 4, current_time);
    wr32(out + 8, request_time);
    wr16(out + 12, min_block_period);
    return 14u;
}

size_t zbc_ota_build_block_rsp_status(uint8_t tsn, uint8_t status, uint8_t *out, size_t cap)
{
    if (!out || cap < 4u) {
        return 0;
    }
    out[0] = ZBC_OTA_ZCL_FC_RSP;
    out[1] = tsn;
    out[2] = ZBC_OTA_CMD_BLOCK_RSP;
    out[3] = status;
    return 4u;
}

size_t zbc_ota_build_upgrade_end_rsp(uint8_t tsn, const zbc_ota_hdr_t *hdr, uint32_t current_time,
                                     uint32_t upgrade_time, uint8_t *out, size_t cap)
{
    if (!out || !hdr || cap < 19u) {
        return 0;
    }
    out[0] = ZBC_OTA_ZCL_FC_RSP;
    out[1] = tsn;
    out[2] = ZBC_OTA_CMD_UPGRADE_RSP;
    wr16(out + 3, hdr->manuf_code);
    wr16(out + 5, hdr->image_type);
    wr32(out + 7, hdr->file_version);
    wr32(out + 11, current_time);
    wr32(out + 15, upgrade_time);
    return 19u;
}

size_t zbc_ota_build_default_rsp(uint8_t tsn, uint8_t req_cmd_id, uint8_t status, uint8_t *out, size_t cap)
{
    if (!out || cap < 5u) {
        return 0;
    }
    out[0] = ZBC_OTA_ZCL_FC_DEFAULT_RSP;
    out[1] = tsn;
    out[2] = ZBC_OTA_CMD_DEFAULT_RSP;
    out[3] = req_cmd_id;
    out[4] = status;
    return 5u;
}
