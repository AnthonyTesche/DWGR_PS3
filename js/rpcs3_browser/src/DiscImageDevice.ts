// The PS3 VFS performs synchronous reads. A dedicated worker waits on a
// shared mailbox and uses FileReaderSync so emulation never depends on the
// browser main thread's event loop.
export default class DiscImageDevice {
    module: any;
    file: File | null;
    fileSize: number;
    worker: Worker | null;
    status: string;
    lastRead: string;
    heap0Warning: string;

    constructor(module: any) {
        this.module = module;
        this.file = null;
        this.fileSize = 0;
        this.worker = null;
        this.status = 'idle';
        this.lastRead = '';
        this.heap0Warning = '';
    }

    getFileSize() {
        if (!this.file && !this.fileSize) throw new Error("No file set.");
        return this.fileSize;
    }

    getStatus() {
        if (this.heap0Warning) return this.heap0Warning;
        const mailboxAddress = this.module.getDiscReadMailboxAddress?.() >>> 0;
        const memory = this.module.wasmMemory || this.module.asm?.memory;
        let mailboxStatus = '';
        if (mailboxAddress && memory && typeof SharedArrayBuffer !== 'undefined' && memory.buffer instanceof SharedArrayBuffer) {
            const mailbox = new Int32Array(memory.buffer, mailboxAddress, 7);
            const request = Atomics.load(mailbox, 0) >>> 0;
            const acknowledged = Atomics.load(mailbox, 1) >>> 0;
            mailboxStatus = request === acknowledged
                ? `reader idle #${acknowledged}`
                : `read pending #${request} (ack #${acknowledged})`;
        }
        const lastRead = this.lastRead ? ` · last ${this.lastRead}` : '';
        const mailbox = mailboxStatus ? ` · ${mailboxStatus}` : '';
        return `${this.status}${lastRead}${mailbox}`;
    }

    setFile(file: File): Promise<void> {
        this.worker?.terminate();
        this.file = file;
        this.fileSize = file.size;
        return this.startReader(file, null);
    }

    setRemoteFile(url: string, size: number): Promise<void> {
        this.worker?.terminate();
        this.file = null;
        this.fileSize = size;
        return this.startReader(null, url);
    }

