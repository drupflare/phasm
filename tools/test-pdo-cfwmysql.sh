#!/usr/bin/env bash
# Quoter vectors for src/ext/pdo_cfwmysql. Needs a C compiler and nothing else; the PHP suite and the
# differential against pdo_mysql need docker and run from tools/pdo-cfwmysql/run.sh.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/pdo-cfwmysql.XXXXXX")"

cc -std=c11 -Wall -Wextra -Werror -o "$WORK/quote" "$ROOT/tools/test-pdo-cfwmysql-quote.c"
"$WORK/quote"
