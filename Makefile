<<<<<<< HEAD
CXX = qcc -Vgcc_ntox86_64
CXXFLAGS = -Wall -O2 -I.
TARGETS = alarm_scheduler voice_recorder wake_actuator
=======
# AlarmCare - build all four QNX processes
# Usage: make            (override target:  make QCC_V=gcc_ntoaarch64le)
QCC_V    ?= gcc_ntox86_64
CXXSTD   ?= -Wc,-std=gnu++11
CXX      = qcc -V$(QCC_V) -lang-c++ $(CXXSTD)
CXXFLAGS = -O2 -Wall
PROCS    = wake_actuator alarm_scheduler voice_recorder peer_sync_service
>>>>>>> c734405323e3baec4c9a616848153b342534505c

all: $(PROCS)

<<<<<<< HEAD
wake_actuator: wake_actuator.cpp alarmcare_common.h
	$(CXX) $(CXXFLAGS) wake_actuator.cpp -o wake_actuator

alarm_scheduler: alarm_scheduler.cpp alarmcare_common.h
	$(CXX) $(CXXFLAGS) alarm_scheduler.cpp -o alarm_scheduler

#peer_sync_service: peer_sync_service.cpp alarmcare_common.h
#	$(CXX) $(CXXFLAGS) peer_sync_service.cpp -o peer_sync_service

voice_recorder: voice_recorder.cpp alarmcare_common.h
	$(CXX) $(CXXFLAGS) voice_recorder.cpp -o voice_recorder

deploy: $(TARGETS)
	scp -O -o MACs=hmac-sha2-256 -c aes128-ctr $(TARGETS) $(QNX_TARGET):/tmp/
	ssh -o MACs=hmac-sha2-256 -c aes128-ctr $(QNX_TARGET) "chmod +x /tmp/*"
=======
%: %.cpp alarmcare_common.h
	$(CXX) $(CXXFLAGS) -o $@ $<
>>>>>>> c734405323e3baec4c9a616848153b342534505c

clean:
	rm -f $(PROCS)