#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
commit=210448b8c6384b68ce971bce004b3084a23ef4e0
target="$root/vendor/NGT"
if [[ -e "$target" ]]; then
    actual=$(git -C "$target" rev-parse HEAD)
    [[ "$actual" == "$commit" ]] || { echo "Unexpected NGT revision: $actual" >&2; exit 1; }
    [[ -z $(git -C "$target" status --porcelain) ]] || { echo "NGT contains local changes; refusing to overwrite." >&2; exit 1; }
else
    mkdir -p "$root/vendor"
    git clone --depth 1 --branch v2.9.2 https://github.com/NGT-labs/NGT.git "$target"
    [[ $(git -C "$target" rev-parse HEAD) == "$commit" ]]
fi
printf 'NGT source: %s (%s)\n' "$target" "$commit"
