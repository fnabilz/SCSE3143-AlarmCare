/*
 * alarm_scheduler.cpp  --  MEMBER 1  (tau2: Ti=100 ms, Ci=12 ms, Di=100 ms, P=20)
 *
 * Deterministic timekeeper on the receiver's edge device.
 *  - Thread 1 (P20): periodic POSIX timer (CLOCK_MONOTONIC, 100 ms) delivered as
 *                    a pulse; each tick reads the alarm record from shared memory
 *                    (under the mutex in modes 2/3) and fires a non-blocking
 *                    MsgSendPulse(PULSE_WAKE_UP) to wake_actuator when due.
 *  - Thread 2 (P19): clock-drift & fault watchdog (REALTIME vs MONOTONIC drift,
 *                    stalled-timer detection).
 *
 * Usage:  ./alarm_scheduler [-p]      (-p = pin threads to CPU 0)
 * Start AFTER wake_actuator (it retries for 30 s, so order is not critical).
 */
#include "alarmcare_common.h"
#include <signal.h>

#define PULSE_TICK            (_PULSE_CODE_MINAVAIL + 20)   /* private to this process */
#define TICK_PERIOD_NS        ((int64_t)AC_PERIOD_SCHEDULER_MS * 1000000LL)
#define DRIFT_LIMIT_NS        (50LL * 1000000LL)             /* 50 ms per second */

static volatile sig_atomic_t g_run = 1;
static AcShared *g_s         = nullptr;
static int       g_act_coid  = -1;
static bool      g_pin       = false;

/* scheduler statistics */
static uint64_t g_ticks        = 0;   /* updated by thread 1, read by thread 2 (atomic) */
static uint64_t g_max_jitter   = 0;   /* ns, |tick lateness| */
static uint64_t g_max_resp     = 0;   /* ns, tick handling time incl. lock wait */
static uint64_t g_misses       = 0;   /* handling time > Di */
static uint64_t g_fires        = 0;
static uint64_t g_clock_anoms  = 0;
static uint64_t g_timer_faults = 0;

static void on_signal(int) { g_run = 0; }

static bool has_flag(int argc, char **argv, const char *f)
{
    for (int i = 1; i < argc; ++i) if (strcmp(argv[i], f) == 0) return true;
    return false;
}

static void sleep_until_ns(int64_t abs_ns)   /* CLOCK_MONOTONIC absolute */
{
    struct timespec ts;
    ts.tv_sec  = abs_ns / 1000000000LL;
    ts.tv_nsec = abs_ns % 1000000000LL;
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
}

/* ---------------- Thread 1: periodic timer & schedule checker ---------------- */
static void *schedule_thread(void *)
{
    if (g_pin) ac_pin_to_cpu0();
    if (ac_set_priority(AC_PRIO_SCHEDULER) != 0)
        fprintf(stderr, "[scheduler] WARNING: cannot set SCHED_FIFO %d (run as root)\n",
                AC_PRIO_SCHEDULER);

    /* private channel receiving the timer's pulse */
    const int chid = ChannelCreate(0);
    const int coid = ConnectAttach(ND_LOCAL_NODE, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (chid == -1 || coid == -1) { perror("channel/connect"); g_run = 0; return nullptr; }

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, AC_PRIO_SCHEDULER, PULSE_TICK, 0);

    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) {
        perror("timer_create"); g_run = 0; return nullptr;
    }
    struct itimerspec its;
    its.it_value.tv_sec  = 0;
    its.it_value.tv_nsec = (long)TICK_PERIOD_NS;
    its.it_interval      = its.it_value;

    const int64_t start = ac_now_ns();
    timer_settime(tid, 0, &its, nullptr);

    int64_t  fired_wake = 0;     /* wake_time_ns we already fired for */
    uint64_t n = 0;
    struct _pulse pulse;

    while (g_run) {
        int rcvid = MsgReceivePulse(chid, &pulse, sizeof(pulse), nullptr);
        if (rcvid == -1) { if (errno == EINTR) continue; perror("MsgReceivePulse"); break; }
        if (pulse.code != PULSE_TICK) continue;

        const int64_t t_tick = ac_now_ns();
        ++n;
        __atomic_store_n(&g_ticks, n, __ATOMIC_RELEASE);

        /* jitter: how late did this tick run vs. the ideal grid? */
        int64_t jit = t_tick - (start + (int64_t)n * TICK_PERIOD_NS);
        if (jit < 0) jit = -jit;
        if ((uint64_t)jit > g_max_jitter) g_max_jitter = (uint64_t)jit;

        /* read the alarm record (this is where the mutex is contended) */
        AcAlarmRecord rec;
        const bool intact = ac_read_alarm(g_s, &rec);
        if (!intact) {
            printf("[scheduler] ** TORN READ ** seq=%u (record changed mid-read)\n", rec.seq);
        }

        const int64_t now_rt = ac_now_ns(CLOCK_REALTIME);
        if (rec.wake_time_ns != 0 && now_rt >= rec.wake_time_ns &&
            rec.wake_time_ns != fired_wake) {

            int rc = ac_send_wake_pulse(g_s, g_act_coid);
            if (rc != 0) {   /* fallback: some configs reject a priority above ours */
                rc = MsgSendPulse(g_act_coid, SIGEV_PULSE_PRIO_INHERIT,
                                  AC_PULSE_WAKE_UP, (int)rec.seq);
                if (rc == 0) ac_atomic_inc(&g_s->stats.pulses_sent);
            }
            fired_wake = rec.wake_time_ns;
            ++g_fires;
            printf("[scheduler] FIRE seq=%u  lateness vs. schedule=%.2f ms  rc=%d\n",
                   rec.seq, (now_rt - rec.wake_time_ns) / 1e6, rc);
            fflush(stdout);
        }

        /* handling time of this activation (includes any lock blocking) */
        const uint64_t resp = (uint64_t)(ac_now_ns() - t_tick);
        if (resp > g_max_resp) g_max_resp = resp;
        if (resp > (uint64_t)TICK_PERIOD_NS) {
            ++g_misses;
            printf("[scheduler] ** DEADLINE MISS ** tick handling took %.2f ms (Di=%d ms)\n",
                   resp / 1e6, AC_PERIOD_SCHEDULER_MS);
        }
    }

    timer_delete(tid);
    ConnectDetach(coid);
    ChannelDestroy(chid);
    return nullptr;
}

