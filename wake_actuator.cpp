#include <iostream>
#include <cstring>
#include <cstdlib>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "alarmcare_common.h"

// Forward declaration of internal threads
void* pulse_listener_thread(void* arg);
void* dismissal_monitor_thread(void* arg);

// Shared runtime variables
static SharedAlarmState* g_shm_ptr = nullptr;
static name_attach_t*    g_attach  = nullptr;
static bool              g_running = true;

// Utility function to get monotonic time in milliseconds
static uint64_t get_time_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

int main() {
    // 1. Set Process Scheduling Policy & Priority (T1: SCHED_FIFO, Priority 25)
    struct sched_param thread_sched_param;
    std::memset(&thread_sched_param, 0, sizeof(thread_sched_param));
    thread_sched_param.sched_priority = 25;

    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &thread_sched_param) != 0) {
        std::cerr << "[Member 4: Actuator] Warning: Failed to set SCHED_FIFO Priority 25\n";
    }

    std::cout << "[Member 4: Actuator] Initializing Wake Actuator Subsystem (MODE=" << MODE << ")..." << std::endl;

    // 2. Initialize Shared Memory Region
    int shm_fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (shm_fd == -1) {
        perror("[Member 4: Actuator] shm_open failed");
        return EXIT_FAILURE;
    }

    if (ftruncate(shm_fd, sizeof(SharedAlarmState)) == -1) {
        perror("[Member 4: Actuator] ftruncate failed");
        close(shm_fd);
        return EXIT_FAILURE;
    }

    g_shm_ptr = (SharedAlarmState*)mmap(NULL, sizeof(SharedAlarmState),
                                         PROT_READ | PROT_WRITE,
                                         MAP_SHARED, shm_fd, 0);
    close(shm_fd);

    if (g_shm_ptr == MAP_FAILED) {
        perror("[Member 4: Actuator] mmap failed");
        return EXIT_FAILURE;
    }

    // 3. Initialize Process-Shared Mutex according to MODE
    pthread_mutexattr_t mattr;
    pthread_mutexattr_init(&mattr);
    pthread_mutexattr_setpshared(&mattr, PTHREAD_PROCESS_SHARED);

    if (MODE == 3) {
        // Mode 3: QNX Fix - Enable Priority Inheritance
        pthread_mutexattr_setprotocol(&mattr, PTHREAD_PRIO_INHERIT);
        std::cout << "[Member 4: Actuator] Mutex configured with PTHREAD_PRIO_INHERIT (Mode 3).\n";
    } else if (MODE == 2) {
        std::cout << "[Member 4: Actuator] Mutex configured standard PTHREAD_PROCESS_SHARED (Mode 2: Priority Inversion).\n";
    } else {
        std::cout << "[Member 4: Actuator] Mode 1: Race Condition (Mutex disabled during read operations).\n";
    }

    pthread_mutex_init(&(g_shm_ptr->mtx), &mattr);
    pthread_mutexattr_destroy(&mattr);

    // Initialize state default fields
    g_shm_ptr->target_sec = 0;
    g_shm_ptr->valid = true;
    strncpy(g_shm_ptr->voice_text, "Default Wake Up Call!", sizeof(g_shm_ptr->voice_text));

    // 4. Register QNX Named Channel for Pulse Reception
    g_attach = name_attach(NULL, ACTUATOR_NAME, 0);
    if (g_attach == NULL) {
        perror("[Member 4: Actuator] name_attach failed");
        munmap(g_shm_ptr, sizeof(SharedAlarmState));
        return EXIT_FAILURE;
    }

    // 5. Spawn Internal Threads (2 Threads as specified for Member 4)
    pthread_t thread_listener, thread_dismissal;
    pthread_create(&thread_listener, NULL, pulse_listener_thread, NULL);
    pthread_create(&thread_dismissal, NULL, dismissal_monitor_thread, NULL);

    // Wait for internal worker threads
    pthread_join(thread_listener, NULL);
    pthread_join(thread_dismissal, NULL);

    // Cleanup Resources
    name_detach(g_attach, 0);
    munmap(g_shm_ptr, sizeof(SharedAlarmState));
    std::cout << "[Member 4: Actuator] Process Terminated Cleanly.\n";
    return EXIT_SUCCESS;
}

// -------------------------------------------------------------------------
// Thread 1: High-Priority Pulse Listener & Audio Playback Thread (T1)
// -------------------------------------------------------------------------
void* pulse_listener_thread(void* arg) {
    struct _pulse pulse_msg;

    std::cout << "[Thread 1: Actuator] Pulse listener thread running. Waiting on MsgReceivePulse()...\n";

    while (g_running) {
        // Passively block waiting for pulses from alarm_scheduler (0% CPU)
        int rcvid = MsgReceivePulse(g_attach->chid, &pulse_msg, sizeof(pulse_msg), NULL);
        if (rcvid == 0) {
            if (pulse_msg.code == PULSE_WAKE_UP) {
                uint64_t start_time = get_time_ms();
                std::cout << "\n[ALARM TRIGGERED] Actuator received wake pulse at T=" 
                          << start_time << " ms" << std::endl;

                char audio_buffer[64];
                bool is_valid = true;

                // Execute data retrieval protocol based on system MODE
                if (MODE == 1) {
                    // Mode 1: Race Condition (No mutex protection on read)
                    // Reads direct memory regardless of whether voice_recorder is mid-write
                    strncpy(audio_buffer, g_shm_ptr->voice_text, sizeof(audio_buffer));
                    is_valid = g_shm_ptr->valid;
                } else {
                    // Mode 2 & 3: Mutex protected read
                    pthread_mutex_lock(&(g_shm_ptr->mtx));
                    strncpy(audio_buffer, g_shm_ptr->voice_text, sizeof(audio_buffer));
                    is_valid = g_shm_ptr->valid;
                    pthread_mutex_unlock(&(g_shm_ptr->mtx));
                }

                // Play back audio & drive hardware output simulation
                std::cout << " -> Driving Haptic Vibration Motor..." << std::endl;
                if (!is_valid && MODE == 1) {
                    std::cout << " -> [AUDIO PLAYBACK CORRUPTED]: \"" << audio_buffer 
                              << "\" (Torn State Detected!)" << std::endl;
                } else {
                    std::cout << " -> [AUDIO PLAYBACK SUCCESS]: \"" << audio_buffer 
                              << "\"" << std::endl;
                }

                // WCET Latency Metric Logging (Target Ci: 5 ms)
                usleep(5000); // Simulate speaker playback hardware execution (5 ms)
                uint64_t end_time = get_time_ms();
                std::cout << "[LATENCY LOG] WCET Actuation Latency: " 
                          << (end_time - start_time) << " ms (Deadline: 50 ms)\n" << std::endl;
            }
        } else if (rcvid == -1) {
            std::cerr << "[Thread 1: Actuator] Error in MsgReceivePulse\n";
            break;
        }
    }
    return NULL;
}

// -------------------------------------------------------------------------
// Thread 2: User Dismissal & Snooze Monitor Thread
// -------------------------------------------------------------------------
void* dismissal_monitor_thread(void* arg) {
    std::cout << "[Thread 2: Actuator] Dismissal & Snooze monitor thread active.\n";
    while (g_running) {
        // Polls for user dismissal/snooze hardware inputs or signals periodically
        sleep(5);
    }
    return NULL;
}