#!/usr/bin/env bash
# The PHP suites for src/ext/pdo_cfwsqlite and src/ext/pdo_cfwpgsql, run in docker against php:8.5-cli.
# The drivers are built as shared extensions under the names cfwsqlite and cfwpgsql, because the PHP
# builds in the image ship pdo_sqlite and pdo_pgsql under sqlite and pgsql. The bridges are the fakes
# in fake-bridge.php; the worker's real host-helpers.php supplies cfw_host and cfw_call.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
HELPERS="$ROOT/../worker/src/site/php/host-helpers.php"
BUILD="$(mktemp -d "${TMPDIR:-/tmp}/pdo-cfwsqlite.XXXXXX")"

[ -f "$HELPERS" ] || {
	echo "no worker host-helpers at $HELPERS"
	exit 1
}

for ext in pdo_cfwsqlite pdo_cfwpgsql; do
	mkdir -p "$BUILD/$ext"
	cp "$ROOT/src/ext/$ext/"* "$BUILD/$ext/"
done

docker run --rm --memory 2g --cpus 2 -v "$BUILD/pdo_cfwsqlite:/src" -w /src php:8.5-cli sh -c \
	'phpize >/dev/null && ./configure --enable-pdo-cfwsqlite=shared >/dev/null && make EXTRA_CFLAGS="-Wall -Wextra -Wno-unused-parameter -DCFWSQLITE_DRIVER_NAME=cfwsqlite -DCFWSQLITE_MODULE_NAME=pdo_cfwsqlite" >/dev/null'

docker run --rm --memory 2g --cpus 2 -v "$BUILD/pdo_cfwpgsql:/src" -w /src php:8.5-cli sh -c \
	'phpize >/dev/null && ./configure --enable-pdo-cfwpgsql=shared >/dev/null && make EXTRA_CFLAGS="-Wall -Wextra -Wno-unused-parameter -DCFWPGSQL_DRIVER_NAME=cfwpgsql -DCFWPGSQL_MODULE_NAME=pdo_cfwpgsql" >/dev/null'

for suite in driver pg; do
	docker run --rm --memory 2g --cpus 2 \
		-v "$BUILD/pdo_cfwsqlite/modules:/ext1:ro" -v "$BUILD/pdo_cfwpgsql/modules:/ext2:ro" \
		-v "$ROOT/tools/pdo-cfwsqlite:/t:ro" -v "$HELPERS:/w/host-helpers.php:ro" php:8.5-cli \
		php -d extension=/ext1/pdo_cfwsqlite.so -d extension=/ext2/pdo_cfwpgsql.so \
		-d auto_prepend_file=/t/prelude.php "/t/$suite.test.php"
done
