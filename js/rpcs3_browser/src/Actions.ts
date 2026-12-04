import { configureStore, createAsyncThunk, createReducer } from "@reduxjs/toolkit";
import { TypedUseSelectorHook, useDispatch, useSelector } from "react-redux";
import { Rpcs3Module, initRpcs3Module } from './Rpcs3Module';

export type EmuState = {
    value: string,
};

const initialState: EmuState = {
    value: "unknown",
};

export const init = createAsyncThunk<void>('init',
    async () => {
        await initRpcs3Module();
    }
);

const waitForBoot = () => new Promise<void>((resolve, reject) => {
    const started = Date.now();
    let previous = -999;
    const poll = () => {
        let progress: number;
        try {
            progress = Rpcs3Module.getBootProgress();
        } catch (error) {
            reject(new Error(`Runtime wasm parou durante o boot: ${String(error)}`));
            return;
        }
        if (progress !== previous) {
            const detail = Rpcs3Module.getBootDetail?.() || '';
            console.log(`[boot] native progress=${progress}${detail ? ` detail=${detail}` : ''}`);
            previous = progress;
        }
        if (progress === 6) return resolve();
        if (progress < 0) return reject(new Error('RPCS3 não conseguiu iniciar o jogo.'));
        if (Date.now() - started > 30 * 60 * 1000) return reject(new Error('Tempo limite ao iniciar o jogo.'));
        window.setTimeout(poll, 500);
    };
    poll();
});

// Boot routing. PS3 accepts:
//   .self / .elf        → raw PPU executable; written to MEMFS, BootElf
//   .iso / .bin / .pkg  → disc image / package; streamed via DiscImageDevice
//                         and started via BootDiscImage
export const bootFile = createAsyncThunk<void, File>('bootFile',
    async (file: File, thunkAPI) => {
        const fileName = file.name;
        const fileDotPos = fileName.lastIndexOf('.');
        if (fileDotPos === -1) {
            console.log("File name must have an extension.");
            thunkAPI.rejectWithValue(null);
            return;
        }
        const fileExtension = fileName.substring(fileDotPos).toLowerCase();
        if (fileExtension === ".elf" || fileExtension === ".self") {
            const url = URL.createObjectURL(file);
            const blob = await fetch(url).then(response => response.ok ? response.blob() : null);
            if (blob === null) {
                thunkAPI.rejectWithValue(null);
                return;
            }
            const data = new Uint8Array(await blob.arrayBuffer());
            const stream = Rpcs3Module.FS.open(fileName, "w+");
            Rpcs3Module.FS.write(stream, data, 0, data.length, 0);
            Rpcs3Module.FS.close(stream);
            URL.revokeObjectURL(url);
            Rpcs3Module.bootElf(fileName);
            await waitForBoot();
        } else {
            // .iso / .bin / .pkg are too large for MEMFS — stream via the
            // disc bridge instead. The C++ side calls back on demand.
            // Large PS3 images must stay range backed; preloading a BD-ROM
            // can allocate tens of gigabytes in the browser process.
            await Rpcs3Module.discImageDevice.setFile(file);
            Rpcs3Module.setDiscImageSize(file.size >>> 0, Math.floor(file.size / 4294967296) >>> 0);
            Rpcs3Module.bootDiscImage(fileName);
            await waitForBoot();
        }
    }
);

export type RemoteDisc = { url: string; name: string; size: number };
export const bootRemoteDisc = createAsyncThunk<void, RemoteDisc>('bootRemoteDisc',
    async ({ url, name, size }) => {
        await Rpcs3Module.discImageDevice.setRemoteFile(url, size);
        Rpcs3Module.setDiscImageSize(size >>> 0, Math.floor(size / 4294967296) >>> 0);
        Rpcs3Module.bootDiscImage(name);
        await waitForBoot();
    }
);

