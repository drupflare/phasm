#!/usr/bin/env bash
# Builds the ledger85 research arm and its control with src/build-variant.sh.
#
# The ledger lives in emscripten's own dlmalloc.c, so the rc alone cannot carry it. This driver
# patches the builder's dlmalloc.c and src/library.js with the diffs in src/ledger85/ and mounts them
# over the builder's copies beside a private emsdk cache, so the system libraries are rebuilt from the
# mounted source. The control is built against the STOCK files with no extra flag, so the two differ
# by the ledger and nothing else.
#
# NO FLAG CARRIES THE JS HALF. A first attempt passed --js-library through EMCC_CFLAGS so configure's
# test programs would link; emcc then warned "linker flag ignored during compilation" on every
# compile, configure took each warning as a failed probe and dropped -fvisibility=hidden among
# others, and the link exported 8,522 symbols against the shipping module's 4,875. The function now
# lives in the mounted library.js, which every emcc link reads.
#
# usage:
#   build-ledger85.sh prepare <variant> <rig-dir>     clone, patch and fetch; takes the network
#   build-ledger85.sh copy <from> <to> <rig-dir>      copy a prepared, unbuilt tree
#   build-ledger85.sh build <variant> <rig-dir> [out]  compile and link into <rig-dir>/out/<out or variant>
#
# <variant> is ledger85 or ledger85-control. The trees live at <rig-dir>/php-wasm-<variant>.
# Docker is capped by the override this writes into each tree: 4 cpus, 6g, no swap.
set -euo pipefail

CMD="${1:?usage: build-ledger85.sh prepare|copy|build <variant> <rig-dir>}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"

STOCK_SHA=13c0ffca48960b1f4d760b654802070783af68e2c3507085ed537162c5596b16
PATCHED_SHA=09a061639324142899923a4ab5ceddc39ae96223589e0d000174144061f158de
LIB_STOCK_SHA=855cc0a7d281e4ff4fecad091dc7a90161f0484c657fa14759eee340f0419143
LIB_PATCHED_SHA=dfa901c70a2d731f0270efb6dc6de0da581602cf2e0388a3f8d08b2c7c4734de
PHP_VERSION=8.5
export PHP_VERSION

IMAGE="$(bash "$ROOT/src/pin-builder-image.sh" --print)"
EMSDK=/emsdk/upstream/emscripten

sha256_of() { sha256sum "$1" | cut -d' ' -f1; }

# copies one builder file out of the pinned image, checks it is the file the diff was cut against,
# and applies the diff to a second copy
stage_file() {
	local rig="$1" name="$2" path="$3" stock_sha="$4" patched_sha="$5" diff="$6"
	if [ ! -f "$rig/$name-stock" ]; then
		docker run --rm --cpus 1 --memory 1g --entrypoint cat "$IMAGE" "$path" > "$rig/$name-stock"
	fi
	[ "$(sha256_of "$rig/$name-stock")" = "$stock_sha" ] || {
		echo "the builder's $path is not the file $diff was cut against"
		exit 1
	}
	if [ ! -f "$rig/$name-ledger85" ]; then
		cp "$rig/$name-stock" "$rig/$name-ledger85"
		patch -s "$rig/$name-ledger85" < "$ROOT/src/ledger85/$diff"
		[ "$(sha256_of "$rig/$name-ledger85")" = "$patched_sha" ] || {
			echo "the patched $name does not match the recorded hash"
			exit 1
		}
	fi
}

stage_sources() {
	local rig="$1"
	stage_file "$rig" dlmalloc.c "$EMSDK/system/lib/dlmalloc.c" "$STOCK_SHA" "$PATCHED_SHA" dlmalloc-ledger.diff
	stage_file "$rig" library.js "$EMSDK/src/library.js" "$LIB_STOCK_SHA" "$LIB_PATCHED_SHA" library-ledger.diff
}

# emcc reuses a cached libmalloc whatever source is mounted, so a cache is bound to one dlmalloc.c
hold_cache() {
	local dir="$1" want="$2"
	mkdir -p "$dir"
	if [ -f "$dir/.dlmalloc-sha256" ]; then
		[ "$(cat "$dir/.dlmalloc-sha256")" = "$want" ] || {
			echo "$dir was built from another dlmalloc.c"
			exit 1
		}
	elif [ -n "$(ls -A "$dir")" ]; then
		echo "$dir holds libraries of unknown origin"
		exit 1
	else
		echo "$want" > "$dir/.dlmalloc-sha256"
	fi
}

