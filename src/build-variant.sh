#!/usr/bin/env bash
# Builds one php-wasm variant into vendor/static-<variant>, driving
# src/build-static.sh with the rc in src/rc/<variant>.rc.
#
# Variants named vmswitch / vmgoto additionally regenerate Zend/zend_vm_execute.h
# with a different ZEND_VM_KIND before building. That regeneration MUST run under
# PHP 8.3 or 8.4, never 8.5: PHP 8.5 predefines ZEND_VM_KIND (as the string
# "ZEND_VM_KIND_TAILCALL"), so the generator's own define() silently fails and it
# emits `#define ZEND_VM_KIND` with an empty value. Hence docker php:8.3-cli.
#
# Never overwrites an existing build: each vendor/static-* directory cost hours.
set -euo pipefail

VARIANT="${1:?usage: build-variant.sh <variant> [php-wasm-checkout]}"
SRC="${2:-/tmp/phpwasm-build/php-wasm}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
RC="$ROOT/src/rc/${VARIANT}.rc"
OUT="${OUT:-$ROOT/vendor/static-${VARIANT}}"
PRISTINE=/tmp/phpwasm-build/vmgen-pristine

# configure writes the `configured` stamp as the builder's uid inside a php-src the builder created,
# so a host rm is refused on any rebuild of that tree; the container removes it
drop_configured() {
	[ -e "$1/configured" ] || return 0
	docker run --rm -v "$1:/w" alpine:3 rm -f /w/configured
}

# an unproven arm lives as .rc.pending so the push matrix cannot schedule it; building one
# explicitly by name is how it earns the rename
if [ ! -f "$RC" ] && [ -f "$RC.pending" ]; then
	echo "building the PENDING rc $RC.pending; rename it to $RC once it links"
	RC="$RC.pending"
fi
[ -f "$RC" ] || {
	echo "no rc file at $RC"
	exit 1
}
# the MAKEFILE, not the directory. `-d` passes against a tree docker left behind: a `-v` mount of a
# path that does not exist creates it, so one failed regeneration turns $SRC into a stub that every
# later run accepts and then fails inside, several minutes and one image pull later
[ -f "$SRC/Makefile" ] || {
	echo "no php-wasm checkout at $SRC (no Makefile there)"
	echo "clone it first; a directory alone is not a checkout"
	exit 1
}
compgen -G "$OUT/*.wasm" > /dev/null && {
	echo "refusing to overwrite an existing build at $OUT"
	exit 1
}

cp "$RC" "$SRC/.php-wasm-rc"

PHP_VERSION="$(sed -n 's/^PHP_VERSION=\([0-9][0-9.]*\).*/\1/p' "$RC" | tail -1)"
PHP_VERSION="${PHP_VERSION:-8.3}"
export PHP_VERSION
echo "building $VARIANT at PHP $PHP_VERSION"

case "$VARIANT" in
	vmgoto) VM_KIND=GOTO ;;
	# NOT a VM_KIND regeneration; see the TAIL_CALL patch below for why
	*) VM_KIND= ;;
esac

