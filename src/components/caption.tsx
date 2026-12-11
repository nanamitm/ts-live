/** @jsxImportSource @emotion/react */
import { css } from '@emotion/react'
import React, {
  RefObject,
  useCallback,
  useEffect,
  useRef
} from 'react'
import { WasmModule } from '../lib/wasmmodule'
import { B24Caption } from '../lib/b24-caption'
import { Service } from 'mirakurun/api'
import {
  TtmlClock,
  TtmlDocument,
  TtmlGlyph,
  TtmlPair,
  TMD_NO_TIME_CONTROL,
  initialTtmlClock,
  layoutTtml,
  parseCodepointAttribute,
  placeTtml,
  ttmlBoundaries,
  ttmlColor,
  ttmlFirstBegin,
  ttmlPlaneSize,
  ttmlUsesAnyCodepoint,
} from '../lib/ttml'

type Props = {
  //
  wasmModule: WasmModule | undefined
  canvasRef: RefObject<HTMLCanvasElement>
  width?: number
  height?: number
  service: Service | undefined
  // 字幕表示ON/OFF。TTML は同一内容が間引かれ再送されないため、OFF→ON した
  // 瞬間に直近の字幕を再描画するのに使う。
  show?: boolean
  // 再生を切り替えるたびに親が加算するトークン。service が変わらない
  // ローカルファイルの切替でも字幕(canvas と同期状態)をクリアするのに使う。
  resetToken?: number
}

// --- ARIB-TTML (4K/8K MMT 字幕) レンダラ -----------------------------------
// 2K の ARIB STD-B24 は aribb24.js が描画するが、4K/8K の MMT 字幕は TTML
// (STD-B62 / TR-B39) で符号体系が異なり aribb24.js では描画できない。TTML の
// 解析は WASM に組み込んだ dantto4k の parser/resolver が行い(parseTtml)、
// ここでは解決済みの文書を ttml.ts の layoutTtml で配置して Canvas に描く。

// DRCS(外字)グリフ。MMT の字幕リソース(SVGフォント)由来。unitsPerEm 座標系
// (y-up, ベースライン=0)の SVG パスを保持する。
type DrcsGlyph = {
  path: Path2D
  unitsPerEm: number
  advance: number
}

// SVGフォント(<font><glyph unicode d>...)を解析し、コードポイント→グリフの
// 表に登録する。TTML 本文中の PUA 文字がこの表で置換描画される。
// 戻り値は今回初めて登録されたコードポイント(リソースの再送で既に持っている
// グリフは含めない)。表示中の字幕を描き直すかの判定に使う。
const registerDrcsGlyphs = (
  svg: string,
  map: Map<number, DrcsGlyph>
): number[] => {
  const doc = new DOMParser().parseFromString(svg, 'image/svg+xml')
  if (doc.getElementsByTagName('parsererror').length > 0) return []
  const added: number[] = []
  // <font> ごとに font-face(units-per-em, unicode-range)が付く。<font> が
  // 無い文書は全体を 1 つのフォントとして扱う。
  const fonts = Array.from(doc.getElementsByTagName('font'))
  const scopes: Element[] = fonts.length > 0 ? fonts : [doc.documentElement]
  for (const fontEl of scopes) {
    const faceEl = fontEl.getElementsByTagName('font-face')[0]
    const unitsPerEm =
      parseFloat(faceEl?.getAttribute('units-per-em') || '') || 1000
    const fontAdv =
      parseFloat(fontEl.getAttribute('horiz-adv-x') || '') || unitsPerEm
    // 放送のリソースは 1 フォント 1 グリフで、コードポイントを font-face の
    // unicode-range にしか書かないことが多い。glyph 側に無ければこれを使う。
    const faceCp = parseCodepointAttribute(faceEl?.getAttribute('unicode-range'))
    for (const g of Array.from(fontEl.getElementsByTagName('glyph'))) {
      const d = g.getAttribute('d')
      if (!d) continue
      const cp =
        parseCodepointAttribute(g.getAttribute('unicode')) ??
        parseCodepointAttribute(g.getAttribute('unicode-range')) ??
        faceCp
      if (cp === undefined) continue
      const advance = parseFloat(g.getAttribute('horiz-adv-x') || '') || fontAdv
      try {
        const isNew = !map.has(cp)
        map.set(cp, { path: new Path2D(d), unitsPerEm, advance })
        if (isNew) added.push(cp)
      } catch {
        // 無効なパスは無視
      }
    }
  }
  return added
}

