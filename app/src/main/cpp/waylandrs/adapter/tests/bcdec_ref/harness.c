/* Host-only reference for the bcdec port test (src/bcn/decode.rs, test `byte_exact_vs_bcdec`).
 * Reads records of 1 format byte + 16 block bytes from stdin and writes bcdec's decoded 4x4 block, tightly
 * packed, to stdout. Built with BCDEC_BC4BC5_PRECISE like the Classic adapter's wrapper_bcdec.c. */
#include <stdio.h>
#define BCDEC_BC4BC5_PRECISE
#define BCDEC_IMPLEMENTATION
#include "bcdec.h"

int main(void) {
    unsigned char rec[17];
    unsigned char out[96];
    while (fread(rec, 1, 17, stdin) == 17) {
        const void *b = rec + 1;
        size_t n = 0;
        switch (rec[0]) {
        case 1: bcdec_bc1(b, out, 16); n = 64; break;
        case 2: bcdec_bc2(b, out, 16); n = 64; break;
        case 3: bcdec_bc3(b, out, 16); n = 64; break;
        case 4: bcdec_bc4(b, out, 4, 0); n = 16; break;
        case 5: bcdec_bc4(b, out, 4, 1); n = 16; break;
        case 6: bcdec_bc5(b, out, 8, 0); n = 32; break;
        case 7: bcdec_bc5(b, out, 8, 1); n = 32; break;
        case 8: bcdec_bc6h_half(b, out, 12, 0); n = 96; break;
        case 9: bcdec_bc6h_half(b, out, 12, 1); n = 96; break;
        case 10: bcdec_bc7(b, out, 16); n = 64; break;
        default: return 2;
        }
        if (fwrite(out, 1, n, stdout) != n) return 3;
    }
    return 0;
}
