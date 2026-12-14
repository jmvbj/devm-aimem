#!/bin/sh
cd /data
slay -9 -f cpu_contend aimem_demo 2>/dev/null; sleep 0.5
PER_MS=$(on -p 8r ./cpu_contend calib)
W=$((PER_MS * 5))
echo "calibration: $PER_MS iterations per ms on CPU 2 -> HMI job = $W iterations (about 5 ms) every 50 ms"
run_case() {
  slay -9 -f cpu_contend aimem_demo 2>/dev/null; slay -f devm-aimem 2>/dev/null; sleep 1
  ./devm-aimem -c $1 > /data/aimem.log 2>&1 &
  sleep 1.5; grep -E "CPU budget" /data/aimem.log
  # HMI fixes its schedule to start 1 s from now; the LLM starts at once and runs 7 s, covering it
  on -p 8r ./cpu_contend hmi 5 50 $W > /data/hmi9.log 2>&1 &
  sleep 0.2
  on -u 1001:1001 -p 10r ./cpu_contend llm 7 > /data/llm9.log 2>&1 &
  sleep 8.5; cat /data/hmi9.log /data/llm9.log
}
echo "### A: HMI alone on CPU 2"
on -p 8r ./cpu_contend hmi 5 50 $W
echo "### B: HMI + background LLM, no CPU budget"
run_case /data/aimem.conf
echo "### C: HMI + background LLM, driver sets a 30 % / 100 ms sporadic budget"
run_case /data/aimem_cpubudget.conf
slog2info 2>/dev/null | grep -E "devm.aimem" | grep "CPU:" | tail -1
echo "### END"