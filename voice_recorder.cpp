// voice_recorder.cpp — Member 2 (Single-Run / No-Loop QNX Implementation)
#include <iostream>
#include <cstring>
#include <cerrno>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include "alarmcare_common.h"

struct CapturedClip {
    char raw_msg[64];
    int  mic_level;
    int  target_sec;
    bool ready;
};

CapturedClip internal_buf = {};
pthread_mutex_t internal_mtx = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t  internal_cv  = PTHREAD_COND_INITIALIZER;
SharedAlarmState* shm = nullptr;

// Thread 1: Microphone Sampling Producer (runs once)
void* producer_thread(void*) {
    int mic_amplitude = 75; // Set to 0 to test mic hardware dropout detection
    const char* raw_voice = "Wake up! Morning lecture starts soon [NOISE_SPIKE]";

    pthread_mutex_lock(&internal_mtx);
    if (mic_amplitude == 0) {
        std::cout << "[Producer] Mic hardware dropout detected! Recording aborted.\n";
        internal_buf.mic_level = 0;
    } else {
        std::strncpy(internal_buf.raw_msg, raw_voice, sizeof(internal_buf.raw_msg) - 1);
        internal_buf.raw_msg[sizeof(internal_buf.raw_msg) - 1] = '\0';
        internal_buf.mic_level = mic_amplitude;
        internal_buf.target_sec = static_cast<int>(time(nullptr)) + 5; // Due in 5 seconds
        std::cout << "[Producer] Captured raw voice clip.\n";
    }
    internal_buf.ready = true;
    pthread_cond_signal(&internal_cv);
    pthread_mutex_unlock(&internal_mtx);

    return nullptr;
}

// Thread 2: Noise-Filtering & Shared Memory Consumer (runs once)
void* consumer_thread(void*) {
    char clean_msg[64];
    int  target_time = 0;

    // 1. Wait for Producer thread to finish
    pthread_mutex_lock(&internal_mtx);
    while (!internal_buf.ready) {
        pthread_cond_wait(&internal_cv, &internal_mtx);
    }

    // Exit cleanly if Producer flagged a mic fault
    if (internal_buf.mic_level == 0) {
        pthread_mutex_unlock(&internal_mtx);
        return nullptr;
    }

    std::strncpy(clean_msg, internal_buf.raw_msg, sizeof(clean_msg));
    target_time = internal_buf.target_sec;
    pthread_mutex_unlock(&internal_mtx);

    // 2. Noise filter: strip "[NOISE_SPIKE]" artifact from voice payload
    char* noise_pos = std::strstr(clean_msg, " [NOISE_SPIKE]");
    if (noise_pos != nullptr) {
        *noise_pos = '\0';
    }

    // 3. Write to SharedAlarmState (MODE 1 = unlocked, MODE 2/3 = locked)
    if (MODE != 1) {
        pthread_mutex_lock(&shm->mtx);
    }

    shm->valid = false;
    shm->target_sec = target_time;

    // Split write with 15 ms pause (within Ci = 40 ms) to test race/priority inversion
    std::memset(shm->voice_text, 0, sizeof(shm->voice_text));
    std::strncpy(shm->voice_text, clean_msg, 12);
    usleep(15000);
    std::strncpy(shm->voice_text, clean_msg, sizeof(shm->voice_text) - 1);

    shm->valid = true;

    if (MODE != 1) {
        pthread_mutex_unlock(&shm->mtx);
    }

    std::cout << "[Consumer][MODE " << MODE << "] Published: \""
              << shm->voice_text << "\" (target_sec=" << target_time << ")\n";
    return nullptr;
}

int main() {
    // 1. Set QNX SCHED_FIFO Priority 10 (Task T4)
    struct sched_param param{};
    param.sched_priority = 10;
    sched_setscheduler(0, SCHED_FIFO, &param);

    // 2. Open existing /alarmcare_shm or create if running standalone
    bool created = false;
    int fd = shm_open(SHM_NAME, O_RDWR, 0666);
    if (fd == -1 && errno == ENOENT) {
        fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
        if (fd != -1) {
            ftruncate(fd, sizeof(SharedAlarmState));
            created = true;
        }
    }
    if (fd == -1) {
        perror("shm_open failed");
        return 1;
    }

    shm = static_cast<SharedAlarmState*>(
        mmap(nullptr, sizeof(SharedAlarmState), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)
    );
    close(fd);

    // 3. Initialize mutex only if running standalone without wake_actuator
    if (created) {
        std::memset(shm, 0, sizeof(SharedAlarmState));
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
        if (MODE == 3) {
            pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
        }
        pthread_mutex_init(&shm->mtx, &attr);
        pthread_mutexattr_destroy(&attr);
    }

    std::cout << "[voice_recorder] Started single-run capture (Priority 10, MODE " << MODE << ")\n";

    // 4. Run Producer and Consumer once and wait for both to finish
    pthread_t prod_tid, cons_tid;
    pthread_create(&cons_tid, nullptr, consumer_thread, nullptr);
    pthread_create(&prod_tid, nullptr, producer_thread, nullptr);

    pthread_join(prod_tid, nullptr);
    pthread_join(cons_tid, nullptr);

    munmap(shm, sizeof(SharedAlarmState));
    std::cout << "[voice_recorder] Done.\n";
    return 0;
}