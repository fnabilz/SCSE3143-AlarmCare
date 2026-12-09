/*
 * voice_recorder.cpp  --  MEMBER 2  (tau4: Ti=1000 ms, Ci=40 ms, Di=1000 ms, P=10)
 *
 * Peer voice capture & audio filter (the WRITER of /alarmcare_shm).
 *  - Thread 1 (P10): microphone sampling producer. 50 Hz samples, 50 samples per
 *                    frame (1 s). Detects mic hardware dropouts.
 *  - Thread 2 (P10): noise-filtering consumer. Low-pass filter suppresses spikes,
 *                    then writes the validated voice payload + wake-up timestamp
 *                    into shared memory (mutex-protected in modes 2/3).
 *
 * The payload is a uniform stamp (every byte = same value, changing each write)
 * so readers can PROVE a torn read: any mixed bytes = corrupted playback.
 *
 * Usage:  ./voice_recorder [-p] [-d usec_per_chunk] [-i alarm_interval_s] [-f dropout_per_1000]
 *   -p  pin threads to CPU 0
 *   -d  delay between 64-byte chunks while writing (default: mode1 1500 us sleep,
 *       mode2/3 600 us BUSY-spin => ~38 ms lock hold, matching Ci=40 ms).
 *       Use -d 2000 to make the inversion easy to reproduce (~128 ms hold).
 *   -i  seconds between scheduled alarms (default 10)
 *   -f  mic dropout starts per 1000 samples (default 2; 0 = never)
 */
#include "alarmcare_common.h"
#include <signal.h>
#include <cmath>

#define MIC_PERIOD_NS    (20LL * 1000000LL)     /* 50 Hz */
#define FRAME_SAMPLES    50                      /* 1 s per frame */
#define QDEPTH           8

struct Frame { float v[FRAME_SAMPLES]; int fault; };

static volatile sig_atomic_t g_run = 1;
static AcShared *g_s   = nullptr;
static bool      g_pin = false;

static long g_chunk_delay_us = -1;   /* -1 = choose from mode */
static long g_interval_s     = 10;
static long g_dropout_per_k  = 2;

/* intra-process frame queue (ordinary mutex: never shared between processes) */
static Frame           g_q[QDEPTH];
static int             g_qh = 0, g_qt = 0, g_qn = 0;
static pthread_mutex_t g_qm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_qc = PTHREAD_COND_INITIALIZER;

/* stats */
static uint64_t g_frames = 0, g_overruns = 0, g_faults = 0, g_spikes = 0;
static uint64_t g_max_hold_ns = 0;

static void on_signal(int) { g_run = 0; }

static bool has_flag(int argc, char **argv, const char *f)
{
    for (int i = 1; i < argc; ++i) if (strcmp(argv[i], f) == 0) return true;
    return false;
}
static long opt_long(int argc, char **argv, const char *f, long def)
{
    for (int i = 1; i + 1 < argc; ++i) if (strcmp(argv[i], f) == 0) return atol(argv[i + 1]);
    return def;
}
static void sleep_until_ns(int64_t abs_ns)
{
    struct timespec ts;
    ts.tv_sec  = abs_ns / 1000000000LL;
    ts.tv_nsec = abs_ns % 1000000000LL;
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
}

/* ---------------- Thread 1: microphone sampling producer ---------------- */
static void *producer_thread(void *)
{
    if (g_pin) ac_pin_to_cpu0();
    ac_set_priority(AC_PRIO_RECORDER);

    unsigned seed = (unsigned)ac_now_ns();
    double   phase = 0.0;
    int      zero_run = 0, dropout_left = 0, n = 0;
    Frame    f; f.fault = 0;
    int64_t  next = ac_now_ns();

    while (g_run) {
        next += MIC_PERIOD_NS;
        sleep_until_ns(next);

        float x;
        if (dropout_left > 0) {
            x = 0.0f; --dropout_left;                      /* hardware dropout: dead input */
        } else if (g_dropout_per_k > 0 && (long)(rand_r(&seed) % 1000) < g_dropout_per_k) {
            x = 0.0f; dropout_left = 10;
        } else {
            x = 0.8f * (float)sin(phase) + 0.1f * ((rand_r(&seed) % 2000) / 1000.0f - 1.0f);
            phase += 0.3;
            if (rand_r(&seed) % 100 < 2) x += 6.0f;        /* ambient noise spike */
        }

        if (x == 0.0f) { if (++zero_run >= 5) f.fault = 1; } else zero_run = 0;
        f.v[n++] = x;

        if (n == FRAME_SAMPLES) {
            pthread_mutex_lock(&g_qm);
            if (g_qn == QDEPTH) { g_qh = (g_qh + 1) % QDEPTH; --g_qn; ++g_overruns; }
            g_q[g_qt] = f; g_qt = (g_qt + 1) % QDEPTH; ++g_qn;
            pthread_cond_signal(&g_qc);
            pthread_mutex_unlock(&g_qm);
            n = 0; f.fault = 0; zero_run = 0;
        }
    }
    return nullptr;
}

