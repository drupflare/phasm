#!/usr/bin/env bash
# Compiles single giant php-src objects with -Os, one make override per object in php-wasm's php.mk.
#
# An rc line cannot carry this, and neither can a plain target-specific assignment. The rc is read by
# the outer make, but php-src's objects are built by an inner `make ... -f ../../php.mk` that receives
# EXTRA_CFLAGS on its command line, and a command-line variable beats a target-specific `+=` unless the
# assignment says `override`.
#
# Groups name the giant bodies from the split note (date, dom, ast, inference, optimizer, ini). An apply
# rewrites the whole block to the groups given. Make does not see a flag change, so every object whose
# override is new is touched in the php-src tree; the objects are then rebuilt on the next make.
#
#   bash src/patch-split-os.sh <php-wasm-checkout> <group>...          apply
#   bash src/patch-split-os.sh <php-wasm-checkout> <group>... --verify
#   bash src/patch-split-os.sh <php-wasm-checkout> --present           exit 0 when any override is there
#   bash src/patch-split-os.sh <php-wasm-checkout> --revert
set -euo pipefail

SRC="${1:?usage: patch-split-os.sh <php-wasm-checkout> <group>... [--verify|--present|--revert]}"
shift
MODE=apply
WANTED=()
for arg in "$@"; do
	case "$arg" in
		--verify | --present | --revert) MODE="${arg#--}" ;;
		*) WANTED+=("$arg") ;;
	esac
done

[ -d "$SRC" ] || {
	echo "no php-wasm checkout at $SRC"
	exit 1
}
MK="$SRC/php.mk"
[ -f "$MK" ] || {
	echo "no $MK"
	exit 1
}

# the checkout holds one php-src per series (CI has 8.3 and 8.5), so the tree is chosen by PHP_VERSION
PHP_VERSION="${PHP_VERSION:?set PHP_VERSION to the rc series, e.g. 8.5}"
PHP_SRC="$SRC/third_party/php${PHP_VERSION}-src"
[ -d "$PHP_SRC" ] || {
	echo "no php-src for PHP $PHP_VERSION at $PHP_SRC"
	exit 1
}

LINE_RE='^[A-Za-z0-9_/.-]+[.]lo: override EXTRA_CFLAGS [+][=] -Os$'

object_for() {
	case "$1" in
		date) echo ext/date/lib/parse_date.lo ;;
		dom) echo ext/dom/php_dom.lo ;;
		ast) echo Zend/zend_ast.lo ;;
		inference) echo Zend/Optimizer/zend_inference.lo ;;
		optimizer) echo Zend/Optimizer/zend_optimizer.lo ;;
		ini) echo Zend/zend_ini_parser.lo ;;
		*) return 1 ;;
	esac
}

# touch inside the builder's uid space; php-src is created by the build, so the host may not own it
touch_in_src() {
	docker run --rm -v "$PHP_SRC:/w" -w /w alpine:3 touch "$@"
}

present() {
	grep -E "$LINE_RE" "$MK" || true
}

if [ "$MODE" = present ]; then
	[ -n "$(present)" ]
	exit $?
fi

if [ "$MODE" = revert ]; then
	OLD="$(present)"
	[ -n "$OLD" ] || {
		echo "no split overrides in $MK; nothing to revert"
		exit 0
	}
	grep -vE "$LINE_RE" "$MK" > "$MK.new" || true
	mv "$MK.new" "$MK"
	TOUCH=()
	while IFS= read -r line; do
		obj="${line%%:*}"
		TOUCH+=("${obj%.lo}.c")
	done <<< "$OLD"
	touch_in_src "${TOUCH[@]}"
	[ -z "$(present)" ] || {
		echo "revert left split overrides in $MK"
		exit 1
	}
	echo "reverted: split -Os overrides removed from php.mk"
	exit 0
fi

[ "${#WANTED[@]}" -gt 0 ] || {
	echo "no split groups given; use a SPLIT_OS= line in the rc"
	exit 1
}

WANT=""
TOUCH=()
for g in "${WANTED[@]}"; do
	obj="$(object_for "$g")" || {
		echo "unknown split group '$g'"
		exit 1
	}
	[ -f "$PHP_SRC/${obj%.lo}.c" ] || {
		echo "split group '$g' has no source at ${obj%.lo}.c in $PHP_SRC"
		exit 1
	}
	WANT="${WANT}${obj}: override EXTRA_CFLAGS += -Os"$'\n'
done

OLD="$(present)"
if [ "$MODE" = verify ]; then
	[ "$OLD" = "${WANT%$'\n'}" ] || {
		echo "php.mk split overrides do not match the groups: ${WANTED[*]}"
		echo "found:"
		echo "${OLD:-<none>}"
		exit 1
	}
	echo "verified: split -Os overrides for ${WANTED[*]} in php.mk"
	exit 0
fi

[ "$OLD" = "${WANT%$'\n'}" ] && {
	echo "already applied: ${WANTED[*]}"
	exit 0
}

grep -q '^include Makefile$' "$MK" || {
	echo "php.mk has no 'include Makefile' line; the overrides cannot be placed"
	exit 1
}

while IFS= read -r line; do
	[ -n "$line" ] || continue
	obj="${line%%:*}"
	grep -qxF "$line" <<< "$OLD" || TOUCH+=("${obj%.lo}.c")
done <<< "${WANT%$'\n'}"

grep -vE "$LINE_RE" "$MK" > "$MK.new" || true
mv "$MK.new" "$MK"
[ -z "$(tail -c 1 "$MK")" ] || printf '\n' >> "$MK"
printf '%s' "$WANT" >> "$MK"

if [ "${#TOUCH[@]}" -gt 0 ]; then
	touch_in_src "${TOUCH[@]}"
fi
echo "applied split -Os overrides for ${WANTED[*]}; touched ${#TOUCH[@]} source(s)"
bash "$0" "$SRC" "${WANTED[@]}" --verify
