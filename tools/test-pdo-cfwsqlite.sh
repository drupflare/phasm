#!/usr/bin/env bash
# Scanner vectors for src/ext/pdo_cfwsqlite. Needs a C compiler and nothing else; the PHP suite runs
# on paisley-park once the variant is built.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/pdo-cfwsqlite.XXXXXX")"

cc -std=c11 -Wall -Wextra -Werror -o "$WORK/core" "$ROOT/tools/test-pdo-cfwsqlite-core.c"
"$WORK/core"
