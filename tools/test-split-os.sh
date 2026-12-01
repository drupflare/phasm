#!/usr/bin/env bash
# Drives patch-split-os.sh through apply, --verify, --present and --revert over a synthetic php-wasm
# checkout. The builder's `docker run ... touch` is replaced by a host touch through an exported
# function, so the script's own state machine runs with no Docker and no php-src.
#
# Usage:
#   bash tools/test-split-os.sh

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SCRIPT="$HERE/src/patch-split-os.sh"
PASS=0
FAIL=0

ok() {
	if [ "$2" = "0" ]; then
		PASS=$((PASS + 1))
		echo "  ok   $1"
	else
		FAIL=$((FAIL + 1))
		echo "  FAIL $1"
	fi
}

# asserts a command exits with the code we expect, so a check that stops failing is caught
expect_exit() {
	local want="$1" label="$2"
	shift 2
	local got=0
	"$@" > /dev/null 2>&1 || got=$?
	if [ "$got" = "$want" ]; then
		ok "$label" 0
	else
		ok "$label (wanted exit $want, got $got)" 1
	fi
}

docker() {
	# docker run --rm -v <php-src>:/w -w /w alpine:3 touch <files...>
	local host="${4%:/w}"
	shift 8
	(cd "$host" && touch "$@")
}
export -f docker
export PHP_VERSION=8.5

TREE="$(mktemp -d -t splitos.XXXXXX)"
trap 'rm -rf "$TREE"' EXIT
CHECK="$TREE/php-wasm"
SRCDIR="$CHECK/third_party/php8.5-src"
MK="$CHECK/php.mk"
PRISTINE="$TREE/php.mk.pristine"
REF="$TREE/ref"

mkdir -p "$SRCDIR/ext/date/lib" "$SRCDIR/ext/dom" "$SRCDIR/Zend/Optimizer"
for f in ext/date/lib/parse_date.c ext/dom/php_dom.c Zend/zend_ast.c Zend/Optimizer/zend_inference.c Zend/Optimizer/zend_optimizer.c Zend/zend_ini_parser.c; do
	: > "$SRCDIR/$f"
done
printf 'include Makefile\n\nprint:\n\techo ok\n' > "$MK"
cp "$MK" "$PRISTINE"
touch -t 201001010000 "$REF"
touch -t 200001010000 "$SRCDIR/ext/date/lib/parse_date.c"

count_lines() {
	grep -c 'override EXTRA_CFLAGS += -Os$' "$MK" || true
}

expect_exit 0 "apply date" bash "$SCRIPT" "$CHECK" date
ok "php.mk gains one date override" "$([ "$(count_lines)" = 1 ] && grep -q '^ext/date/lib/parse_date.lo: override EXTRA_CFLAGS += -Os$' "$MK" && echo 0 || echo 1)"
ok "touched parse_date.c so make recompiles it" "$([ "$SRCDIR/ext/date/lib/parse_date.c" -nt "$REF" ] && echo 0 || echo 1)"
expect_exit 0 "verify date" bash "$SCRIPT" "$CHECK" date --verify
expect_exit 0 "present after apply" bash "$SCRIPT" "$CHECK" --present
expect_exit 0 "apply date again is a no-op" bash "$SCRIPT" "$CHECK" date
ok "no-op apply keeps one override" "$([ "$(count_lines)" = 1 ] && echo 0 || echo 1)"

expect_exit 0 "apply date dom" bash "$SCRIPT" "$CHECK" date dom
ok "cumulative apply holds two overrides" "$([ "$(count_lines)" = 2 ] && echo 0 || echo 1)"
expect_exit 0 "verify date dom" bash "$SCRIPT" "$CHECK" date dom --verify
expect_exit 1 "verify date alone fails when dom is also present" bash "$SCRIPT" "$CHECK" date --verify

expect_exit 1 "unknown group refused" bash "$SCRIPT" "$CHECK" bogus
expect_exit 1 "no group refused" bash "$SCRIPT" "$CHECK"

cp "$MK" "$TREE/before-missing"
mv "$SRCDIR/ext/dom/php_dom.c" "$TREE/php_dom.c.moved"
expect_exit 1 "missing source refused" bash "$SCRIPT" "$CHECK" date dom ini
ok "refused apply leaves php.mk alone" "$(cmp -s "$MK" "$TREE/before-missing" && echo 0 || echo 1)"
mv "$TREE/php_dom.c.moved" "$SRCDIR/ext/dom/php_dom.c"

expect_exit 0 "revert" bash "$SCRIPT" "$CHECK" --revert
expect_exit 1 "present after revert" bash "$SCRIPT" "$CHECK" --present
ok "revert restores php.mk byte for byte" "$(cmp -s "$MK" "$PRISTINE" && echo 0 || echo 1)"

printf 'print:\n\techo ok\n' > "$TREE/nomake.mk"
cp "$TREE/nomake.mk" "$MK"
expect_exit 1 "no include line refused" bash "$SCRIPT" "$CHECK" date
cp "$PRISTINE" "$MK"

mkdir -p "$CHECK/third_party/php8.3-src/ext/pcre" "$CHECK/third_party/php8.5-src/ext/pcre"
printf 'PHP_NEW_EXTENSION(pcre, php_pcre.c)\n' > "$CHECK/third_party/php8.3-src/ext/pcre/config0.m4"
printf 'PHP_NEW_EXTENSION(pcre, php_pcre.c)\n    -Os\n    -I@ext_srcdir@/pcre2lib\n' > "$CHECK/third_party/php8.5-src/ext/pcre/config0.m4"

PCRE="$HERE/src/patch-pcre-os.sh"
expect_exit 0 "pcre verify picks the 8.5 tree" env PHP_VERSION=8.5 bash "$PCRE" "$CHECK" --verify
expect_exit 1 "pcre verify on 8.3 tree fails, the 8.5 -Os is not there" env PHP_VERSION=8.3 bash "$PCRE" "$CHECK" --verify
expect_exit 1 "pcre refuses without PHP_VERSION rather than guessing among two trees" env -u PHP_VERSION bash "$PCRE" "$CHECK" --verify
expect_exit 1 "split refuses without PHP_VERSION" env -u PHP_VERSION bash "$SCRIPT" "$CHECK" date
expect_exit 1 "split refuses a PHP_VERSION with no tree" env PHP_VERSION=9.9 bash "$SCRIPT" "$CHECK" date

echo "passed $PASS, failed $FAIL"
[ "$FAIL" = 0 ]
