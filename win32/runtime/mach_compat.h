// mach_absolute_time & co. for the non-Apple hosts (Linux): one tick is one nanosecond of CLOCK_MONOTONIC
#pragma once
#ifdef __APPLE__
#include <mach/mach_time.h>
#else
#include <stdint.h>
#include <time.h>
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;
static inline int mach_timebase_info(mach_timebase_info_data_t *t) { t->numer = 1; t->denom = 1; return 0; }
static inline uint64_t mach_absolute_time(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static inline int mach_wait_until(uint64_t t) {
    struct timespec ts = { (time_t)(t / 1000000000ull), (long)(t % 1000000000ull) };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) != 0) {}
    return 0;
}
#endif
#ifdef __APPLE__
#define RT_CLOCK_UPTIME CLOCK_UPTIME_RAW
#else
#define RT_CLOCK_UPTIME CLOCK_MONOTONIC
#endif
#ifndef __APPLE__
static inline uint64_t clock_gettime_nsec_np(clockid_t c) { struct timespec ts; clock_gettime(c, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
#endif
