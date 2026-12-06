/* Shared definitions of the latency lab probe and harness (tools/latency-lab, docs/performance/latency.md).
 *
 * The probe paints a sequence number as a grid of large solid cells: 12 data bits followed by their 12
 * complements (so a half-updated or codec-smeared marker is rejected, never misread). Cells are CELL px
 * squares; a lossy codec (JPEG, H.264, RemoteFX) keeps a 20 px black/white square decodable at its centre.
 * The probe window is outlined by a magenta border so the harness can find the remote screen inside any
 * client window, whatever the client's scaling and letterboxing. */
#ifndef REMOTEWM_LATENCY_LAB_COMMON_H
#define REMOTEWM_LATENCY_LAB_COMMON_H
#include <stdint.h>
#include <time.h>

#define LAB_BITS 12
#define LAB_MOD (1u << LAB_BITS)
#define LAB_COLS 6
#define LAB_ROWS 4 /* 24 cells = 12 bits + 12 complements */
#define LAB_BORDER 8

static inline int64_t lab_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* bit i of cell c (row-major): cells 0..11 carry bit (11-c) of v, cells 12..23 its complement */
static inline int lab_cell_bit(unsigned v, int c) {
    int b = c < LAB_BITS ? c : c - LAB_BITS;
    int bit = (v >> (LAB_BITS - 1 - b)) & 1;
    return c < LAB_BITS ? bit : !bit;
}
#endif
