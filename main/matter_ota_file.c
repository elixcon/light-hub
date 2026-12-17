/* See matter_ota_file.h. A leaf: no ESP-IDF, compiled whole by test/test_thread_ota.c. */
#include "matter_ota_file.h"

#include <string.h>

/* Matter TLV control byte fields (Matter Core Spec §A.7). */
#define TLV_TAG_MASK       0xE0u
#define TLV_TAG_ANON       0x00u
#define TLV_TAG_CONTEXT    0x20u
#define TLV_TYPE_MASK      0x1Fu

#define TLV_TYPE_UINT8     0x04u
#define TLV_TYPE_UINT16    0x05u
#define TLV_TYPE_UINT32    0x06u
#define TLV_TYPE_UINT64    0x07u
#define TLV_TYPE_UTF8_1    0x0Cu
#define TLV_TYPE_UTF8_2    0x0Du
#define TLV_TYPE_UTF8_4    0x0Eu
#define TLV_TYPE_UTF8_8    0x0Fu
#define TLV_TYPE_BYTES_1   0x10u
#define TLV_TYPE_BYTES_2   0x11u
#define TLV_TYPE_BYTES_4   0x12u
#define TLV_TYPE_BYTES_8   0x13u
#define TLV_TYPE_STRUCT    0x15u
#define TLV_TYPE_END       0x18u

/* OTAImageHeader TLV context tags (Matter Core Spec §11.20.2.2). */
enum {
    TAG_VENDOR_ID        = 0,
    TAG_PRODUCT_ID       = 1,
    TAG_SW_VERSION       = 2,
    TAG_SW_VERSION_STR   = 3,
    TAG_PAYLOAD_SIZE     = 4,
    TAG_MIN_APPLICABLE   = 5,
    TAG_MAX_APPLICABLE   = 6,
    TAG_RELEASE_NOTES    = 7,
    TAG_DIGEST_TYPE      = 8,
    TAG_DIGEST           = 9,
};

#define REQ_TAGS_MASK ((1u << TAG_VENDOR_ID) | (1u << TAG_PRODUCT_ID) | (1u << TAG_SW_VERSION) | \
                       (1u << TAG_SW_VERSION_STR) | (1u << TAG_PAYLOAD_SIZE) |                   \
                       (1u << TAG_DIGEST_TYPE) | (1u << TAG_DIGEST))

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static bool tlv_read_uint(const uint8_t *buf, size_t end, size_t *pos, uint8_t type, uint64_t *val)
{
    size_t n = 0;
    switch (type) {
    case TLV_TYPE_UINT8:  n = 1; break;
    case TLV_TYPE_UINT16: n = 2; break;
    case TLV_TYPE_UINT32: n = 4; break;
    case TLV_TYPE_UINT64: n = 8; break;
    default: return false;
    }
    if (*pos + n > end) {
        return false;
    }
    const uint8_t *p = buf + *pos;
    *pos += n;
    switch (n) {
    case 1: *val = p[0]; break;
    case 2: *val = rd16(p); break;
    case 4: *val = rd32(p); break;
    case 8: *val = rd64(p); break;
    }
    return true;
}

static bool tlv_read_str(const uint8_t *buf, size_t end, size_t *pos, uint8_t type, bool utf8,
                         const uint8_t **data_out, size_t *len_out)
{
    const uint8_t base = utf8 ? TLV_TYPE_UTF8_1 : TLV_TYPE_BYTES_1;
    if (type < base || type > base + 3u) {
        return false;
    }
    const size_t lbytes = (size_t)1u << (type - base);
    if (*pos + lbytes > end) {
        return false;
    }
    uint64_t len = 0;
    const uint8_t *p = buf + *pos;
    *pos += lbytes;
    switch (lbytes) {
    case 1: len = p[0]; break;
    case 2: len = rd16(p); break;
    case 4: len = rd32(p); break;
    case 8: len = rd64(p); break;
    }
    if (len > (uint64_t)(end - *pos)) {
        return false;
    }
    *data_out = buf + *pos;
    *len_out  = (size_t)len;
    *pos += (size_t)len;
    return true;
}

static bool copy_sanitized_str(char *dst, size_t cap, const uint8_t *src, size_t len)
{
    if (len >= cap) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        const uint8_t c = src[i];
        if (c == 0x00 || c < 0x20 || c == 0x7F) {
            return false;
        }
        dst[i] = (char)c;
    }
    dst[len] = '\0';
    return true;
}

