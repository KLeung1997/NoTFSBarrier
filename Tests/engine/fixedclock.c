/*
 * DYLD_INSERT_LIBRARIES shim for the cache on/off equivalence test: freezes the
 * wall clock (time, gettimeofday, clock_gettime(CLOCK_REALTIME)) so that every
 * timestamp libntfs-3g writes is identical between runs.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <sys/time.h>
#include <time.h>

#define FIXED_SEC 1700000000

static time_t my_time(time_t *t) { if (t) *t = FIXED_SEC; return FIXED_SEC; }
static int my_gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    if (tv) { tv->tv_sec = FIXED_SEC; tv->tv_usec = 0; }
    return 0;
}
static int my_clock_gettime(clockid_t id, struct timespec *ts)
{
    if (id != CLOCK_REALTIME) return clock_gettime(id, ts);     /* the original: this image is not interposed */
    ts->tv_sec = FIXED_SEC; ts->tv_nsec = 0;
    return 0;
}

#define INTERPOSE(rep, orig) \
    __attribute__((used)) static struct { const void *r; const void *o; } _ip_##orig \
    __attribute__((section("__DATA,__interpose"))) = { (const void *)(rep), (const void *)(orig) }
INTERPOSE(my_time, time);
INTERPOSE(my_gettimeofday, gettimeofday);
INTERPOSE(my_clock_gettime, clock_gettime);
