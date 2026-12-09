/** @jsxImportSource @emotion/react */
import { css } from '@emotion/react'
import { NextPage } from 'next'
import dynamic from 'next/dynamic'
import { EventHandler, useCallback, useEffect, useRef, useState } from 'react'
import { useKey, useLocalStorage } from 'react-use'
import {
  Box,
  Button,
  Checkbox,
  Divider,
  Drawer,
  FormControl,
  FormControlLabel,
  FormGroup,
  InputLabel,
  MenuItem,
  Select,
  IconButton,
  Slider,
  Stack,
  TextField,
} from '@mui/material'
import { Pause, PlayArrow, VolumeMute, VolumeUp } from '@mui/icons-material'
import { CartesianGrid, LineChart, XAxis, YAxis, Line, Legend } from 'recharts'
import Head from 'next/head'
import { WasmModule, StatsData, VideoStreamInfo } from '../lib/wasmmodule'
import { CONTAINER_PROBE_SIZE, findTsPacketLayout, m2tsSyncAtOrAfter, stripM2tsTimestamps } from '../lib/container'
import { buildWebCodecsConfig } from '../lib/webcodecs'
import { LocalPositionEstimator } from '../lib/local-position'
import { readTlvDuration, readTsDuration } from '../lib/ts-duration'
import dayjs from 'dayjs'

import { Program, Service } from 'mirakurun/api'
import Analytics from '../components/analytics'
import { useRouter } from 'next/router'

const Caption = dynamic(() => import('../components/caption'), {
  ssr: false,
})

declare interface EpgRecordedFile {
  id: number
  filename: string
}

// 秒を mm:ss / h:mm:ss に整形する。
const formatLocalTime = (seconds: number): string => {
  if (!Number.isFinite(seconds) || seconds < 0) return '--:--'
  const total = Math.floor(seconds)
  const h = Math.floor(total / 3600)
  const m = Math.floor((total % 3600) / 60)
  const sec = total % 60
  const mm = h > 0 ? String(m).padStart(2, '0') : String(m)
  return `${h > 0 ? `${h}:` : ''}${mm}:${String(sec).padStart(2, '0')}`
}

// グラフに保持する統計データの点数。
const CHART_HISTORY = 300

// localStorage に保存した設定を、静的書き出しした HTML と食い違わせずに使う。
//
// このページはビルド時に既定値で HTML へ書き出される。react-use の
// useLocalStorage は最初のレンダーで保存値をそのまま返すので、保存値が既定と
// 違うと hydration 時点で食い違い、React は属性のずれを直さない。結果として
// 例えば hidden 属性が書き出し時のまま残り、「設定は保存されているのに最初の
// 1 回だけ効かない」ことになる。
//
// そこで最初のレンダーでは既定値を返し、マウント後に保存値へ切り替える。
// これなら切り替えが React にとって本物の更新になり、DOM へ反映される。
const usePersistedState = <T,>(
  key: string,
  initialValue?: T
): [T | undefined, (value: T) => void] => {
  const [stored, setStored] = useLocalStorage<T>(key, initialValue)
  const [mounted, setMounted] = useState(false)
  useEffect(() => setMounted(true), [])
  return [mounted ? stored : initialValue, setStored as (value: T) => void]
}

// WASM 経路の描画バッファの基準サイズ。canvas の縦横比はこれで決まるので、
// 解像度だけを表示サイズに合わせて倍率で上下させる。
const BASE_VIDEO_WIDTH = 1920
const BASE_VIDEO_HEIGHT = 1080
// 倍率の下限と上限。上げすぎても元の映像以上には精細にならず GPU を使うだけ。
const MIN_VIDEO_SCALE = 1.0
const MAX_VIDEO_SCALE = 2.0

// VideoDecoder の出力が音声クロックから遅れてよい秒数の上限。正常時は
// 先行してデコードしている(=遅れは負)ので、これを超えるのはデコーダの中に
// 消化しきれない AU が滞留しているとき。BS4K の GOP (約2秒) より長く取る。
const MAX_DECODE_LAG_SEC = 3

let wasmModulePromise: Promise<WasmModule> | null = null

