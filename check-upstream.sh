#!/bin/sh
# check-upstream.sh: fail if any upstream twin of an override file
# changed since the recorded sync in UPSTREAM-HASHES.
#
# Usage: check-upstream.sh HURD_ROOT
#   HURD_ROOT is a Hurd source tree (e.g. hurdkit-4/3p/hurd or a
#   build copy).  On mismatch, print the upstream diff stat so the
#   rebase starts from evidence, and exit 1.
set -u

HURD=${1:?usage: check-upstream.sh HURD_ROOT}
cd "$(dirname "$0")" || exit 1

fail=0
while read -r hash uppath local; do
  case "$hash" in ''|'#'*) continue ;; esac
  if [ ! -f "$HURD/$uppath" ]; then
    echo "check-upstream: MISSING $HURD/$uppath (twin of $local)" >&2
    fail=1
    continue
  fi
  now=$(sha256sum "$HURD/$uppath" | awk '{print $1}')
  if [ "$now" != "$hash" ]; then
    echo "check-upstream: DRIFT $uppath (twin of $local) changed since sync" >&2
    echo "  recorded: $hash" >&2
    echo "  now:      $now" >&2
    echo "  re-diff: diff -u $HURD/$uppath $local" >&2
    fail=1
  fi
done < UPSTREAM-HASHES

if [ "$fail" -eq 0 ]; then
  echo "check-upstream: all upstream twins match the recorded sync"
fi
exit $fail
