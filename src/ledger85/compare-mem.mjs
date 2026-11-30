// Byte comparison of two linear memory copies.
//
//   node compare-mem.mjs <a.mem> <b.mem> [--noise <a2.mem>] [--noise2 <b2.mem>]
//     [--facts <manifest.json>] [--top <n>]
//
// A noise copy is a second boot of the same build; bytes that differ between the two boots of one
// build are what the harness alone produces (clocks, seeds), so they are reported separately and
// left out of the count that decides "identical".
import { readFileSync, writeFileSync } from 'node:fs';

const args = Object.fromEntries(
	process.argv.slice(4).flatMap((a, i, all) => {
		if (!a.startsWith('--')) return [];
		const next = all[i + 1];
		return [[a.slice(2), next && !next.startsWith('--') ? next : true]];
	})
);
const read = (p) => new Uint8Array(readFileSync(p));
const a = read(process.argv[2]);
const b = read(process.argv[3]);
const n = Math.min(a.length, b.length);

function diffMask(x, y) {
	const m = new Uint8Array(n);
	for (let i = 0; i < n; i++) if (x[i] !== y[i]) m[i] = 1;
	return m;
}

const raw = diffMask(a, b);
const noise = new Uint8Array(n);
for (const key of ['noise', 'noise2']) {
	if (!args[key]) continue;
	const own = key === 'noise' ? a : b;
	const m = diffMask(own, read(args[key]));
	for (let i = 0; i < n; i++) if (m[i]) noise[i] = 1;
}

const facts = args.facts ? JSON.parse(readFileSync(args.facts, 'utf8')) : undefined;
const layout = facts?.layout ?? facts;
const regionOf = (at) => {
	if (!layout?.stack_lo) return 'unknown';
	if (at < layout.stack_lo) return 'static';
	if (at < layout.stack_hi) return 'stack';
	return 'heap';
};

const regions = {};
const runs = [];
let total = 0;
let unexplained = 0;
let current;
for (let i = 0; i < n; i++) {
	if (!raw[i]) {
		current = undefined;
		continue;
	}
	total++;
	const explained = noise[i] === 1;
	if (!explained) unexplained++;
	const key = `${regionOf(i)}${explained ? ' (noise)' : ''}`;
	regions[key] = (regions[key] ?? 0) + 1;
	if (!explained) {
		if (current && current.end === i) {
			current.end = i + 1;
		} else {
			current = { start: i, end: i + 1 };
			runs.push(current);
		}
	}
}

const top = Number(args.top ?? 25);
const report = {
	a: process.argv[2],
	b: process.argv[3],
	compared_bytes: n,
	length_a: a.length,
	length_b: b.length,
	differing_bytes: total,
	noise_bytes: noise.reduce((s, v) => s + v, 0),
	unexplained_differing_bytes: unexplained,
	unexplained_runs: runs.length,
	by_region: regions,
	largest_runs: [...runs]
		.sort((x, y) => y.end - y.start - (x.end - x.start))
		.slice(0, top)
		.map((r) => ({ start: r.start, length: r.end - r.start, region: regionOf(r.start) }))
};
if (args.runs) writeFileSync(args.runs, JSON.stringify(runs));
console.log(JSON.stringify(report, null, '\t'));