# The override carries the caps and the mounts; compose merges it over php-wasm's own file.
# Mode stock: dependencies, configure and the control. Mode ledger: the patched files in their own cache.
write_override() {
	local rig="$1" pw="$2" mode="$3" cache dlmalloc library
	# the builder runs as uid 1000 and /emsdk is root-owned, so `emcc -v` inside libtool's probe dies on
	# git's safe.directory check and every dependency's .la names a .so that never gets built
	mkdir -p "$pw/.cfw-home"
	printf '[safe]\n\tdirectory = *\n' > "$pw/.cfw-home/.gitconfig"
	if [ "$mode" = ledger ]; then
		cache="$rig/cache-ledger85"
		dlmalloc="$rig/dlmalloc.c-ledger85"
		library="$rig/library.js-ledger85"
		hold_cache "$cache" "$PATCHED_SHA"
	else
		cache="$rig/cache-stock"
		dlmalloc="$rig/dlmalloc.c-stock"
		library="$rig/library.js-stock"
		hold_cache "$cache" "$STOCK_SHA"
	fi
	cat > "$pw/docker-compose.override.yml" << EOF
services:
  emscripten-builder:
    mem_limit: 6g
    memswap_limit: 6g
    cpus: 4
    environment:
      EMCC_CORES: 4
      HOME: /src/.cfw-home
    volumes:
      - $cache:$EMSDK/cache/
      - $dlmalloc:$EMSDK/system/lib/dlmalloc.c:ro
      - $library:$EMSDK/src/library.js:ro
EOF
}

case "$CMD" in
	prepare)
		VARIANT="${2:?variant}"
		RIG="${3:?rig dir}"
		PW="$RIG/php-wasm-$VARIANT"
		RC="$ROOT/src/rc/$VARIANT.rc.pending"
		[ -f "$RC" ] || {
			echo "no $RC"
			exit 1
		}
		mkdir -p "$RIG"
		bash "$ROOT/src/pin-builder-image.sh"
		git clone https://github.com/seanmorris/php-wasm "$PW"
		(cd "$PW" && git checkout --detach "$(bash "$ROOT/src/php-pin.sh" php-wasm-ref)")
		(cd "$PW" && npm install --no-audit --no-fund && echo "packages visible to the Makefile: $(npm ls -p | wc -l)")
		stage_sources "$RIG"
		write_override "$RIG" "$PW" stock
		cp "$RC" "$PW/.php-wasm-rc"
		bash "$ROOT/src/stage-php-patch.sh" "$PW"
		PIN="$(bash "$ROOT/src/php-pin.sh" resolve "$PHP_VERSION")"
		(cd "$PW" && make "third_party/php${PHP_VERSION}-src/patched" \
			PHP_BUILDER_DIR="$PW" IS_TTY=0 ENV_DIR="$PW/" ENV_FILE="$PW/.php-wasm-rc" \
			PHP_VERSION_FULL="$PIN" PHP_BRANCH="php-$PIN")
		test -f "$PW/third_party/php${PHP_VERSION}-src/Zend/zend_execute.c"
		bash "$ROOT/src/patch-vm-interrupt.sh" "$PW"
		bash "$ROOT/src/patch-vm-interrupt.sh" "$PW" --verify
		bash "$ROOT/src/fetch-deps.sh" "$PW"
		;;
	copy)
		FROM="${2:?from}"
		TO="${3:?to}"
		RIG="${4:?rig dir}"
		[ ! -e "$RIG/php-wasm-$TO" ] || {
			echo "$RIG/php-wasm-$TO exists; not overwriting it"
			exit 1
		}
		cp -a "$RIG/php-wasm-$FROM" "$RIG/php-wasm-$TO"
		stage_sources "$RIG"
		write_override "$RIG" "$RIG/php-wasm-$TO" stock
		;;
	build)
		VARIANT="${2:?variant}"
		RIG="${3:?rig dir}"
		PW="$RIG/php-wasm-$VARIANT"
		stage_sources "$RIG"
		# a fourth argument names a second output, for a repeat build of the same tree
		export OUT="$RIG/out/${4:-$VARIANT}"
		export JOBS="${JOBS:-4}"
		if [ "$VARIANT" = ledger85 ]; then
			write_override "$RIG" "$PW" ledger
			# the long64 flags build-variant.sh derives, plus the one export the ledger adds;
			# build-static.sh evals MAKE_EXTRA, so the quotes inside are meant literally
			# shellcheck disable=SC2089,SC2090
			MAKE_EXTRA="EXTRA_CFLAGS='-DZEND_ENABLE_ZVAL_LONG64=1' EXTRA_FLAGS='-sSTACK_SIZE=8MB -Wl,--export=__instance_signal -Wl,--export=cfw_layout'"
			# shellcheck disable=SC2090
			export MAKE_EXTRA
		else
			write_override "$RIG" "$PW" stock
		fi
		bash "$ROOT/src/build-variant.sh" "$VARIANT" "$PW"
		;;
	*)
		echo "unknown command $CMD"
		exit 2
		;;
esac
