#!/usr/bin/env bash
# Adds -Os to the compile flags of the BUNDLED pcre2 in php-src's ext/pcre config.
#
# php_pcre2_match is the third-largest function body in the shipping interpreter (131 KB), and the
# V8 tier-up compile zone it creates is one of the three that dominate the peak. The bundled pcre2
# objects take their flags from the extension's PHP_NEW_EXTENSION cflags, so one line in that list
# reaches every pcre2lib object and php_pcre.c without a per-file Makefile rule.
#
# Keyed on the SHAPE of the list: the `-I@ext_srcdir@/pcre2lib` line of the bundled branch, which
# occurs once. Refuses when the shape is missing or not unique, rather than building a binary that
# matches the arm it is supposed to differ from.
#
# Runs inside the builder container: php-src is created there, so on a Linux runner it is owned by
# the container's uid and the host cannot rewrite the file (the same trap as patch-vm-interrupt.sh).
#
#   bash src/patch-pcre-os.sh <php-wasm-checkout>
#   bash src/patch-pcre-os.sh <php-wasm-checkout> --verify
#   bash src/patch-pcre-os.sh <php-wasm-checkout> --revert
set -euo pipefail

SRC="${1:?usage: patch-pcre-os.sh <php-wasm-checkout> [--verify|--revert]}"
MODE="${2:-apply}"
[ -d "$SRC" ] || {
	echo "no php-wasm checkout at $SRC"
	exit 1
}

# the checkout holds one php-src per series (CI has 8.3 and 8.5), so the tree is chosen by PHP_VERSION
PHP_VERSION="${PHP_VERSION:?set PHP_VERSION to the rc series, e.g. 8.5}"
PHP_TREE="$SRC/third_party/php${PHP_VERSION}-src"
[ -d "$PHP_TREE" ] || {
	echo "no php-src for PHP $PHP_VERSION at $PHP_TREE"
	exit 1
}
FOUND=()
for c in "$PHP_TREE"/ext/pcre/config0.m4 "$PHP_TREE"/ext/pcre/config.m4; do [ -f "$c" ] && FOUND+=("$c"); done
[ "${#FOUND[@]}" -eq 1 ] || {
	echo "expected one ext/pcre config under $PHP_TREE, found ${#FOUND[@]}"
	exit 1
}
CONFIG="${FOUND[0]}"
PHP_SRC="$(dirname "$(dirname "$(dirname "$CONFIG")")")"
REL="${CONFIG#"$PHP_SRC"/}"

# awk over the file inside the container; the file is read in place, never rewritten by the host
inside() {
	docker run --rm -v "$PHP_SRC:/w" -w /w alpine:3 sh -c "$1"
}

MARK='^    -Os$'
ANCHOR='^    -I@ext_srcdir@/pcre2lib$'

ANCHORS="$(grep -c -- "$ANCHOR" "$CONFIG" || true)"
OSLINES="$(grep -c -- "$MARK" "$CONFIG" || true)"

if [ "$MODE" = "--verify" ]; then
	[ "$OSLINES" -eq 1 ] || {
		echo "$REL has $OSLINES '    -Os' lines, expected exactly 1; the patch did not take"
		exit 1
	}
	awk 'prev == "    -Os" && $0 == "    -I@ext_srcdir@/pcre2lib" { ok = 1 } { prev = $0 } END { exit !ok }' "$CONFIG" || {
		echo "the -Os line is not directly above the bundled pcre2lib include in $REL"
		exit 1
	}
	echo "verified: -Os in the bundled pcre2 cflags of $REL"
	exit 0
fi

if [ "$MODE" = "--revert" ]; then
	[ "$OSLINES" -eq 1 ] || {
		echo "$REL has $OSLINES '    -Os' lines; nothing to revert cleanly"
		exit 1
	}
	inside "sed -i '/^    -Os\$/d' $REL"
	[ "$(grep -c -- "$MARK" "$CONFIG" || true)" -eq 0 ] || {
		echo "revert did not remove the -Os line"
		exit 1
	}
	echo "reverted: -Os removed from $REL"
	exit 0
fi

if [ "$OSLINES" -eq 1 ]; then
	echo "already patched: $REL"
	bash "$0" "$SRC" --verify
	exit 0
fi

[ "$ANCHORS" -eq 1 ] || {
	echo "$REL has $ANCHORS bundled pcre2lib include lines, expected exactly 1"
	echo "upstream changed the ext/pcre config; find the bundled cflags before building this arm"
	exit 1
}

echo "patching $REL"
inside "sed -i 's|^    -I@ext_srcdir@/pcre2lib\$|    -Os\n&|' $REL"
bash "$0" "$SRC" --verify
