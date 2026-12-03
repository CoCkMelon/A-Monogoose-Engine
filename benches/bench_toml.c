/* Parse/free a synthetic 100-record catalog. CPU-time only, not I/O.
 * Configure Release for optimized parser code, not just this driver. */
#include "../src/internal/toml_private.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

int main(void)
{
    char text[32768]; size_t len = 0;
    for (int i = 0; i < 100; ++i) {
        int n = snprintf(text + len, sizeof text - len,
            "[[setting]]\nid = \"category.setting_%03d\"\ntype = \"float\"\ndefault = 0.75\nmin = 0.0\nmax = 1.0\nlive = false\n", i);
        if (n < 0 || (size_t)n >= sizeof text - len) return 1;
        len += (size_t)n;
    }
    const int count = 10000;
    clock_t start = clock();
    if (start == (clock_t)-1) return 1;
    for (int i = 0; i < count; ++i) {
        toml_result_t r = toml_parse(text, (int)len);
        if (!r.ok) { fprintf(stderr, "parse failed: %s\n", r.errmsg); toml_free(r); return 1; }
        toml_datum_t a = toml_get(r.toptab, "setting");
        if (a.type != TOML_ARRAY || a.u.arr.size != 100) { toml_free(r); return 1; }
        toml_free(r);
    }
    clock_t end = clock();
    if (end == (clock_t)-1 || end < start) return 1;
    double us = (double)(end - start) * 1e6 / CLOCKS_PER_SEC / count;
    printf("TOML 100 records, %zu bytes, %d parse+free iterations: %.3f us/op CPU time\n", len, count, us);
    return 0;
}
