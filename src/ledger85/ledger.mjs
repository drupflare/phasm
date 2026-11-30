import { writeFileSync, readFileSync } from 'node:fs';
import { join } from 'node:path';

export const EV = {
	ALLOC: 1,
	FREE: 2,
	REALLOC_OUT: 3,
	REALLOC_IN: 4,
	ALLOC_ALIGNED: 5,
	CALLOC: 6,
	UNSUPPORTED: 9
};

/** the names behind the integers cfw_layout(which) takes, in the order dlmalloc.c switches on them */
export const LAYOUT_FIELDS = [
	'heap_base',
	'brk',
	'stack_lo',
	'stack_hi',
	'stack_pointer',
	'mstate',
	'malloc_alignment',
	'data_end',
	'off_top',
	'off_topsize',
	'off_least_addr',
	'off_seg',
	'sizeof_mstate',
	'min_chunk_size',
	'chunk_overhead',
	'chunk_offset'
];

const MAGIC = 0x4c574643;
const FIELDS = 5;
const RECORD_BYTES = FIELDS * 4;
const HEADER_BYTES = 16;
const MIB = 1048576;

/** reads every layout fact from a booted module; allocates nothing */
export function readLayout(module) {
	const out = {};
	LAYOUT_FIELDS.forEach((name, which) => {
		out[name] = module._cfw_layout(which) >>> 0;
	});
	return out;
}

/**
 * The host half of the allocation ledger.
 *
 * `hook` is what `Module.cfwLedger` must be before the module instantiates. Events go into typed
 * arrays here and never into linear memory. Live bytes and the high water are kept per event from
 * the usable sizes the wasm side reports, so no per-block map is held.
 *
 * The peak rule keeps ONE spare copy of linear memory: it is overwritten when the live total passes
 * the last copy by `peakStepBytes`, so the copy that survives a request is the last one taken in it.
 */
export class Ledger {
	constructor({ getBuffer, peakStepBytes = 8 * MIB, chunkEvents = 1 << 16 }) {
		this.getBuffer = getBuffer;
		this.peakStepBytes = peakStepBytes;
		this.chunkEvents = chunkEvents;
		this.chunks = [];
		this.count = 0;
		this.epoch = 0;
		this.live = 0;
		this.high = 0;
		this.highIndex = -1;
		this.unsupported = 0;
		this.copyLive = 0;
		this.spare = undefined;
		this.copy = undefined;
		this.hook = (kind, addr, requested, usable) => this.record(kind, addr, requested, usable);
	}

	record(kind, addr, requested, usable) {
		const at = this.count % this.chunkEvents;
		if (at === 0) this.chunks.push(new Uint32Array(this.chunkEvents * FIELDS));
		const chunk = this.chunks[this.chunks.length - 1];
		const o = at * FIELDS;
		chunk[o] = kind;
		chunk[o + 1] = addr;
		chunk[o + 2] = requested;
		chunk[o + 3] = usable;
		chunk[o + 4] = this.epoch;
		const index = this.count++;
		if (kind === EV.UNSUPPORTED) {
			this.unsupported++;
			return;
		}
		if (kind === EV.FREE || kind === EV.REALLOC_OUT) {
			this.live -= usable >>> 0;
			return;
		}
		this.live += usable >>> 0;
		if (this.live > this.high) {
			this.high = this.live;
			this.highIndex = index;
		}
		if (this.live >= this.copyLive + this.peakStepBytes) this.takeCopy(index);
	}

	takeCopy(index) {
		const source = new Uint8Array(this.getBuffer());
		if (!this.spare || this.spare.length !== source.length) {
			this.spare = new Uint8Array(source.length);
		}
		this.spare.set(source);
		this.copyLive = this.live;
		this.copy = { index, live: this.live, epoch: this.epoch };
	}

	beginRequest() {
		this.epoch++;
		this.high = this.live;
		this.highIndex = this.count - 1;
		this.copyLive = this.live;
		this.copy = undefined;
	}

	endRequest() {
		this.epoch++;
	}