# Flags that are NOT link-only have to arrive as a make command-line variable: Makefile:209 clears
# EXTRA_CFLAGS after the rc is included, so an rc cannot carry a compile flag at all. Derived here
# rather than in build.yml so a local build is the same build CI runs -- it was only in the workflow,
# which meant a local `build-variant.sh jspisjlj` silently compiled without -sSUPPORT_LONGJMP=wasm.
COMPILE_FLAGS=
LINK_FLAGS=
grep -q 'SUPPORT_LONGJMP=wasm' "$RC" && COMPILE_FLAGS="$COMPILE_FLAGS -sSUPPORT_LONGJMP=wasm"
grep -q 'MEMORY64=1' "$RC" && COMPILE_FLAGS="$COMPILE_FLAGS -sMEMORY64=1"
# Zend/zend_long.h sets ZEND_ENABLE_ZVAL_LONG64 from compiler predefines and derives
# SIZEOF_ZEND_LONG from it; no configure macro is involved, so a -D is the whole mechanism
grep -q 'ZEND_LONG64=1' "$RC" && COMPILE_FLAGS="$COMPILE_FLAGS -DZEND_ENABLE_ZVAL_LONG64=1"
# the patched VM yield suspends only under JSPI; patch-vm-interrupt.sh stubs it otherwise
grep -q 'JSPI=1' "$RC" && COMPILE_FLAGS="$COMPILE_FLAGS -DCFW_VM_JSPI=1"
# -mbulk-memory is an LLVM TARGET FEATURE, so it has to be on the compile line for every object;
# putting it only on the link leaves each object already lowered to a libc memcpy call
grep -q 'BULK_MEMORY=1' "$RC" && {
	COMPILE_FLAGS="$COMPILE_FLAGS -mbulk-memory"
	LINK_FLAGS="$LINK_FLAGS -mbulk-memory"
}
# same shape as -mbulk-memory and for the same reason: -mtail-call is an LLVM TARGET FEATURE, so an
# object compiled without it is already lowered to an ordinary call and no link flag recovers it
grep -q 'TAIL_CALL=1' "$RC" && {
	COMPILE_FLAGS="$COMPILE_FLAGS -mtail-call"
	LINK_FLAGS="$LINK_FLAGS -mtail-call"
	# The SHIPPED zend_vm_execute.h already carries 4,926 _TAILCALL handlers, the macro definitions
	# and 21 `#if ZEND_VM_KIND == ZEND_VM_KIND_TAILCALL` guards: the kind is chosen at COMPILE time,
	# not at generation time. Regenerating with ZEND_VM_GEN_KIND=5 is therefore WRONG and was tried
	# -- the generator's macro-emission switch has cases for HYBRID and CALL only, so kind 5 matches
	# nothing, emits no ZEND_OPCODE_HANDLER_RET / _ARGS / ZEND_VM_TAIL_CALL, and the handlers it
	# does emit reference macros that no longer exist. CI failed with 20 `unknown type name` errors.
	#
	# So: leave the shipped header alone and satisfy the gate instead. Measured against this emcc,
	# HAVE_MUSTTAIL and __clang__ hold while HAVE_PRESERVE_NONE and the arch test do not. Both of
	# those are patched in the gate below rather than defined here: -DHAVE_PRESERVE_NONE=1 would make
	# zend_portability.h define ZEND_PRESERVE_NONE as the attribute and REDEFINE this empty one, which
	# is the opposite of what it was reaching for. Empty selects the default calling convention; it
	# costs the register-pressure win and leaves musttail, the half that emits return_call, untouched.
	COMPILE_FLAGS="$COMPILE_FLAGS -DZEND_PRESERVE_NONE="
}
# MALLOC picks the allocator implementation, which is compiled INTO the output, so both halves
grep -q 'MALLOC=emmalloc' "$RC" && {
	COMPILE_FLAGS="$COMPILE_FLAGS -sMALLOC=emmalloc"
	LINK_FLAGS="$LINK_FLAGS -sMALLOC=emmalloc"
}
# IMPORTED_MEMORY is link-only: it changes who CREATES the WebAssembly.Memory, not how code
# addresses it
grep -q 'IMPORTED_MEMORY=1' "$RC" && LINK_FLAGS="$LINK_FLAGS -sIMPORTED_MEMORY=1"
# the C stack size is link-only too. php-wasm's Makefile hardcodes `-s TOTAL_STACK=32MB`, and
# EXTRA_FLAGS lands after it on the emcc line, where the later setting wins. Anchored so a comment
# naming the marker does not turn it on
STACK_SIZE_RC="$(sed -n 's/^STACK_SIZE=//p' "$RC" | tail -n1)"
[ -n "$STACK_SIZE_RC" ] && LINK_FLAGS="$LINK_FLAGS -sSTACK_SIZE=$STACK_SIZE_RC"
if grep -q '^STACK_GUARD=1' "$RC" && [ ! -d "$ROOT/node_modules/binaryen" ]; then
	echo "$RC asks for STACK_GUARD=1, which needs binaryen; run bun install in $ROOT first"
	exit 1
