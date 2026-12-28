import LibRawModule from './libraw.js';

let ready;
let LibRawClass;
let raw;
let module;

async function initLibRaw() {
	ready = (async () => {
		// Pthreads must bootstrap the standalone Emscripten module, not this
		// RPC worker (whose message handler owns the public decoder calls).
		module = await LibRawModule({mainScriptUrlOrBlob: new URL('./libraw.js', import.meta.url).href});
		LibRawClass = module.LibRaw;
		raw = new LibRawClass();
	})();
}

initLibRaw();

function isTypedArray(obj) {
	return ArrayBuffer.isView(obj) && !(obj instanceof DataView);
}

// A browser delivers each Blob read through one pipe. Reading quarters side by
// side takes about half the time, and needs no more memory than one read.
async function readBlobIntoHeap(blob) {
	const {size} = blob;
	const target = raw.allocateInput(size);
	const partSize = Math.max(1024 * 1024, Math.ceil(size / 4));
	const parts = [];
	for (let start = 0; start < size; start += partSize) {
		parts.push(blob.slice(start, Math.min(size, start + partSize)).arrayBuffer()
			.then(part => target.set(new Uint8Array(part), start)));
	}
	// Wait for every part even after a failure: a late one must not write into
	// memory that the next file has reused.
	const failed = (await Promise.allSettled(parts)).find(({status}) => status === 'rejected');
	if (failed) throw failed.reason;
}

// Calls run in the order they arrive. The client can queue the next ones
// without waiting for a reply to pass through a busy page.
let queue = Promise.resolve();
self.onmessage = event => {
	queue = queue.then(() => runCall(event.data));
};

async function runCall({id, fn, args}) {
	try {
		await ready;
		if (fn === 'openIncrementalInput') {
			self.postMessage({
				id,
				event: 'incremental-open-start',
				timestamp: performance.now()
			});
		}
		let out;
		if (fn === 'warmup') {
			out = true;
		} else if (fn === 'openBlob') {
			const readStart = performance.now();
			await readBlobIntoHeap(args[0]);
			const fileReadMs = performance.now() - readStart;
			const openStart = performance.now();
			raw.openInput(args[1]);
			out = {fileReadMs, openMs: performance.now() - openStart};
		} else {
			out = raw[fn](...args);
		}
		if (fn === 'beginIncrementalInput') {
			out.heapBuffer = out.sharedView.buffer;
			delete out.sharedView;
		}
		const transferList = [];
		for (const key in out) {
			const value = out[key];
			// Shared memory is visible to both sides and cannot be transferred.
			if (isTypedArray(value) && !(value.buffer instanceof SharedArrayBuffer))
				transferList.push(value.buffer);
		}
		self.postMessage({id, out}, transferList);
	} catch (err) {
		self.postMessage({id, error: err.message});
	}
}
