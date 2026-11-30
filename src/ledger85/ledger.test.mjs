import assert from 'node:assert/strict';
import { mkdtempSync, readFileSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { EV, Ledger, readLedger, replay, walkHeap } from './ledger.mjs';

const MIB = 1048576;

function ledgerOf(events) {
	const l = new Ledger({
		getBuffer: () => new ArrayBuffer(64),
		chunkEvents: 4,
		peakStepBytes: MIB
	});
	for (const e of events) l.hook(...e);
	return l;
}

test('live bytes follow alloc, free and realloc pairs', () => {
	const l = ledgerOf([
		[EV.ALLOC, 100, 10, 12],
		[EV.CALLOC, 200, 20, 24],
		[EV.REALLOC_OUT, 100, 0, 12],
		[EV.REALLOC_IN, 300, 40, 44],
		[EV.FREE, 200, 0, 24]
	]);
	assert.equal(l.live, 44);
	assert.equal(l.count, 5);
	assert.equal(l.high, 68);
});

test('the file written round trips through the reader and replays clean', () => {
	const l = ledgerOf([
		[EV.ALLOC, 100, 10, 12],
		[EV.ALLOC, 200, 20, 24],
		[EV.FREE, 100, 0, 12],
		[EV.ALLOC_ALIGNED, 400, 16, 16],
		[EV.REALLOC_OUT, 200, 0, 24],
		[EV.REALLOC_IN, 500, 30, 32]
	]);
	const dir = mkdtempSync(join(tmpdir(), 'ledger85-'));
	writeFileSync(join(dir, 'l.bin'), l.toBuffer());
	const back = readLedger(join(dir, 'l.bin'));
	assert.equal(back.count, 6);
	const { live, liveBytes, anomalies } = replay(back);
	assert.deepEqual([...live.keys()].sort(), [400, 500]);
	assert.equal(liveBytes, 48);
	assert.deepEqual(anomalies, []);
	assert.equal(readFileSync(join(dir, 'l.bin')).length, 16 + 6 * 20);
});

test('replay names a release of a block it never saw and an overlapping allocation', () => {
	const back = ledgerOf([
		[EV.FREE, 100, 0, 12],
		[EV.ALLOC, 200, 8, 8],
		[EV.ALLOC, 200, 8, 8],
		[EV.UNSUPPORTED, 0, 3, 1]
	]);
	const dir = mkdtempSync(join(tmpdir(), 'ledger85-'));
	writeFileSync(join(dir, 'l.bin'), back.toBuffer());
	const { anomalies } = replay(readLedger(join(dir, 'l.bin')));
	assert.deepEqual(
		anomalies.map((a) => a.what),
		['release of an unknown block', 'allocation over a live block', 'unsupported call']
	);
});

test('the peak copy is taken at each 8 MiB step and only the last one is kept', () => {
	const buffers = [];
	const l = new Ledger({
		getBuffer: () => {
			const b = new ArrayBuffer(16);
			buffers.push(b);
			return b;
		},
		peakStepBytes: 8 * MIB
	});
	l.beginRequest();
	l.hook(EV.ALLOC, 1000, 4 * MIB, 4 * MIB);
	assert.equal(l.copy, undefined);
	l.hook(EV.ALLOC, 2000, 4 * MIB, 4 * MIB);
	assert.equal(l.copy.index, 1);
	l.hook(EV.ALLOC, 3000, 4 * MIB, 4 * MIB);
	l.hook(EV.ALLOC, 4000, 4 * MIB, 4 * MIB);
	assert.equal(l.copy.index, 3);
	assert.equal(l.copy.live, 16 * MIB);
	l.hook(EV.ALLOC, 5000, 2 * MIB, 2 * MIB);
	assert.equal(l.copy.index, 3);
	assert.equal(l.high - l.copy.live, 2 * MIB);
	assert.equal(l.highIndex, 4);
	l.beginRequest();
	assert.equal(l.copy, undefined);
});

test('the chunk walk finds in-use chunks and stops at top', () => {
	const mem = new Uint8Array(1024);
	const v = new DataView(mem.buffer);
	const facts = {
		mstate: 8,
		off_top: 0,
		off_seg: 4,
		malloc_alignment: 8,
		chunk_offset: 8,
		chunk_overhead: 4,
		min_chunk_size: 16
	};
	v.setUint32(8, 256 + 48 + 32, true);
	v.setUint32(12, 256, true);
	v.setUint32(16, 1024 - 256, true);
	v.setUint32(20, 0, true);
	v.setUint32(256 + 4, 48 | 3, true);
	v.setUint32(256 + 48 + 4, 32 | 1, true);
	v.setUint32(256 + 48 + 32 + 4, 100 | 1, true);
	const { blocks, freeChunks } = walkHeap(mem, facts);
	assert.deepEqual(blocks, [{ addr: 256 + 8, usable: 44 }]);
	assert.equal(freeChunks, 1);
});
