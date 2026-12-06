// Browser-side wrapper around the Emscripten-built RPCS3 WASM module.
//
// Mirrors Play!.js's PlayModule.ts: pick a memory variant via ?ram=, locate
// the matching .js/.wasm pair, hand-off WebGPU device + adapter to the C++
// side via embind initVmWebGPU, set up DiscImageDevice for streaming the
// PS3 ISO. The PS3's address space is wider than the PS2's (32-bit user
// space plus separate RSX VRAM), so the default heap is larger.
//
// Variants:
//   ?ram=512  → Rpcs3512  (small profile, 512 MB heap — testing only)
//   ?ram=1024 → Rpcs31024 (default — fits typical commercial games)
//   ?ram=2048 → Rpcs32048 (larger games + state with headroom)
//   ?ram=dyna → Rpcs3Dyna (growable memory; slower per-alloc, smaller start)
import Rpcs3512 from "./Rpcs3512";
import Rpcs31024 from "./Rpcs31024";
import Rpcs32048 from "./Rpcs32048";
import Rpcs3Dyna from "./Rpcs3Dyna";
import DiscImageDevice from "./DiscImageDevice";

export let Rpcs3Module: any = null;

// `ignore_log` flag — default TRUE. When set, the WASM module's stdout
// (every printf from the emulator core / log channels) is routed to a no-op
// so the page console stays quiet. `printErr` is left intact so genuine
// WASM aborts still surface. index.tsx silences the JS-side console too.
const ignoreLog = new URLSearchParams(window.location.search).get('ignore_log') !== 'false';

