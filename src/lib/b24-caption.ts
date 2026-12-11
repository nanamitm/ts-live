import { CanvasMainThreadRenderer } from 'aribb24.js'
import { B24LiveFeeder } from './b24-live-feeder'
import drcs from './b24-drcs'

type Cue = NonNullable<ReturnType<B24LiveFeeder['content']>>

// FFmpeg gives us B24 PES payloads and WASM supplies the audio clock.
// 1 インスタンスが 1 つの字幕ストリーム(字幕本文 or 文字スーパー)を受け持ち、
// 自分専用のレイヤー canvas に描く。表示用 canvas への合成は呼び出し側が
// onChange を受けて行う(本文とスーパーを同時に表示するため)。
export class B24Caption {
  private readonly feeder = new B24LiveFeeder()
  private readonly renderer = new CanvasMainThreadRenderer({ replace: { drcs } })
  // このストリームの描画結果。表示用 canvas と同じ解像度に保つ。
  readonly layer: HTMLCanvasElement = document.createElement('canvas')
  private frame: number | null = null
  private shown: Cue | null = null
  private lastDts = -Infinity

  constructor(
    // 解像度の基準にする表示用 canvas。ここには描かない。
    private readonly display: HTMLCanvasElement,
    private readonly audioTime: () => number,
    // レイヤーの内容が変わったときに呼ばれる。
    private readonly onChange: () => void
  ) {
    this.layer.width = 0
    this.layer.height = 0
    // Start at the beginning of the live queue. The feeder otherwise seeks to
    // the newest packet before the first paint and can skip caption management.
    this.feeder.content(0)
  }

  feed(data: Uint8Array, delay: number) {
    const now = this.audioTime()
    if (!Number.isFinite(now) || now < 0 || !Number.isFinite(delay)) return

    // 音声クロックが 1 秒以上巻き戻った場合(PTS ラップアラウンドや番組境界での
    // リセット等)は、未来の lastDts に固着して字幕停止・メモリリークが起きるのを
    // 防ぐためフィーダーをリセットする。
    if (now + 1 < this.lastDts) {
      this.feeder.clear()
      this.lastDts = -Infinity
      this.shown = null
      this.feeder.content(now)
    }

    // Decode on arrival, even if its presentation time is already past.
    // A WASM callback can deliver several PES packets at the same audio time.
    const dts = Math.max(now, this.lastDts + 0.000001)
    this.lastDts = dts
    this.feeder.feedB24(data, now + delay, dts)
    if (this.frame === null) this.frame = requestAnimationFrame(this.paint)
  }

  private readonly paint = () => {
    this.frame = requestAnimationFrame(this.paint)
    const now = this.audioTime()
    if (!Number.isFinite(now) || now < 0) return

    const cue = this.feeder.content(now)
    const visible = cue && now < cue.pts + cue.duration ? cue : null
    const { width, height } = this.display
    const layer = this.layer
    if (this.shown === visible && layer.width === width && layer.height === height) return

    // 解像度の変更は canvas の内容も消す。
    if (layer.width !== width) layer.width = width
    if (layer.height !== height) layer.height = height
    const context = layer.getContext('2d')
    if (!context) return
    context.clearRect(0, 0, width, height)
    if (visible && width && height) {
      this.renderer.onContainerResize(width, height)
      // The renderer consumes bitmap tokens; the feeder owns its originals.
      this.renderer.render(
        structuredClone(visible.state),
        structuredClone(visible.data),
        structuredClone(visible.info)
      )
      context.drawImage(this.renderer.getPresentationCanvas(), 0, 0, width, height)
    }
    this.shown = width && height ? visible : null
    this.onChange()
  }

  // 表示中の字幕があるか(合成時に空のレイヤーを飛ばすため)。
  get visible(): boolean {
    return this.shown !== null
  }

  destroy() {
    if (this.frame !== null) cancelAnimationFrame(this.frame)
    this.frame = null
    this.shown = null
    this.feeder.clear()
    this.feeder.destroy()
    this.renderer.destroy()
  }
}
