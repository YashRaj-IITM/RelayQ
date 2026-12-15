#!/usr/bin/env bash
# MODEL evidence: builds and runs the pure-core and journal tests with the
# container's Linux gcc (no QNX headers involved), plus the verifier self-test
# on the Mac. Output is saved under evidence/$RQ_PHASE/.
set -euo pipefail
source "$(dirname "$0")/rq_env.sh"
mkdir -p "$RQ_EVID/$RQ_PHASE"
OUT="$RQ_EVID/$RQ_PHASE/MODEL_host_tests.txt"
rq_cexec "mkdir -p '$RQ_CDIR'"
rq_sync_src
{
  echo "# MODEL evidence — host tests (Linux gcc in $RQ_CONTAINER), $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  rq_cexec "gcc --version | head -1"
  rq_cexec "cd '$RQ_CDIR/src' && mkdir -p ../host && \
    CF='-std=c11 -Wall -Wextra -Werror -pedantic -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Iinclude' && \
    gcc \$CF -o ../host/test_core tests/host/test_core.c src/core/*.c && \
    gcc \$CF -o ../host/test_journal tests/host/test_journal.c src/common/rq_journal.c && \
    ../host/test_core && ../host/test_journal" && echo "# exit status: 0" || { echo "# exit status: FAILED"; exit 1; }
} 2>&1 | tee "$OUT"
echo "# verifier self-test (host Python)" | tee -a "$OUT"
python3 -I "$RQ_ROOT/tests/verifier/test_verifier.py" 2>&1 | tee -a "$OUT"
echo "# export test (host Python)" | tee -a "$OUT"
python3 -I "$RQ_ROOT/tests/verifier/test_export.py" 2>&1 | tee -a "$OUT"
