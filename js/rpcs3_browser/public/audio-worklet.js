class Rpcs3AudioProcessor extends AudioWorkletProcessor {
    constructor(options) {
        super();
        const p = options.processorOptions;
        this.samples = new Float32Array(p.buffer, p.ring, p.capacity * 2);
        this.indices = new Int32Array(p.buffer);
        this.readIndex = p.read >>> 2;
        this.writeIndex = p.write >>> 2;
        this.capacity = p.capacity;
        this.mute = p.mute;
        this.port.onmessage = (event) => {
            if (event.data?.type === 'mute') this.mute = Boolean(event.data.value);
        };
        this.frames = 0;
    }
    process(_inputs, outputs) {
        const output = outputs[0];
        if (!output || output.length < 2) return true;
        const left = output[0];
        const right = output[1];
        let read = Atomics.load(this.indices, this.readIndex) >>> 0;
        const write = Atomics.load(this.indices, this.writeIndex) >>> 0;
        for (let i = 0; i < left.length; i++) {
            if (read !== write) {
                const pos = (read % this.capacity) * 2;
                left[i] = this.mute ? 0 : this.samples[pos];
                right[i] = this.mute ? 0 : this.samples[pos + 1];
                read++;
            } else {
                left[i] = 0;
                right[i] = 0;
            }
        }
        Atomics.store(this.indices, this.readIndex, read);
        return true;
    }
}
registerProcessor('rpcs3-audio', Rpcs3AudioProcessor);
