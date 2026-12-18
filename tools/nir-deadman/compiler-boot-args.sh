#!/bin/sh
# compiler-boot-args.sh ROUTE BOOT-ARGS: prints BOOT-ARGS with the bigsurf_shader_compiler token's value set to
# ROUTE, in place and in the same word order; the token is appended when absent, and a repeated token keeps only
# its first position. Builds the nir boot line (NIRB) from the stored
# boot-args (PREV), which the dead-man restores unchanged.
route=${1:?route}
line=${2-}
TOKEN=bigsurf_shader_compiler
set -f
r=
found=0
for w in $line; do
	case "$w" in
	"$TOKEN="*) [ "$found" = 1 ] && continue; w=$TOKEN=$route; found=1 ;;
	esac
	r=${r:+$r }$w
done
[ "$found" = 1 ] || r=${r:+$r }$TOKEN=$route
printf '%s\n' "$r"
