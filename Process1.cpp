#include <iostream>
#include <cstdlib>
#include <ctime>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <sys/neutrino.h>

using namespace std;

// =========================================================================
// SELECT MODE TO DEMO:
// 1 = Violating Mutual Exclusion (no mutex -> torn multi-modal packet)
// 2 = Priority Inversion (standard mutex -> background task delays sensor)
// 3 = QNX Resolution (PTHREAD_PRIO_INHERIT -> deterministic & safe)
// =========================================================================
#define RUN_MODE 1

constexpr int RING_SIZE = 8;
constexpr int8_t PULSE_TIMER_TICK   = _PULSE_CODE_MINAVAIL + 1;
constexpr int8_t PULSE_WAKE_ANOMALY = _PULSE_CODE_MINAVAIL + 2;
constexpr int8_t PULSE_SENSOR_FAULT = _PULSE_CODE_MINAVAIL + 3;

struct SensorPacket {
    int   sample_id;
    int   rtc_sec;          // Sensor 1: Real-Time Clock (seconds)
    float filtered_mic_db;  // Sensor 2: Filtered Microphone level (dB)
    bool  alarm_due;        // Context-aware trigger (RTC due AND user asleep)
    int   checksum;         // Detects torn/corrupted writes in Mode 1
};

// Shared Ring Buffer (Producer: Member 1 Sensor Node | Consumer: Logger/Actuator)
SensorPacket    g_ring[RING_SIZE];
int             g_head  = 0;
int             g_tail  = 0;
int             g_count = 0;
pthread_mutex_t g_ring_mutex;

int g_actuator_coid = -1; // Connection ID to Actuator channel

int calcChecksum(const SensorPacket& p) {
    return p.sample_id + p.rtc_sec + static_cast<int>(p.filtered_mic_db) + (p.alarm_due ? 100 : 0);
}

// -------------------------------------------------------------------------
// MEMBER 1: Multi-Modal Edge Sensor Node (High Priority P20)
// -------------------------------------------------------------------------
void* sensorNodeThread(void* arg) {
    // 1. Setup QNX Channel + POSIX Periodic Timer (CLOCK_MONOTONIC, 1s period)
    int chid = ChannelCreate(0);
    int self_coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);

    struct sigevent event{};
    SIGEV_PULSE_INIT(&event, self_coid, SIGEV_PULSE_PRIO_INHERIT, PULSE_TIMER_TICK, 0);

    timer_t timer_id{};
    timer_create(CLOCK_MONOTONIC, &event, &timer_id);

    struct itimerspec itime{};
    itime.it_value.tv_sec    = 1;
    itime.it_interval.tv_sec = 1;
    timer_settime(timer_id, 0, &itime, nullptr);

    int   sample_id           = 0;
    int   rtc_sec             = 0;
    int   peer_target_sec     = 5;     // Peer #102 scheduled alarm for t = 5s
    float prev_filtered_db    = 35.0f; // Baseline sleeping room noise (~35 dB)
    bool  alarm_already_fired = false;
    struct _pulse pulse{};

    cout << "[M1 sensor_node] Multi-modal RTC + Mic Sensor started (Peer alarm at t="
         << peer_target_sec << "s)..." << endl;

    while (sample_id < 8) {
        int rcvid = MsgReceivePulse(chid, &pulse, sizeof(pulse), nullptr);
        if (rcvid == 0 && pulse.code == PULSE_TIMER_TICK) {
            sample_id++;
            rtc_sec++;

            // 2. Multi-Modal Sensor Sampling + Injected Noise & Faults
            float raw_mic_db = 32.0f + static_cast<float>(rand() % 10); // Quiet room (32-41 dB)

            if (sample_id == 3) {
                raw_mic_db = 68.0f;   // Inject sudden ambient noise spike (e.g., door slam)
            } else if (sample_id == 7) {
                raw_mic_db = -999.0f; // Inject Microphone ADC/hardware fault
            }

            // Context-Aware Low-Pass Filter (prevents brief noise spikes from faking "user awake")
            float filtered_db = (raw_mic_db < 0.0f)
                                ? raw_mic_db
                                : (0.6f * raw_mic_db + 0.4f * prev_filtered_db);
            if (raw_mic_db >= 0.0f) {
                prev_filtered_db = filtered_db;
            }

            // Context fusion: Alarm triggers ONLY if RTC reached peer target AND user is still asleep (<55 dB)
            bool user_asleep = (filtered_db >= 0.0f && filtered_db < 55.0f);
            bool alarm_due   = (rtc_sec >= peer_target_sec && user_asleep && !alarm_already_fired);
            if (alarm_due) {
                alarm_already_fired = true;
            }

            // 3. Ring Buffer Producer (protected by pthread_mutex_t in Modes 2 & 3)
        #if RUN_MODE != 1
            pthread_mutex_lock(&g_ring_mutex);
        #endif
            if (g_count < RING_SIZE) {
                g_ring[g_head].sample_id       = sample_id;
                g_ring[g_head].rtc_sec         = rtc_sec;
                usleep(150000); // Write window to expose torn reads in Mode 1
                g_ring[g_head].filtered_mic_db = filtered_db;
                g_ring[g_head].alarm_due       = alarm_due;
                g_ring[g_head].checksum        = calcChecksum(g_ring[g_head]);

                g_head = (g_head + 1) % RING_SIZE;
                g_count++;
            }
        #if RUN_MODE != 1
            pthread_mutex_unlock(&g_ring_mutex);
        #endif

            cout << "[M1 sensor_node] Tick #" << sample_id
                 << " | RTC=" << rtc_sec << "s"
                 << " | RawMic=" << raw_mic_db << "dB"
                 << " | FilteredMic=" << filtered_db << "dB"
                 << " | AlarmDue=" << alarm_due << endl;

            // 4. QNX Pulses (MsgSendPulse) for Faults & Wake-Up Anomaly Interrupts
            if (raw_mic_db < 0.0f) {
                cout << "   -> [PULSE] Mic hardware fault! MsgSendPulse(PULSE_SENSOR_FAULT)" << endl;
                if (g_actuator_coid != -1) {
                    MsgSendPulse(g_actuator_coid, -1, PULSE_SENSOR_FAULT, sample_id);
                }
            } else if (alarm_due) {
                cout << "   -> [PULSE] Peer alarm due & user asleep! MsgSendPulse(PULSE_WAKE_ANOMALY)" << endl;
                if (g_actuator_coid != -1) {
                    MsgSendPulse(g_actuator_coid, -1, PULSE_WAKE_ANOMALY, rtc_sec);
                }
            }
        }
    }

    timer_delete(timer_id);
    return nullptr;
}

