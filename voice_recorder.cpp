// voice_recorder.cpp — Member 2 (Tailored to alarmcare_common.h)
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

// Internal Producer -> Consumer buffer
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

// Thread 1: Microphone Sampling Producer (Period = 1000 ms)
void* producer_thread(void*) {
    for (int cycle = 1; ; cycle++) {
        // Simulate microphone sampling (amplitude + raw voice text with noise tag)
        int mic_amplitude = (cycle % 5 == 0) ? 0 : 75; // Every 5th cycle simulates mic dropout
        const char* raw_voice = "Wake up! Morning lecture starts soon [NOISE_SPIKE]";

        // 1. Hardware fault detection
        if (mic_amplitude == 0) {
            std::cout << "[Producer] Cycle " << cycle << ": Mic hardware dropout! Dropped.\n";
        } else {
            // 2. Hand valid capture to Consumer thread
            pthread_mutex_lock(&internal_mtx);
            std::strncpy(internal_buf.raw_msg, raw_voice, sizeof(internal_buf.raw_msg) - 1);
            internal_buf.raw_msg[sizeof(internal_buf.raw_msg) - 1] = '\0';
            internal_buf.mic_level = mic_amplitude;
            internal_buf.target_sec = static_cast<int>(time(nullptr)) + 5; // Due in 5 seconds
            internal_buf.ready = true;
            pthread_cond_signal(&internal_cv);
            pthread_mutex_unlock(&internal_mtx);
        }

        sleep(1); // Ti = 1000 ms
    }
    return nullptr;
}

// Thread 2: Noise-Filtering & Shared Memory Consumer
void* consumer_thread(void*) {
    char clean_msg[64];
    int  target_time = 0;

    while (true) {
        // 1. Wait for Producer frame
        pthread_mutex_lock(&internal_mtx);
        while (!internal_buf.ready) {
            pthread_cond_wait(&internal_cv, &internal_mtx);
        }
        std::strncpy(clean_msg, internal_buf.raw_msg, sizeof(clean_msg));
        target_time = internal_buf.target_sec;
        internal_buf.ready = false;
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

        shm->valid = false; // Mark mid-update
        shm->target_sec = target_time;

        // Write voice_text in two chunks with a 15 ms pause (within Ci = 40 ms)
        // Exposes torn reads in MODE 1 and priority inversion in MODE 2
        std::memset(shm->voice_text, 0, sizeof(shm->voice_text));
        std::strncpy(shm->voice_text, clean_msg, 12); // First half: "Wake up! Mor"
        usleep(15000);                                // 15 ms mid-write window
        std::strncpy(shm->voice_text, clean_msg, sizeof(shm->voice_text) - 1);

        shm->valid = true; // Mark complete

        if (MODE != 1) {
            pthread_mutex_unlock(&shm->mtx);
        }

        std::cout << "[Consumer][MODE " << MODE << "] Published: \""
                  << shm->voice_text << "\" (target_sec=" << target_time << ")\n";
    }
    return nullptr;
}

int main() {
    // 1. Set QNX SCHED_FIFO Priority 10 (Task T4)
    struct sched_param param{};
    param.sched_priority = 10;
    sched_setscheduler(0, SCHED_FIFO, &param);

    // 2. Open existing /alarmcare_shm (created by wake_actuator) or create if standalone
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

    std::cout << "[voice_recorder] Started (Priority 10, MODE " << MODE << ")\n";

    // 4. Launch Producer and Consumer threads
    pthread_t prod_tid, cons_tid;
    pthread_create(&cons_tid, nullptr, consumer_thread, nullptr);
    pthread_create(&prod_tid, nullptr, producer_thread, nullptr);

    pthread_join(prod_tid, nullptr);
    pthread_join(cons_tid, nullptr);
    return 0;
}