/* remotewm-latency-clockcheck: verify that two processes (e.g. host and a docker container) read the same
 * CLOCK_MONOTONIC, so timestamps logged on either side can be subtracted directly.
 *
 *   remotewm-latency-clockcheck serve <unix-socket-path>        (one side, e.g. inside the container)
 *   remotewm-latency-clockcheck probe <unix-socket-path> [N]    (other side, e.g. on the host)
 *
 * The prober sends a byte at t1, the server answers with its own CLOCK_MONOTONIC tc, the prober reads it at
 * t2. If the clocks are the same, t1 <= tc <= t2 for every exchange. Prints violations, the spread of
 * tc - (t1+t2)/2 and the round-trip; exit status 0 only when no exchange violated the bracket. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "common.h"

static int cmp64(const void* a, const void* b) {
    int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s serve|probe <socket> [N]\n", argv[0]); return 2; }
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", argv[2]);
    if (!strcmp(argv[1], "serve")) {
        unlink(argv[2]);
        int s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (bind(s, (struct sockaddr*)&sa, sizeof sa) || listen(s, 1)) { perror("bind"); return 1; }
        for (;;) {
            int c = accept(s, NULL, NULL);
            if (c < 0) continue;
            char b;
            while (read(c, &b, 1) == 1) {
                int64_t t = lab_now_ns();
                if (write(c, &t, sizeof t) != sizeof t) break;
                if (b == 'q') { close(c); close(s); unlink(argv[2]); return 0; }
            }
            close(c);
        }
    }
    int n = argc > 3 ? atoi(argv[3]) : 2000;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (connect(s, (struct sockaddr*)&sa, sizeof sa)) { perror("connect"); return 1; }
    int64_t* off = calloc((size_t)n, sizeof *off);
    int64_t* rtt = calloc((size_t)n, sizeof *rtt);
    int bad = 0;
    for (int i = 0; i < n; i++) {
        char b = i == n - 1 ? 'q' : 'p';
        int64_t t1 = lab_now_ns(), tc;
        if (write(s, &b, 1) != 1 || read(s, &tc, sizeof tc) != sizeof tc) { fprintf(stderr, "io error\n"); return 1; }
        int64_t t2 = lab_now_ns();
        if (tc < t1 || tc > t2) bad++;
        off[i] = tc - (t1 + t2) / 2;
        rtt[i] = t2 - t1;
    }
    qsort(off, (size_t)n, sizeof *off, cmp64);
    qsort(rtt, (size_t)n, sizeof *rtt, cmp64);
    printf("{\"exchanges\":%d,\"bracket_violations\":%d,\"offset_ns_min\":%lld,\"offset_ns_p50\":%lld,"
           "\"offset_ns_max\":%lld,\"rtt_ns_p50\":%lld,\"rtt_ns_max\":%lld}\n",
           n, bad, (long long)off[0], (long long)off[n / 2], (long long)off[n - 1], (long long)rtt[n / 2],
           (long long)rtt[n - 1]);
    return bad ? 1 : 0;
}
