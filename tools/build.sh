#!/usr/bin/env bash
# TARGET build: cross-compiles RelayQ target binaries with qcc in the
# shared builder container, inside the isolated $RQ_CDIR only. The shared SDK
# is only read (sourced env + compiler); nothing in it is modified.
# Old outputs are deleted first so a failed build can never leave a stale binary.
set -euo pipefail
source "$(dirname "$0")/rq_env.sh"
mkdir -p "$RQ_BUILD/target" "$RQ_EVID/$RQ_PHASE"
rm -f "$RQ_BUILD/target/"rq_{smoke,gate,ctl,admit,synth}
rq_cexec "rm -rf '$RQ_CDIR/target' && mkdir -p '$RQ_CDIR/target'"
rq_sync_src 2> >(grep -v LIBARCHIVE >&2)
LOG="$RQ_EVID/$RQ_PHASE/TARGET_build.txt"
echo "# TARGET build log $(date -u +%Y-%m-%dT%H:%M:%SZ)" > "$LOG"
set +e
rq_cexec "set -e; source ~/qnx800/qnxsdp-env.sh >/dev/null; cd '$RQ_CDIR/src'; \
  CW='-Wall -Wextra -Werror -O2 -Iinclude'; \
  qcc -Vgcc_ntox86_64 -std=gnu11 \$CW -o ../target/rq_smoke src/smoke/rq_smoke.c src/common/rq_journal.c; \
  qcc -Vgcc_ntox86_64 -std=gnu11 \$CW -o ../target/rq_gate src/gate/rq_gate_svc.c src/common/rq_journal.c src/core/rq_base.c src/core/rq_lease.c src/core/rq_gate.c; \
  qcc -Vgcc_ntox86_64 -std=gnu11 \$CW -o ../target/rq_ctl src/ctl/rq_ctl.c src/common/rq_journal.c src/core/rq_base.c; \
  qcc -Vgcc_ntox86_64 -std=gnu11 \$CW -o ../target/rq_admit src/admit/rq_admit_svc.c src/common/rq_journal.c src/core/rq_base.c src/core/rq_admit.c; \
  qcc -Vgcc_ntox86_64 -std=gnu11 \$CW -o ../target/rq_synth src/synth/rq_synth.c src/common/rq_journal.c src/core/rq_base.c; \
  for u in rq_base rq_lease rq_gate rq_admit; do \
    qcc -Vgcc_ntox86_64 -std=c11 -pedantic \$CW -c src/core/\$u.c -o ../target/\$u.o; done; \
  file ../target/rq_* " >> "$LOG" 2>&1
RC=$?
set -e
echo "# build exit: $RC" >> "$LOG"
cat "$LOG"
[ "$RC" -eq 0 ] || exit "$RC"
for b in rq_smoke rq_gate rq_ctl rq_admit rq_synth; do
  docker cp "$RQ_CONTAINER:$RQ_CDIR/target/$b" "$RQ_BUILD/target/$b"
done
(cd "$RQ_BUILD/target" && shasum -a 256 rq_smoke rq_gate rq_ctl rq_admit rq_synth) | tee -a "$LOG"