fi
# Both link-only, and both are needed before a side module can be placed: the table has to grow to
# hold a library's element segment, and `__stack_pointer` is one of the five globals every side
# module imports. A build with only the first links the library and then cannot give it a stack.
# emcc emits `max == initial` without ALLOW_TABLE_GROWTH and stops exporting the global by default,
# so the two failures look unrelated and are one missing pair. See the rc for what this costs.
grep -q 'TABLE_GROWTH=1' "$RC" && {
	LINK_FLAGS="$LINK_FLAGS -sALLOW_TABLE_GROWTH=1"
	LINK_FLAGS="$LINK_FLAGS -Wl,--export=__stack_pointer"
}
# The same pair with the stack pointer IMPORTED rather than exported: exporting a mutable global is
# what cost ~8%, and an import shares it with a side module just as well. The link keeps the global
# module-private; src/import-stack-pointer.mjs moves it to an import after the build, below.
grep -q 'STACK_POINTER=import' "$RC" && LINK_FLAGS="$LINK_FLAGS -sALLOW_TABLE_GROWTH=1"
# the shim finds __instance_signal among the exports; wasm-ld refuses to export a symbol the tree
# does not define, so the rc flag is checked against the patched source here rather than at link
grep -q 'INSTANCE_SIGNAL=1' "$RC" && {
	grep -qF 'ZEND_API volatile uint32_t __instance_signal' "$SRC/third_party/php${PHP_VERSION}-src/Zend/zend_execute.c" || {
		echo "$RC exports __instance_signal, but zend_execute.c has no such word; apply patch-vm-interrupt.sh first"
		exit 1
	}
	LINK_FLAGS="$LINK_FLAGS -Wl,--export=__instance_signal"
}
# cfw_layout lives in dlmalloc.c, which is staged and mounted below; the export only links once it exists
grep -q '^CFW_LAYOUT=1' "$RC" && LINK_FLAGS="$LINK_FLAGS -Wl,--export=cfw_layout"
if [ -n "$COMPILE_FLAGS" ] || [ -n "$LINK_FLAGS" ]; then
	# each value is QUOTED as one argument: an arm passing two compile flags produces
	# `EXTRA_CFLAGS=-DX=1 -mbulk-memory`, and unquoted that hands make `-mbulk-memory` as an
	# option rather than as part of the assignment. make answers with its usage and exit 2,
	# which looks like a toolchain failure -- it killed the emmalloc and bulkmem arms
	DERIVED=
	[ -n "$COMPILE_FLAGS" ] && DERIVED="EXTRA_CFLAGS='${COMPILE_FLAGS# }'"
	[ -n "$LINK_FLAGS" ] && DERIVED="$DERIVED EXTRA_FLAGS='${LINK_FLAGS# }'"
	# a caller-supplied MAKE_EXTRA wins, so an explicit override is still possible
	MAKE_EXTRA="${MAKE_EXTRA:-${DERIVED# }}"
	export MAKE_EXTRA
	echo "derived flags for $VARIANT: $MAKE_EXTRA"
fi

# php-wasm hardcodes the patch release per minor and an rc cannot move it (the assignment follows the
# rc include), so the pinned release arrives as make variables; src/php-versions.lock names it
PHP_PINNED="$(bash "$ROOT/src/php-pin.sh" resolve "$PHP_VERSION")"
if [ -n "$PHP_PINNED" ]; then
	MAKE_EXTRA="${MAKE_EXTRA:+$MAKE_EXTRA }PHP_VERSION_FULL=$PHP_PINNED PHP_BRANCH=php-$PHP_PINNED"
	export MAKE_EXTRA
	echo "pinned PHP $PHP_PINNED for the $PHP_VERSION series"
fi

