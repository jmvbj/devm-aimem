#!/bin/sh
# On the guest, run the extra tests T27, T28 (PCI BAR only), T29, T30 (system RAM and PCI BAR) for one backend in turn, for background use with polling.
# T26c needs the host-side monitor and a guest reboot and is not in this script; run it with tests/t26c_reboot.sh on WSL.
# Usage: sh /data/run_backend_ext.sh <run#> <main config> <slots config> <backend: sysmem|tymem|pcibar>
#   T27/T29 use the main config; T28/T30 use the slots config (same as T24/T25). T30 does not apply to the tymem backend and is skipped.
RUN=${1:?need run}
CONF=${2:?need conf}
SLOTS=${3:?need slots conf}
BK=${4:?need backend}
cd /data
echo "[$(date)] T27 start"
A_CONF=$CONF sh /data/t27_mapfail.sh $RUN > /data/T27_summary_run$RUN.out 2>&1
echo "[$(date)] T27 rc=$?"
if [ "$BK" = pcibar ]; then
    echo "[$(date)] T28 start"
    A_CONF=$SLOTS sh /data/t28_pcibar_realloc.sh $RUN > /data/T28_summary_run$RUN.out 2>&1
    echo "[$(date)] T28 rc=$?"
fi
echo "[$(date)] T29 start"
CONF=$CONF sh /data/t29_old_journal.sh $RUN > /data/T29_summary_run$RUN.out 2>&1
echo "[$(date)] T29 rc=$?"
if [ "$BK" != tymem ]; then
    echo "[$(date)] T30 start"
    A_CONF=$SLOTS sh /data/t30_pcibar_guard.sh $RUN > /data/T30_summary_run$RUN.out 2>&1
    echo "[$(date)] T30 rc=$?"
fi
echo "[$(date)] EXT DONE"
