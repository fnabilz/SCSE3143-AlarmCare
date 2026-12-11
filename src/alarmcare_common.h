/*
 * alarmcare_common.h
 * SCSE 3143 - AlarmCare: shared definitions for all four QNX Neutrino processes
 *   alarm_scheduler, voice_recorder, peer_sync_service, wake_actuator
 *
 * Header-only. Build each process with:  qcc -Vgcc_ntox86_64 -o <name> <name>.cpp
 * (adjust -V target to match your QNX VM)
 *
 * Operating modes (stored in shared memory so ALL processes agree):
 *   MODE 1 = baseline race   : NO locking on the alarm record  -> torn reads
 *   MODE 2 = plain mutex     : process-shared mutex, NO PI     -> priority inversion
 *   MODE 3 = PRIO_INHERIT    : process-shared mutex WITH PI    -> resolved
 *
 * Only wake_actuator creates the shared memory and picks the mode (-m 1|2|3).
 * The other three processes attach and read the mode from shared memory.
 */
#ifndef ALARMCARE_COMMON_H
#define ALARMCARE_COMMON_H

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <ctime>

#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/netmgr.h>
#include <sys/dispatch.h>

/* Set to 0 if your QNX version lacks robust mutexes */
#ifndef ALARMCARE_USE_ROBUST
#define ALARMCARE_USE_ROBUST 1
#endif

/* ------------------------------------------------------------------ */
/* Names                                                               */
/* ------------------------------------------------------------------ */
#define AC_SHM_NAME        "/alarmcare_shm"
#define AC_CHANNEL_NAME    "alarmcare_actuator"   /* name_attach() / name_open() */

/* ------------------------------------------------------------------ */
/* Modes                                                               */
/* ------------------------------------------------------------------ */
enum AcMode : uint32_t {
    AC_MODE_RACE         = 1,
    AC_MODE_MUTEX        = 2,
    AC_MODE_PRIO_INHERIT = 3
};

static inline const char *ac_mode_name(uint32_t m)
{
    switch (m) {
    case AC_MODE_RACE:         return "MODE 1: no mutex (race condition)";
    case AC_MODE_MUTEX:        return "MODE 2: plain mutex (priority inversion)";
    case AC_MODE_PRIO_INHERIT: return "MODE 3: PTHREAD_PRIO_INHERIT (resolved)";
    default:                   return "UNKNOWN MODE";
    }
}

/* ------------------------------------------------------------------ */
/* Pulse codes (user codes must lie in _PULSE_CODE_MINAVAIL.._MAXAVAIL) */
/* ------------------------------------------------------------------ */
#define AC_PULSE_WAKE_UP   (_PULSE_CODE_MINAVAIL + 1)
#define AC_PULSE_DISMISS   (_PULSE_CODE_MINAVAIL + 2)
#define AC_PULSE_SNOOZE    (_PULSE_CODE_MINAVAIL + 3)
#define AC_PULSE_SHUTDOWN  (_PULSE_CODE_MINAVAIL + 4)

/* ------------------------------------------------------------------ */
/* Task timing parameters (ms) - from the architecture document        */
/* ------------------------------------------------------------------ */
#define AC_PRIO_ACTUATOR   25   /* tau1  wake_actuator       */
#define AC_PRIO_SCHEDULER  20   /* tau2  alarm_scheduler     */
#define AC_PRIO_SYNC       15   /* tau3  peer_sync_service   */
#define AC_PRIO_RECORDER   10   /* tau4  voice_recorder      */

#define AC_PERIOD_ACTUATOR_MS   50
#define AC_PERIOD_SCHEDULER_MS  100
#define AC_PERIOD_SYNC_MS       500
#define AC_PERIOD_RECORDER_MS   1000

#define AC_WCET_ACTUATOR_MS     5
#define AC_WCET_SCHEDULER_MS    12
#define AC_WCET_SYNC_MS         80
#define AC_WCET_RECORDER_MS     40

/* Deadlines equal periods (Di = Ti) */

/* ------------------------------------------------------------------ */
/* Shared memory layout                                                */
/* ------------------------------------------------------------------ */
#define AC_PAYLOAD_SIZE    4096
#define AC_CHUNK_SIZE      64            /* writer fills the payload in chunks */
#define AC_SHM_MAGIC       0xA1A2CA7Eu