const Page: NextPage = () => {
  const router = useRouter()
  const { debug } = router.query

  const [debugLog, setDebugLog] = useState<boolean>(false)
  // どちらの canvas を見せるか。'none' は「この再生ではまだ何も描いていない」。
  // 描画経路は probe (videoStreamInfo) で決まるので、再生の開始・切り替え・
  // シークの間はどちらとも決まらない。その間に前の再生で描いた絵を見せないため、
  // 決まるまでは両方隠す (WebGPU 側の canvas は最後に描いた絵を保持し続けるので、
  // 隠さないと 4K の再生中に 2K の絵が透けて見える)。
  const [activeCanvas, setActiveCanvas] = useState<'none' | 'wasm' | 'webcodecs'>(
    'none'
  )

  const [drawer, setDrawer] = useState<boolean>(true)
  const [touched, setTouched] = useState<boolean>(false)
  // Mirakurun 管理UIの ▷(TSPlay) ボタン等から
  //   <playerUrl>#http://host/api/services/<id>/stream?decode=1
  // の形で開かれたときに自動再生するための、対象サービス ID。
  const [pendingServiceId, setPendingServiceId] = useState<number | null>(null)

  const [mirakurunServer, setMirakurunServer] = usePersistedState<string>('mirakurunServer', '')
  const [mirakurunOk, setMirakurunOk] = useState<boolean>(false)
  const [mirakurunVersion, setMirakurunVersion] = useState<string>('unknown')
  const [tvServices, setTvServices] = useState<Array<Service>>([])
  const [activeService, setActiveService] = usePersistedState<Service>(
    'tsplayerActiveService',
    undefined
  )
  const [programs, setPrograms] = useState<Array<Program>>([])
  const [currentProgram, setCurrentProgram] = useState<Program>()

  const [epgStationServer, setEpgStationServer] = usePersistedState<string>(
    'tsplayerEpgStationServer',
    ''
  )
  const [epgStationOk, setEpgStationOk] = useState<boolean>(false)
  const [epgStationVersion, setEpgStationVersion] = useState<string>('unknown')
  const [epgRecordedFiles, setEpgRecordedFiles] = useState<Array<EpgRecordedFile>>()
  const [activeRecordedFileId, setActiveRecordedFileId] = useState<number>()
  // ローカルファイル(デバッグ用)再生の選択状態。BS4K の TLV/HEVC を既定にする。
  const localFileInputRef = useRef<HTMLInputElement>(null)
  const [localFileName, setLocalFileName] = useState<string>('')
  const [localTlvMode, setLocalTlvMode] = usePersistedState<boolean>('tsplayerLocalTlvMode', true)
  // 直近に開いたローカルファイル(最初から再生/ループ用)と、ループ設定。
  // ループ判定は実行中の非同期フィードから参照するため ref に同期する。
  const lastLocalFileRef = useRef<File | null>(null)
  // File System Access API で開けたときのハンドル。input[type=file] の File は
  // 選んだ時点のスナップショット(サイズと更新時刻)に紐づいていて、録画中の
  // ファイルのように中身が変わると以降の読み出しが NotReadableError になる。
  // ハンドルがあれば再生を始めるたびに取り直せるので、録画中でもシークできる。
  const localFileHandleRef = useRef<FileSystemFileHandle | null>(null)
  // ローカルファイルの読み出しに失敗したときの表示。
  const [localReadError, setLocalReadError] = useState<string>('')
  const [localLoop, setLocalLoop] = usePersistedState<boolean>('tsplayerLocalLoop', false)
  const localLoopRef = useRef<boolean>(false)
  // 総時間は先頭と末尾のPTSから求め(取れなければ消費レートで推定)、音声クロックで進める。
  const localStartOffsetRef = useRef<number>(0)
  const localPositionEstimatorRef = useRef<LocalPositionEstimator | null>(null)
  // 解析した総時間の使い回し。シークやループでも playLocalFile() を通るので、
  // これが無いと同じファイルを開き直すたびに先頭と末尾を読み直してしまう。
  // 録画中のファイルはサイズが変わるので、キーが変われば解析し直す。
  const localDurationCacheRef = useRef<{ key: string; duration: number } | null>(null)
  const [localPosition, setLocalPosition] = useState<{
    bytes: number
    size: number
    seconds: number
    duration: number
    exact: boolean
  } | null>(null)
  // スライダーをドラッグしている間は、推定位置での上書きを止める。
  const [localSeeking, setLocalSeeking] = useState<number | null>(null)
  const [localPaused, setLocalPaused] = useState<boolean>(false)
  // WebCodecs 経路の resumeAudio (pointerdown/keydown) から参照する。一時停止の
  // クリックそのものが pointerdown なので、これが無いと押した瞬間に
  // AudioContext が再開されてしまう。
  const localPausedRef = useRef<boolean>(false)
  // WebCodecs で再生不能だったとき true にして WASM ソフトデコードで再生し直す
  // (ループ/最初から再生でも維持)。新しいファイルを開いたらリセットする。
  const localForceSoftwareRef = useRef<boolean>(false)
  // ローカル再生のコンテナ種別。'auto'=先頭バイトで TS(2K)/TLV(BS4K)を自動判定、
  // 'ts'=2K(通常TS)固定、'tlv'=BS4K(TLV/HEVC)固定。
  const [localMode, setLocalMode] = usePersistedState<string>('tsplayerLocalMode', 'auto')
  const [playMode, setPlayMode] = useState<string>('live')
  const [dualMonoMode, setDualMonoMode] = usePersistedState<number>('tsplayerDualMonoMode', 0)
  // 再生速度。ライブで速くすると供給が追いつかないので、保存はせず毎回 1.0
  // から始める。
  const [playbackRate, setPlaybackRate] = useState<number>(1.0)
  // 逆テレシネ (0=しない, 1=常に, 2=自動)。インターレース解除と同じく WASM
  // ソフトデコード経路にのみ効く。
  const [detelecineMode, setDetelecineMode] = usePersistedState<number>(
    'tsplayerDetelecineMode',
    0
  )
  // インターレース解除の方式。WASM ソフトデコード経路にのみ効く。
  const [deinterlace, setDeinterlaceSetting] = usePersistedState<string>(
    'tsplayerDeinterlace',
    'yadif'
  )
  const [volume, setVolume] = usePersistedState<number>('tsplayerVolume', 1.0)
  const [mute, setMute] = usePersistedState<boolean>('tsplayerMute', false)

  const localModeRef = useRef<string>(localMode ?? 'auto')
  const showChartsRef = useRef<boolean>(false)
  const volumeRef = useRef<number>(volume ?? 1.0)
  const muteRef = useRef<boolean>(!!mute)
  const wakeLockRef = useRef<WakeLockSentinel | null>(null)

  const acquireWakeLock = useCallback(() => {
    if (wakeLockRef.current && !wakeLockRef.current.released) return
    if (!navigator.wakeLock?.request) return
    navigator.wakeLock
      .request('screen')
      .then(lock => {
        wakeLockRef.current = lock
        lock.addEventListener(
          'release',
          () => {
            if (wakeLockRef.current === lock) {
              wakeLockRef.current = null
            }
          },
          { once: true }
        )
      })
      .catch(() => {})
  }, [])

  const releaseWakeLock = useCallback(() => {
    const lock = wakeLockRef.current
    wakeLockRef.current = null
    if (lock && !lock.released) {
      lock.release().catch(() => {})
    }
  }, [])

  const stopFuncRef = useRef<() => void>(() => {})
  const stopPlayback = useCallback(() => {
    const stop = stopFuncRef.current
    stopFuncRef.current = () => {}
    stop()
    releaseWakeLock()
  }, [releaseWakeLock])

  useEffect(() => {
    localModeRef.current = localMode ?? 'auto'
  }, [localMode])
  useEffect(() => {
    volumeRef.current = volume ?? 1.0
  }, [volume])
  useEffect(() => {
    muteRef.current = !!mute
  }, [mute])
  useEffect(() => {
    return () => {
      stopPlayback()
    }
  }, [stopPlayback])
  const [chartData, setChartData] = useState<Array<StatsData>>([
    {
      time: 0,
      VideoFrameQueueSize: 0,
      AudioFrameQueueSize: 0,
      InputBufferSize: 0,
      AudioWorkletBufferSize: 0,
      CaptionDataQueueSize: 0,
      HeapSizeMB: 0,
    },
  ])
  const [showCharts, setShowCharts] = useState<boolean>(false)
  useEffect(() => {
    showChartsRef.current = showCharts
  }, [showCharts])
  const [showCaption, setShowCaption] = usePersistedState<boolean>('tsplayerShowCaption', false)
  // 再生を切り替えるたびに加算し、Caption に字幕クリアを促すトークン。ローカル
  // ファイル切替のように service が変わらないケースで前ファイルの字幕を消す。
  const [captionResetToken, setCaptionResetToken] = useState<number>(0)

  const videoCanvasRef = useRef<HTMLCanvasElement>(null)
  const videoAreaRef = useRef<HTMLDivElement>(null)
  const captionCanvasRef = useRef<HTMLCanvasElement>(null)
  // WebCodecs (BS4K) 用の描画 canvas と再生制御
  const wcCanvasRef = useRef<HTMLCanvasElement>(null)
  const webCodecsCtrlRef = useRef<{ stop: () => void } | null>(null)
  // WebCodecs 経路で canvas へ描画した回数。WASM 経路の
  // getDisplayedFrameCount() と同じ役割 (シーク後の最初の1枚の検出)。
  const wcFramesDrawnRef = useRef<number>(0)
  // WebCodecs が利用可能でも対象サービスの codec をデコードできない場合は、
  // 同じサービスを WASM ソフトウェアデコードで再起動する。
  const liveForceSoftwareServiceRef = useRef<number | null>(null)
  const [webCodecsRetryToken, setWebCodecsRetryToken] = useState(0)
  // ライブのストリームが途切れたら同じサービスを再生し直す。連続で失敗する
  // ときは間隔を広げる (チューナー不足で 503 が続く場合など)。
  const [liveReconnectToken, setLiveReconnectToken] = useState(0)
  const liveReconnectRef = useRef<{ serviceId: number | null; attempts: number }>({
    serviceId: null,
    attempts: 0,
  })

  // WebCodecs 用: JS の VideoDecoder(ハードウェアデコード)で映像をデコードし、
  // WASM が保持する音声クロックに同期して canvas へ描画する。対象コーデックは
  // HEVC (BS4K/8K) と H.264 (スカパープレミアム等)。構成は WASM の probe が
  // 通知してくるストリーム情報(info)から決める (buildWebCodecsConfig)。
  const startWebCodecs = (
    Module: WasmModule,
    canvas: HTMLCanvasElement | null,
    info: VideoStreamInfo,
    // WebCodecs で再生不能(HW/SW とも Decoding error)なとき呼ばれる。呼び出し
    // 側はこれを受けて WASM ソフトデコードで再生し直すなどの回復を行う。
    onFatal?: () => void
  ) => {
    if (webCodecsCtrlRef.current) {
      webCodecsCtrlRef.current.stop()
      webCodecsCtrlRef.current = null
    }
    if (!canvas) return
    const config = buildWebCodecsConfig(info)
    if (!config) {
      console.error('WebCodecs: unsupported codec', info.codec)
      onFatal?.()
      return
    }
    // canvas を表示解像度に合わせる。1440x1080 (SAR 4:3) のような非正方画素は
    // 横方向へ引き伸ばして描画する(drawImage が canvas サイズへスケール)。
    const width = info.width > 0 ? info.width : info.codec === 'hevc' ? 3840 : 1920
    const height = info.height > 0 ? info.height : info.codec === 'hevc' ? 2160 : 1080
    const displayWidth =
      info.sarNum > 0 && info.sarDen > 0
        ? Math.round((width * info.sarNum) / info.sarDen)
        : width
    canvas.width = displayWidth
    canvas.height = height
    const ctx2d = canvas.getContext('2d')
    if (!ctx2d) return

    type WCFrame = { frame: VideoFrame; ts: number }
    let frameQueue: WCFrame[] = []
    let gotKey = false
    let stopped = false
    let rafId = 0
    let droppedBeforeKey = 0
    let triedSoftware = false
    // デコーダが最後に出したフレームの時刻(秒)。-1 は不明。
    let lastOutputTs = -1
    let fatalCalled = false
    let decoder: VideoDecoder

    const failFatal = () => {
      if (!onFatal || fatalCalled) return
      fatalCalled = true
      console.warn('WebCodecs: giving up — falling back to WASM software decode')
      onFatal()
    }

    const decoderInit: VideoDecoderInit = {
      output: (frame: VideoFrame) => {
        if (stopped) {
          frame.close()
          return
        }
        const ts = frame.timestamp / 1e6
        lastOutputTs = ts
        frameQueue.push({ frame, ts })
        // 万一溜まりすぎたら古い方を捨てる
        while (frameQueue.length > 60) {
          frameQueue.shift()!.frame.close()
        }
      },
      error: (e: DOMException) => {
        console.error('WebCodecs VideoDecoder error:', e.message)
        if (stopped) return
        // 放送の 1080i H.264 など、ハードウェアデコーダが受け付けない
        // ストリームは Decoding error になる(WebCodecs は自動フォールバック
        // しない)。一度だけソフトウェアデコード指定で作り直し、次のキー
        // フレームから再開する。それでも失敗する場合は onFatal に委ねる
        // (WASM ソフトデコードでの再生し直し)。
        if (!triedSoftware) {
          triedSoftware = true
          console.warn(
            'WebCodecs: retrying with hardwareAcceleration=prefer-software'
          )
          try {
            decoder.close()
          } catch (err) {}
          try {
            decoder = new VideoDecoder(decoderInit)
            decoder.configure({
              ...config,
              hardwareAcceleration: 'prefer-software',
            })
          } catch (err) {
            console.error('WebCodecs software configure failed:', err)
            failFatal()
            return
          }
          gotKey = false
          for (const f of frameQueue) f.frame.close()
          frameQueue = []
        } else {
          failFatal()
        }
      },
    }
    decoder = new VideoDecoder(decoderInit)
    console.log('WebCodecs configure:', config, 'display:', displayWidth, height)
    try {
      decoder.configure(config)
    } catch (err) {
      console.error('WebCodecs configure failed:', err)
      try {
        decoder.close()
      } catch (closeErr) {}
      failFatal()
      return
    }

    // WASM から呼ばれる: アクセスユニット 1 個を VideoDecoder へ投入。
    let lastTsUs = 0
    Module.setVideoAuCallback((data: Uint8Array, ptsSec: number, isKey: boolean) => {
      if (stopped) return
      // エラー後(closed)は捨てる。リトライ中の decode() 例外スパムを防ぐ。
      if (decoder.state !== 'configured') return
      // デコーダの出力が音声クロックから大きく遅れている = VideoDecoder の中に
      // 消化しきれない AU が滞留している。タブが非表示の間はデコード出力の配送が
      // 絞られる一方 AU の供給は実時間で続くのでこれが積み上がり、復帰後は 4K の
      // ように実時間の数倍でしかデコードできない映像だと、音声に追いつくまで
      // 延々と早送りになる (2K はすぐ消化できるので目立たない)。
      // 滞留を捨てて次のキーフレームから作り直す。
      //
      // 判定に decodeQueueSize は使えない。こちらは表示待ちのフレームを最大 60 枚
      // 開いたまま持つので、その分のバックプレッシャーで正常時も数十まで積まれる。
      const audioTime = Module.getAudioPlaybackTime()
      if (
        audioTime >= 0 &&
        lastOutputTs >= 0 &&
        audioTime - lastOutputTs > MAX_DECODE_LAG_SEC
      ) {
        console.warn(
          'WebCodecs: decoder output is',
          (audioTime - lastOutputTs).toFixed(1),
          's behind the audio clock — discarding the backlog'
        )
        // reset() は投入済みの AU を破棄する。configure() のやり直しが必要。
        lastOutputTs = -1
        gotKey = false
        for (const f of frameQueue) f.frame.close()
        frameQueue = []
        try {
          decoder.reset()
          decoder.configure(
            triedSoftware
              ? { ...config, hardwareAcceleration: 'prefer-software' }
              : config
          )
        } catch (err) {
          console.error('WebCodecs: reconfigure after reset failed:', err)
          failFatal()
        }
        return
      }
      if (!gotKey) {
        if (!isKey) {
          // 最初のキーフレームが来るまで delta は捨てる。長時間キーが来ない
          // 場合はキー判定(AV_PKT_FLAG_KEY)がストリームと合っていない可能性が
          // 高いので診断用に警告する。
          droppedBeforeKey++
          if (droppedBeforeKey === 300) {
            console.warn(
              'WebCodecs: no key frame in first 300 AUs — key detection may be failing for this stream'
            )
          }
          return
        }
        gotKey = true
      }
      // PTS の無い AU(インターレースの第2フィールド等)は 0 に潰さず直前の
      // タイムスタンプから外挿する。同一 timestamp のチャンク連発は Chrome の
      // デコーダの出力照合を壊し Decoding error の原因になる。
      const tsUs =
        ptsSec >= 0 ? Math.round(ptsSec * 1e6) : lastTsUs + 16683 // +1/59.94s
      lastTsUs = tsUs
      // data は WASM ヒープ上のビューなのでコピーしてから渡す
      const buf = new Uint8Array(data)
      try {
        decoder.decode(
          new EncodedVideoChunk({
            type: isKey ? 'key' : 'delta',
            timestamp: tsUs,
            data: buf,
          })
        )
      } catch (e) {
        console.error('decode() failed:', e)
      }
    })

    // 描画ループ: 音声再生時刻(WASM の音声クロック)に合うフレームを表示する。
    let wallStart = 0 // 音声クロックが未確立(起動直後)の間のフォールバック用
    let tsStart = 0
    const render = () => {
      if (stopped) return
      rafId = requestAnimationFrame(render)
      let audioTime = Module.getAudioPlaybackTime()
      if (audioTime < 0 && frameQueue.length > 0) {
        // 音声クロックが立ち上がるまではウォールクロックで暫定ペーシング。
        // 音声が流れ始めれば audioTime が正の値になり音声同期へ切り替わる。
        const nowSec = performance.now() / 1000
        if (wallStart === 0) {
          wallStart = nowSec
          tsStart = frameQueue[0].ts
        }
        audioTime = tsStart + (nowSec - wallStart)
      }
      if (audioTime < 0 || frameQueue.length === 0) return
      // ts <= audioTime の中で最新のフレームを表示、古いものは破棄。
      let showIdx = -1
      for (let i = 0; i < frameQueue.length; i++) {
        if (frameQueue[i].ts <= audioTime) showIdx = i
        else break
      }
      if (showIdx < 0) return
      const target = frameQueue[showIdx]
      // showIdx より前(古い)のフレームは閉じて捨てる
      for (let i = 0; i < showIdx; i++) frameQueue[i].frame.close()
      // SAR(非正方画素)はデコード済み VideoFrame の displayWidth/Height に
      // 反映される(SPS 由来)。probe の codecpar で SAR が取れないストリームが
      // あるため、実フレームの表示解像度に canvas を合わせる
      // (例: 1440x1080 SAR4:3 → 1920x1080)。
      const dw = target.frame.displayWidth
      const dh = target.frame.displayHeight
      if (dw > 0 && dh > 0 && (canvas.width !== dw || canvas.height !== dh)) {
        console.log('WebCodecs canvas resize:', dw, dh)
        canvas.width = dw
        canvas.height = dh
      }
      ctx2d.drawImage(target.frame, 0, 0, canvas.width, canvas.height)
      wcFramesDrawnRef.current++
      target.frame.close()
      frameQueue = frameQueue.slice(showIdx + 1)
    }
    rafId = requestAnimationFrame(render)

    // AudioContext がブラウザの自動再生ポリシーで suspended のままだと音が
    // 出ない。feedAudioData 内の resume() は非同期でジェスチャから離れており
    // 効かないため、ユーザーの操作(クリック/キー)で確実に resume する。
    const resumeAudio = () => {
      // 一時停止中の suspend を勝手に解除しない。
      if (localPausedRef.current) return
      const ctx = (Module as any).myAudio?.ctx as AudioContext | undefined
      if (ctx && ctx.state === 'suspended') {
        ctx.resume().catch(() => {})
      }
    }
    document.addEventListener('pointerdown', resumeAudio)
    document.addEventListener('keydown', resumeAudio)
    resumeAudio()

    webCodecsCtrlRef.current = {
      stop: () => {
        stopped = true
        cancelAnimationFrame(rafId)
        document.removeEventListener('pointerdown', resumeAudio)
        document.removeEventListener('keydown', resumeAudio)
        Module.setVideoAuCallback(null as any)
        try {
          decoder.close()
        } catch (e) {}
        for (const f of frameQueue) f.frame.close()
        frameQueue = []
      },
    }
  }

  // Module.reset() の後片付けはデコードスレッドで進むので、完了フラグが立つのを
  // 待ってから次の再生データを流し込む。固定の待ち時間だと短すぎれば前の再生の
  // 新しい再生が前のダウンローダーや入力バッファを上書きしないよう、
  // リセット完了か、この開始要求のキャンセルを待つ。
  const waitForDecoderReset = async (
    Module: WasmModule,
    isAborted: () => boolean
  ) => {
    while (!isAborted() && !Module.isResetCompleted()) {
      await new Promise(resolve => setTimeout(resolve, 20))
    }
  }

  // WASM 経路の canvas は、この再生の最初のフレームを描いてから見せる。WebGPU
  // 側の canvas は前の再生で最後に描いた絵を保持しているので、すぐ見せると
  // 新しい映像が出るまでその古い絵が映ってしまう (4K→2K の切替など)。
  const showWasmCanvasOnFirstFrame = (
    Module: WasmModule,
    isAborted: () => boolean
  ) => {
    const baseFrames = Module.getDisplayedFrameCount()
    ;(async () => {
      while (!isAborted()) {
        if (Module.getDisplayedFrameCount() > baseFrames) {
          setActiveCanvas('wasm')
          return
        }
        await new Promise(resolve => setTimeout(resolve, 20))
      }
    })()
  }

  const [wasmMod, setWasmMod] = useState<WasmModule | null>(null)
  // WebGPU 非対応や WASM 読み込み失敗を握り潰さずに画面へ出す。
  const [initError, setInitError] = useState<string | null>(null)

  useEffect(() => {
    let cancelled = false
    // WASM は <script> をグローバルに読み込むので、初期化 Promise を共有する。
    // 再マウント時もキャッシュされた Promise から wasmMod を復元できる。
    if (!wasmModulePromise) {
      wasmModulePromise = (async () => {
        const gpu = (navigator as any).gpu
        if (!gpu) {
          throw new Error(
            'このブラウザでは WebGPU が使えません。Chrome/Edge の最新版でお試しください。'
          )
        }
        const adapter = await gpu.requestAdapter()
        if (!adapter) {
          throw new Error('WebGPU アダプタを取得できませんでした。')
        }
        const device = await adapter.requestDevice()
        return await new Promise<WasmModule>((resolve, reject) => {
          const script = document.createElement('script')
          script.onload = () => {
            ;(window as any)
              .createWasmModule({ preinitializedWebGPUDevice: device })
              .then(resolve)
              .catch((err: unknown) => {
                script.remove()
                reject(err)
              })
          }
          script.onerror = () => {
            script.remove()
            reject(new Error('/wasm/ts-live.js の読み込みに失敗しました。'))
          }
          script.src = '/wasm/ts-live.js'
          document.head.appendChild(script)
        })
      })()
    }
    wasmModulePromise
      .then(loadedModule => {
        if (!cancelled) setWasmMod(loadedModule)
      })
      .catch((ex: unknown) => {
        console.error('WASM initialization failed:', ex)
        // 失敗したままだと再試行できないのでキャッシュを戻す。
        wasmModulePromise = null
        if (!cancelled) {
          setInitError(ex instanceof Error ? ex.message : String(ex))
        }
      })
    return () => {
      cancelled = true
    }
  }, [])

  useEffect(() => {
    if (!wasmMod) return
    if (dualMonoMode === undefined) return
    wasmMod.setDualMonoMode(dualMonoMode)
  }, [wasmMod, dualMonoMode])

  // 表示サイズが変わったら WASM 経路の描画バッファもそれに合わせる。固定の
  // 1920x1080 のままだと、大きく表示したときはブラウザの引き伸ばしで甘くなり、
  // 映像がそれより大きいとき(4K/8K のソフトデコード)は解像度が捨てられる。
  useEffect(() => {
    if (!wasmMod) return
    const area = videoAreaRef.current
    if (!area || typeof ResizeObserver === 'undefined') return
    let timer: ReturnType<typeof setTimeout> | undefined
    const apply = () => {
      const rect = area.getBoundingClientRect()
      if (rect.width <= 0 || rect.height <= 0) return
      const dpr = window.devicePixelRatio || 1
      // object-fit: contain で実際に表示される大きさ(デバイスピクセル)。
      const fit = Math.min(
        rect.width / BASE_VIDEO_WIDTH,
        rect.height / BASE_VIDEO_HEIGHT
      )
      const scale = Math.min(
        Math.max(fit * dpr, MIN_VIDEO_SCALE),
        MAX_VIDEO_SCALE
      )
      wasmMod.resizeSwapChain(
        Math.round(BASE_VIDEO_WIDTH * scale),
        Math.round(BASE_VIDEO_HEIGHT * scale)
      )
    }
    // ドラッグ中は何度も呼ばれる。スワップチェーンの作り直しは軽くないので
    // 落ち着いてから一度だけ適用する。
    const observer = new ResizeObserver(() => {
      if (timer !== undefined) clearTimeout(timer)
      timer = setTimeout(apply, 150)
    })
    observer.observe(area)
    apply()
    return () => {
      observer.disconnect()
      if (timer !== undefined) clearTimeout(timer)
    }
  }, [wasmMod])

  useEffect(() => {
    if (!wasmMod) return
    wasmMod.setPlaybackRate(playbackRate)
  }, [wasmMod, playbackRate])

  useEffect(() => {
    if (!wasmMod) return
    if (detelecineMode === undefined) return
    wasmMod.setDetelecineMode(detelecineMode)
  }, [wasmMod, detelecineMode])

  useEffect(() => {
    if (!wasmMod) return
    if (deinterlace === undefined) return
    const applied = wasmMod.setDeinterlace(deinterlace)
    if (applied !== deinterlace) {
      // 未対応の値が保存されていた場合。実際に適用された方式へ戻す。
      console.warn('setDeinterlace:', deinterlace, '->', applied)
      setDeinterlaceSetting(applied)
    }
  }, [wasmMod, deinterlace, setDeinterlaceSetting])

  useEffect(() => {
    if (!wasmMod) return
    if (debugLog === undefined) return
    if (debugLog) {
      wasmMod.setLogLevelDebug()
    } else {
      wasmMod.setLogLevelInfo()
    }
  }, [wasmMod, debugLog])

  // 直近 CHART_HISTORY 点だけを保持する。state 配列を直接書き換えると React の
  // 再レンダー判定が壊れるので、必ず新しい配列を返す。
  const statsCallback = useCallback(function statsCallbackFunc(statsDataList: StatsData[]) {
    setChartData(prev => {
      const merged = prev.concat(statsDataList)
      return merged.length > CHART_HISTORY
        ? merged.slice(merged.length - CHART_HISTORY)
        : merged
    })
  }, [])

  useEffect(() => {
    if (!mirakurunServer) {
      setMirakurunOk(false)
      return
    }
    const ac = new AbortController()
    fetch(`${mirakurunServer}/api/version`, { signal: ac.signal })
      .then(response => {
        if (!response.ok || response.body === null) {
          setMirakurunOk(false)
          return
        }
        return response.json().then(({ current }) => {
          setMirakurunOk(true)
          setMirakurunVersion(current)
        })
      })
      .catch(e => {
        if (e?.name === 'AbortError') return
        console.log(e)
        setMirakurunOk(false)
      })
    return () => ac.abort()
  }, [mirakurunServer])

  useEffect(() => {
    if (!mirakurunServer || !mirakurunOk) {
      return
    }
    const ac = new AbortController()
    fetch(`${mirakurunServer}/api/services?type=1`, { signal: ac.signal })
      .then(response => {
        if (!response.ok || response.body === null) return
        return response.json().then((retval: Array<Service>) => {
          const registeredIdMap: { [key: string]: boolean } = {}
          setTvServices(
            retval
              .map(v => {
                if (v.id in registeredIdMap) {
                  return null
                } else {
                  registeredIdMap[v.id] = true
                  return v
                }
              })
              .filter(v => v) as Array<Service>
          )
        })
      })
      .catch(e => {
        if (e?.name === 'AbortError') return
        console.error('services fetch failed:', e)
      })
    return () => ac.abort()
  }, [mirakurunOk, mirakurunServer])

  // 起動時: URL ハッシュに stream URL があれば Mirakurun サーバーと対象
  // サービスを取り出して自動再生の準備をする。
  useEffect(() => {
    let hash = ''
    try {
      hash = decodeURIComponent(location.hash.replace(/^#/, ''))
    } catch {
      return
    }
    if (!hash) return
    const m = hash.match(/^(https?:\/\/[^/]+)\/api\/services\/(\d+)\/stream/)
    if (!m) return
    setMirakurunServer(m[1])
    setPendingServiceId(parseInt(m[2], 10))
    setTouched(true)
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [])

  // サービス一覧が揃ったら、ハッシュで指定されたサービスを選択して再生する。
  useEffect(() => {
    if (pendingServiceId == null) return
    if (!tvServices || tvServices.length === 0) return
    const svc = tvServices.find(s => s.id === pendingServiceId)
    if (svc) {
      setActiveService(svc)
      setTouched(true)
      setPendingServiceId(null)
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [pendingServiceId, tvServices])

  useEffect(() => {
    if (!mirakurunServer || !mirakurunOk) {
      return
    }
    const ac = new AbortController()
    fetch(`${mirakurunServer}/api/programs`, { signal: ac.signal })
      .then(response => {
        if (!response.ok || response.body === null) return
        return response.json().then((retVal: Array<Program>) => {
          setPrograms(retVal)
        })
      })
      .catch(e => {
        if (e?.name === 'AbortError') return
        console.error('programs fetch failed:', e)
      })
    return () => ac.abort()
  }, [mirakurunOk, mirakurunServer])

  // 現在放送中の番組を選び、その番組が終わる時刻に一覧から取り除くタイマーを
  // 張る。タイマー ID を返し、呼び出し側(effect)が破棄できるようにする
  // (放置すると service を切り替えるたびに最長で番組長ぶん残り続ける)。
  const findCurrentProgram = (
    programs: Array<Program>,
    activeService: Service
  ): ReturnType<typeof setTimeout> | null => {
    const currentTime = Date.now()
    const current = programs.find(v => {
      if (
        v.networkId === activeService.networkId &&
        v.serviceId === activeService.serviceId &&
        v.startAt <= currentTime &&
        currentTime < v.startAt + v.duration
      ) {
        return true
      } else {
        return false
      }
    })
    if (current === undefined) {
      setCurrentProgram(undefined)
      return null
    }
    setCurrentProgram(current)
    // setTimeout の遅延は 32bit を超えると即発火してしまうので上限を設ける。
    const delay = Math.min(
      Math.max(current.startAt + current.duration - currentTime, 0),
      0x7fffffff
    )
    return setTimeout(() => {
      setPrograms(prev => prev.filter(p => p.id !== current.id))
    }, delay)
  }

  useEffect(() => {
    if (!activeService) {
      return
    }
    const timer = findCurrentProgram(programs, activeService)
    return () => {
      if (timer !== null) clearTimeout(timer)
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [programs, activeService])

  useEffect(() => {
    if (!epgStationServer) {
      setEpgStationOk(false)
      return
    }
    const ac = new AbortController()
    fetch(`${epgStationServer}/api/version`, { signal: ac.signal })
      .then(response => {
        if (!response.ok || response.body === null) {
          setEpgStationOk(false)
          return
        }
        return response.json().then(({ version }) => {
          setEpgStationOk(true)
          setEpgStationVersion(version)
        })
      })
      .catch(e => {
        if (e?.name === 'AbortError') return
        console.log(e)
        setEpgStationOk(false)
      })
    return () => ac.abort()
  }, [epgStationServer])

  useEffect(() => {
    if (!epgStationServer || !epgStationOk) return
    const ac = new AbortController()
    fetch(`${epgStationServer}/api/recorded?isHalfWidth=false&offset=0&limit=30`, {
      signal: ac.signal,
    })
      .then(response => {
        if (!response.ok || response.body === null) return
        return response.json().then(ret => {
          const recordedFileList: Array<EpgRecordedFile> = []
          ret.records?.forEach((v: any) => {
            v.videoFiles.forEach((r: any) => {
              if (r.type === 'ts') {
                recordedFileList.push({ filename: v.name, id: r.id })
              }
            })
          })
          setEpgRecordedFiles(recordedFileList)
        })
      })
      .catch(e => {
        if (e?.name === 'AbortError') return
        console.log(e)
        setEpgRecordedFiles([])
      })
    return () => ac.abort()
  }, [epgStationServer, epgStationOk])

  useEffect(() => {
    if (!touched) {
      console.log('not touched')
      return
    }
    // ローカルファイル再生は playLocalFile() がライフサイクルを管理する。
    // playMode の更新でこの effect が再実行されても、新しいローカル再生を止めない。
    if (playMode === 'localfile') return
    const liveService = playMode === 'live' && mirakurunOk && mirakurunServer ? activeService : undefined
    const recordedUrl = playMode === 'file' && epgStationOk && epgStationServer && activeRecordedFileId !== undefined
      ? `${epgStationServer}/api/videos/${activeRecordedFileId}`
      : undefined
    if (!liveService && !recordedUrl) return
    if (!wasmMod) {
      console.log('WasmModule not loaded', wasmMod)
      return
    }
    const Module = wasmMod
    // 現在の再生中を止める（or 何もしない）
    stopPlayback()
    // 再生開始のたびに前の字幕を消す(同一 service の再選択や EPGStation ファイル
    // 切替では service が変わらないため、token で明示的にクリアする)
    setCaptionResetToken(t => t + 1)

    // 視聴中のスリープを避ける
    acquireWakeLock()

    // 直前のローカル再生(一時停止中のシーク)が途中で中断されるとゲインが 0 の
    // まま残るので、再生開始時に現在の音量へ戻しておく。
    Module.setAudioGain(muteRef.current ? 0 : volumeRef.current)

    // ARIB字幕パケットそのものを受け取るコールバック
    // Module.setCaptionCallback(captionData => {
    //   console.log('Caption Callback', captionData)
    // })
    if (showCharts) {
      // depsに入れると毎回リスタートするので入れない
      Module.setStatsCallback(statsCallback)
    } else {
      Module.setStatsCallback(null)
    }

    let stopped = false
    let ac: AbortController | null = null
    let reconnectTimer: ReturnType<typeof setTimeout> | null = null
    const stop = () => {
      if (stopped) return
      stopped = true
      if (reconnectTimer !== null) clearTimeout(reconnectTimer)
      ac?.abort()
      Module.setVideoStreamInfoCallback(null as any)
      if (webCodecsCtrlRef.current) {
        webCodecsCtrlRef.current.stop()
        webCodecsCtrlRef.current = null
      }
      setActiveCanvas('none')
      Module.reset()
    }
    // 待機中の切替でも古い開始処理を止められるよう、待ちに入る前に停止関数を公開する。
    stopFuncRef.current = stop

    ;(async () => {
      // 直前の reset の後片付けが終わるのを待つ。
      await waitForDecoderReset(Module, () => stopped)
      if (stopped) return
      // 再生スタート
      if (liveService) {
        ac = new AbortController()
        const channelType = liveService.channel?.type as string
        const isBS4K = channelType === 'BS4K'
        // WebCodecs (ハードウェアデコード) を試みる対象: BS4K (HEVC) と
        // SKY=スカパープレミアム (H.264)。実際に使うかは WASM が probe 後に
        // コーデックを見て決め、videoStreamInfo で通知してくる(非対応コーデック
        // は WASM ソフトデコードへ自動フォールバック)。
        const wantWebCodecs =
          (isBS4K || channelType === 'SKY') &&
          typeof VideoDecoder !== 'undefined' &&
          liveForceSoftwareServiceRef.current !== liveService.id
        if (wantWebCodecs) {
          Module.setVideoStreamInfoCallback((info: VideoStreamInfo) => {
            if (stopped) return
            console.log('videoStreamInfo:', info)
            if (info.webCodecs) {
              startWebCodecs(Module, wcCanvasRef.current, info, () => {
                // 現在の effect の cleanup がストリームを停止・reset し、同じ
                // service を WASM ソフトウェアデコードで再起動する。
                liveForceSoftwareServiceRef.current = liveService.id
                setWebCodecsRetryToken(t => t + 1)
              })
            }
            if (info.webCodecs) {
              setActiveCanvas('webcodecs')
            } else {
              showWasmCanvasOnFirstFrame(Module, () => stopped)
            }
          })
        } else {
          Module.setVideoStreamInfoCallback(null as any)
          showWasmCanvasOnFirstFrame(Module, () => stopped)
        }
        Module.setTlvMode(isBS4K)
        Module.setWebCodecsMode(wantWebCodecs)
        const url = `${mirakurunServer}/api/services/${liveService.id}/stream?decode=1`
        console.log('start fetch', url, Module)
        const reconnect = liveReconnectRef.current
        if (reconnect.serviceId !== liveService.id) {
          reconnect.serviceId = liveService.id
          reconnect.attempts = 0
        }
        // ストリームが終わった・切れたときに再生し直す。デコーダーは途中から
        // つなぐより作り直すほうが確実なので、effect ごとやり直す。
        // 待ち時間を延ばすのはデータが 1 バイトも来ない失敗が続くときだけ
        // (データを受け取れたら attempts は 0 に戻している)。
        const scheduleReconnect = (reason: unknown) => {
          if (stopped) return
          const delay = Math.min(1000 * 2 ** reconnect.attempts, 10000)
          reconnect.attempts++
          console.warn(
            'live stream ended:',
            reason,
            `— reconnecting in ${delay / 1000}s (attempt ${reconnect.attempts})`
          )
          reconnectTimer = setTimeout(() => {
            reconnectTimer = null
            if (!stopped) setLiveReconnectToken(t => t + 1)
          }, delay)
        }
        // NOTE: カスタムヘッダーを付けると CORS preflight が必須になり、HTTPS(公開)
        // オリジンから LAN 上の HTTP Mirakurun への Local Network Access が
        // preflight 経路で拒否される (Chrome)。ヘッダーを付けず simple request に
        // することで /api/services などと同じく通す。優先度は既定(0)で十分。
        fetch(url, {
          signal: ac.signal,
        })
          .then(async response => {
            if (!response.ok) {
              throw new Error(`HTTP ${response.status}`)
            }
            if (!response.body) {
              console.error('response body is not supplied.')
              return
            }
            const sleep = (msec: number) => new Promise(resolve => setTimeout(resolve, msec))
            const reader = response.body.getReader()
            let ret = await reader.read()
            while (!ret.done) {
              if (stopped) {
                reader.cancel().catch(() => {})
                return
              }
              if (ret.value) {
                reconnect.attempts = 0
                try {
                  while (true) {
                    if (stopped) return
                    const buffer = Module.getNextInputBuffer(ret.value.length)
                    if (!buffer) {
                      await sleep(100)
                      continue
                    }
                    buffer.set(ret.value)
                    // console.debug('calling enqueueData', chunk.length)
                    Module.commitInputData(ret.value.length)
                    // console.debug('enqueData done.')
                    break
                  }
                } catch (ex) {
                  if (typeof ex === 'number') {
                    console.error(Module.getExceptionMsg(ex))
                  } else {
                    console.error('stream feed error:', ex)
                  }
                  throw ex
                }
              }
              ret = await reader.read()
            }
            scheduleReconnect('end of stream')
          })
          .catch(ex => {
            if (stopped) return
            console.error('stream fetch failed:', ex)
            scheduleReconnect(ex)
          })
      } else if (recordedUrl) {
        // 直前の再生のモードが残らないよう明示的にリセットする(EPGStation の
        // 録画は 2K TS 前提で WASM ソフトデコード)。
        Module.setVideoStreamInfoCallback(null as any)
        Module.setTlvMode(false)
        Module.setWebCodecsMode(false)
        showWasmCanvasOnFirstFrame(Module, () => stopped)
        Module.playFile(recordedUrl)
      }
    })()

    return () => {
      if (stopFuncRef.current === stop) stopFuncRef.current = () => {}
      stop()
    }
    // 再生中にサーバー URL や統計表示の設定が変わっても再生を止めたくないので、
    // それらは意図的に依存から外している。
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [
    touched,
    mirakurunOk,
    epgStationOk,
    activeService,
    activeRecordedFileId,
    playMode,
    wasmMod,
    webCodecsRetryToken,
    liveReconnectToken,
    stopPlayback,
  ])

  // ローカルに保存した TS/TLV ファイルを再生する(字幕デバッグ用)。ライブ視聴と
  // 同じ push 入力経路(getNextInputBuffer/commitInputData)へ File を流し込むので
  // サーバー不要で、デコード・字幕経路もライブと完全に同一になる。
  useEffect(() => {
    localLoopRef.current = !!localLoop
  }, [localLoop])

  const playLocalFile = (file: File, startOffset = 0, pauseAtStart = false) => {
    if (!wasmMod) {
      console.error('WasmModule not loaded')
      return
    }
    const Module = wasmMod
    lastLocalFileRef.current = file
    // いったん再生状態にする。pauseAtStart のときは、新しい位置の映像が 1 枚
    // 出た時点で下の監視が止め直す (音声クロックが進まないと 1 枚も描画され
    // ないので、止めたまま位置を変えることはできない)。
    localPausedRef.current = false
    setLocalPaused(false)
    Module.setPaused(false)
    localStartOffsetRef.current = startOffset
    localPositionEstimatorRef.current = null
    setLocalReadError('')
    setLocalPosition({
      bytes: startOffset,
      size: file.size,
      seconds: 0,
      duration: 0,
      exact: false,
    })
    setLocalFileName(file.name)
    setPlayMode('localfile')
    // 現在の再生を止める
    stopPlayback()
    // 前ファイルの字幕を消す(service が変わらないので token で明示的にクリア)
    setCaptionResetToken(t => t + 1)
    setDrawer(false)

    // 視聴中のスリープを避ける
    acquireWakeLock()

    if (showChartsRef.current) {
      Module.setStatsCallback(statsCallback)
    } else {
      Module.setStatsCallback(null)
    }

    const sleep = (msec: number) => new Promise(resolve => setTimeout(resolve, msec))
    let aborted = false
    const stop = () => {
      if (aborted) return
      aborted = true
      Module.setVideoStreamInfoCallback(null as any)
      if (webCodecsCtrlRef.current) {
        webCodecsCtrlRef.current.stop()
        webCodecsCtrlRef.current = null
      }
      setActiveCanvas('none')
      Module.reset()
    }
    // 500ms の開始待ち中に別ファイルが選ばれても、この処理を中止できるようにする。
    stopFuncRef.current = stop
    ;(async () => {
      // ハンドルがあれば File を取り直す。録画中のファイルは選んだ後も中身が
      // 増えるので、古い File のままだと読み出しが NotReadableError になる。
      let src = file
      if (localFileHandleRef.current) {
        try {
          src = await localFileHandleRef.current.getFile()
          if (aborted) return
          lastLocalFileRef.current = src
          if (src.size !== file.size) {
            setLocalPosition(prev => (prev ? { ...prev, size: src.size } : prev))
          }
        } catch (ex) {
          console.warn('getFile() failed, using the previous snapshot:', ex)
        }
      }
      // 再生モード(TLV=BS4K / TS=2K)を確定する。auto は先頭バイトで判定。
      const currentLocalMode = localModeRef.current
      const layout = currentLocalMode === 'tlv' ? undefined : findTsPacketLayout(
        new Uint8Array(await src.slice(0, CONTAINER_PROBE_SIZE).arrayBuffer())
      )
      const tlv = currentLocalMode === 'tlv' || (currentLocalMode !== 'ts' && !layout)
      const m2ts = layout?.stride === 192
      console.log('local file mode', file.name, { localMode: currentLocalMode, tlv })
      // 直前の再生停止(reset)の後片付けが終わるのを待つ
      await waitForDecoderReset(Module, () => aborted)
      if (aborted) return
      let duration: number
      // 同じファイルでも TS/TLV のどちらとして読むかで結果が変わる。
      const key = `${src.name}|${src.size}|${src.lastModified}|${tlv ? 'tlv' : 'ts'}`
      const cached = localDurationCacheRef.current
      if (cached && cached.key === key) {
        duration = cached.duration
      } else {
        const readDuration = tlv ? readTlvDuration : readTsDuration
        duration = await readDuration(src, Module, () => aborted).catch(ex => {
          console.warn(`${tlv ? 'TLV' : 'TS'} duration probe failed:`, ex)
          return 0
        })
        // 中断で打ち切った 0 は結果ではないので覚えない。
        if (aborted) return
        localDurationCacheRef.current = { key, duration }
      }
      if (aborted) return
      const estimator = new LocalPositionEstimator(duration)
      localPositionEstimatorRef.current = estimator
      setLocalPosition(estimator.position(startOffset, src.size))

      // ローカルファイルは常に WebCodecs を試みる。実際に使うかは WASM が
      // probe 後にコーデックで決める(HEVC/H.264 なら WebCodecs、MPEG-2 等は
      // WASM ソフトデコードへ自動フォールバック)。WebCodecs がデコードエラーで
      // 全滅した場合は forceSoftware を立てて WASM ソフトデコードで再生し直す。
      const wantWebCodecs =
        typeof VideoDecoder !== 'undefined' && !localForceSoftwareRef.current
      if (wantWebCodecs) {
        Module.setVideoStreamInfoCallback((info: VideoStreamInfo) => {
          if (aborted) return
          console.log('videoStreamInfo:', info)
          if (info.webCodecs) {
            startWebCodecs(Module, wcCanvasRef.current, info, () => {
              localForceSoftwareRef.current = true
              playLocalFile(file, startOffset, pauseAtStart)
            })
          }
          if (info.webCodecs) {
            setActiveCanvas('webcodecs')
          } else {
            showWasmCanvasOnFirstFrame(Module, () => aborted)
          }
        })
      } else {
        Module.setVideoStreamInfoCallback(null as any)
        showWasmCanvasOnFirstFrame(Module, () => aborted)
      }
      Module.setTlvMode(tlv)
      Module.setWebCodecsMode(wantWebCodecs)

      // 一時停止したままのシーク: 最初の 1 フレームが出たら止め直す。その間の
      // 数百ミリ秒ぶん音が出てしまうので、ゲインを 0 にして黙らせておく。
      if (pauseAtStart) {
        Module.setAudioGain(0)
        const restoreGain = () =>
          Module.setAudioGain(muteRef.current ? 0 : volumeRef.current)
        const baseWasmFrames = Module.getDisplayedFrameCount()
        const baseWcFrames = wcFramesDrawnRef.current
        ;(async () => {
          const deadline = performance.now() + 5000
          while (!aborted && performance.now() < deadline) {
            if (
              Module.getDisplayedFrameCount() > baseWasmFrames ||
              wcFramesDrawnRef.current > baseWcFrames
            ) {
              setPlaybackPaused(true)
              restoreGain()
              return
            }
            await sleep(50)
          }
          if (aborted) return
          // 5 秒経っても 1 枚も出ない (デコードできない位置など)。そのまま
          // 再生を続けるより一時停止しておく方が意図に近い。
          setPlaybackPaused(true)
          restoreGain()
        })()
      } else {
        Module.setAudioGain(muteRef.current ? 0 : volumeRef.current)
      }

      console.log('start local file', src.name, src.size, 'from', startOffset)
      {
        // 指定バイト位置から供給する。TS は read_packet 側が 0x47 を探し直し、
        // TLV は mmttlv の resync が効くので、パケット境界に合っていなくてよい。
        const offset = m2ts ? m2tsSyncAtOrAfter(startOffset, layout.syncOffset) : startOffset
        const input = src.slice(offset).stream()
        const reader = (m2ts ? input.pipeThrough(stripM2tsTimestamps()) : input).getReader()
        let ret = await reader.read()
        while (!ret.done) {
          if (aborted) {
            reader.cancel().catch(() => {})
            break
          }
          if (ret.value) {
            try {
              while (true) {
                if (aborted) {
                  reader.cancel().catch(() => {})
                  break
                }
                const buffer = Module.getNextInputBuffer(ret.value.length)
                if (!buffer) {
                  // バッファ満杯: ライブと同じくデコード側が消費するまで待つ
                  await sleep(100)
                  continue
                }
                buffer.set(ret.value)
                Module.commitInputData(ret.value.length)
                break
              }
            } catch (ex) {
              if (typeof ex === 'number') {
                console.error(Module.getExceptionMsg(ex))
              } else {
                console.error('local file feed error:', ex)
              }
              throw ex
            }
            if (aborted) break
          }
          ret = await reader.read()
        }
        console.log('local file feed done.', src.name)
        // 供給終了をデコーダへ伝える。これが無いとデマルチプレクサは次のデータを
        // 待ち続け、バッファ末尾に残ったぶんが処理されないまま再生が止まる。
        if (!aborted) Module.setInputEnded()

        // ループ再生: フィード完了後もバッファ(最大48MB)分は再生が続くため、音声
        // クロックが進まなくなった=バッファ枯渇を待ってから頭出しし直す。
        if (!aborted && localLoopRef.current) {
          let last = -999
          let stable = 0
          while (!aborted && localLoopRef.current) {
            await sleep(500)
            // 一時停止によるクロック停止は終端ではない。再開後は改めて
            // 連続した停滞を計測し、停止前の判定回数を引き継がない。
            if (localPausedRef.current) {
              last = -999
              stable = 0
              continue
            }
            const t = Module.getAudioPlaybackTime()
            if (t >= 0 && Math.abs(t - last) < 0.05) {
              // 約1秒(2回連続)進捗が無ければ枯渇とみなす
              if (++stable >= 2) break
            } else {
              stable = 0
            }
            last = t
          }
          if (!aborted && localLoopRef.current) {
            console.log('local file loop: restart', file.name)
            playLocalFile(file, 0)
          }
        }
      }
    })().catch(ex => {
      console.log('local file read ex:', ex)
      if (aborted) return
      const name = ex instanceof DOMException ? ex.name : ''
      setLocalReadError(
        name === 'NotReadableError'
          ? 'ファイルを読めなくなりました。録画中などで中身が変わったためです。' +
              '「ファイルを開く」で選び直してください。'
          : `ファイルの読み出しに失敗しました: ${ex}`
      )
    })
  }

  // reset中は計測せず、ファイル切替・シークごとに新しい推定器を使う。
  useEffect(() => {
    if (playMode !== 'localfile' || !wasmMod) return
    const timer = setInterval(() => {
      const file = lastLocalFileRef.current
      const estimator = localPositionEstimatorRef.current
      if (!file || !estimator || !wasmMod.isResetCompleted()) return
      estimator.update(
        wasmMod.getAudioPlaybackTime(),
        wasmMod.getConsumedInputBytes(),
        wasmMod.isDemuxEnded(),
        localPausedRef.current
      )
      const next = estimator.position(localStartOffsetRef.current, file.size)
      // 一時停止中など値が動かないときに再レンダーを起こさない。
      setLocalPosition(prev =>
        prev &&
        prev.bytes === next.bytes &&
        prev.size === next.size &&
        prev.seconds === next.seconds &&
        prev.duration === next.duration &&
        prev.exact === next.exact
          ? prev
          : next
      )
    }, 250)
    return () => clearInterval(timer)
  }, [playMode, wasmMod])

  // 一時停止/再開。WASM 側は「メインループで映像を出さない・音声を渡さない」
  // だけなので、AudioWorklet に既に積まれているぶんが鳴り続けないよう
  // AudioContext も合わせて止める。
  const setPlaybackPaused = useCallback(
    (paused: boolean) => {
      const Module = wasmMod
      if (!Module) return
      Module.setPaused(paused)
      const ctx = (Module as any).myAudio?.ctx as AudioContext | undefined
      if (ctx) {
        if (paused) {
          ctx.suspend().catch(() => {})
        } else {
          ctx.resume().catch(() => {})
        }
      }
      localPausedRef.current = paused
      setLocalPaused(paused)
    },
    [wasmMod]
  )

  // ファイル選択。File System Access API が使えるならそちらで開いてハンドルを
  // 覚えておく (録画中のファイルでもシークできるようにするため)。
  const pickLocalFile = async () => {
    const picker = (window as any).showOpenFilePicker
    if (typeof picker === 'function') {
      try {
        const [handle] = await picker({
          types: [
            {
              description: 'TS / TLV',
              accept: {
                'application/octet-stream': ['.ts', '.m2ts', '.tlv', '.mmts'],
              },
            },
          ],
          multiple: false,
        })
        localFileHandleRef.current = handle
        const file = await handle.getFile()
        localForceSoftwareRef.current = false
        playLocalFile(file)
        return
      } catch (ex) {
        if (ex instanceof DOMException && ex.name === 'AbortError') return
        console.warn('showOpenFilePicker() failed, falling back:', ex)
      }
    }
    localFileHandleRef.current = null
    localFileInputRef.current?.click()
  }

  const seekLocalFile = (bytes: number) => {
    const file = lastLocalFileRef.current
    if (!file) return
    const offset = Math.min(Math.max(Math.floor(bytes), 0), Math.max(file.size - 1, 0))
    const keepPaused = localPausedRef.current
    console.log(
      'local file seek to',
      offset,
      `${((offset / file.size) * 100).toFixed(1)}%`,
      keepPaused ? '(paused)' : ''
    )
    playLocalFile(file, offset, keepPaused)
  }

  // スペースキーで一時停止/再開 (ローカルファイル再生中のみ)。
  useKey(
    ' ',
    ev => {
      if (playMode !== 'localfile' || !lastLocalFileRef.current) return
      if (
        ev.target instanceof HTMLElement &&
        ev.target.closest('input, textarea, select, button, [contenteditable="true"]')
      ) {
        return
      }
      ev.preventDefault()
      setPlaybackPaused(!localPaused)
    },
    {},
    [playMode, localPaused, setPlaybackPaused]
  )

  useKey(
    'F2',
    () => {
      console.log('Hotkey s pressed!!!')
      // 映っているほうの canvas を撮る。WebCodecs 経路 (BS4K の HEVC など) は
      // 別の canvas に描いているので、WASM 側だけを撮ると空の画像になる。
      const video =
        activeCanvas === 'webcodecs'
          ? wcCanvasRef.current
          : activeCanvas === 'wasm'
          ? videoCanvasRef.current
          : null
      if (!video || !captionCanvasRef.current) return
      const caption = captionCanvasRef.current
      const canvas = document.createElement('canvas')
      canvas.width = video.width
      canvas.height = video.height
      const ctx = canvas.getContext('2d')!
      ctx.drawImage(video, 0, 0)
      if (showCaption) {
        // 字幕 canvas は 1920x1080 固定。4K の映像に重ねるので引き伸ばす。
        ctx.drawImage(caption, 0, 0, canvas.width, canvas.height)
      }
      const a = document.createElement('a')
      a.href = canvas.toDataURL('image/png')
      a.download = `${dayjs().format('YYYYMMDD-HHmmss_SSS')}.png`
      a.click()
    },
    {},
    [showCaption, activeCanvas]
  )

  const getServicesOptions = useCallback(() => {
    return tvServices.map((service, idx) => {
      return (
        <MenuItem key={service.id} value={service.id}>
          {service.name}
        </MenuItem>
      )
    })
  }, [tvServices])

  const getProgramFilesOptions = useCallback(() => {
    return epgRecordedFiles?.map(prog => {
      return (
        <MenuItem key={prog.id} value={prog.id}>
          {prog.filename}
        </MenuItem>
      )
    })
  }, [epgRecordedFiles])

  useEffect(() => {
    if (!wasmMod) return
    if (volume === undefined) return
    wasmMod.setAudioGain(mute ? 0.0 : volume)
  }, [wasmMod, volume, mute])

  return (
    <Box
      css={css`
        display: flex;
        align-items: center;
        justify-content: center;
        height: 100vh;
        background: #1e1e1e;
      `}
    >
      <Head>
        <title>
          TS-Live! {currentProgram && currentProgram.name && `| ${currentProgram.name}`}
        </title>
      </Head>
      <Analytics />
      <Drawer
        anchor="left"
        open={drawer}
        onClose={() => {
          // Mirakurun 接続時に加え、ローカルファイル再生中も背景クリック/Escape で
          // 閉じられるようにする(未接続だと閉じられず操作不能になる不具合の対策)。
          if (mirakurunOk || epgStationOk || localFileName) {
            setTouched(true)
            setDrawer(false)
          }
        }}
      >
        <Box
          css={css`
            width: 320px;
            padding: 24px 24px;
          `}
        >
          <div
            css={css`
              font-weight: bold;
              font-size: 19px;
            `}
          >
            {'TS-Live!'} {debug ? 'Debug' : ''}
          </div>
          <div>{`version: ${process.env.VERSION} (${process.env.COMMIT})`}</div>
          <Divider
            css={css`
              margin: 10px 0px;
            `}
          ></Divider>
          <FormGroup>
            <TextField
              label="Mirakurun Server"
              placeholder="http://mirakurun:40772"
              css={css`
                width: 100%;
              `}
              onChange={ev => {
                setMirakurunServer(ev.target.value)
              }}
              value={mirakurunServer}
            ></TextField>
            <div
              css={css`
                margin-top: 16px;
              `}
            >
              {mirakurunOk ? `Mirakurun: OK (version: ${mirakurunVersion})` : 'Mirakurun: NG'}
            </div>
          </FormGroup>
          <FormGroup>
            <FormControl
              fullWidth
              css={css`
                margin-top: 24px;
                width: 100%;
              `}
            >
              <InputLabel id="services-label">Services</InputLabel>
              <Select
                css={css`
                  width: 100%;
                `}
                label="Services"
                labelId="services-label"
                // 一覧に無い値を渡すと MUI が範囲外の値として警告するので、
                // サービス一覧が届くまで(と未選択のとき)は空文字にする。
                value={
                  activeService && tvServices.some(s => s.id === activeService.id)
                    ? activeService.id
                    : ''
                }
                onChange={ev => {
                  if (ev.target.value !== null && typeof ev.target.value === 'number') {
                    const id = ev.target.value
                    const active = tvServices.find(v => v.id === id)
                    if (active) {
                      setActiveService(active)
                      setPlayMode('live')
                    }
                    setTouched(true)
                  }
                  setDrawer(false)
                }}
              >
                {getServicesOptions()}
              </Select>
            </FormControl>
          </FormGroup>
          <FormGroup>
            <FormControl
              fullWidth
              css={css`
                margin-top: 24px;
                width: 100%;
              `}
            >
              <Stack spacing={2} direction="row" sx={{ mb: 1 }} alignItems="center">
                <Button
                  size="small"
                  variant="outlined"
                  css={css`
                    padding: 3px 3px;
                    min-width: 32px;
                  `}
                  onClick={() => setMute(!mute)}
                >
                  {mute ? <VolumeMute /> : <VolumeUp />}
                </Button>
                <Slider
                  aria-label="Volume"
                  min={0}
                  max={2}
                  step={0.05}
                  value={mute ? 0 : volume}
                  disabled={mute}
                  valueLabelDisplay="auto"
                  onChange={(ev, val) => {
                    if (typeof val === 'number') setVolume(val)
                  }}
                />
              </Stack>
            </FormControl>
          </FormGroup>
          <FormControl
            fullWidth
            css={css`
              margin-top: 24px;
              width: 100%;
            `}
          >
            <InputLabel id="dualmonomode-label">音声 主/副</InputLabel>
            <Select
              css={css`
                width: 100%;
              `}
              label="音声 0主/副"
              labelId="dualmonomode-label"
              value={dualMonoMode}
              onChange={ev => {
                if (ev.target.value !== null && typeof ev.target.value === 'number') {
                  setDualMonoMode(ev.target.value)
                }
              }}
            >
              <MenuItem value={0}>主</MenuItem>
              <MenuItem value={1}>副</MenuItem>
            </Select>
          </FormControl>
          <FormControl
            fullWidth
            css={css`
              margin-top: 24px;
              width: 100%;
            `}
          >
            <InputLabel id="deinterlace-label">インターレース解除</InputLabel>
            <Select
              css={css`
                width: 100%;
              `}
              label="インターレース解除"
              labelId="deinterlace-label"
              value={deinterlace ?? 'yadif'}
              onChange={ev => {
                if (typeof ev.target.value === 'string') {
                  setDeinterlaceSetting(ev.target.value)
                }
              }}
            >
              <MenuItem value="yadif">yadif</MenuItem>
              <MenuItem value="yadif=1">yadif=1 (倍レート)</MenuItem>
              <MenuItem value="bwdif">bwdif (やや軽い)</MenuItem>
              <MenuItem value="bwdif=1">bwdif=1 (倍レート)</MenuItem>
              <MenuItem value="none">なし</MenuItem>
            </Select>
          </FormControl>
          <FormControl
            fullWidth
            css={css`
              margin-top: 24px;
              width: 100%;
            `}
          >
            <InputLabel id="detelecine-label">逆テレシネ</InputLabel>
            <Select
              css={css`
                width: 100%;
              `}
              label="逆テレシネ"
              labelId="detelecine-label"
              value={detelecineMode ?? 0}
              onChange={ev => {
                if (typeof ev.target.value === 'number') {
                  setDetelecineMode(ev.target.value)
                }
              }}
            >
              <MenuItem value={0}>しない</MenuItem>
              <MenuItem value={2}>自動 (フィルム素材を判定)</MenuItem>
              <MenuItem value={1}>常にかける</MenuItem>
            </Select>
          </FormControl>
          {/* ライブでは供給が実時間なので使いどころがない。デバッグ時のみ。 */}
          {debug ? (
            <FormControl
              fullWidth
              css={css`
                margin-top: 24px;
                width: 100%;
              `}
            >
              <InputLabel id="playbackrate-label">再生速度</InputLabel>
              <Select
                css={css`
                  width: 100%;
                `}
                label="再生速度"
                labelId="playbackrate-label"
                value={playbackRate}
                onChange={ev => {
                  if (typeof ev.target.value === 'number') {
                    setPlaybackRate(ev.target.value)
                  }
                }}
              >
                <MenuItem value={0.25}>0.25x (無音)</MenuItem>
                <MenuItem value={0.5}>0.5x</MenuItem>
                <MenuItem value={0.75}>0.75x</MenuItem>
                <MenuItem value={1.0}>1.0x</MenuItem>
                <MenuItem value={1.25}>1.25x</MenuItem>
                <MenuItem value={1.5}>1.5x</MenuItem>
                <MenuItem value={2.0}>2.0x</MenuItem>
              </Select>
            </FormControl>
          ) : (
            <></>
          )}
          <FormGroup>
            <FormControlLabel
              control={
                <Checkbox
                  checked={showCaption}
                  onChange={ev => {
                    setShowCaption(ev.target.checked)
                  }}
                ></Checkbox>
              }
              label="字幕を表示する"
            ></FormControlLabel>
          </FormGroup>
          {debug ? (
            <div>
              <Divider
                css={css`
                  margin: 10px 0px;
                `}
              ></Divider>
              <FormGroup>
                <TextField
                  label="EPGStation Server"
                  placeholder="http://epgstation:8888"
                  css={css`
                    width: 100%;
                  `}
                  onChange={ev => {
                    setEpgStationServer(ev.target.value)
                  }}
                  value={epgStationServer ?? ''}
                ></TextField>
                <div>
                  {epgStationOk
                    ? `EPGStation: OK (version: ${epgStationVersion})`
                    : 'EPGStation: NG'}
                </div>
              </FormGroup>
              <FormGroup>
                <FormControl
                  fullWidth
                  css={css`
                    margin-top: 24px;
                    width: 100%;
                  `}
                >
                  <InputLabel id="program-files-label">録画ファイル</InputLabel>
                  <Select
                    css={css`
                      width: 100%;
                    `}
                    label="ProgramFiles"
                    labelId="program-files-label"
                    value={activeRecordedFileId !== undefined ? activeRecordedFileId : ''}
                    onChange={ev => {
                      if (ev.target.value !== null && typeof ev.target.value === 'number') {
                        setActiveRecordedFileId(ev.target.value)
                        setPlayMode('file')
                        setTouched(true)
                        setDrawer(false)
                      }
                    }}
                  >
                    {getProgramFilesOptions()}
                  </Select>
                </FormControl>
              </FormGroup>
              <FormGroup>
                <FormControl
                  fullWidth
                  css={css`
                    margin-top: 24px;
                    width: 100%;
                  `}
                >
                  <InputLabel id="playmode-label">再生モード</InputLabel>
                  <Select
                    css={css`
                      width: 100%;
                    `}
                    label="再生モード"
                    labelId="playmode-label"
                    value={playMode}
                    onChange={ev => {
                      if (ev.target.value !== null && typeof ev.target.value === 'string') {
                        setPlayMode(ev.target.value)
                      }
                    }}
                  >
                    <MenuItem value="live">ライブ視聴</MenuItem>
                    {activeRecordedFileId !== undefined && (
                      <MenuItem value="file">ファイル再生</MenuItem>
                    )}
                    {localFileName && (
                      <MenuItem value="localfile">ローカルファイル</MenuItem>
                    )}
                  </Select>
                </FormControl>
              </FormGroup>
              <Divider
                css={css`
                  margin: 16px 0px 8px;
                `}
              ></Divider>
              <FormGroup>
                <FormControl
                  fullWidth
                  css={css`
                    width: 100%;
                  `}
                >
                  <InputLabel id="localmode-label">ローカル再生の種別</InputLabel>
                  <Select
                    css={css`
                      width: 100%;
                    `}
                    label="ローカル再生の種別"
                    labelId="localmode-label"
                    value={localMode}
                    onChange={ev => {
                      if (typeof ev.target.value === 'string') setLocalMode(ev.target.value)
                    }}
                  >
                    <MenuItem value="auto">自動判定</MenuItem>
                    <MenuItem value="ts">2K (TS)</MenuItem>
                    <MenuItem value="tlv">BS4K (TLV/HEVC)</MenuItem>
                  </Select>
                </FormControl>
                <input
                  ref={localFileInputRef}
                  type="file"
                  accept=".ts,.m2ts,.tlv,.mmts,application/octet-stream"
                  hidden
                  onChange={ev => {
                    const file = ev.target.files?.[0]
                    if (file) {
                      // 新しいファイルではまず WebCodecs から試し直す
                      localFileHandleRef.current = null
                      localForceSoftwareRef.current = false
                      playLocalFile(file)
                    }
                    // 同じファイルを再選択しても onChange が発火するようクリア
                    ev.target.value = ''
                  }}
                />
                <FormControlLabel
                  control={
                    <Checkbox
                      checked={!!localLoop}
                      onChange={ev => setLocalLoop(ev.target.checked)}
                    ></Checkbox>
                  }
                  label="ループ再生"
                ></FormControlLabel>
                <Stack spacing={1} direction="row" css={css`margin-top: 8px;`}>
                  <Button
                    variant="outlined"
                    css={css`flex: 1;`}
                    onClick={() => {
                      pickLocalFile()
                    }}
                  >
                    ファイルを開く
                  </Button>
                  <Button
                    variant="outlined"
                    css={css`flex: 1;`}
                    disabled={!localFileName}
                    onClick={() => {
                      if (lastLocalFileRef.current)
                        playLocalFile(lastLocalFileRef.current, 0)
                    }}
                  >
                    最初から再生
                  </Button>
                </Stack>
                {localFileName && (
                  <div
                    css={css`
                      margin-top: 8px;
                      font-size: 12px;
                      word-break: break-all;
                    `}
                  >
                    {`再生中: ${localFileName}`}
                  </div>
                )}
              </FormGroup>
              <FormGroup>
                <FormControlLabel
                  control={
                    <Checkbox
                      checked={showCharts}
                      onChange={ev => {
                        setShowCharts(ev.target.checked)
                        if (ev.target.checked) {
                          wasmMod?.setStatsCallback(statsCallback)
                        } else {
                          wasmMod?.setStatsCallback(null)
                        }
                      }}
                    ></Checkbox>
                  }
                  label="統計グラフを表示する"
                ></FormControlLabel>
              </FormGroup>
              <FormGroup>
                <FormControlLabel
                  control={
                    <Checkbox
                      checked={debugLog}
                      onChange={ev => {
                        setDebugLog(ev.target.checked)
                      }}
                    ></Checkbox>
                  }
                  label="デバッグログを出力する"
                ></FormControlLabel>
              </FormGroup>
            </div>
          ) : (
            <></>
          )}
        </Box>
      </Drawer>
      <div
        ref={videoAreaRef}
        css={css`
          position: relative;
          width: 100%;
          height: 100%;
        `}
      >
        <canvas
          // WebGPU のコンテキストは WASM 側が握っているので、hidden
          // (display: none) ではなく visibility で隠す。レイアウトから外すと
          // スワップチェーンの構成に影響しかねないため。
          css={css`
            position: absolute;
            top: 50%;
            left: 50%;
            width: 100%;
            height: 100%;
            object-fit: contain;
            z-index: 1;
            visibility: ${activeCanvas === 'wasm' ? 'visible' : 'hidden'};
          `}
          id="video"
          ref={videoCanvasRef}
          tabIndex={-1}
          width={1920}
          height={1080}
          onClick={() => setDrawer(true)}
          onContextMenu={ev => ev.preventDefault()}
          // transformはWasmが書き換えるので要素のタグに直接書くこと
          style={{
            transform: 'translate(-50%, -50%)',
          }}
        ></canvas>
        <canvas
          css={css`
            position: absolute;
            top: 50%;
            left: 50%;
            width: 100%;
            height: 100%;
            object-fit: contain;
            z-index: 2;
          `}
          id="videoWC"
          ref={wcCanvasRef}
          tabIndex={-1}
          width={3840}
          height={2160}
          hidden={activeCanvas !== 'webcodecs'}
          onClick={() => setDrawer(true)}
          onContextMenu={ev => ev.preventDefault()}
          style={{
            transform: 'translate(-50%, -50%)',
          }}
        ></canvas>
        <div hidden={!showCaption}>
          <Caption
            service={playMode === 'live' ? activeService : undefined}
            wasmModule={wasmMod!}
            canvasRef={captionCanvasRef}
            width={1920}
            height={1080}
            show={showCaption}
            resetToken={captionResetToken}
          ></Caption>
        </div>
        {localReadError && (
          <div
            css={css`
              position: absolute;
              top: 50%;
              left: 50%;
              transform: translate(-50%, -50%);
              z-index: 100;
              max-width: 80%;
              padding: 16px 24px;
              border-radius: 8px;
              background: rgba(0, 0, 0, 0.75);
              color: #ff8a80;
              font-size: 15px;
              line-height: 1.6;
              text-align: center;
            `}
          >
            {localReadError}
          </div>
        )}
        {initError && (
          <div
            css={css`
              position: absolute;
              top: 50%;
              left: 50%;
              transform: translate(-50%, -50%);
              z-index: 100;
              max-width: 80%;
              padding: 16px 24px;
              border-radius: 8px;
              background: rgba(0, 0, 0, 0.75);
              color: #ff8a80;
              font-size: 15px;
              line-height: 1.6;
              text-align: center;
            `}
          >
            {initError}
          </div>
        )}
        <div
          css={css`
            position: absolute;
            z-index: 99;
            width: 100%;
            height: 100%;
          `}
          onClick={() => setDrawer(true)}
        ></div>
        {playMode === 'localfile' && localPosition && localPosition.size > 0 && (
          // クリックでドロワーを開く全面オーバーレイ(z-index:99)より手前に置く。
          <div
            css={css`
              position: absolute;
              left: 0;
              right: 0;
              bottom: 0;
              z-index: 100;
              padding: 24px 24px 4px;
              background: linear-gradient(
                to bottom,
                rgba(0, 0, 0, 0) 0%,
                rgba(0, 0, 0, 0.6) 100%
              );
            `}
          >
            <Slider
              aria-label="再生位置"
              size="small"
              min={0}
              max={localPosition.size}
              step={Math.max(Math.floor(localPosition.size / 1000), 1)}
              value={localSeeking ?? localPosition.bytes}
              onChange={(ev, val) => {
                if (typeof val === 'number') setLocalSeeking(val)
              }}
              onChangeCommitted={(ev, val) => {
                setLocalSeeking(null)
                if (typeof val === 'number') seekLocalFile(val)
              }}
              css={css`
                color: #ffffff;
                padding: 8px 0;
              `}
            />
            <div
              css={css`
                display: flex;
                align-items: center;
                gap: 8px;
                font-size: 12px;
                color: #ffffff;
                text-shadow: 0 1px 2px rgba(0, 0, 0, 0.8);
              `}
            >
              <IconButton
                aria-label={localPaused ? '再生' : '一時停止'}
                size="small"
                onClick={() => setPlaybackPaused(!localPaused)}
                css={css`
                  color: #ffffff;
                  padding: 2px;
                `}
              >
                {localPaused ? <PlayArrow /> : <Pause />}
              </IconButton>
              <span>
                {formatLocalTime(
                  localPosition.duration > 0 && localPosition.size > 0
                    ? ((localSeeking ?? localPosition.bytes) /
                        localPosition.size) *
                        localPosition.duration
                    : -1
                )}
              </span>
              <span css={css`margin-left: auto;`}>
                {localPosition.duration > 0
                  ? `${formatLocalTime(localPosition.duration)}${localPosition.exact ? '' : ' (推定)'}`
                  : `${(
                      ((localSeeking ?? localPosition.bytes) /
                        localPosition.size) *
                      100
                    ).toFixed(1)}%（総時間不明）`}
              </span>
            </div>
          </div>
        )}
        {debug ? (
          <div
            css={css`
              display: ${showCharts ? 'flex' : 'none'};
              align-content: flex-start;
              flex-direction: column;
              flex-wrap: wrap;
              position: absolute;
              left: 0px;
              top: 0px;
              width: 100%;
              height: 100%;
              padding: 28px 12px;
              pointer-events: none;
              z-index: 5;
            `}
          >
            <LineChart
              width={550}
              height={250}
              data={showCharts ? chartData : []}
              css={css`
                position: absolute;
                left: 0px;
                top: 0px;
              `}
            >
              <CartesianGrid strokeDasharray={'3 3'} />
              <XAxis dataKey="time" />
              <YAxis />
              <Legend />
              <Line
                type="linear"
                dataKey="VideoFrameQueueSize"
                name="Video Queue Size"
                stroke="#8884d8"
                isAnimationActive={false}
                dot={false}
              />
            </LineChart>
            <LineChart width={550} height={250} data={showCharts ? chartData : []}>
              <CartesianGrid strokeDasharray={'3 3'} />
              <XAxis dataKey="time" />
              <YAxis />
              <Legend />
              <Line
                type="linear"
                dataKey="AudioFrameQueueSize"
                name="Audio Queue Size"
                stroke="#82ca9d"
                isAnimationActive={false}
                dot={false}
              />
            </LineChart>
            <LineChart width={550} height={250} data={showCharts ? chartData : []}>
              <CartesianGrid strokeDasharray={'3 3'} />
              <XAxis dataKey="time" />
              <YAxis />
              <Legend />
              <Line
                type="linear"
                dataKey="CaptionDataQueueSize"
                name="Caption Data Size"
                stroke="#9dca82"
                isAnimationActive={false}
                dot={false}
              />
            </LineChart>
            <LineChart width={550} height={250} data={showCharts ? chartData : []}>
              <CartesianGrid strokeDasharray={'3 3'} />
              <XAxis dataKey="time" />
              <YAxis />
              <Legend />
              <Line
                type="linear"
                dataKey="AudioWorkletBufferSize"
                name="AudioWorklet Buffer Size"
                stroke="#9d82ca"
                isAnimationActive={false}
                dot={false}
              />
            </LineChart>
            <LineChart width={550} height={250} data={showCharts ? chartData : []}>
              <CartesianGrid strokeDasharray={'3 3'} />
              <XAxis dataKey="time" />
              <YAxis />
              <Legend />
              <Line
                type="linear"
                dataKey="InputBufferSize"
                name="Input Buffer Size"
                stroke="#ca829d"
                isAnimationActive={false}
                dot={false}
              />
            </LineChart>
          </div>
        ) : (
          <></>
        )}
      </div>
    </Box>
  )
}

export default Page
