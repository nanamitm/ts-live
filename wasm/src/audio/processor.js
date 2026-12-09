class AudioFeederProcessor extends AudioWorkletProcessor {
  bufferedSamples = 0
  currentBufferReadSize = 0
  processCallCount = 0
  buffers0 = new Array(0)
  buffers1 = new Array(0)
  started = false
  constructor (...args) {
    super(...args)
    this.port.onmessage = e => {
      if (e.data.type === 'feed') {
        if (!e.data.buffer0 || e.data.buffer0.length === 0) {
          return
        }
        this.buffers0.push(e.data.buffer0)
        this.buffers1.push(e.data.buffer1)
        this.bufferedSamples += e.data.buffer0.length
        this.port.postMessage(this.bufferedSamples)
      } else if (e.data.type === 'reset') {
        // 再生の切り替え時。ここで捨てないと、切替直後にバッファ長ぶん
        // (最大数百ms) 前番組の音が鳴ってから新しい音声に切り替わる。
        this.started = false
        this.currentBufferReadSize = 0
        this.buffers0.length = 0
        this.buffers1.length = 0
        this.bufferedSamples = 0
        this.port.postMessage(0)
      }
    }
  }
  process (inputs, outputs, parameters) {
    const output = outputs[0]

    if (
      this.buffers0.length == 0 ||
      (!this.started && this.bufferedSamples < 48000 / 10)
    ) {
      output[0].fill(0)
      output[1].fill(0)
      return true
    }
    this.started = true

    const outLen = output[0].length
    let written = 0
    while (written < outLen && this.buffers0.length > 0) {
      const buffer0 = this.buffers0[0]
      const buffer1 = this.buffers1[0]
      const available = buffer0.length - this.currentBufferReadSize
      if (available <= 0) {
        this.buffers0.shift()
        this.buffers1.shift()
        this.currentBufferReadSize = 0
        continue
      }
      const take = Math.min(outLen - written, available)
      output[0].set(
        buffer0.subarray(
          this.currentBufferReadSize,
          this.currentBufferReadSize + take
        ),
        written
      )
      output[1].set(
        buffer1.subarray(
          this.currentBufferReadSize,
          this.currentBufferReadSize + take
        ),
        written
      )
      written += take
      this.currentBufferReadSize += take
      this.bufferedSamples -= take
      if (this.currentBufferReadSize >= buffer0.length) {
        this.buffers0.shift()
        this.buffers1.shift()
        this.currentBufferReadSize = 0
      }
    }
    if (written < outLen) {
      output[0].fill(0, written)
      output[1].fill(0, written)
    }
    if (this.processCallCount++ % 20 == 0) {
      this.port.postMessage(this.bufferedSamples)
    }
    return true
  }
}

registerProcessor('audio-feeder-processor', AudioFeederProcessor)
