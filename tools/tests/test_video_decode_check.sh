#!/bin/bash
# Real-file acceptance for #782. No decode, GPU access, or binary fixtures.
# Args: fixed H264, actual R17 NV12, actual R18 NV12, preserved iHD driver.
set -eu
[ "$#" -eq 4 ] || { printf 'Usage: %s INPUT R17_NV12 R18_NV12 DRIVER\n' "$0" >&2; exit 64; }
helper=$(dirname "$0")/../video-decode-check.sh
scratch=$(mktemp -d "${TMPDIR:-/tmp}/bigsurf-decode-check.XXXXXX")
trap 'rm -rf "$scratch"' EXIT

# Both historical decoder exits were zero; historical boot UUIDs unavailable.
# Exit 2 is the production mismatch signal, not a test of a report parser.
status=0
/bin/bash "$helper" record-existing "$1" "$2" "$scratch/r17" "$4" \
    0 unavailable-historical 1280 720 30 || status=$?
[ "$status" -eq 2 ] || { printf 'R17: expected mismatch exit 2, got %s\n' "$status" >&2; exit 1; }
/bin/bash "$helper" record-existing "$1" "$3" "$scratch/r18" "$4" \
    0 unavailable-historical 1280 720 30
printf 'Real R17 mismatch and R18 match accepted by production validator.\n'