struct AcAlarmRecord {
    uint32_t seq;                        /* incremented on every completed write   */
    uint32_t payload_len;
    int64_t  wake_time_ns;               /* CLOCK_REALTIME ns of scheduled wake-up */
    uint8_t  payload[AC_PAYLOAD_SIZE];   /* simulated voice data: ALL bytes equal
                                            to one fill value when intact          */
};

struct AcStats {
    uint64_t writes;                     /* voice_recorder completed writes        */
    uint64_t reads;                      /* reads by scheduler + actuator          */
    uint64_t torn_reads;                 /* reads that saw mixed fill values       */
    uint64_t pulses_sent;                /* alarm_scheduler                        */
    uint64_t pulses_received;            /* wake_actuator                          */
    uint64_t deadline_misses;            /* wake_actuator latency > Di             */
    uint64_t max_lock_wait_ns;           /* worst time spent waiting for the lock  */
    uint64_t max_wake_latency_ns;        /* pulse sent -> actuator running         */
};

struct AcShared {
    uint32_t        magic;               /* set LAST by creator (release store)    */
    uint32_t        mode;                /* AcMode                                 */
    pthread_mutex_t lock;                /* process-shared; protocol depends mode  */
    int64_t         last_trigger_ns;     /* CLOCK_MONOTONIC when pulse was sent    */
    AcAlarmRecord   rec;
    AcStats         stats;
};

