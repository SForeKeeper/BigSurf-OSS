#!/bin/sh
# Runs the production Local Network alert selector against its positive case and every invariant that must
# suppress AXPress and CGEvent posting. The installed helper contains the selector so this test cannot drift.
set -eu
case "${1:-}" in
  "") echo "usage: $0 /path/to/hecate-privacy-helper" >&2; exit 2 ;;
  *) helper=$1 ;;
esac
[ -x "$helper" ]
"$helper" --self-test
