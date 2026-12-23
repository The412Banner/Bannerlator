// Device test: npusr_test <data_dir> <model.wpk> <w> <h> <in.rgba> <out.raw> <runs> [power] [gap_us] [slot]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../npusr.h"
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
int main(int c, char **v) {
    if (c < 8) return 2;
    npusr *n = npusr_open(v[1], v[2], "test", atoi(v[3]), atoi(v[4]), c > 8 ? v[8] : "balanced");
    if (!n) { printf("open failed: %s\n", npusr_error()); return 1; }
    npusr_info i; npusr_get_info(n, &i);
    int s = c > 10 ? atoi(v[10]) : 0; unsigned char *m = (unsigned char *)npusr_mapped(n) + s * i.slot_bytes; FILE *f = fopen(v[5], "rb");
    if (!f || fread(m + i.in_off, 1, i.in_bytes, f) != i.in_bytes) { printf("bad input\n"); return 1; }
    fclose(f);
    int r = atoi(v[7]), gap = c > 9 ? atoi(v[9]) : 0; double *t = calloc(r, 8);
    for (int k = 0; k < r; k++) { if (!npusr_run(n, s, 0, &t[k])) { printf("run failed\n"); return 1; } if (gap) usleep(gap); }
    f = fopen(v[6], "wb"); fwrite(m + i.out_off, 1, i.out_bytes, f); fclose(f);
    qsort(t, r, 8, cmp); printf("shared with GPU: %s, scale %.6f, ms min %.2f median %.2f p95 %.2f max %.2f\n", i.ahb ? "yes" : "no", i.detail_scale, t[0], t[r / 2], t[r * 95 / 100], t[r - 1]);
    npusr_close(n); return 0;
}