/* ---------------- Thread 2: clock-drift & fault watchdog ---------------- */
static void *watchdog_thread(void *)
{
    if (g_pin) ac_pin_to_cpu0();
    ac_set_priority(AC_PRIO_SCHEDULER - 1);

    int64_t  next = ac_now_ns();
    int64_t  prev_rt = ac_now_ns(CLOCK_REALTIME);
    int64_t  prev_mono = ac_now_ns();
    uint64_t prev_ticks = 0;
    int      sec = 0;

    while (g_run) {
        next += 1000000000LL;
        sleep_until_ns(next);

        const int64_t rt = ac_now_ns(CLOCK_REALTIME);
        const int64_t mo = ac_now_ns();

        /* clock anomaly: wall clock moved differently from the monotonic clock */
        int64_t drift = (rt - prev_rt) - (mo - prev_mono);
        if (drift < 0) drift = -drift;
        if (drift > DRIFT_LIMIT_NS) {
            ++g_clock_anoms;
            printf("[watchdog] ** CLOCK ANOMALY ** wall clock jumped by %.1f ms\n", drift / 1e6);
        }
        prev_rt = rt; prev_mono = mo;

        /* fault: the periodic timer stopped delivering ticks */
        const uint64_t t = __atomic_load_n(&g_ticks, __ATOMIC_ACQUIRE);
        if (t == prev_ticks) {
            ++g_timer_faults;
            printf("[watchdog] ** TIMER FAULT ** no ticks in the last second\n");
        }
        prev_ticks = t;

        if (++sec % 5 == 0) {
            printf("[scheduler] ticks=%llu fires=%llu max_jitter=%.2f ms max_handling=%.2f ms misses=%llu\n",
                   (unsigned long long)t, (unsigned long long)g_fires,
                   g_max_jitter / 1e6, g_max_resp / 1e6, (unsigned long long)g_misses);
        }
        fflush(stdout);
    }
    return nullptr;
}

int main(int argc, char **argv)
{
    g_pin = has_flag(argc, argv, "-p");
    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);

    g_s = ac_shm_attach();
    if (!g_s) return 1;
    g_act_coid = ac_pulse_connect();
    if (g_act_coid == -1) return 1;

    printf("[scheduler] %s | pinned=%d | attached\n", ac_mode_name(g_s->mode), (int)g_pin);
    fflush(stdout);

    pthread_t t1, t2;
    pthread_create(&t1, nullptr, schedule_thread, nullptr);
    pthread_create(&t2, nullptr, watchdog_thread, nullptr);

    while (g_run) sleep(1);

    pthread_join(t1, nullptr);
    pthread_join(t2, nullptr);

    printf("[scheduler] FINAL ticks=%llu fires=%llu max_jitter=%.2f ms max_handling=%.2f ms "
           "(WCET budget %d ms) deadline_misses=%llu clock_anomalies=%llu timer_faults=%llu\n",
           (unsigned long long)g_ticks, (unsigned long long)g_fires,
           g_max_jitter / 1e6, g_max_resp / 1e6, AC_WCET_SCHEDULER_MS,
           (unsigned long long)g_misses, (unsigned long long)g_clock_anoms,
           (unsigned long long)g_timer_faults);

    name_close(g_act_coid);
    munmap(g_s, sizeof(AcShared));
    return 0;
}