// 表示中の TTML。外字のグリフが後から届いたときや OFF→ON で描き直すのに使う。
type ShownTtml = {
  doc: TtmlDocument
  plane: TtmlPair
  // 描いた時点の文書の時刻(秒)。
  at: number
}

// TTML 字幕ストリーム 1 本ぶんの状態。字幕本文と文字スーパーは別の字幕アセット
// (別ストリーム)で届くので、時刻合わせ・予約・表示をストリームごとに持つ。
type TtmlTrack = {
  // 時刻合わせの状態(reference_start_time が無いときに使う)。
  clock: TtmlClock
  // 表示/消去の予約(setTimeout)。
  timers: Array<ReturnType<typeof setTimeout>>
  // 世代トークン。各文書に単調増加 id を振り、表示中の id を追跡する。
  seq: number
  shownId: number
  // いま出ている文書。外字のグリフが後から届いたときや OFF→ON で描き直す。
  shown: ShownTtml | null
  // このストリームの描画先。表示用 canvas に合成する。
  layer: HTMLCanvasElement
}

const newTtmlTrack = (): TtmlTrack => ({
  clock: initialTtmlClock(),
  timers: [],
  seq: 0,
  shownId: -1,
  shown: null,
  layer: document.createElement('canvas'),
})

const fontOf = (g: TtmlGlyph): string => {
  const family = g.style.fontFamily || 'sans-serif'
  const italic = g.style.fontStyle === 'italic' ? 'italic ' : ''
  const bold = g.style.fontWeight === 'bold' ? 'bold ' : ''
  return `${italic}${bold}${g.h}px "${family}", sans-serif`
}

// 字形を (g.x, g.y) の g.w×g.h の枠に描く。stroke は縁取りだけを描く
// パス(全文字の縁取りを先に描き、本体が隣の縁取りに隠れないようにする)。
const drawGlyph = (
  ctx: CanvasRenderingContext2D,
  g: TtmlGlyph,
  glyphs: Map<number, DrcsGlyph>,
  stroke: boolean
) => {
  const drcs = glyphs.get(g.ch.codePointAt(0) as number)
  const sx = g.w / g.h
  ctx.save()
  if (drcs) {
    if (stroke) {
      ctx.restore()
      return
    }
    // SVGフォントは y-up/ベースライン=0。枠の上端に合わせて反転配置する。
    const s = g.h / drcs.unitsPerEm
    ctx.translate(g.x, g.y)
    ctx.scale(s * sx, -s)
    ctx.translate(0, -drcs.unitsPerEm)
    ctx.fillStyle = ttmlColor(g.style.color) ?? 'white'
    ctx.fill(drcs.path)
    ctx.restore()
    return
  }
  ctx.font = fontOf(g)
  ctx.textBaseline = 'top'
  // 全角の字形は枠いっぱい、それより狭い字形(英数字など)は枠の中央に置く。
  const width = ctx.measureText(g.ch).width * sx
  ctx.translate(g.x + Math.max(0, (g.w - width) / 2), g.y)
  ctx.scale(sx, 1)
  if (stroke) {
    const outline = g.style.textOutline
    if (outline && outline.width > 0) {
      // textOutline の太さは字形の外側の幅。stroke は線の半分が外に出る。
      ctx.lineWidth = outline.width * 2
      ctx.strokeStyle = ttmlColor(outline.color ?? g.style.color) ?? 'black'
      ctx.lineJoin = 'round'
      ctx.strokeText(g.ch, 0, 0)
    }
  } else {
    ctx.fillStyle = ttmlColor(g.style.color) ?? 'white'
    ctx.fillText(g.ch, 0, 0)
  }
  ctx.restore()
}

