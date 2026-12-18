#!/bin/sh
# Fetch the reference repositories listed in refs.lock into refs/ (or the directory given as $1).
# Each entry becomes a shallow, partial (blob:none), sparse checkout of exactly the pinned commit.
# Reference code is read-only material: this script never builds or runs anything from it.
set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
lock="$root/refs.lock"
dest=${1:-"$root/refs"}
mkdir -p "$dest"
dest=$(cd "$dest" && pwd)

# No repository hooks, no submodules, no local-file transport.
g() { git -c core.hooksPath=/dev/null -c protocol.file.allow=never -c submodule.recurse=false "$@"; }

failed=""
while IFS='	' read -r name url ref commit paths; do
    case "$name" in ''|'#'*) continue ;; esac
    # Optional selection: BIGSURF_REF_FILTER lists exact names, separated by commas or spaces
    # (tools/bigsurf.py fetch passes the references a build needs); unset fetches everything.
    if [ -n "${BIGSURF_REF_FILTER:-}" ]; then
        case " $(echo "$BIGSURF_REF_FILTER" | tr ',' ' ') " in
            *" $name "*) ;;
            *) continue ;;
        esac
    fi
    dir="$dest/$name"
    if [ -d "$dir/.git" ] && [ "$(g -C "$dir" rev-parse -q --verify HEAD 2>/dev/null)" = "$commit" ]; then
        echo "= $name $ref (already at ${commit%"${commit#????????????}"})"
        if [ "$paths" != "-" ]; then
            echo "$paths" | tr ',' '\n' | g -C "$dir" sparse-checkout set --no-cone --stdin
        fi
        continue
    fi
    echo "> $name $ref"
    if [ ! -d "$dir/.git" ]; then
        rm -rf "$dir"
        g init -q "$dir"
        g -C "$dir" remote add origin "$url"
    fi
    if [ "$paths" = "-" ]; then
        g -C "$dir" sparse-checkout disable 2>/dev/null || true
    else
        echo "$paths" | tr ',' '\n' | g -C "$dir" sparse-checkout set --no-cone --stdin
    fi
    # Fetch the pinned commit directly; fall back to the tag or branch for hosts that refuse it.
    if ! g -C "$dir" fetch -q --depth 1 --filter=blob:none origin "$commit" 2>/dev/null; then
        g -C "$dir" fetch -q --depth 1 --filter=blob:none origin "$ref" || { failed="$failed $name"; continue; }
    fi
    got=$(g -C "$dir" rev-parse FETCH_HEAD)
    if [ "$got" != "$commit" ]; then
        echo "! $name: $ref is now $got, not the pinned $commit; update refs.lock deliberately" >&2
        failed="$failed $name"
        continue
    fi
    g -C "$dir" -c advice.detachedHead=false checkout -q --detach "$commit"
done < "$lock"

du -sh "$dest"/* 2>/dev/null | sort -h
if [ -n "$failed" ]; then
    echo "Failed:$failed" >&2
    exit 1
fi