# wasm64 changes the ABI of every object, so a tree configured for wasm32 cannot be reused: the
# `configured` stamp is a plain file target and would otherwise be honoured across the change.
#
# The stamp lives in the CHECKOUT ROOT, not in php-src: php-src is created by the builder container
# and is not host-writable on a Linux runner, which is the same trap that broke two patch scripts.
ABI=wasm32
grep -q 'MEMORY64=1' "$RC" && ABI=wasm64
# a long64 arm is wasm32 by pointer width and NOT by object layout: zend_long is 8 bytes, so every
# object differs and a tree compiled for plain wasm32 must not be reused
grep -q 'ZEND_LONG64=1' "$RC" && ABI="${ABI}-long64"
# same reasoning one level down: both of these change emitted code in every object, so a tree
# compiled without them cannot be relinked into an arm that has them
grep -q 'BULK_MEMORY=1' "$RC" && ABI="${ABI}-bulkmem"
grep -q 'MALLOC=emmalloc' "$RC" && ABI="${ABI}-emmalloc"
# the allocator is chosen inside php-src rather than by a flag, so a tree patched for it holds
# different objects; without this a zendalloc build could be relinked from a stock tree
grep -q 'ZEND_ALLOC=1' "$RC" && ABI="${ABI}-zendalloc"
# the VM regeneration rewrites zend_vm_execute.h into a different handler shape, and -mtail-call
# changes emitted code in every object; a tree compiled as CALL cannot be relinked into this
grep -q 'TAIL_CALL=1' "$RC" && ABI="${ABI}-tailcall"
# CFW_VM_JSPI changes the patched yield's objects, so a JSPI tree is not relinked as a stub build
grep -q 'JSPI=1' "$RC" && ABI="${ABI}-jspi"
# the pcre2 cflags are read by configure, so a tree configured without -Os cannot be reused
grep -q '^PCRE_OS=1' "$RC" && ABI="${ABI}-pcreos"
ABI_STAMP="$SRC/.php-wasm-abi"
WAS="$(cat "$ABI_STAMP" 2> /dev/null || echo wasm32)"
if [ "$WAS" != "$ABI" ]; then
	echo "the tree was built for $WAS and this is a $ABI build; forcing a reconfigure"
	drop_configured "$SRC/third_party/php${PHP_VERSION}-src"
fi
printf '%s\n' "$ABI" > "$ABI_STAMP"
MEMORY64=0
# read from the rc rather than from $ABI, which now carries a long64 suffix as well
grep -q 'MEMORY64=1' "$RC" && MEMORY64=1
export MEMORY64

PHP_SRC="$SRC/third_party/php${PHP_VERSION}-src"
ZEND="$PHP_SRC/Zend"

# a php-src cloned at another release is reused by make without a word, so an old tree would build
# the old version under the new pin
if [ -n "$PHP_PINNED" ] && [ -f "$PHP_SRC/main/php_version.h" ]; then
	TREE_VERSION="$(sed -n 's/^#define PHP_VERSION "\(.*\)"/\1/p' "$PHP_SRC/main/php_version.h")"
	[ "$TREE_VERSION" = "$PHP_PINNED" ] || {
		echo "the php-src at $PHP_SRC is $TREE_VERSION and src/php-versions.lock pins $PHP_PINNED"
		echo "use a fresh php-wasm checkout; a tree for another release cannot be reused"
		exit 1
	}
fi

# The pib_run exit bracket edits php-wasm's own source/pib/pib.c, which is host-writable, so it needs
# no container. Applied and verified here so a local build cannot skip it, and the negative is
# asserted so an unpatched control cannot be built from a checkout a patched arm already used.
if grep -q '^PIB_RUN_EXIT=1' "$RC"; then
	grep -q -- '--enable-cfwpark' "$RC" || {
		echo "$RC sets PIB_RUN_EXIT=1, whose pib_run calls cfw_park_held from ext/cfwpark"
		echo "add --enable-cfwpark to the rc"
		exit 1
	}
	bash "$ROOT/src/patch-pib-run.sh" "$SRC"
	bash "$ROOT/src/patch-pib-run.sh" "$SRC" --verify