// -------------------------------------------------------------------------
// CONSUMER / LOGGER THREAD (Low Priority P10): Reads Ring Buffer
// -------------------------------------------------------------------------
void* ringConsumerThread(void* arg) {
    int read_count = 0;
    while (read_count < 8) {
        usleep(1100000); // Reads during sensor_node's write window in Mode 1

    #if RUN_MODE != 1
        pthread_mutex_lock(&g_ring_mutex);
    #endif
        if (g_count > 0) {
            SensorPacket pkt = g_ring[g_tail];
            g_tail = (g_tail + 1) % RING_SIZE;
            g_count--;
            read_count++;

            if (pkt.checksum != calcChecksum(pkt)) {
                cout << "   [Consumer] ERROR: Torn/Corrupted packet #" << pkt.sample_id
                     << " (Mutual Exclusion Violated!)" << endl;
            }
        }
    #if RUN_MODE != 1
        pthread_mutex_unlock(&g_ring_mutex);
    #endif
    }
    return nullptr;
}

// -------------------------------------------------------------------------
// BACKGROUND SYNC THREAD (Medium Priority P15): Triggers Priority Inversion
// -------------------------------------------------------------------------
void* mediumBackgroundThread(void* arg) {
    sleep(3);
    time_t end = time(nullptr) + 2;
    while (time(nullptr) < end) {} // Burns CPU for 2s at Priority 15
    return nullptr;
}

void createRTThread(pthread_t* tid, int priority, void* (*func)(void*)) {
    pthread_attr_t attr;
    struct sched_param param{};
    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
    param.sched_priority = priority;
    pthread_attr_setschedparam(&attr, &param);
    pthread_create(tid, &attr, func, nullptr);
    pthread_attr_destroy(&attr);
}

int main() {
    pthread_mutexattr_t mattr;
    pthread_mutexattr_init(&mattr);
#if RUN_MODE == 3
    pthread_mutexattr_setprotocol(&mattr, PTHREAD_PRIO_INHERIT);
#endif
    pthread_mutex_init(&g_ring_mutex, &mattr);
    pthread_mutexattr_destroy(&mattr);

    pthread_t t_sensor, t_consumer, t_med;
    createRTThread(&t_consumer, 10, ringConsumerThread);
    createRTThread(&t_med,      15, mediumBackgroundThread);
    createRTThread(&t_sensor,   20, sensorNodeThread);

    pthread_join(t_sensor, nullptr);
    pthread_join(t_consumer, nullptr);
    pthread_join(t_med, nullptr);

    pthread_mutex_destroy(&g_ring_mutex);
    return 0;
}