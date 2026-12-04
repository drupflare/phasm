#!/usr/bin/env node
/**
 * Tests patch-tick-clock.mjs.
 *
 * The text half runs anywhere: it applies the patch to a synthetic glue and drives the patched
 * read functions under a frozen clock. The runtime half needs a built interpreter: with
 * `PHASM_GLUE` and `PHASM_WASM` set it runs PHP built-ins that wait on the clock in a child process
 * with `Date.now` and `performance.now` frozen (what the platform does inside synchronous code),
 * once on the stock glue where they must spin, and once on the patched glue where they must return.
 *
 * Usage:
 *   node tools/test-tick-clock.mjs
 *   PHASM_GLUE=php8.5-worker.mjs PHASM_WASM=php8.5.wasm node tools/test-tick-clock.mjs
 */

import { spawnSync } from 'node:child_process';
import { mkdtempSync, readFileSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { tickGlue } from '../src/patch-tick-clock.mjs';

const here = dirname(fileURLToPath(import.meta.url));
let pass = 0;
let fail = 0;
const ok = (label, cond) => {
	if (cond) pass++;
	else fail++;
	console.log(`  ${cond ? 'ok  ' : 'FAIL'} ${label}`);
};

if (process.argv[2] === '--child') {
	await child();
	process.exit(0);
}

const stock =
	'a;var _emscripten_get_now=()=>performance.now();b;var _emscripten_date_now=()=>Date.now();c';

// text half
{
	const first = tickGlue(stock);
	ok('patches both reads', first.applied === 2 && first.already);
	const second = tickGlue(first.out);
	ok('is idempotent', second.applied === 0 && second.already && second.out === first.out);
	ok('refuses a glue with neither form', !tickGlue('var x=1;').already);
	ok(
		'refuses a glue with one stock read',
		!tickGlue('var _emscripten_get_now=()=>performance.now();').already
	);

	const realNow = performance.now;
	const realDate = Date.now;
	const frozenP = realNow.call(performance);
	const frozenD = realDate();
	performance.now = () => frozenP;
	Date.now = () => frozenD;
	try {
		const load = new Function(
			`${first.out.replace(/^a;|;b;|;c$/g, ';')};return{n:_emscripten_get_now,d:_emscripten_date_now}`
		);
		const { n, d } = load();
		const reads = Array.from({ length: 1000 }, () => n());
		ok('advances under a frozen clock', reads[999] > reads[0]);
		ok(
			'is strictly monotonic',
			reads.every((v, i) => i === 0 || v > reads[i - 1])
		);
		ok('drifts 1 microsecond per read', Math.abs(reads[999] - reads[0] - 0.999) < 1e-6);
		d();
		for (let i = 0; i < 5; i++) n();
		const ahead = d() - frozenD;
		ok('a wait on one clock shows on the other', ahead > 0.0055 && ahead < 0.0065);
		const [d1, d2, d3] = [d(), d(), d()];
		ok('date read advances too', d1 >= frozenD && d2 > d1 && d3 > d2);
		performance.now = () => frozenP + 500;
		ok('snaps to the real clock when it moves', n() === frozenP + 500);
	} finally {
		performance.now = realNow;
		Date.now = realDate;
	}
}

// runtime half
const glue = process.env.PHASM_GLUE;
const wasm = process.env.PHASM_WASM;
if (glue && wasm) {
	const work = mkdtempSync(join(tmpdir(), 'tick-clock-'));
	const patched = join(work, 'patched.mjs');
	const src = readFileSync(resolve(glue), 'utf8');
	writeFileSync(patched, tickGlue(src).out);
	const stockCopy = join(work, 'stock.mjs');
	writeFileSync(stockCopy, src);
	const run = (g, code) => {
		const r = spawnSync(process.execPath, [fileURLToPath(import.meta.url), '--child', code], {
			env: { ...process.env, TICK_GLUE: g, TICK_WASM: resolve(wasm) },
			timeout: 6000,
			encoding: 'utf8'
		});
		if (r.error && r.error.code === 'ETIMEDOUT') return 'SPINS';
		return r.stdout.includes('RETURNED') ? r.stdout.trim() : `error: ${r.stderr.slice(-200)}`;
	};
	const cases = [
		'usleep(25000);',
		'sleep(1);',
		'time_nanosleep(0, 1000000);',
		'time_sleep_until(microtime(true) + 0.01);',
		'$t = microtime(true); while (microtime(true) < $t + 0.01) {}'
	];
	for (const code of cases) {
		ok(`stock glue spins: ${code}`, run(stockCopy, code) === 'SPINS');
		ok(`patched glue returns: ${code}`, run(patched, code).includes('RETURNED'));
	}
	const out = run(
		patched,
		'$t = microtime(true); usleep(25000); echo round((microtime(true) - $t) * 1e6), "us ";'
	);
	const us = Number(/(\d+)us/.exec(out)?.[1]);
	ok(`usleep(25000) measures 25 ms on the patched glue (${us} us)`, us >= 25000 && us < 40000);
	const mono = run(
		patched,
		'$p = 0; $bad = 0; for ($i = 0; $i < 200000; $i++) { $t = microtime(true); if ($t < $p) $bad++; $p = $t; } echo "bad=$bad ";'
	);
	ok('microtime never goes backwards over 200000 reads', mono.includes('bad=0'));
} else {
	console.log('  skip runtime half: set PHASM_GLUE and PHASM_WASM');
}

console.log(`${pass} passed, ${fail} failed`);
process.exit(fail > 0 ? 1 : 0);

async function child() {
	const { default: fs } = await import('node:fs');
	globalThis.self = { location: { href: 'file:///x/' } };
	const T = Date.now();
	const P = performance.now();
	Date.now = () => T;
	performance.now = () => P;
	const { default: PHP } = await import(resolve(process.env.TICK_GLUE));
	const module = await WebAssembly.compile(fs.readFileSync(process.env.TICK_WASM));
	const memory = new WebAssembly.Memory({ initial: 1024, maximum: 65536 });
	const outB = [];
	const php = await PHP({
		noInitialRun: true,
		stdout: (b) => {
			if (b != null) outB.push(b);
		},
		printErr: () => {},
		instantiateWasm(imports, receive) {
			imports.env.memory = memory;
			WebAssembly.instantiate(module, imports).then((i) => receive(i, module));
			return {};
		}
	});
	php.FS.writeFile('/php.ini', 'opcache.enable=0\nmemory_limit=-1\n');
	php.ccall('pib_storage_init', 'number', [], []);
	php.ccall('pib_init', 'number', ['string'], ['embed']);
	php.ccall('pib_run', 'number', ['string'], [`${process.argv[3]} echo "RETURNED";`]);
	console.log(Buffer.from(outB).toString().slice(-60));
}