elif bash "$ROOT/src/patch-pib-run.sh" "$SRC" --verify > /dev/null 2>&1; then
	echo "source/pib/pib.c in $SRC is patched and $RC has no PIB_RUN_EXIT line"
	echo "use a fresh php-wasm checkout, or run src/patch-pib-run.sh $SRC --revert first"
	exit 1
fi

# The layout accessor patches emscripten's dlmalloc.c inside the builder image, so it is staged beside
# the checkout and mounted over the builder's copy through a second compose file. Link-only: no php
# object changes, so the ABI stamp stays as it is.
if grep -q '^CFW_LAYOUT=1' "$RC"; then
	COMPOSE_FILE="$(bash "$ROOT/src/stage-dlmalloc-layout.sh" "$SRC")"
	export COMPOSE_FILE
	echo "mounting the layout dlmalloc.c through $COMPOSE_FILE"
fi

# The park extension, installed into php-src before configure. Copied INSIDE a container for the
# same reason the TAILCALL patch below is: php-src is created by the builder and is not
# host-writable on a Linux runner.
if grep -q -- '--enable-cfwpark' "$RC"; then
	# checked before the docker run, because mounting a missing path CREATES it and one failed
	# install would leave a stub that breaks every later run
	[ -d "$PHP_SRC" ] || {
		echo "no php-src at $PHP_SRC; php-src is cloned by the build, so build this variant"
		echo "once with --enable-cfwpark removed from the rc, then build again with it"
		exit 1
	}
	docker run --rm -v "$PHP_SRC:/w" -v "$ROOT/src/ext/cfwpark:/ext:ro" -w /w alpine:3 sh -c '
		mkdir -p ext/cfwpark
		cp /ext/cfwpark.c /ext/php_cfwpark.h /ext/config.m4 ext/cfwpark/
	'
	# php_cfwpark.h must be present when configure RUNS: PHP_NEW_EXTENSION emits its include into
	# main/internal_functions*.c only if it finds the header then, and without that include the
	# static link fails on an undeclared phpext_cfwpark_ptr. Dropping the stamp is what guarantees
	# the order on a tree that was already configured without the extension.
	drop_configured "$PHP_SRC"
	INSTALLED="$(docker run --rm -v "$PHP_SRC:/w" -w /w alpine:3 \
		sh -c 'ls ext/cfwpark 2>/dev/null | tr "\n" " "' || true)"
	case "$INSTALLED" in
		*cfwpark.c*php_cfwpark.h*) ;;
		*)
			echo "ext/cfwpark did not install; it reads: $INSTALLED"
			exit 1
			;;
	esac
	echo "installed ext/cfwpark ($INSTALLED) and forced a reconfigure"
fi
# The cfw MySQL PDO driver, installed the way the park is above. Copied inside a container for the
# same reason; configure reads its config.m4 only when the rc names --enable-pdo-cfwmysql.
if grep -q -- '--enable-pdo-cfwmysql' "$RC"; then
	[ -d "$PHP_SRC" ] || {
		echo "no php-src at $PHP_SRC; php-src is cloned by the build, so build this variant"
		echo "once with --enable-pdo-cfwmysql removed from the rc, then build again with it"
		exit 1
	}
	docker run --rm -v "$PHP_SRC:/w" -v "$ROOT/src/ext/pdo_cfwmysql:/ext:ro" -w /w alpine:3 sh -c '
		mkdir -p ext/pdo_cfwmysql
		cp /ext/config.m4 /ext/pdo_cfwmysql.c /ext/php_pdo_cfwmysql.h /ext/cfwmysql_core.h ext/pdo_cfwmysql/
	'
	drop_configured "$PHP_SRC"
	INSTALLED="$(docker run --rm -v "$PHP_SRC:/w" -w /w alpine:3 \
		sh -c 'ls ext/pdo_cfwmysql 2>/dev/null | tr "\n" " "' || true)"
	case "$INSTALLED" in
		*cfwmysql_core.h*config.m4*pdo_cfwmysql.c*php_pdo_cfwmysql.h*) ;;
		*)
			echo "ext/pdo_cfwmysql did not install; it reads: $INSTALLED"
			exit 1
			;;
	esac
	echo "installed ext/pdo_cfwmysql ($INSTALLED) and forced a reconfigure"