// 下線と囲み(arib-tt:border)。文字の色で描く。
const drawDecorations = (ctx: CanvasRenderingContext2D, g: TtmlGlyph) => {
  const st = g.style
  if (
    !st.underline &&
    !st.borderTop &&
    !st.borderRight &&
    !st.borderBottom &&
    !st.borderLeft
  ) {
    return
  }
  const lw = Math.max(1, g.h / 24)
  ctx.fillStyle = ttmlColor(st.color) ?? 'white'
  if (st.underline || st.borderBottom) ctx.fillRect(g.x, g.y + g.h - lw, g.w, lw)
  if (st.borderTop) ctx.fillRect(g.x, g.y, g.w, lw)
  if (st.borderLeft) ctx.fillRect(g.x, g.y, lw, g.h)
  if (st.borderRight) ctx.fillRect(g.x + g.w - lw, g.y, lw, g.h)
}

const renderTtml = (
  ctx: CanvasRenderingContext2D,
  canvas: HTMLCanvasElement,
  shown: ShownTtml,
  glyphs: Map<number, DrcsGlyph>
) => {
  ctx.clearRect(0, 0, canvas.width, canvas.height)
  const layout = layoutTtml(shown.doc, shown.at)
  if (layout.glyphs.length === 0 && layout.backgrounds.length === 0) return
  ctx.save()
  // TTML の座標系(4K なら 3840x2160)のまま描く。
  ctx.scale(canvas.width / shown.plane[0], canvas.height / shown.plane[1])
  for (const r of layout.backgrounds) {
    ctx.fillStyle = ttmlColor(r.color) as string
    ctx.fillRect(r.x, r.y, r.w, r.h)
  }
  for (const g of layout.glyphs) drawGlyph(ctx, g, glyphs, true)
  for (const g of layout.glyphs) {
    drawGlyph(ctx, g, glyphs, false)
    drawDecorations(ctx, g)
  }
  ctx.restore()
}

// ---------------------------------------------------------------------------