// Emscripten's libc prints "warning: unsupported syscall: __syscall_X" via
// `err()` (which defaults to console.warn) every time rpcs3 calls mlock /
// mprotect / madvise / getrusage / etc. The stubs return success so these
// are pure noise — but they fire hundreds of times per boot and bury real
// errors. Filter them at the printErr boundary; keep everything else.
const SYSCALL_NOISE_RE = /^warning: unsupported syscall: __syscall_/;
// Console rate-limiter (2026-06-04): the emulator core + leftover debug probes printf heavily every frame
// ([GetConsumer], [SCALL], [SEMBLOCK], repeated [SYS] lwmutex errors via printErr, etc.). Each console.log/warn
// gets progressively slower as the browser console buffer grows, so after a few minutes the worker/main thread
// saturates on logging and the render loop crawls to a "freeze" (observed: flip rate 30/s -> ~2/s after ~5 min,
// heap flat so it's not a leak). Cap output: a generous boot burst (so the capture trigger + init diagnostics
// still appear), then a low steady rate; drop the rest. Dropping is cheap (no console call) so the wasm->JS
// boundary returns immediately and never blocks the worker. Raise LOG_MAX_PER_SEC if you need verbose logs.
let g_logBurst = 0, g_logWinStart = 0, g_logWinCount = 0;
const LOG_BURST = 4000;       // first 4000 lines unlimited (boot diagnostics + the headless-capture trigger)
const LOG_MAX_PER_SEC = 20;   // then at most ~20 console lines/sec — keeps the buffer small so console stays fast
function logGate(): boolean {
    if (g_logBurst < LOG_BURST) { g_logBurst++; return true; }
    const now = (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();
    if (now - g_logWinStart > 1000) { g_logWinStart = now; g_logWinCount = 0; }
    if (g_logWinCount >= LOG_MAX_PER_SEC) return false;
    g_logWinCount++;
    return true;
}

const printErrFiltered = (text: any) => {
    if (typeof text === 'string' && SYSCALL_NOISE_RE.test(text)) return;
    if (!logGate()) return;
    // Fall back to console.warn for genuine wasm aborts / unhandled errors.
    // eslint-disable-next-line no-console
    console.warn(text);
};

let module_overrides: { [k: string]: any } = {
    locateFile: function (path: string) {
        const baseURL = window.location.origin + window.location.pathname.substring(0, window.location.pathname.lastIndexOf("/"));
        return baseURL + '/' + path;
    },
    mainScriptUrlOrBlob: "",
    onAbort: function (this: any, reason: any) {
        const stack = typeof this?.stackTrace === 'function' ? this.stackTrace() : new Error().stack;
        (window as any).__rpcs3RuntimeError = `WASM runtime aborted: ${String(reason).slice(0, 500)}${stack ? `\n${String(stack).slice(0, 1200)}` : ''}`;
        console.error('[Rpcs3Module] WASM runtime aborted:', reason);
    },
    printErr: printErrFiltered,
};
// Silence stdout entirely when ignore_log (default); otherwise still rate-limit it (logGate) so heavy per-frame
// logging can't accumulate and freeze the render loop.
if (ignoreLog) {
    module_overrides.print = () => {};
} else {
    // eslint-disable-next-line no-console
    module_overrides.print = (text: any) => { if (logGate()) console.log(text); };
}

function getRAMFromURL(): string | null {
    return new URLSearchParams(window.location.search).get('ram');
}

// PS3 firmware .sprx files we preload into Emscripten MEMFS before boot.
// These are the modules whose absence forces the rpcs3 loader to fall
// back to HLE — which works for early init but leaves dispatch tables
// (cellSysutil callback chain, sceNp export thunks, sysPrxForUser
// callback registration) only partially populated. Games like Terraria
// dereference those tables and segfault when entries are NULL.
//
// Minimal set chosen to fix the cellSysutilRegisterCallback null-fn
// dispatch path observed in main_thread:
//   - liblv2.sprx        — kernel runtime, callback dispatch
//   - libsysmodule.sprx  — runtime module loader (cellSysmoduleLoadModule)
//   - libsysutil.sprx    — sysutil callback infrastructure
// More can be added as the boot progresses past each new null-fn site.
const FIRMWARE_PRELOAD_PATHS = [
    // Boot/kernel/runtime
    '/dev_flash/sys/external/liblv2.sprx',
    '/dev_flash/sys/external/libsysmodule.sprx',
    '/dev_flash/sys/external/libsysutil.sprx',
    // Modules Terraria asks for at boot (observed via
    // "firmware SPRX not found" log lines). Adding them lets the
    // loader resolve real exports instead of HLE-stubbing them.
    '/dev_flash/sys/external/libfs.sprx',
    '/dev_flash/sys/external/libgcm_sys.sprx',
    '/dev_flash/sys/external/libnet.sprx',
    '/dev_flash/sys/external/librudp.sprx',
    '/dev_flash/sys/external/libsre.sprx',
    // Audio codec firmware images. Terraria's "Multistream" audio engine
    // opens flashMP3.pic at boot (sys_fs_open) and calls abort() —
    // "mp3 failed to load MP3 codec (are you using the correct flash?)" —
    // if it's absent. The real firmware files live in public/dev_flash but
    // were never preloaded into MEMFS. flashATRAC.pic added alongside since
    // the same engine init path loads the ATRAC codec too.
    '/dev_flash/sys/external/flashMP3.pic',
    '/dev_flash/sys/external/flashATRAC.pic',
];

// rpcs3 mounts /dev_flash → `$(EmulatorDir)dev_flash/` which on
// Emscripten resolves to /home/web_user/.config/rpcs3/dev_flash/. We
// write firmware .sprx to that host path, NOT to the guest /dev_flash/
// path, because the loader resolves through the mount before touching
// the FS. (Tried overriding g_cfg_vfs.dev_flash in CreateVM — gets
// clobbered by Emu.Init()'s from_default + load chain.)
const MEMFS_DEV_FLASH_HOST = '/home/web_user/.config/rpcs3/dev_flash/';
const LOCAL_FIRMWARE_SERVER = 'http://localhost:8008';

async function preloadFirmwareFiles(mod: any): Promise<void> {
    console.log('[firmware] preloading .sprx files into MEMFS...');
    let totalBytes = 0;
    let loadedCount = 0;
    let missingCount = 0;

    for (const guestPath of FIRMWARE_PRELOAD_PATHS) {
        // guestPath like "/dev_flash/sys/external/liblv2.sprx".
        // Fetch URL is server-side (under public/dev_flash/...) — same
        // layout, easy. WRITE path is the host-side mount target.
        const relative = guestPath.replace(/^\/dev_flash\//, '');
        const fetchUrl = `${LOCAL_FIRMWARE_SERVER}/_dev_flash/${relative}`;
        const memfsPath = MEMFS_DEV_FLASH_HOST + relative;
        try {
            const resp = await fetch(fetchUrl);
            if (!resp.ok) {
                console.warn(`[firmware] missing ${guestPath} (HTTP ${resp.status}) — falling back to HLE`);
                missingCount++;
                continue;
            }
            const contentType = (resp.headers.get('content-type') || '').toLowerCase();
            if (contentType.includes('text/html')) {
                console.warn(`[firmware] rejected ${guestPath}: server returned HTML (${contentType}) — falling back to HLE`);
                missingCount++;
                continue;
            }
            const buf = new Uint8Array(await resp.arrayBuffer());
            const prefix = new TextDecoder().decode(buf.subarray(0, 32));
            if (/^\s*(?:<!doctype\s+html|<html\b)/i.test(prefix)) {
                console.warn(`[firmware] rejected ${guestPath}: response is an HTML fallback — falling back to HLE`);
                missingCount++;
                continue;
            }
            // Create parent dirs in MEMFS for the host-side path.
            const parts = memfsPath.split('/').filter(Boolean);
            let cur = '';
            for (let i = 0; i < parts.length - 1; i++) {
                cur += '/' + parts[i];
                try { mod.FS.mkdir(cur); } catch (_) { /* EEXIST */ }
            }
            mod.FS.writeFile(memfsPath, buf);
            totalBytes += buf.length;
            loadedCount++;
            console.log(`[firmware] loaded ${guestPath} → ${memfsPath} (${buf.length} bytes)`);
        } catch (e) {
            console.warn(`[firmware] fetch failed for ${guestPath}:`, e);
            missingCount++;
        }
    }

    console.log(`[firmware] preload complete: ${loadedCount} files (${(totalBytes/1024).toFixed(0)} KB), ${missingCount} missing`);
}

async function loadRpcs3Module(ramParam: string | null): Promise<{ moduleFunction: any; jsFileName: string }> {
    let moduleFunction: any;
    let jsFileName: string;

    console.log('Loading Rpcs3 module with RAM setting:', ramParam);

    // Default = 2048 MB (Rpcs32048). The wasm32 vm layer pre-reserves a
    // 1.5 GiB host-side g_base_addr region at static-init (aligned_alloc
    // inside __wasm_call_ctors before main() runs) to back the PS3 guest
    // address space. The 1024 MB build's INITIAL_MEMORY=1 GiB cannot grow
    // far enough to satisfy that allocation → aborts immediately with
    // "Cannot enlarge memory arrays to size 1672445952 bytes (OOM)".
    // Users can opt into smaller builds explicitly via ?ram=1024/512/dyna
    // once we shrink g_base_addr (Phase 5+ work), but 2048 is the safe
    // default that actually boots.
    if (ramParam === '512') {
        jsFileName = 'Rpcs3512.js';
        moduleFunction = Rpcs3512;
    } else if (ramParam === '1024') {
        console.warn('[Rpcs3Module] ?ram=1024 will OOM at static-init on current wasm32 build (g_base_addr=1.5GiB). Use ?ram=2048 unless you know what you are doing.');
        jsFileName = 'Rpcs31024.js';
        moduleFunction = Rpcs31024;
    } else if (ramParam === '2048') {
        jsFileName = 'Rpcs32048.js';
        moduleFunction = Rpcs32048;
    } else if (ramParam === 'dyna' || ramParam === 'Dyna') {
        jsFileName = 'Rpcs3Dyna.js';
        moduleFunction = Rpcs3Dyna;
    } else {
        // No ?ram=: pick 2048 (safe default — see comment above).
        jsFileName = 'Rpcs32048.js';
        moduleFunction = Rpcs32048;
    }
    return { moduleFunction, jsFileName };
}

// ?mute=true — wrap AudioContext so all output is fed through a zero-gain
// node. Useful for thermal/perf testing; cellAudio still runs in the WASM,
// only the final mix is muted at the host layer.
function applyMuteIfRequested() {
    const mute = new URLSearchParams(window.location.search).get('mute') === 'true';
    if (!mute) return;
    const OrigAC: typeof AudioContext = (window.AudioContext || (window as any).webkitAudioContext);
    if (!OrigAC) return;
    (window as any).__muteGainNodes = [];
    const Patched = function (this: any, ...args: any[]) {
        const ctx: AudioContext = new OrigAC(...(args as []));
        const gain = ctx.createGain();
        gain.gain.value = 0;
        gain.connect((ctx as any)._realDestination || ctx.destination);
        Object.defineProperty(ctx, 'destination', {
            get: () => gain,
            configurable: true,
        });
        (window as any).__muteGainNodes.push(gain);
        return ctx;
    } as any;
    Object.setPrototypeOf(Patched, OrigAC);
    Patched.prototype = OrigAC.prototype;
    window.AudioContext = Patched as typeof AudioContext;
    if ((window as any).webkitAudioContext) (window as any).webkitAudioContext = Patched;
}

applyMuteIfRequested();

function attachWebAudio(module: any) {
    const mute = new URLSearchParams(window.location.search).get('mute') === 'true';
    let context: AudioContext | undefined;
    let node: AudioNode | undefined;
    let disposed = false;
    let muted = mute;
    const start = async () => {
        if (disposed || context || !module._getWebAudioRingAddress) return;
        const ring = module._getWebAudioRingAddress();
        const read = module._getWebAudioReadIndexAddress();
        const write = module._getWebAudioWriteIndexAddress();
        const count = module._getWebAudioFrameCounterAddress();
        if (!ring || !read || !write || !count) return;
        const buffer: SharedArrayBuffer = module.wasmMemory?.buffer || module.HEAP8.buffer;
        if (!(buffer instanceof SharedArrayBuffer)) {
            console.warn('[WebAudio] shared WASM memory unavailable; browser audio disabled');
            return;
        }
        context = new AudioContext({ sampleRate: 48000 });
        try {
            if (context.audioWorklet) {
                await context.audioWorklet.addModule('/audio-worklet.js');
                node = new AudioWorkletNode(context, 'rpcs3-audio', {
                    numberOfInputs: 0, numberOfOutputs: 1, outputChannelCount: [2],
                    processorOptions: { buffer, ring, read, write, capacity: module._getWebAudioCapacity(), mute: muted },
                });
            }
        } catch (error) {
            console.warn('[WebAudio] AudioWorklet unavailable, using ScriptProcessor fallback:', error);
        }
        if (!node) {
            const fallback = context.createScriptProcessor(1024, 0, 2);
            const samples = new Float32Array(buffer, ring, module._getWebAudioCapacity() * 2);
            const indices = new Int32Array(buffer);
            fallback.onaudioprocess = (event) => {
                const outL = event.outputBuffer.getChannelData(0);
                const outR = event.outputBuffer.getChannelData(1);
                let r = Atomics.load(indices, read >>> 2) >>> 0;
                const w = Atomics.load(indices, write >>> 2) >>> 0;
                for (let i = 0; i < outL.length; i++) {
                    if (r !== w) { const p = (r % module._getWebAudioCapacity()) * 2; outL[i] = muted ? 0 : samples[p]; outR[i] = muted ? 0 : samples[p + 1]; r++; }
                    else { outL[i] = 0; outR[i] = 0; }
                }
                Atomics.store(indices, read >>> 2, r);
            };
            node = fallback;
        }
        node.connect(context.destination);
        await context.resume();
        window.removeEventListener('pointerdown', unlock);
        window.removeEventListener('keydown', unlock);
        console.info('[WebAudio] output active at', context.sampleRate, 'Hz');
    };
    const unlock = () => { void start(); };
    window.addEventListener('pointerdown', unlock);
    window.addEventListener('keydown', unlock);
    (window as any).__rpcs3Audio = {
        start,
        setMuted: (value: boolean) => {
            muted = value;
            if (typeof AudioWorkletNode !== 'undefined' && node instanceof AudioWorkletNode) node.port.postMessage({ type: 'mute', value });
        },
        getStats: () => {
            const address = module._getWebAudioFrameCounterAddress?.();
            const frames = address ? Atomics.load(new Uint32Array(module.wasmMemory.buffer), address >>> 2) >>> 0 : 0;
            const capacity = module._getWebAudioCapacity?.() || 0;
            const bufferFrames = capacity ? ((Atomics.load(new Int32Array(module.wasmMemory.buffer), module._getWebAudioWriteIndexAddress() >>> 2) >>> 0) - (Atomics.load(new Int32Array(module.wasmMemory.buffer), module._getWebAudioReadIndexAddress() >>> 2) >>> 0)) >>> 0 : 0;
            return { state: context?.state || 'locked', muted, producedFrames: frames, bufferedFrames: bufferFrames };
        },
        dispose: async () => { disposed = true; window.removeEventListener('pointerdown', unlock); window.removeEventListener('keydown', unlock); node?.disconnect(); await context?.close(); context = undefined; node = undefined; },
    };
}

export let initRpcs3Module = async function () {
    console.log('SharedArrayBuffer available:', typeof SharedArrayBuffer !== 'undefined');

    const ramParam = getRAMFromURL();
    const { moduleFunction, jsFileName } = await loadRpcs3Module(ramParam);

    console.log(`Loading Rpcs3 WASM module: ramParam=${ramParam || 'default'}, js=${jsFileName}`);

    module_overrides.mainScriptUrlOrBlob = module_overrides.locateFile(jsFileName);

    try {
        console.log('Loading Rpcs3 WASM module...');
        Rpcs3Module = await moduleFunction(module_overrides);
        console.log('Rpcs3 WASM module loaded successfully');
        try { (window as any).__rpcs3Module = Rpcs3Module; } catch (e) {}
        attachWebAudio(Rpcs3Module);

        if (!Rpcs3Module) {
            throw new Error('Rpcs3Module is null or undefined');
        }
        if (!Rpcs3Module.HEAP8) {
            throw new Error('WASM module memory (HEAP8) not properly initialized');
        }
        console.log('WASM memory initialized, HEAP8 size:', Rpcs3Module.HEAP8.length);

        console.log('Creating /work directory in MEMFS...');
        Rpcs3Module.FS.mkdir("/work");

        // Pre-populate /dev_flash/ in MEMFS with critical PS3 firmware
        // .sprx files. rpcs3 only logs "Failed to load .../liblv2.sprx"
        // and falls back to HLE stubs when these aren't present — but the
        // HLE stubs leave gaps (null callback dispatch tables, missing
        // export resolution) that fail real games like Terraria. With
        // liblv2.sprx + libsysmodule.sprx in place, the loader links
        // against the real firmware exports.
        //
        // Files are served by the dev server from public/dev_flash/ (a
        // symlink to the host's existing rpcs3 install). Fetched only on
        // demand — we don't bundle 188 MB of firmware into the wasm.
        try {
            await preloadFirmwareFiles(Rpcs3Module);
        } catch (e) {
            console.warn('[firmware] preload failed (non-fatal — boot continues with HLE):', e);
        }

        console.log('Initializing DiscImageDevice...');
        Rpcs3Module.discImageDevice = new DiscImageDevice(Rpcs3Module);

        if (!Rpcs3Module.ready) {
            await Rpcs3Module;
        }

        // Wait for pthread workers (PPU / SPU JIT threads, RSX command
        // ring thread) to finish loading before initVm. Same iOS guard as
        // Play!.js — slower devices need a longer initial settle window.
        console.log('Waiting for worker threads to initialize...');
        const isIOS = /iPad|iPhone|iPod/.test(navigator.userAgent);
        const isLowRAMDevice = isIOS || (navigator.hardwareConcurrency && navigator.hardwareConcurrency <= 4);
        const delayMs = isLowRAMDevice ? 1500 : 500;
        await new Promise(resolve => setTimeout(resolve, delayMs));

        if (Rpcs3Module.PThread && Rpcs3Module.PThread.unusedWorkers) {
            const maxWaitTime = 3000;
            const startTime = Date.now();
            while (Date.now() - startTime < maxWaitTime) {
                const allWorkersLoaded = Rpcs3Module.PThread.unusedWorkers.every((worker: any) => worker.loaded);
                if (allWorkersLoaded) {
                    console.log('All worker threads loaded');
                    break;
                }
                await new Promise(resolve => setTimeout(resolve, 100));
            }
        }

        // PS3 native output is 1280x720 (16:9). Without ?hd=false we boot at
        // native; ?hd=false drops to 640x360 for thermal-bounded devices.
        const isHD = new URLSearchParams(window.location.search).get('hd') !== 'false';
        const defaultWidth = isHD ? 1280 : 640;
        const defaultHeight = isHD ? 720 : 360;
        const isPortrait = window.innerHeight > window.innerWidth;

        let canvas = document.getElementById('outputCanvas') as HTMLCanvasElement;
        if (!canvas) {
            console.warn('Canvas #outputCanvas not found, creating it...');
            canvas = document.createElement('canvas');
            canvas.id = 'outputCanvas';
            canvas.width = defaultWidth;
            canvas.height = defaultHeight;
            canvas.style.position = 'fixed';
            canvas.style.top = '0';
            if (isPortrait) {
                canvas.style.left = '50%';
                canvas.style.transform = 'translateX(-50%)';
            } else {
                canvas.style.left = '0';
                canvas.style.transform = '';
            }
            canvas.style.zIndex = isPortrait ? '1' : '-1';
            canvas.style.pointerEvents = 'none';
            document.body.appendChild(canvas);
            console.log(`Canvas created: ${canvas.width}x${canvas.height}, portrait=${isPortrait}`);
        } else if (canvas.width === 0 || canvas.height === 0 || isHD) {
            canvas.width = defaultWidth;
            canvas.height = defaultHeight;
        }

        const canvasBySelector = document.querySelector('#outputCanvas');
        if (!canvasBySelector) {
            throw new Error('Canvas #outputCanvas not found by CSS selector.');
        }
        console.log('Canvas #outputCanvas verified, accessible by CSS selector');

        // --- WebGPU initialization (the headline feature for this POC) ---
        //
        // For the PS3, the RSX (Reality Synthesizer) GPU is a heavily-
        // modified NV47. We back it with a WebGPU translator that maps RSX
        // FP/VP programs and command-buffer ops to WGSL render passes. The
        // browser hands us a GPUDevice + GPUAdapter; the WASM imports them
        // via the emdawnwebgpu --use-port plumbing and they become the
        // backing handles for our Dawn-compatible C++ surface.
        //
        // WebGL fallback is intentionally NOT provided here — RPCS3's
        // shaders (especially RSX fragment programs with their NV47-style
        // unbounded loops + texture reads-modify-writes) cannot be lowered
        // to WebGL2 in a useful way. WebGPU's storage buffers + compute
        // shaders are mandatory.
        const webgpuEnabled = new URLSearchParams(window.location.search).get('webgpu') !== 'false';
        let gpuDevice: any = null;
        let gpuAdapter: any = null;
        let useWebGPU = false;

        let webgpuRecoveryCount = 0;
        const WEBGPU_MAX_RECOVERIES = 8;

        const wireWebGPUDevice = (device: any) => {
            try {
                device.addEventListener('uncapturederror', (ev: any) => {
                    console.error('[WebGPU uncaptured error]', ev?.error?.message || ev);
                });
            } catch (e) {
                console.warn('[WebGPU] Could not install uncapturederror listener:', e);
            }
            try {
                device.lost.then((info: any) => {
                    console.error('[WebGPU device LOST]', info?.reason, info?.message);
                    recoverWebGPUDevice();
                });
            } catch (e) { /* ignore */ }
        };

        const recoverWebGPUDevice = async () => {
            if (webgpuRecoveryCount >= WEBGPU_MAX_RECOVERIES) {
                console.error(`[WebGPU] device lost ${webgpuRecoveryCount} times — giving up recovery`);
                return;
            }
            webgpuRecoveryCount++;
            console.warn(`[WebGPU] recovering lost device, attempt ${webgpuRecoveryCount}`);
            try {
                const adapter = await (navigator as any).gpu.requestAdapter();
                if (!adapter) {
                    console.error('[WebGPU] recovery failed — no adapter available');
                    return;
                }
                const device = await adapter.requestDevice();
                wireWebGPUDevice(device);
                gpuAdapter = adapter;
                gpuDevice = device;
                if (typeof Rpcs3Module.recreateWebGPUDevice === 'function') {
                    Rpcs3Module.recreateWebGPUDevice(device, adapter);
                    console.log('[WebGPU] new device handed to native recovery');
                } else {
                    console.error('[WebGPU] recreateWebGPUDevice export missing — cannot recover');
                }
            } catch (e) {
                console.error('[WebGPU] recovery failed:', e);
            }
        };

        if (webgpuEnabled && (navigator as any).gpu) {
            console.log('WebGPU detected, requesting adapter + device...');
            try {
                // Request a high-performance adapter — PS3 emulation is
                // notoriously GPU-bound, so we prefer dGPU on hybrid systems.
                gpuAdapter = await (navigator as any).gpu.requestAdapter({
                    powerPreference: 'high-performance',
                });
                if (gpuAdapter) {
                    gpuDevice = await gpuAdapter.requestDevice({
                        // RPCS3 leans on these for the RSX→WGSL translator.
                        // If a feature is unsupported the device falls back
                        // to defaults rather than failing outright.
                        requiredFeatures: [],
                        requiredLimits: {},
                    });
                    useWebGPU = true;
                    console.log('WebGPU device acquired successfully');
                    wireWebGPUDevice(gpuDevice);
                } else {
                    console.warn('WebGPU adapter not found');
                }
            } catch (e) {
                console.warn('Failed to initialize WebGPU:', e);
            }
        }

        // Mount IndexedDB (IDBFS) at dev_hdd0 so Drakengard 3's mandatory
        // BLUS31197DATA game-data install persists across page reloads, cutting
        // subsequent boots from ~24 minutes down to seconds.
        const HDD0_MOUNT = '/home/web_user/.config/rpcs3/dev_hdd0';
        try {
            const fs = Rpcs3Module.FS;
            const idbfs = Rpcs3Module.IDBFS || fs?.filesystems?.IDBFS;
            if (fs && idbfs) {
                const gameDataPath = `${HDD0_MOUNT}/game/BLUS31197DATA`;
                const pathExists = (path: string) => {
                    try { fs.stat(path); return true; } catch { return false; }
                };
                for (const dir of ['/home', '/home/web_user', '/home/web_user/.config', '/home/web_user/.config/rpcs3', HDD0_MOUNT]) {
                    try { fs.mkdir(dir); } catch { /* exists */ }
                }
                try { fs.mount(idbfs, {}, HDD0_MOUNT); } catch { /* already mounted */ }
                await new Promise<void>((resolve) => {
                    fs.syncfs(true, (err: any) => {
                        if (err) console.warn('[IDBFS] Initial syncfs(true) error:', err);
                        else {
                            const hasD3 = pathExists(gameDataPath);
                            console.log(`[IDBFS] dev_hdd0 mounted & restored (BLUS31197DATA=${hasD3})`);
                        }
                        resolve();
                    });
                });
                const buildPs3ParamSfo = (entries: Array<{ key: string; str?: string; u32?: number; maxLen: number }>): Uint8Array => {
                    const enc = new TextEncoder();
                    const sorted = [...entries].sort((a, b) => (a.key < b.key ? -1 : a.key > b.key ? 1 : 0));
                    const keyChunks: Uint8Array[] = [];
                    const keyOffsets: number[] = [];
                    let keyLen = 0;
                    for (const e of sorted) {
                        keyOffsets.push(keyLen);
                        const kb = enc.encode(e.key + '\0');
                        keyChunks.push(kb);
                        keyLen += kb.length;
                    }
                    const keyTableStart = 20 + sorted.length * 16;
                    const dataTableStart = (keyTableStart + keyLen + 3) & ~3;
                    let dataLenTotal = 0;
                    const dataOffsets: number[] = [];
                    for (const e of sorted) {
                        dataOffsets.push(dataLenTotal);
                        dataLenTotal += e.maxLen;
                    }
                    const out = new Uint8Array(dataTableStart + dataLenTotal);
                    const dv = new DataView(out.buffer);
                    out[0] = 0x00; out[1] = 0x50; out[2] = 0x53; out[3] = 0x46; // \0PSF
                    dv.setUint32(4, 0x00000101, true);
                    dv.setUint32(8, keyTableStart, true);
                    dv.setUint32(12, dataTableStart, true);
                    dv.setUint32(16, sorted.length, true);
                    for (let i = 0; i < sorted.length; i++) {
                        const e = sorted[i];
                        const off = 20 + i * 16;
                        dv.setUint16(off + 0, keyOffsets[i], true);
                        if (e.u32 !== undefined) {
                            dv.setUint16(off + 2, 0x0404, true);
                            dv.setUint32(off + 4, 4, true);
                            dv.setUint32(off + 8, 4, true);
                            dv.setUint32(off + 12, dataOffsets[i], true);
                            dv.setUint32(dataTableStart + dataOffsets[i], e.u32, true);
                        } else {
                            const sb = enc.encode((e.str || '') + '\0');
                            const len = Math.min(sb.length, e.maxLen);
                            dv.setUint16(off + 2, 0x0204, true);
                            dv.setUint32(off + 4, len, true);
                            dv.setUint32(off + 8, e.maxLen, true);
                            dv.setUint32(off + 12, dataOffsets[i], true);
                            out.set(sb.subarray(0, len), dataTableStart + dataOffsets[i]);
                        }
                        out.set(keyChunks[i], keyTableStart + keyOffsets[i]);
                    }
                    return out;
                };
                // Pre-create BLUS31197DATA (Drakengard 3 GD cache dir + valid PARAM.SFO)
                // so cellGameDataCheck succeeds immediately instead of running a 24-minute
                // first-time Blu-ray->MEMFS install on every fresh browser session.
                try {
                    const gdRoot = `${HDD0_MOUNT}/game/BLUS31197DATA`;
                    for (const d of [
                        `${HDD0_MOUNT}/game`,
                        gdRoot,
                        `${gdRoot}/USRDIR`,
                        `${gdRoot}/USRDIR/FIOS-UNREALENGINE3`,
                    ]) {
                        try { fs.mkdir(d); } catch { /* exists */ }
                    }
                    const sfoPath = `${gdRoot}/PARAM.SFO`;
                    if (!pathExists(sfoPath)) {
                        const sfo = buildPs3ParamSfo([
                            { key: 'APP_VER', str: '01.00', maxLen: 8 },
                            { key: 'ATTRIBUTE', u32: 0, maxLen: 4 },
                            { key: 'CATEGORY', str: 'GD', maxLen: 4 },
                            { key: 'PARENTAL_LEVEL', u32: 9, maxLen: 4 },
                            { key: 'TITLE', str: 'Drakengard 3', maxLen: 128 },
                            { key: 'TITLE_ID', str: 'BLUS31197DATA', maxLen: 16 },
                            { key: 'VERSION', str: '01.00', maxLen: 8 },
                        ]);
                        fs.writeFile(sfoPath, sfo);
                        console.log('[IDBFS] Pre-populated BLUS31197DATA/PARAM.SFO for instant Drakengard 3 boot');
                    }
                } catch (e) {
                    console.warn('[IDBFS] Pre-populate BLUS31197DATA failed:', e);
                }
                let syncInFlight = false;
                const syncToIdb = () => {
                    if (syncInFlight) return;
                    syncInFlight = true;
                    fs.syncfs(false, (err: any) => {
                        syncInFlight = false;
                        if (err) console.warn('[IDBFS] syncfs(false) error:', err);
                        else console.debug('[IDBFS] Persisted dev_hdd0/game snapshot to IndexedDB');
                    });
                };
                (window as any).__syncHdd0ToIdb = syncToIdb;
                // The game-data directory and PARAM.SFO were just pre-created
                // above, so detecting existence here would incorrectly skip the
                // first save. Persist the seed now and checkpoint later writes.
                syncToIdb();
                window.setInterval(() => {
                    if (pathExists(gameDataPath)) syncToIdb();
                }, 60000);
            }
        } catch (e) {
            console.warn('[IDBFS] Setup skipped:', e);
        }

        let initResult;
        if (useWebGPU && typeof Rpcs3Module.initVmWebGPU === 'function') {
            try {
                console.log('Calling initVmWebGPU...');
                const canvasEl = document.getElementById('outputCanvas');
                if (!canvasEl) {
                    throw new Error('outputCanvas element not found in DOM — required for WebGPU surface creation');
                }
                initResult = Rpcs3Module.initVmWebGPU(gpuDevice, gpuAdapter, canvasEl, '');
                console.log('initVmWebGPU completed successfully');
            } catch (error) {
                console.error('initVmWebGPU failed:', error);
                useWebGPU = false;
                throw error;
            }
        } else if (typeof Rpcs3Module.initVm === 'function') {
            // Headless / no-WebGPU path. Won't render anything visible, but
            // still useful for testing the PPU/SPU JIT pipeline.
            try {
                initResult = Rpcs3Module.initVm();
                console.log('initVm (headless) completed');
            } catch (error: any) {
                console.error('initVm failed:', error);
                throw error;
            }
        } else {
            throw new Error('Neither initVmWebGPU nor initVm exported — WASM build is incomplete');
        }

        // Mark VM ready so the UI auto-load can proceed.
        Rpcs3Module.isVmInitialized = true;

        // ?renderRes=N — override final output canvas width. 720p (1280) is
        // the PS3 internal native render target for most titles; smaller
        // values trade sharpness for sustained-fps headroom.
        const renderResParam = new URLSearchParams(window.location.search).get('renderRes');
        if (renderResParam !== null && typeof Rpcs3Module.setResolution === 'function') {
            const w = parseInt(renderResParam, 10);
            if (!isNaN(w) && w >= 320 && w <= 1920) {
                Rpcs3Module.setResolution(w, Math.round(w * 9 / 16));
                console.log(`renderRes: output canvas set to ${w}x${Math.round(w * 9 / 16)} (16:9)`);
            }
        }
    } catch (error) {
        console.error('Error initializing Rpcs3Module:', error);
        if (error instanceof Error) {
            console.error('Error message:', error.message);
            console.error('Error stack:', error.stack);
        }
        if (Rpcs3Module) {
            console.error('Rpcs3Module state:', {
                hasHEAP8: !!Rpcs3Module.HEAP8,
                hasHEAP32: !!Rpcs3Module.HEAP32,
                hasFS: !!Rpcs3Module.FS,
                hasccall: !!Rpcs3Module.ccall
            });
        }
        throw error;
    }
};
