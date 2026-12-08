#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
if [[ ! -x "$root/.deps/pgsql/bin/pg_config" ]]; then
    bash "$root/scripts/bootstrap-postgres.sh"
fi
target="$root/.deps/pgvector"
commit=f37c13f68b57d2c3472b2214fbcff699d6d34876
if [[ ! -e "$target" ]]; then
    git clone --depth 1 --branch v0.8.7 https://github.com/pgvector/pgvector.git "$target"
fi
[[ $(git -C "$target" rev-parse HEAD) == "$commit" ]] || {
    echo "Unexpected pgvector revision; refusing to use it." >&2
    exit 1
}
make -C "$target" -j "${JOBS:-2}" PG_CONFIG="$root/.deps/pgsql/bin/pg_config" OPTFLAGS=""
make -C "$target" PG_CONFIG="$root/.deps/pgsql/bin/pg_config" install
bash "$root/scripts/build-ngt.sh"
