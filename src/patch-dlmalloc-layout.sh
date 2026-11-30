#!/usr/bin/env bash
# Adds cfw_layout(which) to emscripten's dlmalloc.c so the host can read the allocator's layout.
#
# The accessor has to live inside dlmalloc.c: malloc_state, _gm_ and the chunk constants are static
# there. It returns sixteen facts by index (heap base, sbrk(0), stack bounds, the malloc_state
# address, its field offsets and the chunk constants), allocates nothing and calls nothing in the
# allocator, so allocation behaviour is unchanged. Linking it needs -Wl,--export=cfw_layout.
#
# The target is a staged copy of the builder's file, <dir>/dlmalloc.c, which
# src/stage-dlmalloc-layout.sh mounts over the builder's. The copy is host-writable; the builder's
# own file is not touched.
#
# Idempotent and keyed on the patched shape, never on a marker comment.
#
# usage: patch-dlmalloc-layout.sh <dir> [--verify|--revert]
#   (none)   patch <dir>/dlmalloc.c; a second run is a no-op
#   --verify exit 0 only if the accessor is present once, in field order, before the MORECORE notes
#   --revert remove the accessor, byte-identical to the original
#
# tools/test-patch-verify.sh drives all three modes over a synthetic dlmalloc.c.
set -euo pipefail

DIR="${1:?usage: patch-dlmalloc-layout.sh <dir> [--verify|--revert]}"
MODE="${2:-apply}"
F="$DIR/dlmalloc.c"

[ -f "$F" ] || {
	echo "no dlmalloc.c at $F"
	exit 1
}

if [ "$MODE" = "--verify" ]; then
	FAILED=0

	DEFS="$(grep -cF 'size_t cfw_layout(int which) {' "$F" || true)"
	if [ "$DEFS" != "1" ]; then
		echo "VERIFY FAIL: expected 1 cfw_layout definition, found $DEFS"
		FAILED=1
	fi

	if grep -qF 'cfw_ledger' "$F"; then
		echo "VERIFY FAIL: $F carries the allocation ledger, which this patch must not add"
		FAILED=1
	fi

	CASES=(
		'case 0: return (size_t)&__heap_base;'
		'case 1: return (size_t)sbrk(0);'
		'case 2: return (size_t)emscripten_stack_get_end();'
		'case 3: return (size_t)emscripten_stack_get_base();'
		'case 4: return (size_t)emscripten_stack_get_current();'
		'case 5: return (size_t)&_gm_;'
		'case 6: return (size_t)MALLOC_ALIGNMENT;'
		'case 7: return (size_t)&__data_end;'
		'case 8: return offsetof(struct malloc_state, top);'
		'case 9: return offsetof(struct malloc_state, topsize);'
		'case 10: return offsetof(struct malloc_state, least_addr);'
		'case 11: return offsetof(struct malloc_state, seg);'
		'case 12: return sizeof(struct malloc_state);'
		'case 13: return (size_t)MIN_CHUNK_SIZE;'
		'case 14: return (size_t)CHUNK_OVERHEAD;'
		'case 15: return (size_t)TWO_SIZE_T_SIZES;'
	)
	PREV=0
	for line in "${CASES[@]}"; do
		LINE_NO="$(grep -nF "$line" "$F" | head -1 | cut -d: -f1)"
		if [ -z "$LINE_NO" ] || [ "$LINE_NO" -le "$PREV" ]; then
			echo "VERIFY FAIL: '$line' is missing or out of order (line ${LINE_NO:-none}, after $PREV)"
			FAILED=1
		else
			PREV="$LINE_NO"
		fi
	done

	NOTES_LINE="$(grep -nF 'Alternative MORECORE functions' "$F" | head -1 | cut -d: -f1)"
	DEF_LINE="$(grep -nF 'size_t cfw_layout(int which) {' "$F" | head -1 | cut -d: -f1)"
	if [ -z "$NOTES_LINE" ] || [ -z "$DEF_LINE" ] || [ "$DEF_LINE" -ge "$NOTES_LINE" ]; then
		echo "VERIFY FAIL: cfw_layout must precede the MORECORE notes; it is at ${DEF_LINE:-none}, they are at ${NOTES_LINE:-none}"
		FAILED=1
	fi

	for need in '#include <emscripten/stack.h>' 'extern unsigned char __heap_base;' \
		'extern unsigned char __data_end;' '__attribute__((used))'; do
		grep -qF "$need" "$F" || {
			echo "VERIFY FAIL: the accessor lacks $need"
			FAILED=1
		}
	done

	[ "$FAILED" = "0" ] || exit 1
	echo "verified $F: cfw_layout defined once, 16 fields in order, used, no ledger"
	exit 0
fi

if [ "$MODE" = "--revert" ]; then
	grep -qF 'size_t cfw_layout(int which) {' "$F" || {
		echo "not patched, nothing to revert: $F"
		exit 0
	}
elif grep -qF 'size_t cfw_layout(int which) {' "$F"; then
	bash "$0" "$DIR" --verify || {
		echo "$F carries another revision of the accessor; stage a fresh copy"
		exit 1
	}
	echo "already patched: $F"
	exit 0
fi

python3 - "$F" "$MODE" << 'PY'
import sys

path, mode = sys.argv[1], sys.argv[2]
src = open(path).read()

ANCHOR = (
	'#endif\n'
	'\n'
	'/* -------------------- Alternative MORECORE functions ------------------- */\n'
)

BLOCK = '''/* layout facts the host reads at snapshot time; no statics, nothing allocated */
#if defined(__EMSCRIPTEN__) && !ONLY_MSPACES
#include <emscripten/stack.h>
extern unsigned char __heap_base;
extern unsigned char __data_end;

__attribute__((used))
size_t cfw_layout(int which) {
    switch (which) {
    case 0: return (size_t)&__heap_base;
    case 1: return (size_t)sbrk(0);
    case 2: return (size_t)emscripten_stack_get_end();
    case 3: return (size_t)emscripten_stack_get_base();
    case 4: return (size_t)emscripten_stack_get_current();
    case 5: return (size_t)&_gm_;
    case 6: return (size_t)MALLOC_ALIGNMENT;
    case 7: return (size_t)&__data_end;
    case 8: return offsetof(struct malloc_state, top);
    case 9: return offsetof(struct malloc_state, topsize);
    case 10: return offsetof(struct malloc_state, least_addr);
    case 11: return offsetof(struct malloc_state, seg);
    case 12: return sizeof(struct malloc_state);
    case 13: return (size_t)MIN_CHUNK_SIZE;
    case 14: return (size_t)CHUNK_OVERHEAD;
    case 15: return (size_t)TWO_SIZE_T_SIZES;
    default: return (size_t)-1;
    }
}
#endif

'''

PATCHED = '#endif\n\n' + BLOCK + '/* -------------------- Alternative MORECORE functions ------------------- */\n'

old, new = (ANCHOR, PATCHED) if mode != '--revert' else (PATCHED, ANCHOR)
if src.count(old) != 1:
	shape = 'the patched shape' if mode == '--revert' else 'the expected shape'
	sys.stderr.write('anchor not in %s (found %d); refusing to edit:\n%s\n' % (shape, src.count(old), old))
	sys.exit(1)
open(path, 'w').write(src.replace(old, new, 1))
print('reverted %s' % path if mode == '--revert' else 'patched %s' % path)
PY

if [ "$MODE" != "--revert" ]; then
	bash "$0" "$DIR" --verify
fi
