# AlarmCare - build all four QNX processes
# Usage: make            (override target:  make QCC_V=gcc_ntoaarch64le)
QCC_V    ?= gcc_ntox86_64
CXXSTD   ?= -Wc,-std=gnu++11
CXX      = qcc -V$(QCC_V) -lang-c++ $(CXXSTD)
CXXFLAGS = -O2 -Wall
PROCS    = wake_actuator alarm_scheduler voice_recorder peer_sync_service

all: $(PROCS)

%: %.cpp alarmcare_common.h
	$(CXX) $(CXXFLAGS) -o $@ $<

clean:
	rm -f $(PROCS)