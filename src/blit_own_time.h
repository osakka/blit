#ifndef BLIT_OWN_TIME_H
#define BLIT_OWN_TIME_H

/* How long this thread has been ready to run and waited for a processor, by
   the kernel's count (/proc/thread-self/schedstat, its second field). What a
   measured stretch of wall time has of it is the host's; the rest is Blit's
   own: its work, and also every lock, sleep, fsync and ioctl of its own,
   which CPU time would leave out. So a gate can judge Blit on a busy host by
   the same limit (ADR 0250). Read by the main loop's thread only.

   A quota's throttling counts as waiting. In a virtual machine, time the
   host took from the whole machine does not. */

#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

static int own_time_fd = -2;     /* -2 not opened yet, -1 not to be had */

/* Microseconds waited so far; 0 always where the kernel does not say
   (own_time_known), so own time is wall time there: never less strict. */
static uint64_t own_time_waited_us(void)
{
    char text[96], *end;
    ssize_t n;
    if (own_time_fd == -2)
        own_time_fd = open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC);
    if (own_time_fd < 0)
        return 0;
    n = pread(own_time_fd, text, sizeof(text) - 1, 0);
    if (n <= 0) {
        close(own_time_fd);
        own_time_fd = -1;
        return 0;
    }
    text[n] = '\0';
    (void)strtoull(text, &end, 10);
    return (uint64_t)strtoull(end, NULL, 10) / 1000ULL;
}

static int own_time_known(void)
{
    return own_time_fd >= 0;
}

/* `elapsed` without the waiting between two readings. */
static uint64_t own_time_us(uint64_t elapsed, uint64_t waited_from, uint64_t waited_to)
{
    uint64_t waited = waited_to > waited_from ? waited_to - waited_from : 0;
    return waited < elapsed ? elapsed - waited : 0;
}

#endif
