#!/usr/bin/env bash
# The PHP suite for src/ext/pdo_cfwmysql, run in docker against php:8.5-cli. The driver is built as a
# shared extension there, and the bridge is the fake in fake-bridge.php. The worker's real
# host-helpers.php is loaded from the sibling repo, so cfw_host and cfw_call are the shipped code.
#
# DIFF=1 also runs differential.php against a MySQL 8.0 server with real pdo_mysql and diffs the two
# outputs. The reference image is built here from php:8.5-cli plus pdo_mysql.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
HELPERS="$ROOT/../worker/src/site/php/host-helpers.php"
BUILD="$(mktemp -d "${TMPDIR:-/tmp}/pdo-cfwmysql.XXXXXX")"
NET=pdo-cfwmysql-net

[ -f "$HELPERS" ] || {
	echo "no worker host-helpers at $HELPERS"
	exit 1
}

mkdir -p "$BUILD/src" "$BUILD/out"
cp "$ROOT/src/ext/pdo_cfwmysql/"* "$BUILD/src/"

docker run --rm -v "$BUILD/src:/src" -w /src php:8.5-cli sh -c \
	'phpize >/dev/null && ./configure --enable-pdo-cfwmysql=shared >/dev/null && make EXTRA_CFLAGS="-Wall -Wextra -Wno-unused-parameter" >/dev/null'

docker run --rm -v "$BUILD/src/modules:/ext:ro" -v "$ROOT/tools/pdo-cfwmysql:/t:ro" \
	-v "$HELPERS:/w/host-helpers.php:ro" php:8.5-cli \
	php -d extension=/ext/pdo_cfwmysql.so -d auto_prepend_file=/t/prelude.php /t/driver.test.php

[ "${DIFF:-0}" = 1 ] || exit 0

docker network create "$NET" > /dev/null 2>&1 || true
docker rm -f pdo-cfwmysql-mysql > /dev/null 2>&1 || true
docker run -d --name pdo-cfwmysql-mysql --network "$NET" \
	-e MYSQL_ROOT_PASSWORD=root -e MYSQL_DATABASE=d mysql:8.0 > /dev/null
trap 'docker rm -f pdo-cfwmysql-mysql >/dev/null 2>&1; docker network rm "$NET" >/dev/null 2>&1 || true' EXIT

for _ in $(seq 1 60); do
	docker exec pdo-cfwmysql-mysql mysqladmin -uroot -proot ping 2> /dev/null | grep -q alive && break
	sleep 3
done

# shellcheck disable=SC2016
printf 'FROM php:8.5-cli\nRUN apt-get update -qq && apt-get install -y -qq --no-install-recommends $PHPIZE_DEPS >/dev/null && docker-php-ext-install pdo_mysql >/dev/null\n' \
	| docker build -q -t pdo-cfwmysql-ref -f - "$BUILD" > /dev/null

for _ in $(seq 1 10); do
	docker run --rm --network "$NET" -e ENGINE=mysql -e MYSQL_HOST=pdo-cfwmysql-mysql \
		-v "$ROOT/tools:/t:ro" pdo-cfwmysql-ref php /t/pdo-cfwmysql/differential.php \
		> "$BUILD/out/mysql.jsonl" 2> "$BUILD/out/mysql.err" && break
	sleep 4
done

docker run --rm -e ENGINE=cfw -v "$BUILD/src/modules:/ext:ro" -v "$ROOT/tools/pdo-cfwmysql:/t:ro" \
	-v "$HELPERS:/w/host-helpers.php:ro" php:8.5-cli \
	php -d extension=/ext/pdo_cfwmysql.so /t/differential.php > "$BUILD/out/cfw.jsonl"

diff "$BUILD/out/mysql.jsonl" "$BUILD/out/cfw.jsonl"
echo "differential: $(wc -l < "$BUILD/out/cfw.jsonl") cases identical to pdo_mysql"
