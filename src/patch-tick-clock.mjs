/**
 * Makes the clock the wasm reads move on every read, in a built glue.
 *
 * Inside synchronous code the platform's `Date.now()` and `performance.now()` do not advance, so a
 * native loop that waits for the clock to change never returns: `usleep`, `sleep`, `time_nanosleep`,
 * `time_sleep_until` and any PHP loop on `microtime()` spin to the CPU ceiling (a held Drupal lock
 * is enough to reach it). The glue is emitted by emscripten at link time, so this runs after the
 * build.
 *
 * Both host imports the wasm reads time through share one count of reads since the real clock last
 * moved, and add one microsecond per read to the real value. A wait on one clock therefore shows up
 * on the other, so `usleep(25000)` still measures 25 ms in `microtime()`. Each import never returns less than
 * it returned before, and the count restarts when the real clock moves at the next I/O.
 *
 * Idempotent, and keyed on the patched shape. A glue holding neither the stock nor the patched form
 * fails, because a silent no-op here would put the spin back.
 *
 * Usage:
 *   node patch-tick-clock.mjs <glue.mjs> [<out.mjs>]
 *   node patch-tick-clock.mjs --verify <glue.mjs>
 */

import { readFileSync, writeFileSync } from 'node:fs';

const NOW = 'var _emscripten_get_now=()=>performance.now()';
const DATE = 'var _emscripten_date_now=()=>Date.now()';

/** `r` is the last real reading, `l` the last value handed out, `_tickK` the reads shared by both */
const tick = (read) =>
	`(()=>{var r=-1,l=-1;return()=>{var n=${read};if(n!==r){r=n;_tickK=0}else _tickK++;var v=n+_tickK*.001;return l=v>l?v:l+.001}})()`;
const NOW_FIXED = `var _tickK=0;var _emscripten_get_now=${tick('performance.now()')}`;
const DATE_FIXED = `var _emscripten_date_now=${tick('Date.now()')}`;

export function tickGlue(source) {
	let out = source;
	let applied = 0;
	for (const [stock, fixed] of [
		[NOW, NOW_FIXED],
		[DATE, DATE_FIXED]
	]) {
		if (out.includes(stock)) {
			out = out.replace(stock, fixed);
			applied++;
		}
	}
	const already = out.includes(NOW_FIXED) && out.includes(DATE_FIXED);
	return { out, applied, already };
}

function main() {
	const args = process.argv.slice(2);
	const verify = args[0] === '--verify';
	const [input, output = input] = verify ? args.slice(1) : args;
	if (!input) {
		console.error('usage: patch-tick-clock.mjs [--verify] <glue.mjs> [<out.mjs>]');
		process.exit(2);
	}
	const { out, applied, already } = tickGlue(readFileSync(input, 'utf8'));
	if (!already) {
		console.error(`patch-tick-clock: ${input} holds neither the stock nor the patched clock reads`);
		process.exit(1);
	}
	if (verify) {
		console.log('patch-tick-clock: verified');
		return;
	}
	if (applied > 0) writeFileSync(output, out);
	console.log(
		applied > 0
			? `patch-tick-clock: patched ${applied} site(s)`
			: 'patch-tick-clock: already patched'
	);
}

if (import.meta.url === `file://${process.argv[1]}`) main();
