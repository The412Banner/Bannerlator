#include "npusr.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <utime.h>
#include <unistd.h>

#include "../neuralscale/layer/fsr4_qnn.h"

#define EXPORT __attribute__((visibility("default")))
#define WPK_MAGIC 0x314B505734525346ULL
#define HEADER_BYTES 64
#define TENSOR_BYTES 44
#define OUT_CH 12
#define SLOTS 6 /* one shown, one on the NPU, the rest on their way through the GPU before and after it */

struct npusr {
    wl_fsr4_qnn *q;
    npusr_info info;
};

static char g_err[160] = "none";

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static uint8_t *read_all(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = sz > 0 && sz < (16 << 20) ? malloc((size_t)sz) : NULL;
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
    fclose(f);
    if (b) *n = (size_t)sz;
    return b;
}

static int write_all(const char *path, const uint8_t *b, size_t n) {
    char tmp[720];
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
    FILE *f = fopen(tmp, "wb");
    if (!f) return 0;
    int ok = fwrite(b, 1, n, f) == n;
    if (fclose(f) != 0) ok = 0;
    if (ok && rename(tmp, path) == 0) return 1;
    unlink(tmp);
    return 0;
}

static uint64_t fnv(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ULL;
    return h;
}

/* The model file is made for one size; every picture-sized tensor gets the wanted width and height. */
static int set_size(uint8_t *b, size_t n, int w, int h) {
    uint64_t magic;
    if (n < HEADER_BYTES + WL_FSR4_PASS0_WB_BYTES) return 0;
    memcpy(&magic, b, 8);
    if (magic != WPK_MAGIC || rd32(b + 8) != 1 || rd32(b + 20) != 4 || rd32(b + 32) != OUT_CH) return 0;
    uint32_t mh = rd32(b + 12), mw = rd32(b + 16), tensors = rd32(b + 36);
    size_t off = HEADER_BYTES + WL_FSR4_PASS0_WB_BYTES;
    if (tensors > 1024 || off + (size_t)tensors * TENSOR_BYTES > n) return 0;
    for (uint32_t i = 0; i < tensors; i++) {
        uint8_t *t = b + off + (size_t)i * TENSOR_BYTES;
        if (rd32(t + 4) > 2 || rd32(t + 24) != 4 || rd32(t + 12) != mh || rd32(t + 16) != mw) continue;
        wr32(t + 12, (uint32_t)h);
        wr32(t + 16, (uint32_t)w);
    }
    wr32(b + 12, (uint32_t)h); wr32(b + 16, (uint32_t)w);
    wr32(b + 24, (uint32_t)h); wr32(b + 28, (uint32_t)w);
    return 1;
}

/* Compiled graphs not used for two weeks (older models or runtimes) go. */
static void drop_old(const char *dir, const char *key) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || strstr(e->d_name, key)) continue;
        char p[1024];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) == 0 && time(NULL) - st.st_mtime > 14 * 24 * 3600) unlink(p);
    }
    closedir(d);
}

EXPORT npusr *npusr_open(const char *data_dir, const char *model, const char *tag, int w, int h, const char *power) {
    if (!data_dir || !model || w < 64 || h < 64 || w > 2048 || h > 2048) {
        snprintf(g_err, sizeof g_err, "size %dx%d not supported", w, h);
        return NULL;
    }
    size_t n = 0;
    uint8_t *b = read_all(model, &n);
    if (!b || n < 64) {
        snprintf(g_err, sizeof g_err, "model file missing");
        free(b);
        return NULL;
    }
    uint64_t key = fnv(fnv(0xcbf29ce484222325ULL, b, n), tag ? tag : "", tag ? strlen(tag) : 0);
    float detail;
    memcpy(&detail, b + 52, 4);
    char dir[600], keys[24], wpk[96], bin[96], path[720];
    snprintf(dir, sizeof dir, "%s/npusr", data_dir);
    mkdir(dir, 0755);
    snprintf(keys, sizeof keys, "%016llx", (unsigned long long)key);
    drop_old(dir, keys);
    snprintf(wpk, sizeof wpk, "npusr/%s-%dx%d.wpk", keys, w, h);
    snprintf(bin, sizeof bin, "npusr/%s-%dx%d.bin", keys, w, h);
    snprintf(path, sizeof path, "%s/%s", data_dir, bin);
    utime(path, NULL); /* in use */
    snprintf(path, sizeof path, "%s/%s", data_dir, wpk);
    int ok = set_size(b, n, w, h) && write_all(path, b, n);
    free(b);
    if (!ok) {
        snprintf(g_err, sizeof g_err, "model file unusable or folder not writable");
        return NULL;
    }
    npusr *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    /* 64 KB aligned parts for the GPU. */
    uint64_t in = (uint64_t)w * (uint64_t)h * 4u, out = (uint64_t)w * (uint64_t)h * OUT_CH;
    uint64_t oo = (in + 0xFFFFu) & ~0xFFFFull, one = oo + ((out + 0xFFFFu) & ~0xFFFFull), total = SLOTS * one;
    uint64_t ins[SLOTS], outs[SLOTS];
    for (int k = 0; k < SLOTS; k++) {
        ins[k] = (uint64_t)k * one;
        outs[k] = (uint64_t)k * one + oo;
    }
    s->q = wl_fsr4_qnn_init_wpack_slots(data_dir, wpk, bin, "npusr", power && *power ? power : "balanced", (size_t)total,
                                        SLOTS, ins, outs);
    if (!s->q) {
        snprintf(g_err, sizeof g_err, "%s", wl_fsr4_qnn_last_error());
        free(s);
        return NULL;
    }
    s->info = (npusr_info){.ahb = wl_fsr4_qnn_ahb(s->q), .ahb_bytes = total, .in_off = 0, .in_bytes = in, .out_off = oo,
                           .out_bytes = out, .slot_bytes = one, .slots = SLOTS, .detail_scale = detail};
    if (wl_fsr4_qnn_dmabuf_fd(s->q) < 0) s->info.ahb = NULL;
    return s;
}

EXPORT void npusr_get_info(const npusr *n, npusr_info *out) { *out = n->info; }
EXPORT void *npusr_mapped(const npusr *n) { return wl_fsr4_qnn_mapped(n->q); }

EXPORT int npusr_run(npusr *n, int slot, int gpu, double *ms) {
    if (slot < 0 || slot >= n->info.slots) return 0;
    const uint64_t at = (uint64_t)slot * n->info.slot_bytes;
    return wl_fsr4_qnn_exec_offsets_zc(n->q, slot, at + n->info.in_off, (uint32_t)n->info.in_bytes, at + n->info.out_off,
                                       (uint32_t)n->info.out_bytes, gpu, ms);
}

EXPORT void npusr_close(npusr *n) {
    if (!n) return;
    wl_fsr4_qnn_free(n->q);
    free(n);
}

EXPORT const char *npusr_error(void) { return g_err; }
