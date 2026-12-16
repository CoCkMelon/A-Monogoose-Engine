/* Observe the actual Web Audio graph after the scheduler, before the output
 * device. Report audio-clock timestamps: messages can arrive after a stall. */
class StallObserver extends AudioWorkletProcessor {
    constructor(options) { super(); this.batch = []; this.forceSilence = !!options.processorOptions?.forceSilence; }
    process(inputs, outputs) {
        const input = inputs[0] || [], output = outputs[0] || [];
        let peak = 0;
        for (let c = 0; c < output.length; c++) {
            const src = input[c], dst = output[c];
            if (src && !this.forceSilence) dst.set(src); else dst.fill(0);
            for (let i = 0; i < dst.length; i++) peak = Math.max(peak, Math.abs(dst[i]));
        }
        const frames = output[0] ? output[0].length : 0;
        this.batch.push([currentFrame / sampleRate, frames / sampleRate, peak]);
        if (this.batch.length >= 16) { this.port.postMessage(this.batch); this.batch = []; }
        return true;
    }
}
registerProcessor('stall-observer', StallObserver);