export const installFirmware = createAsyncThunk<void, void>('installFirmware',
    async () => {
        const firmwareUrl = 'http://localhost:8008/_firmware/PS3UPDAT.PUP';
        const response = await fetch(firmwareUrl);
        if (!response.ok) throw new Error(`Servidor local não encontrou PS3UPDAT.PUP (HTTP ${response.status}).`);
        const length = Number(response.headers.get('content-length'));
        if (!Number.isSafeInteger(length) || length < 48) throw new Error('PS3UPDAT.PUP inválido ou sem Content-Length.');
        const path = '/work/PS3UPDAT.PUP';
        const fs = Rpcs3Module.FS;
        const stream = fs.open(path, 'w+');
        try {
            const chunkSize = 8 * 1024 * 1024;
            const reader = response.body?.getReader();
            if (!reader) throw new Error('O navegador não oferece leitura em fluxo do firmware.');
            let offset = 0;
            while (true) {
                const { done, value } = await reader.read();
                if (done) break;
                if (!value) continue;
                for (let pos = 0; pos < value.length; pos += chunkSize) {
                    const chunk = value.subarray(pos, Math.min(pos + chunkSize, value.length));
                    fs.write(stream, chunk, 0, chunk.length, offset);
                    offset += chunk.length;
                }
            }
            if (offset !== length) throw new Error(`Firmware incompleto: ${offset}/${length} bytes.`);
        } finally {
            fs.close(stream);
        }

        console.log(`[firmware] installing server PUP into MEMFS (${length} bytes)`);
        Rpcs3Module.installFirmware(path);
        await new Promise<void>((resolve, reject) => {
            const started = Date.now();
            let lastStatus = 0;
            const poll = () => {
                let status: number;
                try {
                    status = Rpcs3Module.getFirmwareInstallStatus();
                } catch (error) {
                    return reject(new Error(`Runtime wasm parou durante a instalação: ${String(error)}`));
                }
                if (status !== lastStatus) {
                    console.log(`[firmware] native installer status=${status}`);
                    lastStatus = status;
                }
                if (status === 2) return resolve();
                if (status < 0) return reject(new Error('RPCS3 não conseguiu instalar este firmware.'));
                if (Date.now() - started > 30 * 60 * 1000) return reject(new Error('Tempo limite ao instalar firmware.'));
                window.setTimeout(poll, 500);
            };
            poll();
        });
    }
);

const reducer = createReducer(initialState, (builder) => (
    builder
        .addCase(init.fulfilled, (state) => {
            console.log("init");
            state.value = "initialized";
            return state;
        })
        .addCase(init.rejected, (state, action) => {
            state.value = `initialization failed: ${action.error.message}`;
            return state;
        })
        .addCase(bootFile.fulfilled, (state) => {
            state.value = "loaded";
            return state;
        })
        .addCase(bootFile.rejected, (state, action) => {
            state.value = `loading failed: ${action.error.message}`;
            return state;
        })
        .addCase(bootRemoteDisc.pending, (state) => {
            state.value = 'loading disc';
            return state;
        })
        .addCase(bootRemoteDisc.fulfilled, (state) => {
            state.value = 'loaded';
            return state;
        })
        .addCase(bootRemoteDisc.rejected, (state, action) => {
            state.value = `loading failed: ${action.error.message}`;
            return state;
        })
        .addCase(installFirmware.pending, (state) => {
            state.value = 'installing firmware';
            return state;
        })
        .addCase(installFirmware.fulfilled, (state) => {
            state.value = 'firmware installed';
            return state;
        })
        .addCase(installFirmware.rejected, (state, action) => {
            state.value = `firmware installation failed: ${action.error.message || action.payload}`;
            return state;
        })
));

export const store = configureStore({
    reducer: { rpcs3: reducer }
});

// Expose store + bootFile on window so an outer shell (Electron, mobile
// wrapper, integration tests) can drop in a file without the user picking
// it via the file input.
if (typeof window !== 'undefined') {
    (window as any).store = store;
    (window as any).bootFileAction = bootFile;
}

export type RootState = ReturnType<typeof store.getState>;
export type AppDispatch = typeof store.dispatch;

export const useAppDispatch = () => useDispatch<AppDispatch>();
export const useAppSelector: TypedUseSelectorHook<RootState> = useSelector;
