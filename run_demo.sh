#!/bin/sh
# AlarmCare demo launcher for the QNX target.
# Usage: ./run_demo.sh <mode 1|2|3> [seconds=60] [pin=1] [stress=1]
#   pin=1    run everything on CPU 0 (needed to reproduce priority inversion)
#   stress=1 longer lock hold + longer sync burst (makes mode 2 inversion reliable)
# Optional: TRACE_CMD="tracelogger ..." ./run_demo.sh 2   (started in background first)
MODE=${1:-3}
DUR=${2:-60}
PIN=${3:-1}
STRESS=${4:-1}

WRAP=""; PF=""
if [ "$PIN" = "1" ]; then WRAP="on -C 0"; PF="-p"; fi
REC_OPT=""; SYNC_OPT=""
if [ "$STRESS" = "1" ]; then REC_OPT="-d 2000"; SYNC_OPT="-B 200"; fi

echo "== AlarmCare demo: mode=$MODE duration=${DUR}s pin=$PIN stress=$STRESS =="

# Clean up leftovers from any earlier run (a stale wake_actuator keeps the
# channel name, so the new one fails with "name_attach: File exists")
for p in wake_actuator alarm_scheduler voice_recorder peer_sync_service; do
    slay -s KILL $p 2>/dev/null
done
sleep 1
if [ -e /dev/name/local/alarmcare_actuator ]; then
    echo "ERROR: /dev/name/local/alarmcare_actuator still exists."
    echo "Find the old process (pidin | grep wake_actuator), kill -9 it, then retry."
    exit 1
fi
[ -n "$TRACE_CMD" ] && { sh -c "$TRACE_CMD" & TRACE_PID=$!; sleep 1; }

$WRAP ./wake_actuator -m $MODE $PF < /dev/null > log_actuator_m$MODE.txt 2>&1 &
ACT=$!
sleep 1
$WRAP ./alarm_scheduler     $PF               > log_scheduler_m$MODE.txt 2>&1 &
SCH=$!
$WRAP ./voice_recorder      $PF $REC_OPT      > log_recorder_m$MODE.txt  2>&1 &
REC=$!
$WRAP ./peer_sync_service   $PF $SYNC_OPT     > log_sync_m$MODE.txt      2>&1 &
SYN=$!

sleep $DUR

kill -INT $SYN $REC $SCH
sleep 2
kill -INT $ACT
sleep 2
[ -n "$TRACE_PID" ] && kill $TRACE_PID 2>/dev/null

echo "---- results (mode $MODE) ----"
grep -h "FINAL" log_*_m$MODE.txt
grep -h -A9 "AlarmCare stats" log_actuator_m$MODE.txt | tail -10
echo "Logs: log_*_m$MODE.txt"