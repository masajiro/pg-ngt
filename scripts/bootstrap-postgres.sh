#!/usr/bin/env bash
# Optional Ubuntu/Linux development bootstrap. No sudo or system installation.
# Requires gcc, make, curl, tar, dpkg-deb and apt download (for missing flex/bison).
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
deps="$root/.deps"
version=18.6
mkdir -p "$deps/downloads" "$deps/tools"
if ! command -v bison >/dev/null || ! command -v flex >/dev/null; then
    (
        cd "$deps/downloads"
        apt download bison flex
        for package in bison_*.deb flex_*.deb; do
            dpkg-deb -x "$package" "$deps/tools"
        done
    )
    export PATH="$deps/tools/usr/bin:$PATH"
    export BISON_PKGDATADIR="$deps/tools/usr/share/bison"
fi
archive="postgresql-$version.tar.bz2"
if [[ ! -e "$deps/downloads/$archive" ]]; then
    curl --fail --location "https://ftp.postgresql.org/pub/source/v$version/$archive" \
        --output "$deps/downloads/$archive"
fi
curl --fail --location "https://ftp.postgresql.org/pub/source/v$version/$archive.sha256" \
    --output "$deps/downloads/$archive.sha256"
(
    cd "$deps/downloads"
    sha256sum -c "$archive.sha256"
)
if [[ ! -d "$deps/postgresql-$version" ]]; then
    tar -xjf "$deps/downloads/$archive" -C "$deps"
fi
mkdir -p "$deps/pg-build"
cd "$deps/pg-build"
"$deps/postgresql-$version/configure" --prefix="$deps/pgsql" --without-icu --without-readline
make -j "${JOBS:-2}"
make install
printf 'Local PostgreSQL: %s\n' "$deps/pgsql/bin/pg_config"
