#ifndef ALARMCARE_COMMON_H
#define ALARMCARE_COMMON_H

#include <pthread.h>
#include <sys/neutrino.h>

// =========================================================================
// SELECT MODE (Recompile all 4 processes after changing):
// 1 = Race Condition (no mutex -> actuator plays partial voice message)
// 2 = Priority Inversion (normal mutex -> peer_sync_service delays alarm)
// 3 = QNX Fix (PTHREAD_PRIO_INHERIT -> clean audio & on-time alarm)
// =========================================================================
#define MODE 2

constexpr const char* SHM_NAME      = "/alarmcare_shm";
constexpr const char* ACTUATOR_NAME = "alarmcare_actuator";
constexpr int8_t      PULSE_WAKE_UP = _PULSE_CODE_MINAVAIL + 1;

struct SharedAlarmState {
    pthread_mutex_t mtx;
    int  target_sec;      // Scheduled alarm time (seconds)
    char voice_text[64];  // Recorded peer voice message
    bool valid;           // False while mid-update
};

#endif