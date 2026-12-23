/* Own NPU upscaler (x2) for the picture of any game: a small INT8 network on the Hexagon NPU.
 * The caller writes RGBA8 pixels (w*h*4 bytes, tightly packed) into the input part of the shared buffer and gets
 * w*h*12 bytes back: for every input pixel the detail of its 2x2 output pixels, 4 bytes R, 4 G, 4 B, each
 * (value - 128) * detail_scale, to be added to the bilinear picture. */
#ifndef BANNER_NPUSR_H
#define BANNER_NPUSR_H
#include <stdint.h>

typedef struct npusr npusr;

typedef struct {
    void *ahb;            /* AHardwareBuffer*, BLOB; NULL = not shareable with the GPU */
    uint64_t ahb_bytes;
    uint64_t in_off, in_bytes, out_off, out_bytes; /* slot 0; slot k is k * slot_bytes further */
    uint64_t slot_bytes;
    int slots;
    float detail_scale;
} npusr_info;

/* data_dir: the NeuralScale data folder (QNN libraries + adsp/); the compiled graph is kept in <data_dir>/npusr.
 * model: the .wpk file (any size: w and h are put in here). tag: NPU generation + runtime version, part of the
 * cache name. NULL on failure, see npusr_error(). The first call for a size compiles (about a second). */
npusr *npusr_open(const char *data_dir, const char *model, const char *tag, int w, int h, const char *power);
void npusr_get_info(const npusr *n, npusr_info *out);
void *npusr_mapped(const npusr *n);
/* One slot through the network. gpu = 1: only the GPU touches the buffer (no CPU cache maintenance). 1 on success. */
int npusr_run(npusr *n, int slot, int gpu, double *ms);
void npusr_close(npusr *n);
const char *npusr_error(void);
#endif