const char *zbc_mota_header_parse(const uint8_t *buf, size_t have, uint32_t remote_total, zbc_mota_hdr_t *out)
{
    if (!buf || !out || have < ZBC_MOTA_FIXED_LEN) {
        return "too short to be a Matter OTA file";
    }
    if (rd32(buf) != ZBC_MOTA_FILE_ID) {
        return "not a Matter OTA file (no 0x1BEEF11E header)";
    }
    const uint64_t total64  = rd64(buf + 4);
    const uint32_t tlv_size = rd32(buf + 12);
    if (tlv_size < 2u || tlv_size > ZBC_MOTA_TLV_MAX) {
        return "invalid Matter OTA header size";
    }
    const uint32_t hdr_size = ZBC_MOTA_FIXED_LEN + tlv_size;
    if (total64 < hdr_size || total64 > UINT32_MAX) {
        return "invalid Matter OTA total file size";
    }
    const uint32_t total = (uint32_t)total64;
    if (remote_total != 0 && total != remote_total) {
        return "the file is not the length its Matter OTA header says";
    }
    if (have < hdr_size) {
        return "too short to contain the full Matter OTA header";
    }

    memset(out, 0, sizeof(*out));
    out->hdr_size   = hdr_size;
    out->total_size = total;

    const uint8_t *tlv = buf + ZBC_MOTA_FIXED_LEN;
    size_t         pos = 0;
    const size_t   end = tlv_size;

    if (tlv[pos++] != (TLV_TAG_ANON | TLV_TYPE_STRUCT)) {
        return "invalid Matter OTA TLV header (expected anonymous struct)";
    }

    uint32_t seen    = 0;
    bool     closed  = false;
    uint64_t payload = 0;

    while (pos < end) {
        const uint8_t ctrl = tlv[pos++];
        if (ctrl == TLV_TYPE_END) {
            closed = true;
            break;
        }
        if ((ctrl & TLV_TAG_MASK) != TLV_TAG_CONTEXT || pos >= end) {
            return "invalid Matter OTA TLV element";
        }
        const uint8_t tag  = tlv[pos++];
        const uint8_t type = ctrl & TLV_TYPE_MASK;
        if (tag > TAG_DIGEST) {
            return "unknown tag in Matter OTA header";
        }
        const uint32_t bit = 1u << tag;
        if (seen & bit) {
            return "duplicate tag in Matter OTA header";
        }
        seen |= bit;

        uint64_t       uval = 0;
        const uint8_t *sptr = NULL;
        size_t         slen = 0;

        switch (tag) {
        case TAG_VENDOR_ID:
            if (!tlv_read_uint(tlv, end, &pos, type, &uval) || uval > UINT16_MAX) {
                return "invalid VendorId in Matter OTA header";
            }
            out->vendor_id = (uint16_t)uval;
            break;
        case TAG_PRODUCT_ID:
            if (!tlv_read_uint(tlv, end, &pos, type, &uval) || uval > UINT16_MAX) {
                return "invalid ProductId in Matter OTA header";
            }
            out->product_id = (uint16_t)uval;
            break;
        case TAG_SW_VERSION:
            if (!tlv_read_uint(tlv, end, &pos, type, &uval) || uval > UINT32_MAX) {
                return "invalid SoftwareVersion in Matter OTA header";
            }
            out->sw_version = (uint32_t)uval;
            break;
        case TAG_SW_VERSION_STR:
            if (!tlv_read_str(tlv, end, &pos, type, true, &sptr, &slen) || slen == 0 ||
                !copy_sanitized_str(out->sw_version_str, sizeof(out->sw_version_str), sptr, slen)) {
                return "invalid SoftwareVersionString in Matter OTA header";
            }
            break;
        case TAG_PAYLOAD_SIZE:
            if (!tlv_read_uint(tlv, end, &pos, type, &payload) || payload > UINT32_MAX) {
                return "invalid PayloadSize in Matter OTA header";
            }
            out->payload_size = (uint32_t)payload;
            break;
        case TAG_MIN_APPLICABLE:
            if (!tlv_read_uint(tlv, end, &pos, type, &uval) || uval > UINT32_MAX) {
                return "invalid MinApplicableSoftwareVersion in Matter OTA header";
            }
            out->has_min_applicable = true;
            out->min_applicable     = (uint32_t)uval;
            break;
        case TAG_MAX_APPLICABLE:
            if (!tlv_read_uint(tlv, end, &pos, type, &uval) || uval > UINT32_MAX) {
                return "invalid MaxApplicableSoftwareVersion in Matter OTA header";
            }
            out->has_max_applicable = true;
            out->max_applicable     = (uint32_t)uval;
            break;
        case TAG_RELEASE_NOTES:
            if (!tlv_read_str(tlv, end, &pos, type, true, &sptr, &slen) ||
                !copy_sanitized_str(out->release_notes_url, sizeof(out->release_notes_url), sptr, slen)) {
                return "invalid ReleaseNotesURL in Matter OTA header";
            }
            break;
        case TAG_DIGEST_TYPE:
            if (!tlv_read_uint(tlv, end, &pos, type, &uval) || uval < 1u || uval > 12u) {
                return "invalid ImageDigestType in Matter OTA header";
            }
            out->digest_type = (uint8_t)uval;
            break;
        case TAG_DIGEST:
            if (!tlv_read_str(tlv, end, &pos, type, false, &sptr, &slen) ||
                slen == 0 || slen > ZBC_MOTA_DIGEST_MAX) {
                return "invalid ImageDigest in Matter OTA header";
            }
            out->digest_len = (uint8_t)slen;
            memcpy(out->digest, sptr, slen);
            break;
        default:
            return "invalid Matter OTA TLV header";
        }
    }

    if (!closed || pos != end) {
        return "unterminated or malformed Matter OTA TLV header";
    }
    if ((seen & REQ_TAGS_MASK) != REQ_TAGS_MASK) {
        return "Matter OTA header is missing required fields";
    }
    if (out->vendor_id == 0 || out->vendor_id == 0xFFFFu) {
        return "Matter OTA header has no valid VendorId";
    }
    if (out->payload_size == 0 || (uint64_t)hdr_size + (uint64_t)out->payload_size != (uint64_t)total) {
        return "Matter OTA PayloadSize does not match TotalSize";
    }
    if (out->has_min_applicable && out->has_max_applicable && out->min_applicable > out->max_applicable) {
        return "Matter OTA header has inverted applicable version range";
    }
    return NULL;
}

