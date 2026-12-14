#!/bin/sh
# Usage: test/run.sh [pgver]   (default 16)
set -eu
cd "$(dirname "$0")/.."
exec docker run --rm -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" \
  -v "$PWD:/repo" -w /repo pgxn/pgxn-tools test/ci.sh "${1:-16}"