/* ---------------- Thread 2: noise filter & shared-memory writer ---------------- */
static void *consumer_thread(void *)
{
    if (g_pin) ac_pin_to_cpu0();
    ac_set_priority(AC_PRIO_RECORDER);

    const bool    busy  = (g_s->mode != AC_MODE_RACE);
    const int64_t delay = (g_chunk_delay_us >= 0 ? g_chunk_delay_us
                                                 : (g_s->mode == AC_MODE_RACE ? 1500 : 600))
                          * 1000LL;
    int64_t  wake_ns = 0;
    uint64_t writes  = 0;

    while (g_run) {
        Frame fr;
        pthread_mutex_lock(&g_qm);
        while (g_qn == 0 && g_run) {
            struct timespec ts;                       /* cond_timedwait uses CLOCK_REALTIME */
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 200 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&g_qc, &g_qm, &ts);
        }
        if (g_qn == 0) { pthread_mutex_unlock(&g_qm); break; }
        fr = g_q[g_qh]; g_qh = (g_qh + 1) % QDEPTH; --g_qn;
        pthread_mutex_unlock(&g_qm);

        ++g_frames;

        if (fr.fault) {                               /* mic fault: never publish bad audio */
            ++g_faults;
            printf("[recorder] ** MIC FAULT ** dropout detected, frame discarded\n");
            fflush(stdout);
            continue;
        }

        /* low-pass filter: replace spikes with previous output, smooth the rest */
        float y = 0.0f, acc = 0.0f; int spikes = 0;
        for (int i = 0; i < FRAME_SAMPLES; ++i) {
            float x = fr.v[i];
            if (fabsf(x) > 2.0f) { x = y; ++spikes; }
            y += 0.2f * (x - y);
            acc += fabsf(y);
        }
        g_spikes += spikes;

        /* schedule management: new alarm after the previous one has had time to fire */
        const int64_t now_rt = ac_now_ns(CLOCK_REALTIME);
        if (wake_ns == 0 || now_rt >= wake_ns + 500000000LL)
            wake_ns = now_rt + g_interval_s * 1000000000LL;

        const uint8_t fill = (uint8_t)(1 + (writes % 250));    /* changes every write */

        const int64_t t0 = ac_now_ns();
        ac_write_alarm(g_s, fill, wake_ns, delay, busy);       /* LOCK HELD IN HERE */
        const uint64_t hold = (uint64_t)(ac_now_ns() - t0);
        if (hold > g_max_hold_ns) g_max_hold_ns = hold;
        ++writes;

        printf("[recorder] wrote seq=%u fill=0x%02X level=%.2f spikes_removed=%d "
               "write_time=%.1f ms next_alarm_in=%.1f s\n",
               g_s->rec.seq, fill, acc / FRAME_SAMPLES, spikes, hold / 1e6,
               (wake_ns - now_rt) / 1e9);
        fflush(stdout);
    }
    return nullptr;
}

int main(int argc, char **argv)
{
    g_pin            = has_flag(argc, argv, "-p");
    g_chunk_delay_us = opt_long(argc, argv, "-d", -1);
    g_interval_s     = opt_long(argc, argv, "-i", 10);
    g_dropout_per_k  = opt_long(argc, argv, "-f", 2);

    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);

    g_s = ac_shm_attach();
    if (!g_s) return 1;

    printf("[recorder] %s | pinned=%d | alarm every %ld s\n",
           ac_mode_name(g_s->mode), (int)g_pin, g_interval_s);
    fflush(stdout);

    pthread_t t1, t2;
    pthread_create(&t1, nullptr, producer_thread, nullptr);
    pthread_create(&t2, nullptr, consumer_thread, nullptr);

    while (g_run) sleep(1);

    pthread_cond_broadcast(&g_qc);
    pthread_join(t1, nullptr);
    pthread_join(t2, nullptr);

    printf("[recorder] FINAL frames=%llu writes=%llu mic_faults=%llu spikes_removed=%llu "
           "overruns=%llu max_write_time=%.1f ms (budget %d ms)\n",
           (unsigned long long)g_frames, (unsigned long long)g_s->stats.writes,
           (unsigned long long)g_faults, (unsigned long long)g_spikes,
           (unsigned long long)g_overruns, g_max_hold_ns / 1e6, AC_WCET_RECORDER_MS);

    munmap(g_s, sizeof(AcShared));
    return 0;
}