	/** the event list as a ledger.bin body: a 16 byte header, then five u32 fields per event */
	toBuffer() {
		const out = Buffer.alloc(HEADER_BYTES + this.count * RECORD_BYTES);
		out.writeUInt32LE(MAGIC, 0);
		out.writeUInt32LE(1, 4);
		out.writeUInt32LE(RECORD_BYTES, 8);
		out.writeUInt32LE(this.count, 12);
		let at = HEADER_BYTES;
		for (let i = 0; i < this.chunks.length; i++) {
			const events = Math.min(this.chunkEvents, this.count - i * this.chunkEvents);
			const view = Buffer.from(this.chunks[i].buffer, 0, events * RECORD_BYTES);
			view.copy(out, at);
			at += view.length;
		}
		return out;
	}

	/** writes <name>.mem, <name>.ledger.bin, <name>.manifest.json and the peak copy when one exists */
	snapshot(dir, name, { layout, module = {}, extra = {} }) {
		const buffer = this.getBuffer();
		writeFileSync(join(dir, `${name}.mem`), new Uint8Array(buffer));
		writeFileSync(join(dir, `${name}.ledger.bin`), this.toBuffer());
		const manifest = {
			format: 1,
			module,
			memory_bytes: buffer.byteLength,
			heap_base: layout.heap_base,
			brk: layout.brk,
			stack_lo: layout.stack_lo,
			stack_hi: layout.stack_hi,
			stack_pointer: layout.stack_pointer,
			mstate: layout.mstate,
			malloc_alignment: layout.malloc_alignment,
			layout,
			events: this.count,
			epoch: this.epoch,
			live_bytes: this.live,
			high_water_bytes: this.high,
			high_water_index: this.highIndex,
			unsupported_calls: this.unsupported,
			peak: undefined,
			...extra
		};
		if (this.copy && this.spare) {
			writeFileSync(join(dir, `${name}.peak.mem`), this.spare);
			manifest.peak = {
				file: `${name}.peak.mem`,
				copy_index: this.copy.index,
				copy_live_bytes: this.copy.live,
				true_peak_index: this.highIndex,
				true_peak_live_bytes: this.high,
				gap_events: this.highIndex - this.copy.index,
				gap_bytes: this.high - this.copy.live,
				epoch: this.copy.epoch
			};
		}
		writeFileSync(join(dir, `${name}.manifest.json`), JSON.stringify(manifest, null, '\t') + '\n');
		return manifest;
	}
}

/** a ledger.bin read back: parallel arrays, one entry per event */
export function readLedger(path) {
	const file = readFileSync(path);
	if (file.readUInt32LE(0) !== MAGIC) throw new Error(`${path} is not a ledger file`);
	const count = file.readUInt32LE(12);
	const words = new Uint32Array(count * FIELDS);
	Buffer.from(words.buffer).set(file.subarray(HEADER_BYTES, HEADER_BYTES + count * RECORD_BYTES));
	const field = (n) => Uint32Array.from({ length: count }, (_, i) => words[i * FIELDS + n]);
	return {
		count,
		kind: field(0),
		addr: field(1),
		requested: field(2),
		usable: field(3),
		epoch: field(4)
	};
}

/** replays a ledger into the live block map; anomalies name every event that did not fit */
export function replay(ledger, upTo = ledger.count) {
	const live = new Map();
	const anomalies = [];
	let liveBytes = 0;
	for (let i = 0; i < upTo; i++) {
		const kind = ledger.kind[i];
		const addr = ledger.addr[i];
		const usable = ledger.usable[i];
		if (kind === EV.FREE || kind === EV.REALLOC_OUT) {
			const held = live.get(addr);
			if (!held) {
				anomalies.push({ index: i, what: 'release of an unknown block', addr });
			} else {
				if (held.usable !== usable) {
					anomalies.push({ index: i, what: 'size differs from the allocation', addr });
				}
				liveBytes -= held.usable;
				live.delete(addr);
			}
		} else if (kind === EV.UNSUPPORTED) {
			anomalies.push({ index: i, what: 'unsupported call', addr });
		} else {
			if (live.has(addr)) anomalies.push({ index: i, what: 'allocation over a live block', addr });
			live.set(addr, { usable, index: i });
			liveBytes += usable;
		}
	}
	return { live, liveBytes, anomalies };
}

const alignOffset = (a, alignment) =>
	a & (alignment - 1) ? (alignment - (a & (alignment - 1))) & (alignment - 1) : 0;

