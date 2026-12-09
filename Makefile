CXX = qcc -Vgcc_ntox86_64
CXXFLAGS = -Wall -O2 -I.
TARGETS = alarm_scheduler voice_recorder wake_actuator

all: $(TARGETS)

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

clean:
	rm -f $(TARGETS)
