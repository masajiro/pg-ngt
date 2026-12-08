#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
prefix="${PGNGT_TEST_PREFIX:-$root/.deps/pgsql}"
export PGPORT="${PGNGT_TEST_PORT:-55432}"
export PGUSER="$(id -un)"
export PGDATABASE=postgres
# Do not let an inherited host address/service redirect tests to a real server.
unset PGHOSTADDR PGSERVICE PGSERVICEFILE PGOPTIONS PGPASSWORD
[[ -x "$prefix/bin/pg_ctl" ]] || { echo "Run bash scripts/bootstrap-dev.sh first." >&2; exit 1; }
test_root="${PGNGT_TEST_ROOT:-${TMPDIR:-/tmp}}"
mkdir -p "$test_root"
work=$(mktemp -d "$test_root/test-XXXXXX")
chmod 700 "$work"
# Running PostgreSQL executables directly on this workspace's shared filesystem
# produced startup/initdb SIGSEGVs even before loading the extension. Use a local
# runtime copy by default; keep all artifacts for diagnosis instead of deleting.
if [[ -z ${PGNGT_TEST_PREFIX:-} ]]; then
    mkdir -p "$work/runtime"
    cp -a "$prefix/." "$work/runtime/"
    prefix="$work/runtime"
fi
export PATH="$prefix/bin:$PATH"
export LD_LIBRARY_PATH="$prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
make -C "$root" PG_CONFIG="$prefix/bin/pg_config" with_llvm=no install
export PGHOST="$work"
cleanup() {
    pg_ctl -D "$work/data" -m fast -w stop >/dev/null 2>&1 || true
}
trap cleanup EXIT
initdb -D "$work/data" --auth=trust --no-locale --encoding=UTF8 > "$work/initdb.log"
pg_ctl -D "$work/data" -l "$work/server.log" \
    -o "-k $work -p $PGPORT -c listen_addresses='' -c max_parallel_workers_per_gather=0 -c huge_pages=off -c io_method=sync" -w start
printf 'Isolated test cluster: %s\n' "$work"
mkdir -p "$work/regression"
make -C "$root" PG_CONFIG="$prefix/bin/pg_config" installcheck \
    REGRESS_OPTS="--inputdir=$root/test --outputdir=$work/regression --load-extension=vector --load-extension=pg_ngt"
psql -X -v ON_ERROR_STOP=1 -c 'CREATE EXTENSION vector; CREATE EXTENSION pg_ngt;'
python3 "$root/test/upgrade.py"
python3 "$root/test/public_interface.py"
python3 "$root/test/distances.py"
python3 "$root/test/zero_norm.py"
python3 "$root/test/search_memory.py"
python3 "$root/test/cardinality.py"
python3 "$root/test/id_reuse.py"
python3 "$root/test/snapshots.py" "$work"
python3 "$root/test/snapshot_gc.py" "$work"
python3 "$root/test/deletion_log.py" "$work"
python3 "$root/test/cache_concurrency.py"
python3 "$root/test/integration.py" "$work"
python3 "$root/test/storage_upgrade.py" "$work"
if [[ -n ${PGNGT_TEST_PYTHON:-} ]]; then
    "$PGNGT_TEST_PYTHON" "$root/test/python_client.py"
fi
if [[ -n ${PGNGT_TEST_NODE:-} ]]; then
    "$PGNGT_TEST_NODE" "$root/test/node_client.mjs"
fi
if [[ -n ${PGNGT_TEST_GO:-} ]]; then
    go_test_args=()
    if [[ -n ${PGNGT_TEST_GO_EXEC:-} ]]; then
        go_test_args+=(-exec "$PGNGT_TEST_GO_EXEC")
    fi
    PGNGT_GO_INTEGRATION=1 "$PGNGT_TEST_GO" -C "$root/go" test -tags=integration -run '^TestIntegration$' -count=1 -v "${go_test_args[@]}"
fi
if [[ ${PGNGT_BENCHMARK:-0} == 1 ]]; then
    python3 "$root/test/benchmark.py"
fi