const Caption: React.FC<Props> = ({
  canvasRef,
  wasmModule,
  width,
  height,
  service,
  show,
  resetToken
}) => {
  // 字幕本文と文字スーパーは別のストリーム(2K は PID、4K は字幕アセット)で
  // 届く。両方を同時に表示するため、stream index ごとに状態と描画先の
  // レイヤー canvas を持ち、表示用 canvas に重ねて描く。
  //
  // 2K(ARIB STD-B24)字幕のストリームごとの描画。
  const b24Ref = useRef<Map<number, B24Caption>>(new Map())
  // 4K/8K(ARIB-TTML)字幕のストリームごとの状態。
  const ttmlRef = useRef<Map<number, TtmlTrack>>(new Map())
  // DRCS(外字)グリフ表: コードポイント→SVGパス。字幕リソース(SVGフォント)を
  // 受信するたびに登録し、service 切替でクリアする。
  const glyphMapRef = useRef<Map<number, DrcsGlyph>>(new Map())
  const serviceRef = useRef<Service | undefined>(undefined)
  // TTML の解析(parseTtml)に使う。captionCallback から参照する。
  const wasmModuleRef = useRef<WasmModule | undefined>(wasmModule)
  wasmModuleRef.current = wasmModule

  // 全ストリームのレイヤーを表示用 canvas に合成する。
  const compose = useCallback(() => {
    const canvas = canvasRef.current
    const context = canvas?.getContext('2d')
    if (!canvas || !context) return
    context.clearRect(0, 0, canvas.width, canvas.height)
    const layers: Array<[number, HTMLCanvasElement]> = []
    for (const [index, caption] of b24Ref.current) {
      if (caption.visible) layers.push([index, caption.layer])
    }
    for (const [index, track] of ttmlRef.current) {
      if (track.shown) layers.push([index, track.layer])
    }
    layers.sort((a, b) => a[0] - b[0])
    for (const [, layer] of layers) {
      if (layer.width === 0 || layer.height === 0) continue
      context.drawImage(layer, 0, 0, canvas.width, canvas.height)
    }
  }, [canvasRef])

  // TTML のレイヤーを描き直して合成する。
  const paintTtml = useCallback(
    (track: TtmlTrack) => {
      const canvas = canvasRef.current
      if (!canvas || !track.shown) return
      const layer = track.layer
      if (layer.width !== canvas.width) layer.width = canvas.width
      if (layer.height !== canvas.height) layer.height = canvas.height
      const context = layer.getContext('2d')
      if (!context) return
      renderTtml(context, layer, track.shown, glyphMapRef.current)
      compose()
    },
    [canvasRef, compose]
  )

  // B24 の描画をすべて破棄する(4K 字幕への切替や番組切替)。
  const destroyB24 = useCallback(() => {
    for (const caption of b24Ref.current.values()) caption.destroy()
    b24Ref.current.clear()
  }, [])
  // TTML の予約と表示状態をすべて破棄する。
  const destroyTtml = useCallback(() => {
    for (const track of ttmlRef.current.values()) {
      for (const t of track.timers) clearTimeout(t)
    }
    ttmlRef.current.clear()
  }, [])

  const captionCallback = useCallback(
    (
      pts: number,
      ptsTime: number,
      captionData: Uint8Array,
      streamIndex: number,
      tmd: number,
      resolution: number
    ) => {
      const canvas = canvasRef.current
      if (!canvas) return

      // 4K/8K MMT 字幕(TTML)は UTF-8 XML なので先頭が '<'(0x3C)。2K の B24 は
      // 該当しないため、先頭バイトで判別して TTML は専用レンダラで描画する。
      if (captionData.length > 0 && captionData[0] === 0x3c) {
        // 4K→2K 切替直後に WASM キューから遅れて届く 4K(TTML)字幕を破棄する。
        // service が非 BS4K(=2K 等)のときは TTML を描かない。service 未定義
        // (ローカルファイル再生のデバッグ)のときは従来どおり描画する。
        const svc = serviceRef.current
        if (svc && (svc.channel?.type as string) !== 'BS4K') {
          return
        }
        const wasm = wasmModuleRef.current
        if (!wasm) return
        if (b24Ref.current.size > 0) {
          destroyB24()
          compose()
        }
        try {
          // captionData は WASM の共有メモリ(SharedArrayBuffer)上のビューで、
          // TextDecoder は共有バッファを拒否するため、非共有バッファへコピー
          // してからデコードする。
          const xml = new TextDecoder('utf-8').decode(captionData.slice())

          // DRCS 外字リソース(SVGフォント)も同じ字幕ストリームで届く。<svg> を
          // 判別してグリフ表に登録し、字幕本文としては描画しない。
          if (/<svg[\s>]/.test(xml.slice(0, 400))) {
            const added = registerDrcsGlyphs(xml, glyphMapRef.current)
            // 字幕本文がリソースより先に届くと、外字はグリフ無しで描かれて
            // いる。表示中の字幕がいま届いたグリフを使っていれば描き直す。
            // TTML は同一内容が再送されないので、次の字幕を待つと外字が
            // 欠けたまま表示し終わってしまう。
            for (const track of ttmlRef.current.values()) {
              if (track.shown && ttmlUsesAnyCodepoint(track.shown.doc, added)) {
                paintTtml(track)
              }
            }
            return
          }

          // TMD=1111 は時刻制御なしで、begin/end を読まない(ARIB TR-B39
          // 8.5.9.2)。
          const doc = wasm.parseTtml(xml, tmd === TMD_NO_TIME_CONTROL)
          if (doc.error !== undefined) {
            console.warn('TTML rejected:', doc.error)
            return
          }

          let track = ttmlRef.current.get(streamIndex)
          if (!track) {
            track = newTtmlTrack()
            ttmlRef.current.set(streamIndex, track)
          }
          const tr = track
          const plane = ttmlPlaneSize(resolution)
          const now = ptsTime
          tr.seq += 1
          const id = tr.seq
          const show = (at: number) => {
            // このストリームで既により新しい字幕が表示済みなら、この古い
            // 文書は描かない(後続の文書に置き換わった古い文書の予約が、
            // 今の字幕を上書き・消去するのを防ぐ)。
            if (id < tr.shownId) return
            tr.shownId = id
            tr.shown = { doc, plane, at }
            paintTtml(tr)
          }
          if (!Number.isFinite(now)) {
            // 再生時刻が分からなければ届いた時点の状態を描く。
            show(ttmlFirstBegin(doc) ?? 0)
            return
          }

          // 文書の時刻 0 を再生時刻に置く。reference_start_time があれば
          // それを起点にし(TMD=0010)、無ければ到着時の再生時刻に合わせる。
          // 時間軸はストリームごとに持つ(本文とスーパーで取り直し合わない)。
          const prevBase = tr.clock.base
          const placement = placeTtml(
            doc,
            { tmd, referenceStartTime: pts, now, streamIndex },
            tr.clock
          )
          tr.clock = placement.clock
          if (placement.immediate) {
            show(0)
            return
          }
          if (prevBase !== null && placement.clock.base !== prevBase) {
            // 時間軸を取り直した(番組境界): 古い時間軸で予約した表示を
            // 破棄する。
            for (const t of tr.timers) clearTimeout(t)
            tr.timers = []
          }

          // 今の状態をすぐ(最初の字幕がまだ先ならその時刻に)描き、以後は
          // begin/end の各時刻に描き直す。表示するものが無くなれば消える。
          const current = now - placement.base
          const first = ttmlFirstBegin(doc) ?? -Infinity
          const times = ttmlBoundaries(doc).filter(t => t > current)
          if (first <= current) {
            show(current)
          } else if (!times.includes(first)) {
            times.unshift(first)
          }
          for (const at of times) {
            const timer = setTimeout(() => {
              tr.timers = tr.timers.filter(t => t !== timer)
              show(at)
            }, Math.min(Math.max((placement.base + at - now) * 1000, 0), 0x7fffffff))
            tr.timers.push(timer)
          }
        } catch (e) {
          console.error('TTML render error', e)
        }
        return
      }

      const wasm = wasmModuleRef.current
      if (!wasm) return
      // 字幕本文(tsreadex で PID 0x130)と文字スーパー(0x138)は別ストリーム。
      // それぞれ独立に描き、表示用 canvas で重ねる。
      let caption = b24Ref.current.get(streamIndex)
      if (!caption) {
        caption = new B24Caption(
          canvas,
          () => wasm.getAudioPlaybackTime(),
          compose
        )
        b24Ref.current.set(streamIndex, caption)
      }
      caption.feed(captionData.slice(), ptsTime)
    },
    [canvasRef, compose, paintTtml, destroyB24]
  )

  useEffect(() => {
    if (!wasmModule) return
    // wasmModule ロード完了時だけでなく、再生対象(service)が変わったときも
    // 張り直す。自動再生などで登録と再生開始が競合してもコールバックが確実に
    // セットされるようにする(字幕トグルを OFF→ON しないと出ない事象の対策)。
    wasmModule.setCaptionCallback(captionCallback)
    return () => {
      wasmModule.setCaptionCallback(null)
    }
  }, [wasmModule, captionCallback, service])

  useEffect(() => {
    // captionCallback から参照する現在 service を常に最新へ。
    serviceRef.current = service
    destroyB24()
    // TTML 同期状態もリセットする。表示中の TTML も破棄し、切替後に
    // OFF→ON しても前番組(4K)の字幕が復活しないようにする。Canvas 未取得時
    // でもタイマーや外字マップが残留しないよう先にクリアする。
    destroyTtml()
    glyphMapRef.current.clear()
    // 番組切替(service 変化)に加え、resetToken 変化(ローカルファイル切替など
    // service が変わらない再生の開始)でも字幕をクリアする。service 未定義でも
    // クリアが必要なので早期 return しない。
    if (!canvasRef.current) return
    const canvas = canvasRef.current
    const context = canvas.getContext('2d')
    if (!context) return
    context.clearRect(0, 0, canvas.width, canvas.height)
  }, [canvasRef, service, resetToken, wasmModule, destroyB24, destroyTtml])

  // アンマウント時にも遅延描画を残さない。
  useEffect(() => {
    return () => {
      destroyB24()
      destroyTtml()
    }
  }, [destroyB24, destroyTtml])

  // 字幕表示が OFF→ON になったら、表示中の TTML 字幕を即座に再描画する。TTML は
  // 同一内容が間引かれ再送されないため、これが無いと ON にしても次に内容が
  // 変わるまで何も表示されない。
  useEffect(() => {
    if (!show) return
    for (const track of ttmlRef.current.values()) paintTtml(track)
  }, [show, paintTtml])

  return (
    <canvas
      css={css`
        position: absolute;
        top: 50%;
        left: 50%;
        width: 100%;
        height: 100%;
        /* 映像 canvas と同じ拡縮でないと字幕の位置がずれる。 */
        object-fit: contain;
        transform: translate(-50%, -50%);
        z-index: 2;
      `}
      ref={canvasRef}
      width={width || 1920}
      height={height || 1080}
    ></canvas>
  )
}

export default Caption
