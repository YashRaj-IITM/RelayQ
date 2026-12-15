#!/usr/bin/env bash
# Boots the RelayQ image under macOS QEMU (x86_64 TCG), networking
# disabled, serial console captured to a file. Uses a per-run COPY of the image
# so build/image stays pristine. Stops only the QEMU process it started.
# Usage: tools/run_qemu.sh [timeout_seconds]
set -euo pipefail
source "$(dirname "$0")/rq_env.sh"
TIMEOUT="${1:-900}"
command -v qemu-system-x86_64 >/dev/null || { echo "run_qemu: qemu-system-x86_64 not found" >&2; exit 2; }
TS="$(date -u +%Y%m%dT%H%M%SZ)"
RUN="$RQ_BUILD/run/$TS"
CAPDIR="$RQ_EVID/$RQ_PHASE/captures"         # git-ignored (private raw captures)
mkdir -p "$RUN" "$CAPDIR"
for f in ifs.bin disk-qemu.vmdk disk-qemu; do
  test -f "$RQ_BUILD/image/$f" || { echo "missing $f (all three files required)"; exit 2; }
  cp "$RQ_BUILD/image/$f" "$RUN/$f"
done
CAP="$CAPDIR/relayq-$TS.log"
: > "$CAP"
cd "$RUN"
qemu-system-x86_64 -display none -monitor none -no-reboot \
  -serial "file:$CAP" -m 1G -smp 2 -cpu max \
  -nic none \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  -drive file=disk-qemu.vmdk,if=ide,id=drv0 -kernel ifs.bin \
  -pidfile "$RUN/qemu.pid" &
QPID=$!
START=$(date +%s)
RESULT="timeout"
while kill -0 "$QPID" 2>/dev/null; do
  if grep -aq "RQ_ALL_DONE" "$CAP"; then RESULT="sentinel"; break; fi
  if (( $(date +%s) - START > TIMEOUT )); then break; fi
  sleep 2
done
sleep 2                                    # let the final lines flush
kill "$QPID" 2>/dev/null || true
wait "$QPID" 2>/dev/null || true
echo "run=$TS result=$RESULT elapsed_s=$(( $(date +%s) - START )) capture=$CAP"
rm -f "$RUN/disk-qemu"                     # drop the 150 MB per-run disk copy
[ "$RESULT" = "sentinel" ] || { echo "run_qemu: no RQ_ALL_DONE sentinel (QEMU exited or timed out)" >&2; exit 3; }
