#!/usr/bin/env bash
# Repository hygiene gate (HOST). Fails (exit 1) if anything that must never
# leave this machine is tracked or staged: QNX images/binaries, raw console
# captures, SDK or licence material, credentials, generated media, private
# research assets, host paths or e-mail addresses. Also reports files that are
# tracked but PRIVATE (QNX evaluation output: must not be published) and any
# such paths in git history. It changes nothing.
set -uo pipefail
cd "$(dirname "$0")/.."
bad=0
say() { echo "release_check: $*"; }
files="$( { git ls-files; git diff --cached --name-only --diff-filter=AM; } | sort -u)"

# 1. forbidden paths
fp='(^|/)(build|backups|logs|qnx800|\.qnx|captures|fixtures)/|docs/visual_research/|\.(bin|vmdk|o|elf|sym|lic|log|png|jpe?g|gif|webp|pdf|mp4|mov|pem|key|p12)$|(^|/)disk-qemu|(^|/)\.env|id_rsa|id_ed25519|credentials'
hits="$(echo "$files" | grep -E "$fp" || true)"
[ -n "$hits" ] && { say "FORBIDDEN tracked paths:"; echo "$hits" | sed 's/^/  /'; bad=1; }

# 2. content: binaries, raw console framing, host paths, e-mail, private keys, oversized files
while IFS= read -r f; do
  [ -f "$f" ] || continue
  if [ "$(wc -c < "$f")" -gt 1048576 ]; then say "OVERSIZED (>1 MiB): $f"; bad=1; fi
  if LC_ALL=C grep -q $'\x7fELF' "$f" 2>/dev/null && head -c 4 "$f" | grep -q ELF; then say "ELF BINARY: $f"; bad=1; fi
  case "$f" in tools/release_check.sh) continue ;; esac
  case "$f" in evidence/*) ;; *)                      # evidence/ is tracked PRIVATE (see 4)
    if [ "$(grep -cE '^(RQJ1|RQF1) .*\{"v":1,"run":"' "$f")" -ge 3 ]; then say "RAW CONSOLE CAPTURE content: $f"; bad=1; fi ;;
  esac
  if grep -qE '/Users/[A-Za-z]|BEGIN [A-Z ]*PRIVATE KEY|[A-Za-z0-9._%+-]+@(gmail|yahoo|outlook|hotmail)\.' "$f"; then
    say "PRIVATE DATA (host path / key / e-mail): $f"; bad=1; fi
done <<< "$files"

# 3. history: forbidden paths ever committed (informational unless still tracked)
hist="$(git log --all --name-only --pretty=format: 2>/dev/null | sort -u | grep -E "$fp" || true)"
[ -n "$hist" ] && { say "NOTE: paths in local git HISTORY that must never be published (do not push this history):"; echo "$hist" | sed 's/^/  /'; }

# 4. tracked PRIVATE files (allowed locally, never publishable)
priv="$(echo "$files" | grep -E '^(evidence/|samples/)' || true)"
[ -n "$priv" ] && say "PRIVATE (QNX evaluation output, licence G0L): $(echo "$priv" | wc -l | tr -d ' ') tracked files under evidence/ and samples/ — local only"

# 5. remotes and push guard
[ -n "$(git remote)" ] && { say "REMOTE CONFIGURED: $(git remote | tr '\n' ' ') — RelayQ is local-only"; bad=1; }
[ -x .git/hooks/pre-push ] || say "WARNING: no .git/hooks/pre-push guard installed"

[ "$bad" -eq 0 ] && say "PASS: nothing forbidden is tracked or staged" || say "FAIL"
exit "$bad"