/**
 * Walks dlmalloc's chunks in a memory copy, using only facts the module reported, and returns the
 * in-use blocks as { addr, usable }. This is the independent check on the ledger: the two lists
 * must be the same list.
 */
export function walkHeap(mem, facts) {
	const view = new DataView(mem.buffer, mem.byteOffset, mem.byteLength);
	const u32 = (a) => view.getUint32(a, true);
	const word = 4;
	const top = u32(facts.mstate + facts.off_top);
	const blocks = [];
	let freeChunks = 0;
	let segments = 0;
	let seg = facts.mstate + facts.off_seg;
	while (seg !== 0) {
		segments++;
		const base = u32(seg);
		const size = u32(seg + word);
		const next = u32(seg + 2 * word);
		const end = base + size;
		let p = base + alignOffset(base + facts.chunk_offset, facts.malloc_alignment);
		while (p < end && p !== top) {
			const head = u32(p + word);
			const chunk = head & ~7;
			if (chunk < facts.min_chunk_size) break;
			if (head & 2) {
				blocks.push({ addr: p + facts.chunk_offset, usable: chunk - facts.chunk_overhead });
			} else {
				freeChunks++;
			}
			p += chunk;
		}
		seg = next;
	}
	return { blocks, top, freeChunks, segments };
}

/** every check the validation names, as { name, ok, detail } */
export function checkSnapshot({ mem, ledger, manifest }) {
	const checks = [];
	const add = (name, ok, detail) => checks.push({ name, ok, detail });
	const { live, liveBytes, anomalies } = replay(ledger);

	add('ledger replays with no anomaly', anomalies.length === 0, anomalies.slice(0, 5));
	add('live bytes agree with the manifest', liveBytes === manifest.live_bytes, {
		replay: liveBytes,
		manifest: manifest.live_bytes
	});

	const sorted = [...live.entries()].sort((a, b) => a[0] - b[0]);
	let outside = 0;
	let overlap = 0;
	let previousEnd = 0;
	for (const [addr, { usable }] of sorted) {
		if (addr < manifest.heap_base || addr + usable > manifest.brk) outside++;
		if (addr < previousEnd) overlap++;
		previousEnd = addr + usable;
	}
	add('every live block lies inside [heap_base, brk)', outside === 0, { outside });
	add('no live blocks overlap', overlap === 0, { overlap });
	add(
		'mstate lies in the static area',
		manifest.mstate > 0 && manifest.mstate < manifest.heap_base,
		{ mstate: manifest.mstate, heap_base: manifest.heap_base, data_end: manifest.layout.data_end }
	);
	add('brk is inside the memory', manifest.brk <= mem.length, {
		brk: manifest.brk,
		memory: mem.length
	});
	add('live bytes fit the heap', liveBytes <= manifest.brk - manifest.heap_base, {
		live: liveBytes,
		heap: manifest.brk - manifest.heap_base
	});

	const walked = walkHeap(mem, manifest.layout);
	const walkedMap = new Map(walked.blocks.map((b) => [b.addr, b.usable]));
	const onlyLedger = [];
	const sizeDiffers = [];
	for (const [addr, { usable }] of live) {
		if (!walkedMap.has(addr)) onlyLedger.push(addr);
		else if (walkedMap.get(addr) !== usable) sizeDiffers.push(addr);
	}
	const onlyHeap = walked.blocks.filter((b) => !live.has(b.addr)).map((b) => b.addr);
	add(
		'the chunk walk finds exactly the ledger blocks',
		!onlyLedger.length && !onlyHeap.length && !sizeDiffers.length,
		{
			walked: walked.blocks.length,
			ledger: live.size,
			only_in_ledger: onlyLedger.length,
			only_in_heap: onlyHeap.length,
			size_differs: sizeDiffers.length,
			sample_only_in_heap: onlyHeap.slice(0, 5),
			sample_only_in_ledger: onlyLedger.slice(0, 5)
		}
	);
	return {
		checks,
		events: ledger.count,
		live_blocks: live.size,
		live_bytes: liveBytes,
		heap_chunks_in_use: walked.blocks.length,
		heap_chunks_free: walked.freeChunks,
		segments: walked.segments
	};
}