    private startReader(file: File | null, remoteUrl: string | null): Promise<void> {
        this.status = 'starting reader';
        const source = `
            self.onmessage = async ({data}) => {
                if (data.type !== 'init') return;
                const file = data.file;
                const remoteUrl = data.remoteUrl;
                const fileSize = data.fileSize;
                const memory = data.memory;
                const fixedBuffer = data.buffer;
                const mailbox = data.mailbox >>> 0;
                const view = new Int32Array(memory ? memory.buffer : fixedBuffer, mailbox, 7);
                let seen = Atomics.load(view, 0);
                let firstRead = true;
                let lastReportMs = 0;
                const chunkSize = 128 * 1024;
                const maxCacheSlots = 256;
                const remoteCacheMap = new Map();
                self.postMessage({ type: 'ready' });
                self.postMessage({ type: 'waiting' });

                for (;;) {
                    let request = Atomics.load(view, 0);
                    if (request === seen) {
                        // Timed waits also recover if the wasm futex wake is
                        // missed across the C++/JS boundary.
                        Atomics.wait(view, 0, seen, 100);
                        continue;
                    }

                    const dst = view[3] >>> 0;
                    const offset = (view[4] >>> 0) + (view[5] >>> 0) * 4294967296;
                    const size = view[6] >>> 0;
                    const targetBuffer = memory ? memory.buffer : fixedBuffer;
                    const seq = request >>> 0;
                    self.postMessage({ type: 'read-start', seq, offset, size });
                    let bytesRead = 0;
                    let length = 0;
                    try {
                        length = Math.min(size, Math.max(0, (file ? file.size : fileSize) - offset));
                        if (file) {
                            const buf = new FileReaderSync().readAsArrayBuffer(file.slice(offset, offset + length));
                            const srcView = new Uint8Array(buf);
                            new Uint8Array(targetBuffer, dst, srcView.byteLength).set(srcView);
                            bytesRead = srcView.byteLength;
                        } else {
                            let copied = 0;
                            while (copied < length) {
                                const cur = offset + copied;
                                const blockStart = Math.floor(cur / chunkSize) * chunkSize;
                                let block = remoteCacheMap.get(blockStart);
                                if (block) {
                                    remoteCacheMap.delete(blockStart);
                                    remoteCacheMap.set(blockStart, block);
                                } else {
                                    const end = Math.min(fileSize - 1, blockStart + chunkSize - 1);
                                    const response = await fetch(remoteUrl, { headers: { Range: 'bytes=' + blockStart + '-' + end } });
                                    if (response.status !== 206) throw new Error('Range request returned HTTP ' + response.status);
                                    block = await response.arrayBuffer();
                                    if (remoteCacheMap.size >= maxCacheSlots) {
                                        const oldest = remoteCacheMap.keys().next().value;
                                        remoteCacheMap.delete(oldest);
                                    }
                                    remoteCacheMap.set(blockStart, block);
                                }
                                const inBlock = cur - blockStart;
                                const take = Math.min(length - copied, block.byteLength - inBlock);
                                if (take <= 0) break;
                                new Uint8Array(targetBuffer, dst + copied, take).set(new Uint8Array(block, inBlock, take));
                                copied += take;
                            }
                            bytesRead = copied;
                        }
                    } catch (error) {
                        self.postMessage({ type: 'read-error', seq, message: String(error), offset, size });
                    }

                    Atomics.store(view, 2, bytesRead);
                    Atomics.store(view, 1, request);
                    Atomics.notify(view, 1);
                    const error = bytesRead === 0 && length !== 0;
                    if (Atomics.load(view, 0) === request) {
                        self.postMessage({ type: 'read-done', seq, bytesRead, offset, size, error });
                    }
                    const nowMs = Date.now();
                    if (firstRead || error || nowMs - lastReportMs >= 250) {
                        lastReportMs = nowMs;
                        self.postMessage({ type: 'read', seq, bytesRead, offset, size, error });
                    }
                    firstRead = false;
                    seen = request;
                    self.postMessage({ type: 'waiting' });
                }
            };
        `;
        const url = URL.createObjectURL(new Blob([source], { type: 'text/javascript' }));
        this.worker = new Worker(url);

        const memory = this.module.wasmMemory || this.module.asm?.memory || null;
        return new Promise<void>((resolve, reject) => {
            const worker = this.worker!;
            let firstRead = true;
            const readyTimeout = window.setTimeout(() => {
                worker.terminate();
                reject(new Error('O worker de leitura da imagem não iniciou.'));
            }, 10000);
            worker.onmessage = ({ data }) => {
                if (data.type === 'ready') {
                    window.clearTimeout(readyTimeout);
                    URL.revokeObjectURL(url);
                    console.log('[DiscImageDevice] reader worker ready');
                    this.status = 'worker ready';
                    resolve();
                } else if (data.type === 'waiting') {
                    this.status = 'waiting for disc read';
                } else if (data.type === 'read-start') {
                    const seq = data.seq >>> 0;
                    this.status = `reading #${seq} ${data.size} B at 0x${data.offset.toString(16)}`;
                    if (firstRead) {
                        console.log(`[DiscImageDevice] first range read requested (${data.size} bytes at ${data.offset})`);
                        firstRead = false;
                    }
                } else if (data.type === 'read-error') {
                    this.status = `read error #${data.seq >>> 0} at 0x${data.offset.toString(16)}: ${data.message}`;
                    console.error(`[DiscImageDevice] read failed at ${data.offset}: ${data.message}`);
                } else if (data.type === 'read-done') {
                    const seq = data.seq >>> 0;
                    const result = `#${seq} ${data.bytesRead}/${data.size} B @0x${data.offset.toString(16)}`;
                    this.lastRead = data.error ? `#${seq} returned 0 bytes` : result;
                    if (!(data.error && this.status.startsWith(`read error #${seq} `))) {
                        this.status = data.error ? `read ${result} returned 0 bytes` : `read complete ${result}`;
                    }
                } else if (data.type === 'heap0-watch') {
                    this.heap0Warning = `heap0 ${data.before.toString(16)}→${data.after.toString(16)} read @0x${data.offset.toString(16)} dst=0x${data.dst.toString(16)}`;
                    console.error(`[DiscImageDevice] suspicious destination dst=0x${data.dst.toString(16)} bytes=${data.size} heap0=0x${data.before.toString(16)}->0x${data.after.toString(16)}`);
                }
            };
            worker.onerror = (event) => {
                window.clearTimeout(readyTimeout);
                URL.revokeObjectURL(url);
                reject(new Error(`Erro no worker de leitura da imagem: ${event.message}`));
            };
            worker.postMessage({
                type: 'init',
                file,
                remoteUrl,
                fileSize: this.fileSize,
                memory,
                buffer: this.module.HEAPU8.buffer,
                mailbox: this.module.getDiscReadMailboxAddress(),
            });
        });
    }
}