fi
# The cfw SQLite and PostgreSQL PDO drivers, installed the same way as the MySQL one above.
if grep -q -- '--enable-pdo-cfwsqlite' "$RC"; then
	[ -d "$PHP_SRC" ] || {
		echo "no php-src at $PHP_SRC; build once without --enable-pdo-cfwsqlite, then again with it"
		exit 1
	}
	docker run --rm -v "$PHP_SRC:/w" -v "$ROOT/src/ext/pdo_cfwsqlite:/ext:ro" -w /w alpine:3 sh -c '
		mkdir -p ext/pdo_cfwsqlite
		cp /ext/config.m4 /ext/pdo_cfwsqlite.c /ext/php_pdo_cfwsqlite.h /ext/cfwsqlite_core.h ext/pdo_cfwsqlite/
	'
	drop_configured "$PHP_SRC"
	INSTALLED="$(docker run --rm -v "$PHP_SRC:/w" -w /w alpine:3 \
		sh -c 'ls ext/pdo_cfwsqlite 2>/dev/null | tr "\n" " "' || true)"
	case "$INSTALLED" in
		*cfwsqlite_core.h*config.m4*pdo_cfwsqlite.c*php_pdo_cfwsqlite.h*) ;;
		*)
			echo "ext/pdo_cfwsqlite did not install; it reads: $INSTALLED"
			exit 1
			;;
	esac
	echo "installed ext/pdo_cfwsqlite ($INSTALLED) and forced a reconfigure"
fi
if grep -q -- '--enable-pdo-cfwpgsql' "$RC"; then
	[ -d "$PHP_SRC" ] || {
		echo "no php-src at $PHP_SRC; build once without --enable-pdo-cfwpgsql, then again with it"
		exit 1
	}
	docker run --rm -v "$PHP_SRC:/w" -v "$ROOT/src/ext/pdo_cfwpgsql:/ext:ro" -w /w alpine:3 sh -c '
		mkdir -p ext/pdo_cfwpgsql
		cp /ext/config.m4 /ext/pdo_cfwpgsql.c /ext/php_pdo_cfwpgsql.h ext/pdo_cfwpgsql/
	'
	drop_configured "$PHP_SRC"
	INSTALLED="$(docker run --rm -v "$PHP_SRC:/w" -w /w alpine:3 \
		sh -c 'ls ext/pdo_cfwpgsql 2>/dev/null | tr "\n" " "' || true)"
	case "$INSTALLED" in
		*config.m4*pdo_cfwpgsql.c*php_pdo_cfwpgsql.h*) ;;
		*)
			echo "ext/pdo_cfwpgsql did not install; it reads: $INSTALLED"
			exit 1
			;;
	esac
	echo "installed ext/pdo_cfwpgsql ($INSTALLED) and forced a reconfigure"
fi
# The cfw link, installed the same way. Its MINIT copies must exist before disable_functions runs.
if grep -q -- '--enable-cfwlink' "$RC"; then
	[ -d "$PHP_SRC" ] || {
		echo "no php-src at $PHP_SRC; build once without --enable-cfwlink, then again with it"
		exit 1
	}
	docker run --rm -v "$PHP_SRC:/w" -v "$ROOT/src/ext/cfwlink:/ext:ro" -w /w alpine:3 sh -c '
		mkdir -p ext/cfwlink
		cp /ext/config.m4 /ext/cfwlink.c /ext/php_cfwlink.h ext/cfwlink/
	'
	drop_configured "$PHP_SRC"
	INSTALLED="$(docker run --rm -v "$PHP_SRC:/w" -w /w alpine:3 \
		sh -c 'ls ext/cfwlink 2>/dev/null | tr "\n" " "' || true)"
	case "$INSTALLED" in
		*cfwlink.c*config.m4*php_cfwlink.h*) ;;
		*)
			echo "ext/cfwlink did not install; it reads: $INSTALLED"
			exit 1
			;;
	esac
	echo "installed ext/cfwlink ($INSTALLED) and forced a reconfigure"
