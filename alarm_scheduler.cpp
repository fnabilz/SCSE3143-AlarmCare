#include <iostream>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/dispatch.h>
#include <sched.h>
#include <unistd.h>
#include "alarmcare_common.h"

using namespace std;

int main() {
    // 1. Set real-time priority (Priority 20 - High)
    struct sched_param sp{};
    sp.sched_priority = 20;
    sched_setscheduler(0, SCHED_FIFO, &sp);

    // 2. Open POSIX shared memory created by wake_actuator (Member 4)
    int fd = shm_open(SHM_NAME, O_RDWR, 0666);
    auto* shm = static_cast<SharedAlarmState*>(
        mmap(nullptr, sizeof(SharedAlarmState), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)
    );

    // 3. Connect to wake_actuator's QNX IPC channel
    int coid = name_open(ACTUATOR_NAME, 0);
    int current_sec = 0;

    cout << "[M1: alarm_scheduler | P20] Monitoring Real-Time Clock..." << endl;

    // 4. Tick every 1 second and check if the scheduled alarm time has arrived
    while (current_sec < 6) {
        sleep(1);
        current_sec++;

#if MODE != 1
        pthread_mutex_lock(&shm->mtx);
#endif
        int target = shm->target_sec;
#if MODE != 1
        pthread_mutex_unlock(&shm->mtx);
#endif

        cout << "[M1: alarm_scheduler | P20] Clock = " << current_sec
             << "s (Scheduled = " << target << "s)" << endl;

        if (current_sec >= target) {
            cout << "   -> [M1] Alarm time reached! Triggering wake_actuator..." << endl;
            MsgSendPulse(coid, -1, PULSE_WAKE_UP, current_sec);
            break;
        }
    }

    // 5. Clean up local handles
    name_close(coid);
    munmap(shm, sizeof(SharedAlarmState));
    close(fd);
    return 0;
}