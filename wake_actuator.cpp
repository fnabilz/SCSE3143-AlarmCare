/*
 * wake_actuator.cpp  --  MEMBER 4  (tau1: Ti=50 ms, Ci=5 ms, Di=50 ms, P=25)
 *
 * Hard real-time audio & haptic actuator.
 *  - Creates /alarmcare_shm + the process-shared mutex (mode chosen with -m)
 *  - Registers the named channel and blocks at 0% CPU in MsgReceivePulse()
 *  - Thread 1 (P25): pulse listener & playback, measures wake latency / WCET
 *  - Thread 2 (P25): user dismissal & snooze monitor (keys: d=dismiss s=snooze
 *                    p=stats q=quit; auto-dismisses after 3 s for unattended runs)
 *
 * Usage:  ./wake_actuator -m <1|2|3> [-p]
 *           -m  mode (1 race, 2 plain mutex, 3 priority inheritance). Default 3
 *           -p  pin all threads to CPU 0 (needed to show priority inversion)
 * START THIS PROCESS FIRST. Run as root (SCHED_FIFO needs it).
 */
#include "alarmcare_common.h"
#include <signal.h>
#include <sys/select.h>

#define AUTO_DISMISS_NS  (3LL * 1000000000LL)
#define SNOOZE_NS        (5LL * 1000000000LL)

static volatile sig_atomic_t g_run = 1;
static AcShared      *g_s         = nullptr;
static name_attach_t *g_att       = nullptr;
static int            g_self_coid = -1;
static bool           g_pin       = false;

/* playback / user state (shared by the two threads) */
static int      g_playing         = 0;
static int64_t  g_play_start_ns   = 0;
static int64_t  g_snooze_until_ns = 0;

/* local WCET bookkeeping (listener thread only) */
static uint64_t g_activations = 0;
static uint64_t g_wcet_max_ns = 0;

static void on_signal(int) { g_run = 0; }

static bool has_flag(int argc, char **argv, const char *f)
{
    for (int i = 1; i < argc; ++i) if (strcmp(argv[i], f) == 0) return true;
    return false;
}

/* ---------------- Thread 1: pulse listener & playback ---------------- */
static void *listener_thread(void *)
{
    if (g_pin) ac_pin_to_cpu0();
    if (ac_set_priority(AC_PRIO_ACTUATOR) != 0)
        fprintf(stderr, "[actuator] WARNING: cannot set SCHED_FIFO %d (run as root)\n",
                AC_PRIO_ACTUATOR);

    struct _pulse pulse;
    while (g_run) {
        /* blocks passively: 0% CPU until a pulse arrives */
        int rcvid = MsgReceivePulse(g_att->chid, &pulse, sizeof(pulse), nullptr);
        if (rcvid == -1) {
            if (errno == EINTR) continue;
            perror("MsgReceivePulse");
            break;
        }
        /* a receiver may adopt the sender's priority: re-assert ours */
        ac_set_priority(AC_PRIO_ACTUATOR);

        switch (pulse.code) {
        case AC_PULSE_WAKE_UP: {
            const int64_t t_start = ac_now_ns();

            AcAlarmRecord rec;
            const bool intact = ac_read_alarm(g_s, &rec);    /* may block on lock */
            const int64_t lat = ac_note_wake_latency(g_s);    /* pulse -> data ready */

            ac_spin_ns(2 * 1000000LL);   /* speaker + vibration motor driver work */

            __atomic_store_n(&g_play_start_ns, ac_now_ns(), __ATOMIC_RELEASE);
            __atomic_store_n(&g_playing, 1, __ATOMIC_RELEASE);

            const uint64_t exec = (uint64_t)(ac_now_ns() - t_start);
            ++g_activations;
            if (exec > g_wcet_max_ns) g_wcet_max_ns = exec;

            printf("[actuator] WAKE seq=%u fill=0x%02X %s  latency=%.3f ms  exec=%.3f ms%s\n",
                   rec.seq, rec.payload[0], intact ? "intact" : "**TORN**",
                   lat / 1e6, exec / 1e6,
                   lat > (int64_t)AC_PERIOD_ACTUATOR_MS * 1000000LL ? "  ** DEADLINE MISS **" : "");
            fflush(stdout);
            break;
        }
        case AC_PULSE_SHUTDOWN:
            g_run = 0;
            break;
        case _PULSE_CODE_DISCONNECT:
            ConnectDetach(pulse.scoid);
            break;
        default:
            break;
        }
    }
    return nullptr;
}

