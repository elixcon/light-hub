/* Host tests for Matter SRP DNS TXT record parsing (main/matter_srp.cpp). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZBC_HOST_TEST 1
#include "srp-txt.inc"

static int s_checks = 0;

static void check(bool cond, const char *what)
{
    s_checks++;
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        exit(1);
    }
}

static bool entry_eq(const srp_txt_entry_t *e, const char *k, const char *v)
{
    if (strcmp(e->key, k) != 0) {
        return false;
    }
    if (!v) {
        return e->data == NULL && e->data_size == 0;
    }
    const size_t n = strlen(v);
    return e->data_size == n && (n == 0 || memcmp(e->data, v, n) == 0);
}

static void test_icd_txt_records(void)
{
    /* Typical Matter-over-Thread Bilresa ICD TXT wire payload:
     * SII=5000, SAI=300, SAT=4000, T=0, ICD=1 */
    const uint8_t wire[] = {
        8, 'S','I','I','=','5','0','0','0',
        7, 'S','A','I','=','3','0','0',
        8, 'S','A','T','=','4','0','0','0',
        3, 'T','=','0',
        5, 'I','C','D','=','1',
    };
    srp_txt_entry_t entries[8];
    char key_buf[64];
    size_t n = srp_parse_txt(wire, sizeof(wire), entries, 8, key_buf, sizeof(key_buf));
    check(n == 5, "decodes all 5 ICD TXT records");
    check(entry_eq(&entries[0], "SII", "5000"), "SII=5000");
    check(entry_eq(&entries[1], "SAI", "300"), "SAI=300");
    check(entry_eq(&entries[2], "SAT", "4000"), "SAT=4000");
    check(entry_eq(&entries[3], "T", "0"), "T=0");
    check(entry_eq(&entries[4], "ICD", "1"), "ICD=1");
}

static void test_edge_cases(void)
{
    /* Empty record, flag-only entry, empty value, truncated trailing record. */
    const uint8_t wire[] = {
        0,
        4, 'F','L','A','G',
        2, 'K','=',
        2, '=','X',          /* empty key skipped */
        5, 'A','B','C',      /* truncated: claims 5 bytes, only 3 left */
    };
    srp_txt_entry_t entries[4];
    char key_buf[32];
    size_t n = srp_parse_txt(wire, sizeof(wire), entries, 4, key_buf, sizeof(key_buf));
    check(n == 2, "skips empty record, empty key, and truncated tail");
    check(entry_eq(&entries[0], "FLAG", NULL), "flag-only record has NULL value");
    check(entry_eq(&entries[1], "K", ""), "empty value has data_size == 0");

    /* Small key_buf stops safely without overflow. */
    char tiny[4];
    n = srp_parse_txt(wire, sizeof(wire), entries, 4, tiny, sizeof(tiny));
    check(n == 1 && entry_eq(&entries[0], "K", ""), "tiny key_buf skips too-long key safely");

    check(srp_parse_txt(NULL, 0, entries, 4, key_buf, sizeof(key_buf)) == 0, "NULL wire safe");
}

int main(void)
{
    test_icd_txt_records();
    test_edge_cases();
    printf("all %d checks passed\n", s_checks);
    return 0;
}
