#!/usr/bin/env bash
# Generates a NEW QNX 8.0 x86_64 QEMU image with the RelayQ binaries and runner in the
# isolated container directory $RQ_CDIR/vm (never ~/relayq-vm, the G0 guest).
# Copies all three required files (ifs.bin, disk-qemu.vmdk, disk-qemu) to
# build/image/ (git-ignored).
set -euo pipefail
source "$(dirname "$0")/rq_env.sh"
OUT="$RQ_BUILD/image"
LOG="$RQ_EVID/$RQ_PHASE/TARGET_mkimage.txt"
mkdir -p "$OUT" "$RQ_EVID/$RQ_PHASE"
for b in rq_smoke rq_gate rq_ctl rq_admit rq_synth; do test -f "$RQ_BUILD/target/$b" || { echo "no fresh build/target/$b: run tools/build.sh"; exit 2; }; done
rq_sync_src 2> >(grep -v LIBARCHIVE >&2)
{
  echo "# mkqnximage log $(date -u +%Y-%m-%dT%H:%M:%SZ) (isolated dir $RQ_CDIR/vm)"
  rq_cexec "set -e; test -f '$RQ_CDIR/target/rq_gate'; test -f '$RQ_CDIR/target/rq_ctl'; test -f '$RQ_CDIR/target/rq_admit'; test -f '$RQ_CDIR/target/rq_synth'; rm -rf '$RQ_CDIR/vm'; mkdir -p '$RQ_CDIR/vm/local/snippets'; \
    cp '$RQ_CDIR/src/image/relayq/post_start.custom' '$RQ_CDIR/vm/local/snippets/'; \
    sed 's#@RQ_CDIR@#$RQ_CDIR#g' '$RQ_CDIR/src/image/relayq/system_files.custom' > '$RQ_CDIR/vm/local/snippets/system_files.custom'; \
    if grep -q '@RQ_CDIR@' '$RQ_CDIR/vm/local/snippets/system_files.custom'; then echo 'unsubstituted @RQ_CDIR@'; exit 5; fi; \
    source ~/qnx800/qnxsdp-env.sh >/dev/null; cd '$RQ_CDIR/vm'; \
    mkqnximage --type=qemu --arch=x86_64 --hostname=relayq3b --ssh-ident=none --noprompt --force 2>&1 | tail -25; \
    ls -l output/ifs.bin output/disk-qemu output/disk-qemu.vmdk; cat output/disk-qemu.vmdk | grep -a -i 'RW\|createType'"
} 2>&1 | tee "$LOG"
for f in ifs.bin disk-qemu.vmdk disk-qemu; do
  docker cp "$RQ_CONTAINER:$RQ_CDIR/vm/output/$f" "$OUT/$f"
done
(cd "$OUT" && shasum -a 256 ifs.bin disk-qemu.vmdk disk-qemu) | tee -a "$LOG"