/* ---------------- Thread 2: dismissal & snooze monitor ---------------- */
static void *user_thread(void *)
{
    if (g_pin) ac_pin_to_cpu0();
    ac_set_priority(AC_PRIO_ACTUATOR);

    bool stdin_ok = true;
    while (g_run) {
        if (stdin_ok) {
            fd_set rf; FD_ZERO(&rf); FD_SET(0, &rf);
            struct timeval tv = { 0, 100 * 1000 };
            if (select(1, &rf, nullptr, nullptr, &tv) > 0 && FD_ISSET(0, &rf)) {
                char c;
                ssize_t n = read(0, &c, 1);
                if (n == 0) {
                    stdin_ok = false;                 /* EOF (background run) */
                } else if (n == 1) {
                    if (c == 'd') {
                        __atomic_store_n(&g_playing, 0, __ATOMIC_RELEASE);
                        puts("[actuator] user DISMISSED"); fflush(stdout);
                    } else if (c == 's') {
                        __atomic_store_n(&g_playing, 0, __ATOMIC_RELEASE);
                        g_snooze_until_ns = ac_now_ns() + SNOOZE_NS;
                        puts("[actuator] user SNOOZED (5 s)"); fflush(stdout);
                    } else if (c == 'p') {
                        ac_print_stats(g_s);
                    } else if (c == 'q') {
                        g_run = 0;
                    }
                }
            }
        } else {
            ac_sleep_ns(100 * 1000000LL);
        }

        const int64_t now = ac_now_ns();

        /* unattended runs: auto-dismiss after 3 s of playback */
        if (__atomic_load_n(&g_playing, __ATOMIC_ACQUIRE) &&
            now - __atomic_load_n(&g_play_start_ns, __ATOMIC_ACQUIRE) > AUTO_DISMISS_NS) {
            __atomic_store_n(&g_playing, 0, __ATOMIC_RELEASE);
            puts("[actuator] auto-dismissed"); fflush(stdout);
        }

        /* snooze expiry: re-trigger ourselves with a wake-up pulse */
        if (g_snooze_until_ns != 0 && now >= g_snooze_until_ns) {
            g_snooze_until_ns = 0;
            __atomic_store_n(&g_s->last_trigger_ns, now, __ATOMIC_RELEASE);
            MsgSendPulse(g_self_coid, SIGEV_PULSE_PRIO_INHERIT, AC_PULSE_WAKE_UP, 0);
        }
    }
    return nullptr;
}

int main(int argc, char **argv)
{
    const uint32_t mode = ac_parse_mode(argc, argv, AC_MODE_PRIO_INHERIT);
    g_pin = has_flag(argc, argv, "-p");

    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);

    g_s = ac_shm_create(mode);
    if (!g_s) return 1;

    g_att = name_attach(nullptr, AC_CHANNEL_NAME, 0);
    if (!g_att) { perror("name_attach"); return 1; }

    g_self_coid = ConnectAttach(ND_LOCAL_NODE, 0, g_att->chid, _NTO_SIDE_CHANNEL, 0);
    if (g_self_coid == -1) { perror("ConnectAttach(self)"); return 1; }

    printf("[actuator] %s | pinned=%d | channel '%s' ready\n",
           ac_mode_name(mode), (int)g_pin, AC_CHANNEL_NAME);
    fflush(stdout);

    pthread_t t1, t2;
    pthread_create(&t1, nullptr, listener_thread, nullptr);
    pthread_create(&t2, nullptr, user_thread, nullptr);

    for (int i = 0; g_run; ++i) {
        sleep(1);
        if (i % 5 == 4) ac_print_stats(g_s);
    }

    /* wake the listener out of MsgReceivePulse */
    MsgSendPulse(g_self_coid, SIGEV_PULSE_PRIO_INHERIT, AC_PULSE_SHUTDOWN, 0);
    pthread_join(t1, nullptr);
    pthread_join(t2, nullptr);

    printf("[actuator] activations=%llu  observed WCET=%.3f ms (budget %d ms)\n",
           (unsigned long long)g_activations, g_wcet_max_ns / 1e6, AC_WCET_ACTUATOR_MS);
    ac_print_stats(g_s);

    ConnectDetach(g_self_coid);
    name_detach(g_att, 0);
    munmap(g_s, sizeof(AcShared));
    shm_unlink(AC_SHM_NAME);
    return 0;
}