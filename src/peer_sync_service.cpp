/*
 * peer_sync_service.cpp  --  MEMBER 3  (tau3: Ti=500 ms, Ci=80 ms, Di=500 ms, P=15)
 *
 * Asynchronous peer & cloud sync manager. This is the MEDIUM-priority CPU hog that
 * causes priority inversion in MODE 2: it never takes the shared-memory mutex, but
 * its busy work (P15) preempts voice_recorder (P10) while the recorder HOLDS the
 * lock that alarm_scheduler (P20) / wake_actuator (P25) are waiting for.
 *
 *  - Thread 1 (P15): background sync worker. Every 500 ms: simulated Wi-Fi up/down,
 *                    "upload" voice clip + "download" schedule (busy CPU burst of
 *                    ~80 ms for checksum/crypto), stores result in the offline cache.
 *  - Thread 2 (P14): offline cache validator. Every 1 s re-verifies each cached
 *                    entry's checksum and discards corrupted ones.
 *
 * Usage:  ./peer_sync_service [-p] [-B burst_ms] [-w wifi_drop_pct] [-c corrupt_pct]
 *   -p  pin threads to CPU 0
 *   -B  CPU burst per cycle in ms (default 80 = Ci). Use -B 200 to make the
 *       priority-inversion demo reliable.
 *   -w  % chance per cycle that Wi-Fi drops for ~2 s (default 5)
 *   -c  % chance a downloaded entry arrives corrupted (default 5)
 */

#include "alarmcare_common.h"
#include <signal.h>

#define CACHE_SLOTS 8

struct CacheEntry
{
    uint32_t seq;
    uint32_t checksum;
    int64_t wake_ns;
    int valid;
};

static volatile sig_atomic_t g_run = 1;
static AcShared *g_s = nullptr;
static bool g_pin = false;

static long g_burst_ms = AC_WCET_SYNC_MS;
static long g_wifi_drop = 5;
static long g_corrupt_pct = 5;

static CacheEntry g_cache[CACHE_SLOTS];
static int g_cache_next = 0;
static pthread_mutex_t g_cm = PTHREAD_MUTEX_INITIALIZER; /* intra-process only */

/* stats */
static uint64_t g_cycles = 0, g_synced = 0, g_offline = 0;
static uint64_t g_corrupt_found = 0, g_max_exec_ns = 0, g_misses = 0;
static volatile uint32_t g_sink = 0; /* defeats optimizer */

static void on_signal(int) { g_run = 0; }

static bool has_flag(int argc, char **argv, const char *f)
{
    for (int i = 1; i < argc; ++i)
        if (strcmp(argv[i], f) == 0)
            return true;
    return false;
}

static long opt_long(int argc, char **argv, const char *f, long def)
{
    for (int i = 1; i + 1 < argc; ++i)
        if (strcmp(argv[i], f) == 0)
            return atol(argv[i + 1]);
    return def;
}

static void sleep_until_ns(int64_t abs_ns)
{
    struct timespec ts;
    ts.tv_sec = abs_ns / 1000000000LL;
    ts.tv_nsec = abs_ns % 1000000000LL;
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
}

