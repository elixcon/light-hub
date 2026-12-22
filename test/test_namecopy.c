/* Host test for main/name_copy.h: names cut to their field between characters.
 *
 *   make -C test
 */
#include <stdio.h>
#include <string.h>

#include "../main/name_copy.h"

static int failures, checks;
static void cut(const char *in, size_t cap, const char *want)
{
    char out[40];
    memset(out, '#', sizeof(out));
    zbc_name_copy(out, in, cap);
    checks++;
    if (strcmp(out, want) != 0 || out[cap] != '#') {
        failures++;
        printf("FAILED: \"%s\" in %zu: \"%s\"\n", in, cap, out);
    }
}

int main(void)
{
    cut("Porch", 32, "Porch");
    cut("", 32, "");
    cut("abcdef", 6, "abcde");
    cut("abcde", 6, "abcde");
    cut("abcd\xC3\xB6", 7, "abcd\xC3\xB6");      /* fits exactly */
    cut("abcd\xC3\xB6", 6, "abcd");               /* half of it would */
    cut("ab\xE2\x82\xAC", 5, "ab");
    cut("a\xF0\x9F\x92\xA1z", 5, "a");
    cut("a\xF0\x9F\x92\xA1z", 6, "a\xF0\x9F\x92\xA1");
    cut("\xC3\xB6", 2, "");
    cut("\x80\x80\x80", 2, "");                   /* no character at all */
    cut("abc", 1, "");
    if (failures) {
        printf("%d of %d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