const char *zbc_mota_check_expected(const zbc_mota_hdr_t *hdr, const zbc_mota_expect_t *exp)
{
    if (!hdr || !exp) {
        return "missing Matter OTA metadata";
    }
    if (exp->has_vendor && hdr->vendor_id != exp->vendor_id) {
        return "the file is for another vendor than expected";
    }
    if (exp->has_product && hdr->product_id != exp->product_id) {
        return "the file is for another product than expected";
    }
    if (exp->has_version && hdr->sw_version != exp->sw_version) {
        return "the file is another version than expected";
    }
    if (exp->has_file_size && hdr->total_size != exp->file_size) {
        return "the file size differs from what DCL says";
    }
    if (exp->has_current_version) {
        if (hdr->sw_version <= exp->current_version) {
            return "the file is not newer than what the device runs";
        }
        if (hdr->has_min_applicable && exp->current_version < hdr->min_applicable) {
            return "the device's current firmware is too old for this update";
        }
        if (hdr->has_max_applicable && exp->current_version > hdr->max_applicable) {
            return "the device's current firmware is newer than this update allows";
        }
    }
    return NULL;
}

bool zbc_mota_dcl_applies(const zbc_mota_dcl_ver_t *cand, uint16_t vid, uint16_t pid, uint32_t current_ver)
{
    if (!cand || !cand->valid) {
        return false;
    }
    if (cand->vendor_id != vid || cand->product_id != pid) {
        return false;
    }
    if (cand->sw_version <= current_ver) {
        return false;
    }
    if (cand->has_min_applicable && current_ver < cand->min_applicable) {
        return false;
    }
    if (cand->has_max_applicable && current_ver > cand->max_applicable) {
        return false;
    }
    if (strncmp(cand->ota_url, "https://", 8) != 0 || strlen(cand->ota_url) < 12u) {
        return false;
    }
    return true;
}

size_t zbc_mota_dcl_sort_candidates(uint32_t *versions, size_t count, uint32_t current_ver)
{
    if (!versions || count == 0) {
        return 0;
    }
    size_t kept = 0;
    for (size_t i = 0; i < count; i++) {
        if (versions[i] > current_ver) {
            /* Deduplicate while filtering. */
            bool dup = false;
            for (size_t j = 0; j < kept; j++) {
                if (versions[j] == versions[i]) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                versions[kept++] = versions[i];
            }
        }
    }
    /* Insertion sort descending (DCL version lists are short). */
    for (size_t i = 1; i < kept; i++) {
        const uint32_t v = versions[i];
        size_t         j = i;
        while (j > 0 && versions[j - 1] < v) {
            versions[j] = versions[j - 1];
            j--;
        }
        versions[j] = v;
    }
    return kept;
}

bool zbc_mota_parse_u32_str(const char *s, uint32_t *out)
{
    if (!s || !out || s[0] < '0' || s[0] > '9') {
        return false;
    }
    uint64_t v = 0;
    for (size_t i = 0; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        v = v * 10u + (uint64_t)(s[i] - '0');
        if (v > UINT32_MAX) {
            return false;
        }
    }
    *out = (uint32_t)v;
    return true;
}
