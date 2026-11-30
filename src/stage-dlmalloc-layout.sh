#!/usr/bin/env bash
# Stages a dlmalloc.c carrying cfw_layout and a compose file that mounts it into the builder.
#
# The stock file is read out of the pinned builder image, checked against the hash the patch was
# written for, patched with src/patch-dlmalloc-layout.sh and verified. A second compose file mounts
# it over the builder's copy beside a private emsdk cache: emcc reuses a cached libdlmalloc whatever
# source is mounted, so the cache is bound to one dlmalloc.c and a cache of unknown origin is refused.
#
# Prints the COMPOSE_FILE value that includes the new file, for the caller to export. Compose reads
# docker-compose.override.yml only when COMPOSE_FILE is unset, so an existing override is listed too.
#
# usage: stage-dlmalloc-layout.sh <php-wasm-checkout>
set -euo pipefail

SRC="${1:?usage: stage-dlmalloc-layout.sh <php-wasm-checkout>}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"

STOCK_SHA=13c0ffca48960b1f4d760b654802070783af68e2c3507085ed537162c5596b16
PATCHED_SHA=52a3b50d785f6c12bbc9f4746164a8208dd3cd4d277ddb8d97c73f7200dc3895
EMSDK=/emsdk/upstream/emscripten
IMAGE="$(bash "$ROOT/src/pin-builder-image.sh" --print)"
DIR="$(cd "$SRC" && pwd)/.cfw-layout"

sha256_of() {
	if command -v sha256sum > /dev/null; then
		sha256sum "$1" | cut -d' ' -f1
	else
		shasum -a 256 "$1" | cut -d' ' -f1
	fi
}

mkdir -p "$DIR"
if [ ! -f "$DIR/dlmalloc.stock.c" ]; then
	docker run --rm --cpus 1 --memory 1g --entrypoint cat "$IMAGE" "$EMSDK/system/lib/dlmalloc.c" \
		> "$DIR/dlmalloc.stock.c"
fi
[ "$(sha256_of "$DIR/dlmalloc.stock.c")" = "$STOCK_SHA" ] || {
	echo "the builder's dlmalloc.c is not the file patch-dlmalloc-layout.sh was written against" >&2
	exit 1
}
[ -f "$DIR/dlmalloc.c" ] || cp "$DIR/dlmalloc.stock.c" "$DIR/dlmalloc.c"
bash "$ROOT/src/patch-dlmalloc-layout.sh" "$DIR" >&2
[ "$(sha256_of "$DIR/dlmalloc.c")" = "$PATCHED_SHA" ] || {
	echo "the patched dlmalloc.c does not match the recorded hash" >&2
	exit 1
}

mkdir -p "$DIR/cache"
if [ -f "$DIR/cache/.dlmalloc-sha256" ]; then
	[ "$(cat "$DIR/cache/.dlmalloc-sha256")" = "$PATCHED_SHA" ] || {
		echo "$DIR/cache was built from another dlmalloc.c" >&2
		exit 1
	}
elif [ -n "$(ls -A "$DIR/cache")" ]; then
	echo "$DIR/cache holds libraries of unknown origin" >&2
	exit 1
else
	echo "$PATCHED_SHA" > "$DIR/cache/.dlmalloc-sha256"
fi

cat > "$SRC/docker-compose.layout.yml" << EOF
services:
  emscripten-builder:
    volumes:
      - $DIR/cache:$EMSDK/cache/
      - $DIR/dlmalloc.c:$EMSDK/system/lib/dlmalloc.c:ro
EOF

FILES="$SRC/docker-compose.yml"
[ -f "$SRC/docker-compose.override.yml" ] && FILES="$FILES:$SRC/docker-compose.override.yml"
echo "$FILES:$SRC/docker-compose.layout.yml"