fi
# Both halves of the TAILCALL gate that wasm32 fails. Patched INSIDE the container: php-src is
# created there and is not host-writable on a Linux runner, which is the trap that broke two earlier
# patch scripts. Keyed on the patched SHAPE rather than a marker, so a re-run is a no-op.
if grep -q 'TAIL_CALL=1' "$RC"; then
	# `@` as the delimiter, and the NARROWEST substring that identifies each half. A `|` delimiter
	# collides with the `||` inside the condition -- sed answered "bad option in substitution
	# expression" and the arm failed in 1.5 s. Both patterns occur exactly once in the file.
	docker run --rm -v "$PHP_SRC:/w" -w /w alpine:3 sh -c "
		grep -q 'defined(__aarch64__) || defined(__wasm__)' Zend/zend_vm_opcodes.h ||
			sed -i 's@defined(__aarch64__))@defined(__aarch64__) || defined(__wasm__))@' Zend/zend_vm_opcodes.h
		grep -q 'defined(HAVE_PRESERVE_NONE) || defined(__wasm__)' Zend/zend_vm_opcodes.h ||
			sed -i 's@defined(HAVE_PRESERVE_NONE)@(defined(HAVE_PRESERVE_NONE) || defined(__wasm__))@' Zend/zend_vm_opcodes.h
	"
	# read the gate back and PRINT it on refusal. The first attempt asserted `__wasm__.*__clang__`,
	# which the pinned php-8.5.2 tag cannot satisfy: `&& defined(__clang__)` was appended to that
	# condition after the tag, so the patch had taken and the check was reading the branch head
	GATE="$(docker run --rm -v "$PHP_SRC:/w" -w /w alpine:3 \
		grep -m1 HAVE_MUSTTAIL Zend/zend_vm_opcodes.h || true)"
	for want in 'defined(__aarch64__) || defined(__wasm__)' \
		'(defined(HAVE_PRESERVE_NONE) || defined(__wasm__))'; do
		case "$GATE" in
			*"$want"*) ;;
			*)
				echo "the TAILCALL gate patch did not take: $want"
				echo "  gate reads: $GATE"
				echo "refusing to build a CALL binary named vmtailcall"
				exit 1
				;;
		esac
	done
	echo "patched the TAILCALL gate to admit __wasm__: $GATE"
fi

# -Os on the bundled pcre2 cflags, marker-gated so every other rc sees no change. A tree patched
# by an arm that carries the marker is refused by an arm that does not, as pib-run is below.
if grep -q '^PCRE_OS=1' "$RC"; then
	bash "$ROOT/src/patch-pcre-os.sh" "$SRC"
elif bash "$ROOT/src/patch-pcre-os.sh" "$SRC" --verify > /dev/null 2>&1; then
	echo "$SRC has the -Os pcre2 patch and $RC has no PCRE_OS=1 line"
	echo "run src/patch-pcre-os.sh $SRC --revert first, or use a fresh php-wasm checkout"
	exit 1
fi

# Per-object -Os through php.mk, marker-gated like PCRE_OS. The groups are the words after SPLIT_OS=.
read -r -a SPLIT_GROUPS <<< "$(sed -n 's/^SPLIT_OS=//p' "$RC")" || true
if [ "${#SPLIT_GROUPS[@]}" -gt 0 ]; then
	bash "$ROOT/src/patch-split-os.sh" "$SRC" "${SPLIT_GROUPS[@]}"
elif bash "$ROOT/src/patch-split-os.sh" "$SRC" --present > /dev/null 2>&1; then
	echo "$SRC has the split -Os overrides in php.mk and $RC has no SPLIT_OS line"
	echo "run src/patch-split-os.sh $SRC --revert first, or use a fresh php-wasm checkout"
	exit 1
fi