/* ------------------------------------------------------------------ */
/* Small utilities                                                     */
/* ------------------------------------------------------------------ */
static inline int64_t ac_now_ns(clockid_t clk = CLOCK_MONOTONIC)
{
    struct timespec ts;
    clock_gettime(clk, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* Busy-wait: thread stays RUNNABLE, so it can be preempted while holding the
 * lock. This is what makes priority inversion observable. */
static inline void ac_spin_ns(int64_t ns)
{
    const int64_t end = ac_now_ns() + ns;
    while (ac_now_ns() < end) { /* spin */ }
}

/* Sleep-based delay: yields the CPU. Fine for widening the race window. */
static inline void ac_sleep_ns(int64_t ns)
{
    struct timespec ts;
    ts.tv_sec  = ns / 1000000000LL;
    ts.tv_nsec = ns % 1000000000LL;
    nanosleep(&ts, nullptr);
}

static inline void ac_atomic_max(uint64_t *dst, uint64_t v)
{
    uint64_t cur = __atomic_load_n(dst, __ATOMIC_RELAXED);
    while (v > cur &&
           !__atomic_compare_exchange_n(dst, &cur, v, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        /* cur reloaded by CAS */
    }
}

static inline void ac_atomic_inc(uint64_t *dst)
{
    __atomic_fetch_add(dst, 1, __ATOMIC_RELAXED);
}

/* Set the CALLING THREAD to SCHED_FIFO at the given priority. Returns 0 on ok.
 * Call it from every thread (each thread has its own priority). */
static inline int ac_set_priority(int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

/* Pin the calling thread to CPU 0. Needed to reproduce priority inversion on
 * a multi-core VM. Alternative: launch with `on -C 0 ./process`. */
static inline void ac_pin_to_cpu0(void)
{
    ThreadCtl(_NTO_TCTL_RUNMASK, (void *)0x1);
}

/* Parse "-m N" from argv (used by wake_actuator only). */
static inline uint32_t ac_parse_mode(int argc, char **argv, uint32_t def)
{
    for (int i = 1; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "-m") == 0) {
            int m = atoi(argv[i + 1]);
            if (m >= 1 && m <= 3) return (uint32_t)m;
        }
    }
    return def;
}

/* ------------------------------------------------------------------ */
/* Shared memory: create (actuator) and attach (everyone else)         */
/* ------------------------------------------------------------------ */
static inline int ac_mutex_init(AcShared *s, uint32_t mode)
{
    pthread_mutexattr_t attr;
    int rc = pthread_mutexattr_init(&attr);
    if (rc) return rc;

    rc = pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    if (!rc && mode == AC_MODE_PRIO_INHERIT)
        rc = pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
    else if (!rc)
        rc = pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_NONE);
#if ALARMCARE_USE_ROBUST
    if (!rc) rc = pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
#endif
    if (!rc) rc = pthread_mutex_init(&s->lock, &attr);
    pthread_mutexattr_destroy(&attr);
    return rc;
}

/* wake_actuator calls this ONCE, before the others can proceed. */
static inline AcShared *ac_shm_create(uint32_t mode)
{
    shm_unlink(AC_SHM_NAME);             /* start clean after a previous run */
    int fd = shm_open(AC_SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (fd < 0) { perror("shm_open(create)"); return nullptr; }

    if (ftruncate(fd, sizeof(AcShared)) != 0) {
        perror("ftruncate"); close(fd); return nullptr;
    }
    void *p = mmap(nullptr, sizeof(AcShared), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { perror("mmap"); return nullptr; }

    AcShared *s = (AcShared *)p;
    memset(s, 0, sizeof(*s));
    s->mode = mode;
    s->rec.payload_len = AC_PAYLOAD_SIZE;   /* payload zero-filled = intact */

    if (ac_mutex_init(s, mode) != 0) {
        fprintf(stderr, "ac_mutex_init failed\n");
        return nullptr;
    }
    /* publish: everyone else waits for this value */
    __atomic_store_n(&s->magic, AC_SHM_MAGIC, __ATOMIC_RELEASE);
    return s;
}

/* Other three processes: retry until the actuator has created and published
 * the region. Avoids launch-order races. Returns nullptr on timeout. */
static inline AcShared *ac_shm_attach(int timeout_s = 30)
{
    for (int i = 0; i < timeout_s * 10; ++i) {
        int fd = shm_open(AC_SHM_NAME, O_RDWR, 0666);
        if (fd >= 0) {
            struct stat st;
            /* size check avoids SIGBUS if we open before ftruncate() */
            if (fstat(fd, &st) == 0 && (size_t)st.st_size >= sizeof(AcShared)) {
                void *p = mmap(nullptr, sizeof(AcShared),
                               PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                close(fd);
                if (p != MAP_FAILED) {
                    AcShared *s = (AcShared *)p;
                    if (__atomic_load_n(&s->magic, __ATOMIC_ACQUIRE) == AC_SHM_MAGIC)
                        return s;
                    munmap(p, sizeof(AcShared));
                }
            } else {
                close(fd);
            }
        }
        usleep(100 * 1000);
    }
    fprintf(stderr, "ac_shm_attach: timed out waiting for wake_actuator\n");
    return nullptr;
}

/* ------------------------------------------------------------------ */
/* Lock helpers. MODE 1 = deliberately NO locking.                     */
/* ------------------------------------------------------------------ */
static inline int ac_lock(AcShared *s)
{
    if (s->mode == AC_MODE_RACE) return 0;

    const int64_t t0 = ac_now_ns();
    int rc = pthread_mutex_lock(&s->lock);
#if ALARMCARE_USE_ROBUST
    if (rc == EOWNERDEAD) {              /* previous owner died holding the lock */
        pthread_mutex_consistent(&s->lock);
        rc = 0;
    }
#endif
    ac_atomic_max(&s->stats.max_lock_wait_ns, (uint64_t)(ac_now_ns() - t0));
    return rc;
}

static inline void ac_unlock(AcShared *s)
{
    if (s->mode == AC_MODE_RACE) return;
    pthread_mutex_unlock(&s->lock);
}

/* ------------------------------------------------------------------ */
/* Alarm record access                                                 */
/* ------------------------------------------------------------------ */

/* voice_recorder: write the payload as AC_CHUNK_SIZE pieces, all set to `fill`.
 * chunk_delay_ns > 0 stretches the write so readers can catch it half-done.
 *   busy = false : sleep between chunks (widens race window, mode 1)
 *   busy = true  : spin between chunks  (stays runnable -> preemptible while
 *                  holding the lock, needed for the mode 2 inversion demo) */
static inline void ac_write_alarm(AcShared *s, uint8_t fill, int64_t wake_time_ns,
                                  int64_t chunk_delay_ns, bool busy)
{
    ac_lock(s);

    for (size_t off = 0; off < AC_PAYLOAD_SIZE; off += AC_CHUNK_SIZE) {
        memset(&s->rec.payload[off], fill, AC_CHUNK_SIZE);
        if (chunk_delay_ns > 0) {
            if (busy) ac_spin_ns(chunk_delay_ns);
            else      ac_sleep_ns(chunk_delay_ns);
        }
    }
    s->rec.payload_len  = AC_PAYLOAD_SIZE;
    s->rec.wake_time_ns = wake_time_ns;
    s->rec.seq++;

    ac_unlock(s);
    ac_atomic_inc(&s->stats.writes);
}

/* scheduler / actuator: copy the record out and check it for tearing.
 * Returns true if intact, false if torn (also counted in stats). */
static inline bool ac_read_alarm(AcShared *s, AcAlarmRecord *out)
{
    ac_lock(s);
    memcpy(out, &s->rec, sizeof(*out));
    ac_unlock(s);

    bool intact = true;
    const uint32_t n = out->payload_len <= AC_PAYLOAD_SIZE ? out->payload_len
                                                           : AC_PAYLOAD_SIZE;
    for (uint32_t i = 1; i < n; ++i) {
        if (out->payload[i] != out->payload[0]) { intact = false; break; }
    }
    ac_atomic_inc(&s->stats.reads);
    if (!intact) ac_atomic_inc(&s->stats.torn_reads);
    return intact;
}

/* ------------------------------------------------------------------ */
/* Pulse helpers                                                       */
/* ------------------------------------------------------------------ */

/* alarm_scheduler: connect to the actuator's named channel (retries). */
static inline int ac_pulse_connect(int timeout_s = 30)
{
    for (int i = 0; i < timeout_s * 10; ++i) {
        int coid = name_open(AC_CHANNEL_NAME, 0);
        if (coid != -1) return coid;
        usleep(100 * 1000);
    }
    fprintf(stderr, "ac_pulse_connect: timed out\n");
    return -1;
}

/* alarm_scheduler: non-blocking wake-up pulse. Records the send time so the
 * actuator can compute trigger-to-run latency.
 *
 * NOTE for wake_actuator: a receiver normally adopts the priority of the
 * pulse/sender unless its channel uses _NTO_CHF_FIXED_PRIORITY, so re-assert
 * ac_set_priority(AC_PRIO_ACTUATOR) after each MsgReceivePulse() if needed. */
static inline int ac_send_wake_pulse(AcShared *s, int coid)
{
    __atomic_store_n(&s->last_trigger_ns, ac_now_ns(), __ATOMIC_RELEASE);
    int rc = MsgSendPulse(coid, AC_PRIO_ACTUATOR, AC_PULSE_WAKE_UP, (int)s->rec.seq);
    if (rc == 0) ac_atomic_inc(&s->stats.pulses_sent);
    return rc;
}

/* wake_actuator: call right after receiving AC_PULSE_WAKE_UP. Returns latency. */
static inline int64_t ac_note_wake_latency(AcShared *s)
{
    const int64_t lat =
        ac_now_ns() - __atomic_load_n(&s->last_trigger_ns, __ATOMIC_ACQUIRE);
    ac_atomic_inc(&s->stats.pulses_received);
    ac_atomic_max(&s->stats.max_wake_latency_ns, (uint64_t)lat);
    if (lat > (int64_t)AC_PERIOD_ACTUATOR_MS * 1000000LL)   /* Di = 50 ms */
        ac_atomic_inc(&s->stats.deadline_misses);
    return lat;
}

/* ------------------------------------------------------------------ */
/* Reporting                                                           */
/* ------------------------------------------------------------------ */
static inline void ac_print_stats(const AcShared *s)
{
    const AcStats &t = s->stats;
    printf("---- AlarmCare stats | %s ----\n", ac_mode_name(s->mode));
    printf(" writes            : %llu\n", (unsigned long long)t.writes);
    printf(" reads             : %llu\n", (unsigned long long)t.reads);
    printf(" TORN reads        : %llu\n", (unsigned long long)t.torn_reads);
    printf(" pulses sent/recv  : %llu / %llu\n",
           (unsigned long long)t.pulses_sent, (unsigned long long)t.pulses_received);
    printf(" deadline misses   : %llu\n", (unsigned long long)t.deadline_misses);
    printf(" max lock wait     : %.3f ms\n", t.max_lock_wait_ns / 1e6);
    printf(" max wake latency  : %.3f ms\n", t.max_wake_latency_ns / 1e6);
    fflush(stdout);
}

#endif /* ALARMCARE_COMMON_H */