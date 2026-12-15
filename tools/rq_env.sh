# Shared settings for RelayQ scripts (sourced, not executed).
# Nothing here modifies the QNX SDK or any existing guest image.
RQ_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RQ_CONTAINER="qnx-sdp8-builder"
RQ_CUSER="qnxdev"
RQ_CDIR="${RQ_CDIR:-/home/qnxdev/relayq-build}"   # isolated, project-specific
case "$RQ_CDIR" in                           # never anything outside the RelayQ build area
  /home/qnxdev/relayq-build|/home/qnxdev/relayq-build/*) ;;
  *) echo "rq_env: RQ_CDIR must be /home/qnxdev/relayq-build or below it" >&2; exit 2 ;;
esac
RQ_BUILD="$RQ_ROOT/build"                     # git-ignored
RQ_EVID="$RQ_ROOT/evidence"
RQ_PHASE="${RQ_PHASE:-phase3c}"           # evidence subfolder for this phase

rq_cexec() { docker exec -u "$RQ_CUSER" "$RQ_CONTAINER" bash -lc "$*"; }

# Copy the source tree (only the paths we own) into the isolated container dir.
rq_sync_src() {
  rq_cexec "rm -rf '$RQ_CDIR/src' && mkdir -p '$RQ_CDIR/src'"
  local tmp; tmp="$(mktemp -d)"
  COPYFILE_DISABLE=1 tar --no-xattrs -C "$RQ_ROOT" -cf "$tmp/src.tar" include src tests image tools
  docker cp "$tmp/src.tar" "$RQ_CONTAINER:$RQ_CDIR/src.tar"
  docker exec -u 0 "$RQ_CONTAINER" chown "$RQ_CUSER:$RQ_CUSER" "$RQ_CDIR/src.tar"
  rq_cexec "cd '$RQ_CDIR/src' && tar -xf ../src.tar && rm ../src.tar"
  rm -rf "$tmp"
}