if [ -n "$VM_KIND" ]; then
	# php-src is cloned BY the build, so on a tree that has never been built there is nothing to
	# regenerate yet. Checked before the docker run rather than after: mounting a missing path
	# CREATES it, so the failure would otherwise leave a stub behind that breaks the next run too
	[ -f "$ZEND/zend_vm_gen.php" ] || {
		echo "no $ZEND/zend_vm_gen.php; php-src is created by the build, so build this variant"
		echo "once without a VM kind (or run the php-wasm 'patched' target) before regenerating"
		exit 1
	}
	echo "regenerating the VM as ZEND_VM_KIND_${VM_KIND} under php:8.3-cli"
	# TAILCALL is NOT reachable through --with-vm-kind: the flag's switch accepts only
	# CALL|SWITCH|GOTO|HYBRID and everything else dies "Invalid vm kind". The generator DOES carry
	# the backend (ZEND_VM_KIND_TAILCALL = 5, with its own codegen branches); only the argument
	# parser omits it. `ZEND_VM_GEN_KIND` is defaulted behind `if (!defined(...))`, so pre-defining
	# it selects the kind without patching php-src at all
	if [ "$VM_KIND" = TAILCALL ]; then
		docker run --rm -v "$PHP_SRC:/w" -w /w/Zend php:8.3-cli \
			php -r 'define("ZEND_VM_GEN_KIND", 5); require "/w/Zend/zend_vm_gen.php";'
	else
		docker run --rm -v "$PHP_SRC:/w" -w /w/Zend php:8.3-cli \
			php zend_vm_gen.php --with-vm-kind="$VM_KIND"
	fi
	grep -q "define ZEND_VM_KIND[[:space:]]*ZEND_VM_KIND_${VM_KIND}" "$ZEND/zend_vm_opcodes.h" \
		|| {
			echo "VM regeneration did not take; refusing to build"
			exit 1
		}
elif [ "$PHP_VERSION" = 8.3 ] && [ -d "$ZEND" ]; then
	# restore the shipped HYBRID/CALL headers in case a vm variant ran before; vmgen-pristine
	# holds 8.3 headers, so it is only ever the right thing to copy into an 8.3 tree
	if [ -f "$PRISTINE/zend_vm_execute.h" ]; then
		cp "$PRISTINE/zend_vm_execute.h" "$PRISTINE/zend_vm_opcodes.h" "$ZEND/"
	fi
fi

OUT="$OUT" JOBS="${JOBS:-8}" bash "$ROOT/src/build-static.sh" "$SRC"

# the guard runs on the binary wasm-ld wrote, before any edit that moves the stack pointer global
if grep -q '^STACK_GUARD=1' "$RC"; then
	GUARDED=("$OUT"/*.wasm)
	if [ "${#GUARDED[@]}" != 1 ]; then
		echo "STACK_GUARD=1 expects one .wasm in $OUT"
		exit 1
	fi
	node "$ROOT/src/stack-guard.mjs" "${GUARDED[0]}" "${GUARDED[0]}"
	node "$ROOT/src/stack-guard.mjs" --verify "${GUARDED[0]}"
fi

if grep -q 'STACK_POINTER=import' "$RC"; then
	WASMS=("$OUT"/*.wasm)
	GLUES=("$OUT"/php*-worker.mjs)
	if [ "${#WASMS[@]}" != 1 ] || [ "${#GLUES[@]}" != 1 ]; then
		echo "STACK_POINTER=import expects one .wasm and one glue in $OUT"
		exit 1
	fi
	node "$ROOT/src/import-stack-pointer.mjs" "${WASMS[0]}" "${GLUES[0]}" "${WASMS[0]}" "${GLUES[0]}"
fi

# the clock the wasm reads must move inside synchronous code, or a native wait on it never returns
for GLUE in "$OUT"/php*-worker.mjs; do
	node "$ROOT/src/patch-tick-clock.mjs" "$GLUE"
	node "$ROOT/src/patch-tick-clock.mjs" --verify "$GLUE"
done