/* FNV-1a over (seq, wake_ns): the "integrity token" for a cache entry */
static uint32_t entry_checksum(uint32_t seq, int64_t wake_ns)
{
    uint32_t h = 2166136261u;
    const uint8_t *p = (const uint8_t *)&seq;
    for (size_t i = 0; i < sizeof(seq); ++i)
    {
        h ^= p[i];
        h *= 16777619u;
    }
    p = (const uint8_t *)&wake_ns;
    for (size_t i = 0; i < sizeof(wake_ns); ++i)
    {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

/* Real CPU work (stays RUNNABLE, never sleeps): stands in for TLS/crypto/checksums */
static void cpu_burst_ms(long ms)
{
    const int64_t end = ac_now_ns() + ms * 1000000LL;
    uint32_t crc = 0xFFFFFFFFu;
    while (ac_now_ns() < end)
    {
        for (int i = 0; i < 2000; ++i)
        {
            crc ^= (uint32_t)i;
            for (int b = 0; b < 8; ++b)
                crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    g_sink = crc;
}

/* ---------------- Thread 1: background network sync worker ---------------- */
static void *sync_thread(void *)
{
    if (g_pin)
        ac_pin_to_cpu0();
    if (ac_set_priority(AC_PRIO_SYNC) != 0)
        fprintf(stderr, "[sync] WARNING: cannot set SCHED_FIFO %d (run as root)\n", AC_PRIO_SYNC);

    unsigned seed = (unsigned)ac_now_ns();
    int offline_cycles = 0;
    int64_t next = ac_now_ns();

    while (g_run)
    {
        next += (int64_t)AC_PERIOD_SYNC_MS * 1000000LL;
        sleep_until_ns(next);

        const int64_t t0 = ac_now_ns();
        ++g_cycles;

        /* simulated Wi-Fi: occasionally drops for ~2 s (4 cycles) */
        if (offline_cycles == 0 && (long)(rand_r(&seed) % 100) < g_wifi_drop)
        {
            offline_cycles = 4;
            printf("[sync] Wi-Fi DOWN -> running from offline cache\n");
        }
        if (offline_cycles > 0)
        {
            if (--offline_cycles == 0)
                printf("[sync] Wi-Fi back UP\n");
            ++g_offline;
            fflush(stdout);
            continue; /* no network work while offline */
        }

        /* Lock-free peek at the recorder's latest header (never takes the mutex) */
        const uint32_t seq = __atomic_load_n(&g_s->rec.seq, __ATOMIC_ACQUIRE);
        const int64_t wake = __atomic_load_n(&g_s->rec.wake_time_ns, __ATOMIC_ACQUIRE);

        cpu_burst_ms(g_burst_ms); /* upload + download + verify work */

        if (wake != 0)
        { /* store the schedule in offline cache */
            uint32_t chk = entry_checksum(seq, wake);
            if ((long)(rand_r(&seed) % 100) < g_corrupt_pct)
                chk ^= 0x1u; /* bad payload */

            pthread_mutex_lock(&g_cm);
            g_cache[g_cache_next].seq = seq;
            g_cache[g_cache_next].wake_ns = wake;
            g_cache[g_cache_next].checksum = chk;
            g_cache[g_cache_next].valid = 1;
            g_cache_next = (g_cache_next + 1) % CACHE_SLOTS;
            pthread_mutex_unlock(&g_cm);
            ++g_synced;
        }

        const uint64_t exec = (uint64_t)(ac_now_ns() - t0);
        if (exec > g_max_exec_ns)
            g_max_exec_ns = exec;
        if (exec > (uint64_t)AC_PERIOD_SYNC_MS * 1000000ULL)
            ++g_misses;
    }
    return nullptr;
}

/* ---------------- Thread 2: offline cache validator ---------------- */
static void *validator_thread(void *)
{
    if (g_pin)
        ac_pin_to_cpu0();
    ac_set_priority(AC_PRIO_SYNC - 1);

    int64_t next = ac_now_ns();
    int sec = 0;

    while (g_run)
    {
        next += 1000000000LL;
        sleep_until_ns(next);

        int valid_count = 0;
        pthread_mutex_lock(&g_cm);
        for (int i = 0; i < CACHE_SLOTS; ++i)
        {
            if (!g_cache[i].valid)
                continue;
            if (entry_checksum(g_cache[i].seq, g_cache[i].wake_ns) != g_cache[i].checksum)
            {
                g_cache[i].valid = 0;
                ++g_corrupt_found;
                printf("[cache] ** CORRUPT ENTRY ** seq=%u checksum mismatch -> discarded\n",
                       g_cache[i].seq);
            }
            else
            {
                ++valid_count;
            }
        }
        pthread_mutex_unlock(&g_cm);

        if (++sec % 5 == 0)
        {
            printf("[sync] cycles=%llu synced=%llu offline_cycles=%llu cache_valid=%d "
                   "corrupt_found=%llu max_cycle=%.1f ms\n",
                   (unsigned long long)g_cycles, (unsigned long long)g_synced,
                   (unsigned long long)g_offline, valid_count,
                   (unsigned long long)g_corrupt_found, g_max_exec_ns / 1e6);
        }
        fflush(stdout);
    }
    return nullptr;
}

int main(int argc, char **argv)
{
    g_pin = has_flag(argc, argv, "-p");
    g_burst_ms = opt_long(argc, argv, "-B", AC_WCET_SYNC_MS);
    g_wifi_drop = opt_long(argc, argv, "-w", 5);
    g_corrupt_pct = opt_long(argc, argv, "-c", 5);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    g_s = ac_shm_attach();
    if (!g_s)
        return 1;

    printf("[sync] %s | pinned=%d | burst=%ld ms\n",
           ac_mode_name(g_s->mode), (int)g_pin, g_burst_ms);
    fflush(stdout);

    pthread_t t1, t2;
    pthread_create(&t1, nullptr, sync_thread, nullptr);
    pthread_create(&t2, nullptr, validator_thread, nullptr);

    while (g_run)
        sleep(1);

    pthread_join(t1, nullptr);
    pthread_join(t2, nullptr);

    printf("[sync] FINAL cycles=%llu synced=%llu offline_cycles=%llu corrupt_found=%llu "
           "max_cycle=%.1f ms (budget %d ms) deadline_misses=%llu\n",
           (unsigned long long)g_cycles, (unsigned long long)g_synced,
           (unsigned long long)g_offline, (unsigned long long)g_corrupt_found,
           g_max_exec_ns / 1e6, AC_WCET_SYNC_MS, (unsigned long long)g_misses);

    munmap(g_s, sizeof(AcShared));
    return 0;
}
