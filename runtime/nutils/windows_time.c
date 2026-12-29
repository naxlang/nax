#ifdef __WINDOWS

#include <errno.h>
#include <stdint.h>

typedef struct {
    uint32_t low;
    uint32_t high;
} rt_windows_filetime_t;

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} rt_windows_timespec_t;

__declspec(dllimport) void __stdcall GetSystemTimeAsFileTime(
        rt_windows_filetime_t *filetime);
__declspec(dllimport) void __stdcall GetSystemTimePreciseAsFileTime(
        rt_windows_filetime_t *filetime);
__declspec(dllimport) int __stdcall GetSystemTimeAdjustment(
        uint32_t *adjustment, uint32_t *increment, int *disabled);
__declspec(dllimport) int __stdcall QueryPerformanceCounter(int64_t *value);
__declspec(dllimport) int __stdcall QueryPerformanceFrequency(int64_t *value);
__declspec(dllimport) void *__stdcall GetCurrentProcess(void);
__declspec(dllimport) void *__stdcall GetCurrentThread(void);
__declspec(dllimport) int __stdcall GetProcessTimes(
        void *process, rt_windows_filetime_t *created, rt_windows_filetime_t *exited,
        rt_windows_filetime_t *kernel, rt_windows_filetime_t *user);
__declspec(dllimport) int __stdcall GetThreadTimes(
        void *thread, rt_windows_filetime_t *created, rt_windows_filetime_t *exited,
        rt_windows_filetime_t *kernel, rt_windows_filetime_t *user);

// the numbers of pthread_time.h in mingw-w64, as in std/libc/windows.x
enum {
    RT_CLOCK_REALTIME = 0,
    RT_CLOCK_MONOTONIC = 1,
    RT_CLOCK_PROCESS_CPUTIME_ID = 2,
    RT_CLOCK_THREAD_CPUTIME_ID = 3,
    RT_CLOCK_REALTIME_COARSE = 4,
};

// a FILETIME counts units of 100 ns, the system's time from 1601
#define RT_WINDOWS_UNIX_EPOCH UINT64_C(116444736000000000)

static uint64_t rt_windows_ticks(rt_windows_filetime_t filetime) {
    return ((uint64_t) filetime.high << 32U) | filetime.low;
}

static int rt_windows_set_ticks(rt_windows_timespec_t *result, uint64_t ticks) {
    result->tv_sec = (int64_t) (ticks / UINT64_C(10000000));
    result->tv_nsec = (int64_t) ((ticks % UINT64_C(10000000)) * UINT64_C(100));
    return 0;
}

static int rt_windows_clock_error(void) {
    errno = EINVAL;
    return -1;
}

int clock_gettime(int clock_id, rt_windows_timespec_t *result) {
    if (!result) return rt_windows_clock_error();

    rt_windows_filetime_t now, created, exited, kernel, user;
    int64_t counter, frequency;
    switch (clock_id) {
        case RT_CLOCK_REALTIME:
            GetSystemTimePreciseAsFileTime(&now);
            return rt_windows_set_ticks(result, rt_windows_ticks(now) - RT_WINDOWS_UNIX_EPOCH);
        case RT_CLOCK_REALTIME_COARSE:
            GetSystemTimeAsFileTime(&now);
            return rt_windows_set_ticks(result, rt_windows_ticks(now) - RT_WINDOWS_UNIX_EPOCH);
        case RT_CLOCK_MONOTONIC:
            if (!QueryPerformanceCounter(&counter) || !QueryPerformanceFrequency(&frequency)) {
                return rt_windows_clock_error();
            }
            result->tv_sec = counter / frequency;
            result->tv_nsec = (counter % frequency) * INT64_C(1000000000) / frequency;
            return 0;
        case RT_CLOCK_PROCESS_CPUTIME_ID:
            if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
                return rt_windows_clock_error();
            }
            return rt_windows_set_ticks(result, rt_windows_ticks(kernel) + rt_windows_ticks(user));
        case RT_CLOCK_THREAD_CPUTIME_ID:
            if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
                return rt_windows_clock_error();
            }
            return rt_windows_set_ticks(result, rt_windows_ticks(kernel) + rt_windows_ticks(user));
        default:
            return rt_windows_clock_error();
    }
}

int clock_getres(int clock_id, rt_windows_timespec_t *result) {
    if (!result) return rt_windows_clock_error();

    int64_t frequency;
    uint32_t adjustment, increment;
    int disabled;
    result->tv_sec = 0;
    switch (clock_id) {
        case RT_CLOCK_REALTIME:
            result->tv_nsec = 100;
            return 0;
        case RT_CLOCK_MONOTONIC:
            if (!QueryPerformanceFrequency(&frequency)) return rt_windows_clock_error();
            result->tv_nsec = (INT64_C(1000000000) + frequency - 1) / frequency;
            return 0;
        case RT_CLOCK_REALTIME_COARSE:
        case RT_CLOCK_PROCESS_CPUTIME_ID:
        case RT_CLOCK_THREAD_CPUTIME_ID:
            // the system moves these on at every tick of its timer
            if (!GetSystemTimeAdjustment(&adjustment, &increment, &disabled)) return rt_windows_clock_error();
            result->tv_nsec = (int64_t) increment * 100;
            return 0;
        default:
            return rt_windows_clock_error();
    }
}

#endif
