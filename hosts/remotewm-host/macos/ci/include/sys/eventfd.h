/* Darwin stand-in for <sys/eventfd.h> (see ../../darwin_posix_shim.h). Only what the portable modules use: a wake-up
 * descriptor that becomes readable after write(fd, &u64, 8) and is drained by read(fd, &u64, 8).
 * Implemented as a UDP socket on 127.0.0.1 connected to itself: a connected UDP socket only accepts datagrams from
 * its peer (itself), every write queues one datagram, poll() reports POLLIN while any is queued. Unlike eventfd
 * the writes do not coalesce: each extra wake costs one extra (harmless) loop iteration. */
#ifndef REMOTEWM_DARWIN_EVENTFD_H
#define REMOTEWM_DARWIN_EVENTFD_H
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define EFD_CLOEXEC 0x01
#define EFD_NONBLOCK 0x02
#define EFD_SEMAPHORE 0x04

static inline int eventfd(unsigned int initval, int flags) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    if (bind(fd, (struct sockaddr*)&a, sizeof a) != 0 || getsockname(fd, (struct sockaddr*)&a, &len) != 0 ||
        connect(fd, (struct sockaddr*)&a, sizeof a) != 0) {
        close(fd);
        return -1;
    }
    if (flags & EFD_CLOEXEC) (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (flags & EFD_NONBLOCK) (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    if (initval) {
        uint64_t v = initval;
        (void)send(fd, &v, sizeof v, 0);
    }
    return fd;
}
#endif
