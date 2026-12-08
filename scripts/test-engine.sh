#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
temp_root="${TMPDIR:-/tmp}"
# Like PostgreSQL tests, run a local copy rather than executing on the workspace
# share, where this environment has produced sporadic startup/SIGILL failures.
work=$(mktemp -d "$temp_root/pg-ngt-engine-XXXXXX")
cp "$root/build/test-engine" "$work/test-engine"
"$work/test-engine"
printf 'Native test executable: %s\n' "$work/test-engine"
