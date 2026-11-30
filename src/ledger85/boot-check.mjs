// Boots a tuned interpreter under node, takes snapshots, and with --ledger validates each one.
//
//   node boot-check.mjs --wasm <tuned wasm> --glue <tuned glue> --php-wasm <php-wasm package dir>
//     --out <dir> --name <prefix> [--ledger] [--workload] [--sha <sha256 of the wasm>]
//
// A ledger build gets Module.cfwLedger before instantiation and a manifest per snapshot. A control
// build gets the same boot and a bare .mem plus the stack facts its own exports give.
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { createHash } from 'node:crypto';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';
import { Ledger, checkSnapshot, readLayout, readLedger } from './ledger.mjs';

const args = Object.fromEntries(
	process.argv.slice(2).flatMap((a, i, all) => {
		if (!a.startsWith('--')) return [];
		const next = all[i + 1];
		return [[a.slice(2), next && !next.startsWith('--') ? next : true]];
	})
);
for (const need of ['wasm', 'glue', 'php-wasm', 'out', 'name']) {
	if (!args[need]) throw new Error(`--${need} is required`);
}
mkdirSync(args.out, { recursive: true });

globalThis.location ??= new URL(pathToFileURL(process.cwd() + '/').href);
globalThis.self ??= globalThis;

const { PhpBase } = await import(pathToFileURL(join(args['php-wasm'], 'PhpBase.mjs')).href);
const { default: PHPFactory } = await import(pathToFileURL(args.glue).href);
const bytes = readFileSync(args.wasm);
const wasmSha = createHash('sha256').update(bytes).digest('hex');
const module = await WebAssembly.compile(bytes);
const imports = WebAssembly.Module.imports(module);
const memory = imports.some((i) => i.kind === 'memory')
	? new WebAssembly.Memory({ initial: 1024, maximum: 65536 })
	: undefined;
const hasLedger = imports.some((i) => i.name === 'cfw_ledger');
if (args.ledger && !hasLedger)
	throw new Error('--ledger given but the module has no cfw_ledger import');

const getBuffer = () => memory.buffer;
const ledger = args.ledger ? new Ledger({ getBuffer }) : undefined;
const out = [];
const php = new PhpBase(Promise.resolve({ default: PHPFactory }), {
	ini: ['opcache.enable=0', 'opcache.enable_cli=0', 'memory_limit=256M'].join('\n'),
	printErr: () => {},
	onAbort: (what) => out.push(`abort: ${String(what)}`),
	...(ledger ? { cfwLedger: ledger.hook } : {}),
	instantiateWasm(imp, receive) {
		if (memory) imp.env.memory = memory;
		WebAssembly.instantiate(module, imp).then((instance) => receive(instance, module));
		return {};
	}
});
php.addEventListener('output', (e) => out.push(String(e.detail)));
const mod = await php.binary;

async function run(code) {
	ledger?.beginRequest();
	await php._run(code);
	ledger?.endRequest();
}

out.length = 0;
await run('<?php echo PHP_INT_SIZE . " " . PHP_VERSION;');
const banner = out.join('').trim();

const stackFacts = () => ({
	stack_lo: mod._emscripten_stack_get_end() >>> 0,
	stack_hi: mod._emscripten_stack_get_base() >>> 0,
	stack_pointer: mod._emscripten_stack_get_current() >>> 0
});

const module_info = { sha256: wasmSha, bytes: bytes.length, php: banner };
const results = { name: args.name, banner, snapshots: [] };

function snapshot(label) {
	const name = `${args.name}-${label}`;
	if (!ledger) {
		writeFileSync(join(args.out, `${name}.mem`), new Uint8Array(memory.buffer));
		const facts = { ...stackFacts(), memory_bytes: memory.buffer.byteLength, derived: true };
		writeFileSync(
			join(args.out, `${name}.manifest.json`),
			JSON.stringify(facts, null, '\t') + '\n'
		);
		results.snapshots.push({ name, ...facts });
		return;
	}
	const layout = readLayout(mod);
	const manifest = ledger.snapshot(args.out, name, { layout, module: module_info });
	const mem = new Uint8Array(readFileSync(join(args.out, `${name}.mem`)));
	const verdict = checkSnapshot({
		mem,
		ledger: readLedger(join(args.out, `${name}.ledger.bin`)),
		manifest
	});
	results.snapshots.push({ name, manifest, verdict });
}

snapshot('boot');
if (args.workload) {
	await run(`<?php
		$a = [];
		for ($i = 0; $i < 20000; $i++) { $a[] = str_repeat('x', $i % 512) . $i; }
		$j = json_encode($a);
		$b = json_decode($j, true);
		unset($a);
		$s = '';
		for ($i = 0; $i < 2000; $i++) { $s .= md5((string) $i); }
		echo strlen($j) + count($b) + strlen($s);`);
	snapshot('req1');
}

writeFileSync(
	join(args.out, `${args.name}.summary.json`),
	JSON.stringify(results, null, '\t') + '\n'
);
console.log(JSON.stringify(results, null, '\t'));
process.exit(0);
