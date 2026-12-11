#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <emscripten/bind.h>
#include <emscripten/emscripten.h>
#include <emscripten/fetch.h>
#include <emscripten/heap.h>
#include <emscripten/threading.h>
#include <emscripten/val.h>
#include <map>
#include <mutex>
#include <spdlog/spdlog.h>
#include <string>
#include <thread>
#include <vector>

#include "../audio/audioworklet.hpp"
#include "../video/webgpu.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/bprint.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

// tsreadex
#include <servicefilter.hpp>

CServiceFilter servicefilter;
int servicefilterRemain = 0;

// BS4K/8K (MMT/TLV) は 2K放送(~15-20Mbps)より高ビットレート(~25-30Mbps)で、
// resync待ちなどでデコードスレッドが一時的に詰まった際の余裕を持たせるため
// 通常より大きめに確保する。
const size_t MAX_INPUT_BUFFER = 48 * 1024 * 1024;
const size_t PROBE_SIZE = 1024 * 1024;
const size_t DEFAULT_WIDTH = 1920;
const size_t DEFAULT_HEIGHT = 1080;

// 再生時刻(ms)。壁時計ではなく、実際に再生したPTSの進みぶんだけ積算する。
// 一時停止中やストールしている間は進まず、チャンネル切替やシークでPTSが飛んでも
// 巻き戻らない。統計グラフの横軸に使う。
int64_t currentPlaybackTime = 0;
// 積算の基準にした直近のPTS(ms)。負値は基準なし(再生開始やreset直後)。
int64_t currentPlaybackPtsTime = -1;

std::atomic<bool> resetedDecoder{false};
std::uint8_t inputBuffer[MAX_INPUT_BUFFER];
std::mutex inputBufferMtx;
std::condition_variable waitCv;

// これまでに表示した映像フレーム数 (単調増加)。JS が「シーク後に最初の1枚が
// 出たか」を判定して一時停止し直すのに使う。
std::atomic<int64_t> displayedFrameCount{0};

double getDisplayedFrameCount() {
  return (double)displayedFrameCount.load(std::memory_order_relaxed);
}

// 一時停止中。メインループでのフレーム取り出し・描画・音声供給を止める。
// デコード側は各キューの上限に当たって自然に止まるので、ここだけで足りる。
std::atomic<bool> paused{false};

void setPaused(bool value) {
  paused = value;
  spdlog::info("setPaused: {}", value);
}

// 入力の終端に達した (ローカルファイルを流し切った / Range ダウンロードが
// 最後のチャンクまで届いた)。read_packet はバッファを読み切ったところで
// AVERROR_EOF を返し、デマルチプレクサに「もう来ない」と伝える。これが無いと
// ffmpeg は次のデータを待ち続け、バッファ末尾に残ったぶんが処理されないまま
// 再生が止まる。
std::atomic<bool> inputEnded{false};
// 生入力の累積消費量。servicefilter による増減やバッファの詰め直しを含めない。
std::atomic<uint64_t> consumedInputBytes{0};
std::atomic<bool> demuxEnded{false};

double getConsumedInputBytes() {
  return static_cast<double>(consumedInputBytes.load());
}

bool isDemuxEnded() { return demuxEnded.load(); }

// 入力の供給側 (JS のローカルファイル読み込みループ) から呼ぶ。
void setInputEnded();

// BS4K/8K (MMT/TLV) 再生時は true。read_packet() 内の 0x47 (MPEG2-TS
// sync_byte) 探索・188バイト単位の servicefilter 処理は通常放送(MPEG2-TS)
// 専用のロジックであり、可変長パケットの TLV データに対して行うと
// バイト列を破壊してしまうため、TLV モードでは素通しに切り替える。
std::atomic<bool> tlvMode{false};

void setTlvMode(bool isTlv) {
  {
    // read_packet() の待ち条件はモードで変わるので、待っているスレッドに
    // 新しいモードで判定し直させる。
    std::lock_guard<std::mutex> lock(inputBufferMtx);
    tlvMode = isTlv;
  }
  waitCv.notify_all();
  spdlog::info("setTlvMode: {}", isTlv);
}

size_t inputBufferReadIndex = 0;
size_t inputBufferWriteIndex = 0;

// for libav
AVCodecContext *videoCodecContext = nullptr;
AVCodecContext *audioCodecContext = nullptr;

std::deque<AVFrame *> videoFrameQueue, audioFrameQueue;
// 字幕キューの 1 件。streamIndex は届いた字幕アセットの AVStream index で、
// 番組内でアセットが乗り換わったことを JS 側が検出するために添えて渡す。
struct CaptionData {
  int64_t pts = 0;
  int streamIndex = -1;
  AVRational timeBase = {0, 1};
  bool isTtml = false;
  // TTML のみ。字幕アセットの TMD(不明なら -1)、reference_start_time
  // (Unix 秒、TMD=0010 で送られていなければ NaN)と表示解像度の符号
  // (ARIB STD-B60 の resolution。不明なら -1)。
  int tmd = -1;
  double referenceStartTime = NAN;
  int resolution = -1;
  std::vector<uint8_t> data;
};
std::deque<CaptionData> captionDataQueue;
std::mutex videoFrameMtx, audioFrameMtx, captionDataMtx;

// 直前に送出した TTML 字幕。放送は同一内容を繰り返し送るため間引きに使う。
// 字幕本文と文字スーパーは別の字幕アセット(別ストリーム)で交互に届くので、
// ストリームごとに持つ(1 つだと交互に上書きされ、間引きが効かなくなる)。
// リセット(サービス/ファイル切替)のたびに捨てる必要があるので、間引き処理の
// 関数ローカル static ではなくここに置く。
struct LastTtml {
  std::string ttml;
  int tmd = -1;
  double referenceStartTime = NAN;
};
std::mutex ttmlMtx;
std::map<int, LastTtml> lastTtmlByStream;
std::atomic<bool> videoFrameFound{false};

// 10bit→8bit 変換を専用スレッドに分離するための中間キュー。
// 「デコード(高速・並列)」「変換(4K swscale)」「描画」を別スレッドで
// パイプライン化し、各段が単独で実時間を維持できるようにする。デコードと
// 変換を同一スレッドで直列に行うと合計スループットが実時間を割り、映像が
// 遅れる (Video Queue が空に張り付く)。
std::deque<AVFrame *> videoConvertQueue;
std::mutex videoConvertMtx;
std::condition_variable videoConvertCv;

std::deque<AVPacket *> videoPacketQueue, audioPacketQueue;
std::mutex videoPacketMtx, audioPacketMtx;
std::condition_variable videoPacketCv, audioPacketCv;

AVStream *videoStream = nullptr;
std::vector<AVStream *> audioStreamList;
AVStream *captionStream = nullptr;
// 4K/8K (MMT/TLV) の字幕は ARIB-TTML (AV_CODEC_ID_TTML) で、2K の
// ARIB STD-B24 (AV_CODEC_ID_ARIB_CAPTION) とは符号体系が異なる。現状の
// aribb24.js は B24 専用なので、TTML のときは描画せずダンプ観測に留める。
bool captionIsTtml = false;

// AVFrame の参照バッファサイズ。buf[n] は平面数より多いインデックスや
// モノラル音声では nullptr になるため、ログ用に安全に取り出す。
static int64_t frameBufSize(const AVFrame *frame, int index) {
  if (frame == nullptr || index < 0 || index >= AV_NUM_DATA_POINTERS ||
      frame->buf[index] == nullptr) {
    return 0;
  }
  return (int64_t)frame->buf[index]->size;
}

emscripten::val captionCallback = emscripten::val::null();

// WebCodecs (JS 側ハードウェアデコード) モード。true のとき映像は WASM で
// ソフトデコードせず、アクセスユニットをそのまま JS の VideoDecoder へ渡す。
// 対応コーデックは HEVC (BS4K/8K) と H.264 (スカパープレミアム等)。probe の
// 結果が非対応コーデック(MPEG-2 等)だった場合はソフトデコードへ自動で
// フォールバックし、下の videoStreamInfoCallback で JS に通知する。
std::atomic<bool> webCodecsMode{false};
emscripten::val videoAuCallback = emscripten::val::null();

// probe 完了後に映像ストリーム情報(コーデック/解像度/profile/level/SAR と
// WebCodecs を実際に使うか)を JS へ 1 回通知するコールバック。JS はこれを
// 見て VideoDecoder の構成を決める。通知はメインループで AU の受け渡しより
// 先に行うので、JS は最初の AU が届く前に必ず構成できる。
emscripten::val videoStreamInfoCallback = emscripten::val::null();
struct VideoStreamInfo {
  std::string codecName;
  int width, height;
  int profile, level;
  int sarNum, sarDen;
  bool webCodecs;
};
VideoStreamInfo pendingVideoStreamInfo;
std::mutex videoStreamInfoMtx;
std::atomic<bool> videoStreamInfoPending{false};

// WebCodecs モード用の HEVC アクセスユニットキュー。デマルチプレクスは
// 別スレッド(Worker)で動くため、VideoDecoder(メインスレッド API)を触る
// コールバックはここに積んでおき、メインループ(メインスレッド)で呼び出す。
struct VideoAu {
  double ptsSec;
  bool key;
  std::vector<uint8_t> data;
};
std::deque<VideoAu> videoAuQueue;
std::mutex videoAuMtx;
// キューが溢れて捨てた後、次のキーフレームまでは積まない (videoAuMtx で保護)。
bool videoAuDropUntilKey = false;

// メインループが更新する「現在の推定音声再生時刻(秒)」。JS 側の映像表示を
// これに同期させる (音声クロック)。変換スレッドも表示済み判定に読むので
// アトミックにしてある。
std::atomic<double> currentAudioPlaybackTime{-1.0};

// 表示判定をずらす量(秒)と、直前に表示したフレームの PTS (メインスレッド専用)。
double videoPtsAdjustment = 0;
double lastShownVideoPtsTime = -1;
// 直近のフレームをテレシネとして扱ったか (統計表示用)。
bool telecineFlag = false;
// 倍レート出力で、次の呼び出しでもう一方のフィールドを出す番かどうか。
bool secondFieldPending = false;

// 音声クロックの平滑化の内部状態 (メインスレッド専用)。
double smoothedAudioPlayTime = -1.0;
std::chrono::steady_clock::time_point smoothedAudioPlayTimeAt;

void setWebCodecsMode(bool enabled) {
  webCodecsMode = enabled;
  spdlog::info("setWebCodecsMode: {}", enabled);
}

void setVideoAuCallback(emscripten::val callback) {
  videoAuCallback = callback;
}

void setVideoStreamInfoCallback(emscripten::val callback) {
  videoStreamInfoCallback = callback;
}

double getAudioPlaybackTime() {
  return currentAudioPlaybackTime.load(std::memory_order_relaxed);
}

std::mutex downloaderThreadMtx;
std::thread downloaderThread;

std::atomic<bool> resetedDownloader{false};
std::atomic<bool> hasCaptionCallback{false};
uint64_t inputBufferGen = 0;
uint64_t reservedInputGen = 0;
size_t reservedInputSize = 0;

std::vector<emscripten::val> statsBuffer;

emscripten::val statsCallback = emscripten::val::null();

const size_t donwloadRangeSize = 2 * 1024 * 1024;

// Callback register
void setCaptionCallback(emscripten::val callback) {
  captionCallback = callback;
  hasCaptionCallback.store(!callback.isNull(), std::memory_order_relaxed);
}

void setStatsCallback(emscripten::val callback) {
  //
  statsCallback = callback;
}

enum DualMonoMode { MAIN = 0, SUB = 1 };
// JS(メインスレッド)が書き、デマルチプレクススレッドが読むのでアトミック。
std::atomic<int> dualMonoMode{DualMonoMode::MAIN};

// 実際に再生している音声ストリーム (audioStreamList 内の位置)。デマルチプレクサ
// が dualMonoMode から決め、音声デコードスレッドはこれが変わったらデコーダを
// 開き直す。以前は「パケットは選択したストリーム、デコーダと time_base は常に
// [0]」という不整合があり、主/副でストリーム構成が異なる放送では別ストリームの
// パケットを別コンテキストへ送り込んでいた。
std::atomic<int> selectedAudioStreamIndex{0};

// メインループ(decoderMainloop)が参照する値のスナップショット。
//
// AVStream の実体は AVFormatContext のもので、リセット時にデマルチプレクス
// スレッドが avformat_close_input() で解放し audioStreamList も clear() する。
// メインループから audioStreamList や AVStream を直接触ると、
// 「empty() を通った直後に解放される」窓と、vector への無同期アクセスという
// 二重の未定義動作になる。必要な値だけをアトミックに写し取り、メインループは
// そちらだけを見る。
std::atomic<int> currentAudioSampleRate{0};
std::atomic<bool> streamsReady{false};

// 音声を捨てたので、映像も同じだけ飛ばしたい。メインループが次の周回で音声
// クロックを読み直し、そこを videoSkipUntilPtsTime に据える。
std::atomic<bool> audioDiscarded{false};
// この時刻より前の映像は表示せずに捨てる。-1 は「捨てない」。
std::atomic<double> videoSkipUntilPtsTime{-1.0};

// 用意済みの音声を捨てる。AudioWorklet には約1秒ぶんを積んであるので、
// 捨てずに置くと設定を変えてもその時間だけ古い音が鳴り続ける。捨てたぶん音は
// 途切れるが、切り替えは即座に効く。
// (JS から呼ばれる = メインスレッドなので、ここで捨ててよい)
static void dropPendingAudio() {
  {
    std::lock_guard<std::mutex> lock(audioFrameMtx);
    while (!audioFrameQueue.empty()) {
      AVFrame *frame = audioFrameQueue.front();
      audioFrameQueue.pop_front();
      av_frame_free(&frame);
    }
  }
  clearAudioSamples();
  resetWebGpu();
  // 捨てたぶん音声クロックは先へ飛ぶ。映像パイプラインには飛んだぶんの過去の
  // フレームが残っていて、そのまま出すと映像だけが早送りで追いかけることに
  // なるので、表示せずに捨てる目印を立てる。
  audioDiscarded.store(true, std::memory_order_relaxed);
}

void setDualMonoMode(int mode) {
  if (dualMonoMode.exchange(mode, std::memory_order_relaxed) == mode) {
    return;
  }
  spdlog::info("setDualMonoMode: {}", mode);
  // デコード待ちのパケットは音声デコードスレッドが捨てる。ここで捨てるのは
  // デコード済みの、まだ鳴っていない主音声(または副音声)ぶん。
  dropPendingAudio();
}

// 再生速度。音声は atempo フィルタで伸縮し、映像は音声クロックに従うので
// 自動的についてくる。targetAudioTempo は JS から、currentAudioTempo は
// 音声デコードスレッドが実際に適用した値。
std::atomic<double> targetAudioTempo{1.0};
std::atomic<double> currentAudioTempo{1.0};

// atempo の対応範囲は [0.5, 100]。0.5 未満は「範囲内に収まる倍率で atempo を
// かけ、足りない分は無音を水増しして引き伸ばす」ことで実現する (音は出ない)。
static int audioTempoDivisor(double tempo) {
  return tempo < 0.5 ? (int)(1 / tempo) : 1;
}

void setPlaybackRate(double rate) {
  if (!(rate >= 0.1 && rate <= 100.0)) {
    spdlog::error("setPlaybackRate() out of range [0.1 - 100]: {}", rate);
    return;
  }
  if (targetAudioTempo.exchange(rate, std::memory_order_relaxed) == rate) {
    return;
  }
  spdlog::info("setPlaybackRate: {}", rate);
  // ここまでに用意した音声は前の速度のもの。
  dropPendingAudio();
}

// 逆テレシネ。NEVER=しない、FORCE=常にかける、AUTO=テレシネと判定したら。
enum DetelecineMode {
  DETELECINE_NEVER = 0,
  DETELECINE_FORCE = 1,
  DETELECINE_AUTO = 2
};
std::atomic<int> detelecineMode{DETELECINE_NEVER};

void setDetelecineMode(int mode) {
  if (mode < DETELECINE_NEVER || mode > DETELECINE_AUTO) {
    spdlog::error("setDetelecineMode() unsupported mode: {}", mode);
    return;
  }
  detelecineMode.store(mode, std::memory_order_relaxed);
  spdlog::info("setDetelecineMode: {}", mode);
}

// インターレース解除の方式。メインループ(描画)だけが読むが、設定は JS から
// 来るのでアトミックにしておく。
// 末尾が _1 のものは倍レート出力 (ffmpeg の yadif=1 / bwdif=1 と同じ
// send_field)。1 フレームから 2 枚のフィールドを起こして順に出す。
enum class DeinterlaceMode { NONE, YADIF, YADIF_1, BWDIF, BWDIF_1 };
std::atomic<DeinterlaceMode> deinterlaceMode{DeinterlaceMode::YADIF};

static bool isBwdif(DeinterlaceMode mode) {
  return mode == DeinterlaceMode::BWDIF || mode == DeinterlaceMode::BWDIF_1;
}

static bool isSendField(DeinterlaceMode mode) {
  return mode == DeinterlaceMode::YADIF_1 || mode == DeinterlaceMode::BWDIF_1;
}

// 指定した方式を適用し、実際に適用された方式の名前を返す。名前は ffmpeg の
// フィルタ指定に合わせてあり、未対応の指定は無視して現在の設定を返す。
std::string setDeinterlace(std::string filter) {
  DeinterlaceMode mode = deinterlaceMode.load(std::memory_order_relaxed);
  if (filter == "none") {
    mode = DeinterlaceMode::NONE;
  } else if (!filter.compare(0, 5, "yadif") &&
             (filter.size() == 5 || filter[5] == '=')) {
    mode = filter.size() > 6 && filter[6] == '1' &&
                   (filter.size() == 7 || filter[7] == ',')
               ? DeinterlaceMode::YADIF_1
               : DeinterlaceMode::YADIF;
  } else if (!filter.compare(0, 5, "bwdif") &&
             (filter.size() == 5 || filter[5] == '=')) {
    mode = filter.size() > 6 && filter[6] == '1' &&
                   (filter.size() == 7 || filter[7] == ',')
               ? DeinterlaceMode::BWDIF_1
               : DeinterlaceMode::BWDIF;
  }
  deinterlaceMode.store(mode, std::memory_order_relaxed);
  spdlog::info("setDeinterlace: {}", filter);
  if (mode == DeinterlaceMode::YADIF) {
    return "yadif";
  }
  if (mode == DeinterlaceMode::YADIF_1) {
    return "yadif=1";
  }
  if (mode == DeinterlaceMode::BWDIF) {
    return "bwdif";
  }
  if (mode == DeinterlaceMode::BWDIF_1) {
    return "bwdif=1";
  }
  return "none";
}

// 選択中の音声 AVStream。AVFormatContext の寿命内で動くスレッド
// (デマルチプレクス/音声デコード) からのみ呼ぶこと。メインループから呼ぶと
// リセットと競合して解放済みメモリを読む。呼び出し側で audioStreamList が
// 空でないことを確認する。
AVStream *selectedAudioStream() {
  int index = selectedAudioStreamIndex.load(std::memory_order_relaxed);
  if (index < 0 || index >= (int)audioStreamList.size()) {
    index = 0;
  }
  return audioStreamList[index];
}

// Buffer control
emscripten::val getNextInputBuffer(size_t nextSize) {
  std::lock_guard<std::mutex> lock(inputBufferMtx);
  if (nextSize >= MAX_INPUT_BUFFER) {
    spdlog::error("requested input buffer too large: {}", nextSize);
    return emscripten::val::null();
  }
  if (inputBufferWriteIndex >= MAX_INPUT_BUFFER - nextSize &&
      inputBufferReadIndex > 0) {
    size_t remainSize = inputBufferWriteIndex - inputBufferReadIndex;
    memmove(&inputBuffer[0], &inputBuffer[inputBufferReadIndex], remainSize);
    inputBufferReadIndex = 0;
    inputBufferWriteIndex = remainSize;
  }
  if (inputBufferWriteIndex >= MAX_INPUT_BUFFER - nextSize) {
    // 入力リングバッファが満杯。JS 側へ null を返して投入を待たせるための
    // 正常なバックプレッシャであり(特にローカルファイル再生では常時満杯に
    // なりやすい)、エラーではないので debug レベルで記録する。
    spdlog::debug("input buffer full (backpressure)");
    return emscripten::val::null();
  }
  reservedInputGen = inputBufferGen;
  reservedInputSize = nextSize;
  auto retVal = emscripten::val(emscripten::typed_memory_view<uint8_t>(
      nextSize, &inputBuffer[inputBufferWriteIndex]));
  waitCv.notify_all();
  return retVal;
}

// 読み出し位置を次の TS パケット先頭へ進め、飛ばしたバイト数を返す。
// inputBufferMtx を握って呼ぶこと。
//
// 0x47 (sync_byte) はペイロード中にも普通に現れるので、1 バイトだけで判断すると
// 偽の同期に乗りやすい。188 バイト先も 0x47 である位置を先頭とみなす。
// 188 バイト先がまだ届いていないときは、確かめようがないので 1 バイトで
// 判断する。
static size_t skipToTsSync() {
  const size_t start = inputBufferReadIndex;
  // 添字を使う前に必ず範囲を確認する (読み切った位置で配列外を読まないよう
  // 境界チェックを先に置く)。
  while (inputBufferReadIndex < inputBufferWriteIndex) {
    if (inputBuffer[inputBufferReadIndex] == 0x47 &&
        (inputBufferReadIndex + 188 >= inputBufferWriteIndex ||
         inputBuffer[inputBufferReadIndex + 188] == 0x47)) {
      break;
    }
    inputBufferReadIndex++;
  }
  return inputBufferReadIndex - start;
}

int read_packet(void *opaque, uint8_t *buf, int bufSize) {
  std::unique_lock<std::mutex> lock(inputBufferMtx);

  // TS/TLV の別は待ち終わってから決める。デコードスレッドは再生の合間にも
  // 次の入力を待って read_packet に入っており、その後で JS が setTlvMode()
  // してからデータを流す (起動直後の最初の再生や、2K から BS4K への切替)。
  // 待つ前にモードを決めると、TLV のデータを TS として 0x47 探索に回して
  // 読み捨て、probe も失敗する。失敗したスレッドは作り直しの resetInternal()
  // で入力バッファを空にするので、流し込み済みのデータがすべて失われる。
  //
  // TLV モードでは 1 バイトでも届いていればすぐ返す。ffmpeg 側 (mmttlv
  // デマルチプレクサの resync 処理などで ffio_ensure_seekback を通じて) は
  // 状況によって大きめの bufSize を要求することがある。TS モードと同じく
  // 「bufSize 分たまるまで待つ」と、ネットワークから小分けに届く BS4K の
  // 高ビットレートデータに対してデコーダースレッドが不必要に長くブロックされ、
  // その間供給側だけが溜まり続けてリングバッファを溢れさせてしまう
  // (コマ送り/Buffer overflow の原因)。AVIOContext の read_packet は部分
  // 読み出し (要求より少ないバイト数を返す) が正式に許容されている。
  //
  // TS モードでも終端に達したら bufSize 分たまるのを待たない。待ち続けると
  // 末尾の端数が永遠に処理されない。
  waitCv.wait(lock, [&] {
    if (resetedDecoder || inputEnded) {
      return true;
    }
    const size_t available = inputBufferWriteIndex - inputBufferReadIndex;
    return tlvMode ? available > 0 : available >= static_cast<size_t>(bufSize);
  });
  if (resetedDecoder) {
    spdlog::debug("resetedDecoder detected in read_packet");
    return AVERROR_EXIT;
  }

  if (tlvMode) {
    if (inputBufferWriteIndex <= inputBufferReadIndex) {
      // 終端に達していて、かつ読み切った。
      spdlog::debug("input ended in read_packet (tlv)");
      return AVERROR_EOF;
    }
    // TLV は可変長パケットで 0x47 探索や 188 バイト単位の servicefilter
    // 処理が意味を持たない (むしろデータを破壊する) ため、ffmpeg 側の
    // mmttlv デマルチプレクサに生バイト列をそのまま渡す。
    int copySize = static_cast<int>(std::min<size_t>(
        bufSize, inputBufferWriteIndex - inputBufferReadIndex));
    memcpy(buf, &inputBuffer[inputBufferReadIndex], copySize);
    inputBufferReadIndex += copySize;
    consumedInputBytes += copySize;
    waitCv.notify_all();
    return copySize;
  }

  const size_t readStart = inputBufferReadIndex;
  size_t skippedBytes = skipToTsSync();

  // 前回返しきれなかったパケットがあれば消費する
  int copySize = 0;
  if (servicefilterRemain) {
    copySize = bufSize / 188 * 188;
    if (copySize > servicefilterRemain) {
      copySize = servicefilterRemain;
    }
    const auto &packets = servicefilter.GetPackets();
    memcpy(buf, packets.data() + packets.size() - servicefilterRemain,
           copySize);
    servicefilterRemain -= copySize;
    if (!servicefilterRemain) {
      servicefilter.ClearPackets();
    }
  }

  // servicefilterに1パケット（188バイト）だけ入れたからといって、
  // 出てくるのは1パケットとは限らない。色々追加される可能性がある
  while (!servicefilterRemain &&
         inputBufferReadIndex + 188 <= inputBufferWriteIndex) {
    // 途中で 188 バイト境界がずれた入力 (切れたパケット等) を、次の呼び出し
    // まで誤った位置のまま PID 判定に回さないよう、パケットごとに確かめる。
    skippedBytes += skipToTsSync();
    if (inputBufferReadIndex + 188 > inputBufferWriteIndex) {
      break;
    }
    servicefilter.AddPacket(&inputBuffer[inputBufferReadIndex]);
    inputBufferReadIndex += 188;
    const auto &packets = servicefilter.GetPackets();
    servicefilterRemain = static_cast<int>(packets.size());
    if (servicefilterRemain) {
      int addSize = bufSize / 188 * 188 - copySize;
      if (addSize > servicefilterRemain) {
        addSize = servicefilterRemain;
      }
      memcpy(buf + copySize, packets.data(), addSize);
      copySize += addSize;
      servicefilterRemain -= addSize;
      if (!servicefilterRemain) {
        servicefilter.ClearPackets();
      }
    }
  }

  if (skippedBytes > 0) {
    spdlog::warn("TS sync lost: skipped {} bytes", skippedBytes);
  }
  consumedInputBytes += inputBufferReadIndex - readStart;
  waitCv.notify_all();
  if (copySize == 0) {
    if (inputEnded && inputBufferReadIndex + 188 > inputBufferWriteIndex) {
      // 終端に達していて、もう 1 パケットも取り出せない。
      spdlog::debug("input ended in read_packet (ts)");
      return AVERROR_EOF;
    }
    // servicefilter が何も吐かなかった場合。AVIOContext の read_packet で 0 を
    // 返すと ffmpeg
    // 側が即座に呼び直してビジーループになるため、「今は読めない」 を意味する
    // EAGAIN を返す。
    return AVERROR(EAGAIN);
  }
  return copySize;
}

void setInputEnded() {
  spdlog::info("setInputEnded");
  std::lock_guard<std::mutex> lock(inputBufferMtx);
  inputEnded = true;
  waitCv.notify_all();
}

void commitInputData(size_t nextSize) {
  std::lock_guard<std::mutex> lock(inputBufferMtx);
  if (reservedInputGen != inputBufferGen || nextSize > reservedInputSize ||
      nextSize > MAX_INPUT_BUFFER - inputBufferWriteIndex) {
    spdlog::warn("commitInputData ignored: size={} reserved={} avail={}",
                 nextSize, reservedInputSize,
                 MAX_INPUT_BUFFER - inputBufferWriteIndex);
    reservedInputSize = 0;
    return;
  }
  inputBufferWriteIndex += nextSize;
  reservedInputSize = 0;
  waitCv.notify_all();
  spdlog::debug("commit {} bytes", nextSize);
}

// reset
void resetInternal() {
  {
    std::lock_guard<std::mutex> lock(downloaderThreadMtx);
    spdlog::info("downloaderThread joinable: {}", downloaderThread.joinable());
    if (downloaderThread.joinable()) {
      resetedDownloader = true;
      spdlog::info("join to downloader thread");
      downloaderThread.join();
      spdlog::info("done.");
    }
  }
  {
    std::lock_guard<std::mutex> lock(inputBufferMtx);
    inputEnded = false;
    consumedInputBytes = 0;
    demuxEnded = false;
    // 新しい再生は必ず再生状態から始める。
    paused = false;
    inputBufferReadIndex = 0;
    inputBufferWriteIndex = 0;
    inputBufferGen++;
    reservedInputSize = 0;
    servicefilter.ClearPackets();
    servicefilterRemain = 0;
  }
  {
    std::lock_guard<std::mutex> lock(videoPacketMtx);
    while (!videoPacketQueue.empty()) {
      auto ppacket = videoPacketQueue.front();
      videoPacketQueue.pop_front();
      av_packet_free(&ppacket);
    }
  }
  {
    std::lock_guard<std::mutex> lock(audioPacketMtx);
    while (!audioPacketQueue.empty()) {
      auto ppacket = audioPacketQueue.front();
      audioPacketQueue.pop_front();
      av_packet_free(&ppacket);
    }
  }
  {
    std::lock_guard<std::mutex> lock(videoConvertMtx);
    while (!videoConvertQueue.empty()) {
      auto frame = videoConvertQueue.front();
      videoConvertQueue.pop_front();
      av_frame_free(&frame);
    }
  }
  {
    std::lock_guard<std::mutex> lock(videoAuMtx);
    videoAuQueue.clear();
    videoAuDropUntilKey = false;
  }
  currentAudioPlaybackTime.store(-1.0, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(videoFrameMtx);
    while (!videoFrameQueue.empty()) {
      auto frame = videoFrameQueue.front();
      videoFrameQueue.pop_front();
      av_frame_free(&frame);
    }
  }
  {
    std::lock_guard<std::mutex> lock(audioFrameMtx);
    while (!audioFrameQueue.empty()) {
      auto frame = audioFrameQueue.front();
      audioFrameQueue.pop_front();
      av_frame_free(&frame);
    }
  }
  {
    // 再生切替後に前番組の字幕が排出されないよう、stream を捨てる前に
    // キューも空にする。
    std::lock_guard<std::mutex> lock(captionDataMtx);
    captionDataQueue.clear();
  }
  {
    // 間引き用の直前 TTML も捨てる。JS 側は切替で canvas と直近字幕の
    // キャッシュを消すので、これを持ち越すと「同じ番組に戻ったとき、放送中の
    // TTML が直前と同一内容だと間引かれ、内容が変わるまで字幕が出ない」。
    std::lock_guard<std::mutex> lock(ttmlMtx);
    lastTtmlByStream.clear();
  }
  streamsReady = false;
  currentAudioSampleRate = 0;
  videoStream = nullptr;
  audioStreamList.clear();
  captionStream = nullptr;
  captionIsTtml = false;
  videoFrameFound = false;
  {
    std::lock_guard<std::mutex> lock(videoStreamInfoMtx);
    videoStreamInfoPending = false;
  }
}

// reset() の完了フラグ。JS はこれが立つのを待ってから次の再生データを流す。
// 以前は reset() がメインスレッドから resetInternal() を直接呼び、まだ動いて
// いるデコードスレッドと同じ状態を触っていた (JS 側は「たぶん落ち着くだろう」
// という 500ms の待ちで誤魔化していた)。今は片付けそのものをデコードスレッド
// に任せ、終わったことをこのフラグで知らせる。
std::atomic<uint64_t> resetRequestSeq{0};
std::atomic<uint64_t> resetCompletedSeq{0};

bool isResetCompleted() {
  return resetCompletedSeq.load(std::memory_order_acquire) ==
         resetRequestSeq.load(std::memory_order_acquire);
}

static void resetSwr();

void reset() {
  spdlog::debug("reset()");
  resetRequestSeq.fetch_add(1, std::memory_order_acq_rel);
  resetedDecoder.store(true, std::memory_order_release);
  resetedDownloader = true;
  // AudioWorklet に溜まっている前番組の音声も捨てる。捨てないと、切替直後に
  // バッファ長ぶん (最大数百ms) 前番組の音が鳴ってから新しい音声に変わる。
  // reset() は JS からメインスレッドで呼ばれるのでここで捨ててよい
  // (resetInternal() はデコードスレッド側なので EM_ASM の実行先がちがう)。
  clearAudioSamples();
  // swr 内部バッファに残っている前ストリームのサンプルも破棄する。
  resetSwr();
  // 次の再生はPTSが飛ぶので、再生時刻の積算基準も捨てる (resetInternal() では
  // なくここで触るのは、あちらがデコードスレッド側でこれらがメインスレッドの
  // 変数のため)。
  currentPlaybackPtsTime = -1;
  // 音声クロックの平滑化も基準を捨てる。
  smoothedAudioPlayTime = -1.0;
  // 表示判定のずらし量も、次の再生の最初のフレームで取り直す。
  videoPtsAdjustment = 0;
  lastShownVideoPtsTime = -1;
  secondFieldPending = false;
  audioDiscarded.store(false, std::memory_order_relaxed);
  videoSkipUntilPtsTime.store(-1.0, std::memory_order_relaxed);
  // read_packet で待っているデコードスレッドを起こす。
  std::lock_guard<std::mutex> lock(inputBufferMtx);
  waitCv.notify_all();
}

// 一定時間あたりのログ行数を絞る。受信エラーが続く間はデコーダーが
// パケット・マクロブロックごとに警告を出すので、そのまま流すとコンソールが
// 埋まり、他のログ (映像を捨てた/再開した等) が見つからなくなる。
// 窓 (window) ごとに maxLines 行まで通し、それを超えたぶんは数だけ数えて、
// 次に通すときに suppressed で返す。
class LogRateLimiter {
public:
  LogRateLimiter(int maxLines, std::chrono::milliseconds window)
      : maxLines_(maxLines), window_(window) {}

  bool allow(long &suppressed) {
    std::lock_guard<std::mutex> lock(mtx_);
    auto now = std::chrono::steady_clock::now();
    if (now - windowStart_ >= window_) {
      windowStart_ = now;
      lines_ = 0;
    }
    if (lines_ >= maxLines_) {
      suppressed_++;
      return false;
    }
    lines_++;
    suppressed = suppressed_;
    suppressed_ = 0;
    return true;
  }

private:
  std::mutex mtx_;
  const int maxLines_;
  const std::chrono::milliseconds window_;
  std::chrono::steady_clock::time_point windowStart_{};
  int lines_ = 0;
  long suppressed_ = 0;
};

// 失敗は 1 秒に 1 行まで。映像と音声は別々に数える。
static LogRateLimiter videoSendFailureLog(1, std::chrono::seconds(1));
static LogRateLimiter audioSendFailureLog(1, std::chrono::seconds(1));

static void logSendPacketFailure(LogRateLimiter &limiter, const char *kind,
                                 int ret) {
  long suppressed = 0;
  if (!limiter.allow(suppressed)) {
    return;
  }
  if (suppressed > 0) {
    spdlog::warn("avcodec_send_packet({}) failed: {} {} (+{} more since last "
                 "report)",
                 kind, ret, av_err2str(ret), suppressed);
  } else {
    spdlog::warn("avcodec_send_packet({}) failed: {} {}", kind, ret,
                 av_err2str(ret));
  }
}

void videoDecoderThreadFunc(std::atomic<bool> &terminateFlag) {
  // find decoder
  const AVCodec *videoCodec =
      avcodec_find_decoder(videoStream->codecpar->codec_id);
  if (videoCodec == nullptr) {
    spdlog::error("No supported decoder for Video ...");
    return;
  } else {
    spdlog::debug("Video Decoder created.");
  }

  // Codec Context
  videoCodecContext = avcodec_alloc_context3(videoCodec);
  if (videoCodecContext == nullptr) {
    spdlog::error("avcodec_alloc_context3 for video failed");
    return;
  } else {
    spdlog::debug("avcodec_alloc_context3 for video success.");
  }
  // open codec
  if (avcodec_parameters_to_context(videoCodecContext, videoStream->codecpar) <
      0) {
    spdlog::error("avcodec_parameters_to_context failed");
    avcodec_free_context(&videoCodecContext);
    return;
  }
  // BS4K/8K (HEVC 4K/8K 60p) のソフトウェアデコードはシングルスレッドでは
  // リアルタイムに間に合わず、入力バッファ溢れ・コマ送りの原因になる。
  // フレーム並列デコードを有効化して利用可能な論理コアを使い切る。
  {
    int cores = emscripten_num_logical_cores();
    if (cores < 1) {
      cores = 4;
    }
    // HEVC のフレーム並列デコードはこのコンテンツでは 4 スレッド前後が最適で、
    // それ以上はスレッド間同期のオーバーヘッドでかえって遅くなる (native
    // ベンチで 4 スレッド 102fps に対し 8 スレッド 98fps / 16 スレッド 88fps)。
    // 音声デコード・デマルチプレクス・描画スレッド用の余力も残す。
    int threadCount = std::min(cores, 4);
    if (threadCount < 1) {
      threadCount = 1;
    }
    videoCodecContext->thread_count = threadCount;
    videoCodecContext->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    spdlog::info("video decoder thread_count={} (logical cores={})",
                 threadCount, cores);
  }
  // BS4K (HEVC 4K) のソフトウェアデコードはリアルタイム余裕が薄く、少しの
  // 遅延でフレームバッファが枯渇して映像/音声が途切れる。デコード時間の
  // 2-3割を占めるループフィルター(デブロッキング)を省いて余裕を作る。
  // 画質は多少ブロックノイズが乗るが、リアルタイム再生を優先する。
  // 2K (H.264 の WebCodecs からのフォールバック等) は余裕があるので省かない。
  if ((int64_t)videoCodecContext->width * videoCodecContext->height >
      1920 * 1088) {
    videoCodecContext->skip_loop_filter = AVDISCARD_ALL;
  }
  spdlog::info("video decoder {}x{} skip_loop_filter={}",
               videoCodecContext->width, videoCodecContext->height,
               videoCodecContext->skip_loop_filter == AVDISCARD_ALL);
  if (avcodec_open2(videoCodecContext, videoCodec, nullptr) != 0) {
    spdlog::error("avcodec_open2 failed");
    avcodec_free_context(&videoCodecContext);
    return;
  }
  spdlog::debug("avcodec for video open success.");

  AVFrame *frame = av_frame_alloc();
  if (frame == nullptr) {
    spdlog::error("av_frame_alloc for video failed");
    avcodec_free_context(&videoCodecContext);
    return;
  }

  // 受信エラー後の乱れた映像を見せないための状態。
  //
  // ffmpeg は壊れたデータもエラー補完してフレームを出し続けるので、そのまま
  // 描画すると壊れた参照を引き継いだ絵が次の I ピクチャまで流れる。受信が
  // 乱れている間はそれが延々続く。WebCodecs 経路 (BS4K) はデコードエラーで
  // 作り直して次のキーフレームから再開するので、こちらも同じく壊れたと
  // 分かったら次のきれいなキーフレームまで捨てる (その間は直前の絵のまま)。
  //
  // 壊れた合図は 2 つ。パケット側は mpegts が CC 不連続・TEI で付ける
  // AV_PKT_FLAG_CORRUPT、フレーム側はエラー補完が働いた decode_error_flags。
  bool waitVideoKey = false;
  // 最後に壊れていたパケットの PTS。これ以前のキーフレームは壊れたパケット
  // から作られた可能性があるので受け付けない。
  int64_t lastCorruptPts = AV_NOPTS_VALUE;
  int droppedUntilKey = 0;
  // キーフレーム判定がストリームと合わない (H.264 の非 IDR 運用など) 場合に
  // 映像が止まったままにならないよう、捨てる枚数に上限を設ける。
  const int MAX_DROP_UNTIL_KEY = 180;

  while (!terminateFlag) {
    // パイプラインが詰まったら、ここ(映像デコーダー)だけを一時停止する。
    // デマルチプレクスを止めると音声パケット供給まで止まりデッドロックする
    // ため、抑制は映像側に閉じ込める。下流(変換待ちキュー)が溜まっていたら
    // 減るまで待つ。
    while (!terminateFlag) {
      size_t cq;
      {
        std::lock_guard<std::mutex> lock(videoConvertMtx);
        cq = videoConvertQueue.size();
      }
      if (cq <= 8) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    if (terminateFlag) {
      break;
    }

    AVPacket *ppacket;
    {
      std::unique_lock<std::mutex> lock(videoPacketMtx);
      videoPacketCv.wait(
          lock, [&] { return !videoPacketQueue.empty() || terminateFlag; });
      if (terminateFlag) {
        break;
      }
      ppacket = videoPacketQueue.front();
      videoPacketQueue.pop_front();
    }
    AVPacket &packet = *ppacket;

    if (packet.flags & AV_PKT_FLAG_CORRUPT) {
      if (!waitVideoKey) {
        spdlog::warn("corrupt video packet (pts:{}): drop frames until the "
                     "next key frame",
                     packet.pts);
      }
      waitVideoKey = true;
      // パーサがまとめたパケットは PTS が DTS より前を指すことがある。
      // 壊れた範囲を取りこぼさないよう大きい方を取る。
      int64_t corruptTs = packet.pts;
      if (packet.dts != AV_NOPTS_VALUE &&
          (corruptTs == AV_NOPTS_VALUE || packet.dts > corruptTs)) {
        corruptTs = packet.dts;
      }
      if (corruptTs != AV_NOPTS_VALUE) {
        lastCorruptPts = corruptTs;
      }
    }

    int ret = avcodec_send_packet(videoCodecContext, &packet);
    if (ret != 0) {
      logSendPacketFailure(videoSendFailureLog, "video", ret);
    }
    while (avcodec_receive_frame(videoCodecContext, frame) == 0) {
      // spdlog::debug() は関数呼び出しなので、ログレベルに関わらず引数が必ず
      // 評価される。frame->buf[n] は平面数の少ないピクセルフォーマットでは
      // nullptr になり得るため、ダンプ全体をレベル判定で囲う (毎フレームの
      // av_image_get_buffer_size 呼び出しも省ける)。
      if (spdlog::should_log(spdlog::level::debug)) {
        const AVPixFmtDescriptor *desc =
            av_pix_fmt_desc_get((AVPixelFormat)(frame->format));
        int bufferSize = av_image_get_buffer_size(
            (AVPixelFormat)frame->format, frame->width, frame->height, 1);
        spdlog::debug("VideoFrame: {}x{}x{} pixfmt:{} key:{} interlace:{} "
                      "tff:{} codecContext->field_order:?? pts:{} "
                      "stream.timebase:{} bufferSize:{}",
                      frame->width, frame->height, frame->ch_layout.nb_channels,
                      frame->format, frame->flags & AV_FRAME_FLAG_KEY,
                      frame->flags & AV_FRAME_FLAG_INTERLACED,
                      frame->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST, frame->pts,
                      av_q2d(videoStream->time_base), bufferSize);
        if (desc == nullptr) {
          spdlog::debug("desc is NULL");
        } else {
          spdlog::debug(
              "desc name:{} nb_components:{} comp[0].plane:{} .offet:{} "
              "comp[1].plane:{} .offset:{} comp[2].plane:{} .offset:{}",
              desc->name, desc->nb_components, desc->comp[0].plane,
              desc->comp[0].offset, desc->comp[1].plane, desc->comp[1].offset,
              desc->comp[2].plane, desc->comp[2].offset);
        }
        spdlog::debug(
            "buf[0]size:{} buf[1].size:{} buf[2].size:{} buffer_size:{}",
            frameBufSize(frame, 0), frameBufSize(frame, 1),
            frameBufSize(frame, 2), bufferSize);
      }
      frame->time_base.den = videoStream->time_base.den;
      frame->time_base.num = videoStream->time_base.num;

      // time_base が 0/0 な不正フレームはここで捨てる。以前は下流 (メイン
      // ループ) がキューを覗くたびにふるいに掛けていたが、時刻が計算できない
      // フレームはそもそもキューに入れないほうが素直。
      if (frame->time_base.den == 0 || frame->time_base.num == 0) {
        continue;
      }

      const bool frameCorrupt = frame->decode_error_flags != 0 ||
                                (frame->flags & AV_FRAME_FLAG_CORRUPT) != 0;
      if (frameCorrupt && !waitVideoKey) {
        spdlog::warn("corrupt video frame (pts:{} decode_error_flags:{}): "
                     "drop frames until the next key frame",
                     frame->pts, frame->decode_error_flags);
        waitVideoKey = true;
      }
      if (waitVideoKey) {
        const bool cleanKey =
            !frameCorrupt && (frame->flags & AV_FRAME_FLAG_KEY) != 0 &&
            (lastCorruptPts == AV_NOPTS_VALUE || frame->pts == AV_NOPTS_VALUE ||
             frame->pts > lastCorruptPts);
        if (cleanKey || droppedUntilKey >= MAX_DROP_UNTIL_KEY) {
          if (cleanKey) {
            spdlog::info("video resumed at key frame (pts:{}) after dropping "
                         "{} frames",
                         frame->pts, droppedUntilKey);
          } else {
            spdlog::warn("no clean key frame after dropping {} frames: "
                         "resume anyway",
                         droppedUntilKey);
          }
          waitVideoKey = false;
          lastCorruptPts = AV_NOPTS_VALUE;
          droppedUntilKey = 0;
        } else {
          droppedUntilKey++;
          continue;
        }
      }

      // 変換 (10bit→8bit) は専用スレッドに任せ、ここでは生フレームの参照を
      // 中間キューへ渡すだけ。これでデコードスレッドは変換に時間を取られず
      // フル速度でデコードでき、変換 (4K swscale) は別スレッドで並列に進む。
      AVFrame *cloneFrame = av_frame_clone(frame);
      if (cloneFrame != nullptr) {
        std::lock_guard<std::mutex> lock(videoConvertMtx);
        videoConvertQueue.push_back(cloneFrame);
        videoConvertCv.notify_all();
      }
    }
    av_packet_free(&ppacket);
  }

  av_frame_free(&frame);
  spdlog::debug("freeing videoCodecContext");
  avcodec_free_context(&videoCodecContext);
}

// 描画待ちキュー (videoFrameQueue) の上限。これを超えたら変換を抑制する。
const size_t MAX_VIDEO_FRAME_QUEUE_SIZE = 16;

// 表示されないまま溜まったフレームを捨てる。videoFrameMtx を握って呼ぶこと。
//
// キューが上限に達しているのに中身が全部再生時刻を過ぎている = メインループが
// フレームを引き取っていない。タブが非表示の間は fps 指定のメインループが
// setTimeout で回るためブラウザに約 1Hz まで絞られる (音声は AudioWorklet 側で
// 実時間のまま進む) ので、ここが数百フレームぶん詰まる。
//
// 捨てずに待つと、パイプラインの前進がメインループ任せになる (変換が止まり、
// 映像デコードが止まり、最後はデマルチプレクスが映像パケットの上限で止まる)。
// どうせ表示されないフレームなので、先頭 1 枚だけ残して捨てる。残すのが最新の
// 1 枚ではなく先頭なのは、メインループが先頭の参照をロック外で持っているため。
// 残した 1 枚も表示時刻を過ぎているので、メインループ側の間引きですぐ消える。
static int dropUndisplayedVideoFrames(double playTime) {
  if (playTime < 0 || videoFrameQueue.size() < MAX_VIDEO_FRAME_QUEUE_SIZE) {
    return 0;
  }
  for (const AVFrame *frame : videoFrameQueue) {
    if (frame->pts == AV_NOPTS_VALUE ||
        frame->pts * av_q2d(frame->time_base) >= playTime) {
      // まだ表示時刻前のフレームがある = メインループは追いついている
      return 0;
    }
  }
  int dropped = 0;
  while (videoFrameQueue.size() > 1) {
    AVFrame *frame = videoFrameQueue.back();
    videoFrameQueue.pop_back();
    av_frame_free(&frame);
    dropped++;
  }
  return dropped;
}

// テレシネ(2-3プルダウン)の周期を推定し、結果をフレームのメタデータに残す。
// 変換スレッドから、表示順に並んだ yuv420p のフレームに対して呼ぶこと。
//
// vf_idet 相当のことを目的に絞って自前でやる。上下フィールドそれぞれについて
// 前フレームとの差分絶対値和を取り、「片方のフィールドだけがほぼ変化していない」
// = フィールドの繰り返しがあった、とみなして 5 フレーム周期のどこで起きたかを
// 数える。判定の重みは変化の大きさ(静止画では当てにならないので)に応じる。
static void detectTelecine(AVFrame *frame, AVFrame *&prevFrame,
                           double (&telecineDetectCounts)[5], int &frameCount) {
  if (prevFrame && frame->width == prevFrame->width &&
      frame->height == prevFrame->height) {
    int64_t topDiff = 0;
    int64_t bottomDiff = 0;
    for (int i = 0; i < 3; i++) {
      // 周期の推測が目的なので、フレームごとに半分の行だけ見て済ませる
      int odd = frameCount % 2;
      int w = frame->width / (i ? 2 : 1);
      int h = frame->height / (i ? 2 : 1) / (2 - odd);
      for (int y = h / 2 * odd; y < h; y++) {
        const uint8_t *prev = prevFrame->data[i] + y * prevFrame->linesize[i];
        const uint8_t *cur = frame->data[i] + y * frame->linesize[i];
        int sad = 0;
        for (int x = 0; x < w; x++) {
          sad += std::abs((int)cur[x] - (int)prev[x]);
        }
        (y % 2 ? bottomDiff : topDiff) += sad;
      }
    }

    // 前後フレームが最も変化したときに概ね 1 になるような値
    double reliability = std::max(topDiff, bottomDiff) /
                         (0.5 * 0.5 * 1.5 * 255 * frame->width * frame->height);
    // じゅうぶん変化していると判断するしきい値を定めてこれを信頼度とする
    reliability = std::min(reliability, 0.01) * 100;
    if (bottomDiff > 3 * topDiff) {
      // repeated-top
      telecineDetectCounts[frameCount % 5] += reliability;
    } else if (topDiff > 3 * bottomDiff) {
      // repeated-bottom
      telecineDetectCounts[(frameCount + 3) % 5] += reliability;
    }
    for (int i = 0; i < 5; i++) {
      // 信頼度に応じて半減期を∞～30フレームとする。2^(-1/30)≒0.977
      telecineDetectCounts[i] *= 1 - (1 - 0.977) * reliability;
    }

    // テレシネの周期を記録する
    int cycleAdjust = 0;
    for (int i = 0; i < 5; i++) {
      if (telecineDetectCounts[i] > telecineDetectCounts[cycleAdjust]) {
        cycleAdjust = i;
      }
    }
    av_dict_set_int(&frame->metadata, "ts-live.frame_cycle",
                    (frameCount + 5 - cycleAdjust) % 5, 0);

    // テレシネっぽいかどうか記録する。
    // 安定のために前回の判定によってしきい値を変える
    if (telecineDetectCounts[cycleAdjust] >
        (av_dict_get(prevFrame->metadata, "ts-live.is_telecine", nullptr, 0)
             ? 1
             : 4)) {
      av_dict_set(&frame->metadata, "ts-live.is_telecine", "1", 0);
    }
    frameCount = (frameCount + 1) % 10;
  }

  av_frame_free(&prevFrame);
  prevFrame = av_frame_clone(frame);
}

// 10bit→8bit 変換専用スレッド。videoConvertQueue から生フレームを取り出し、
// 必要なら 8bit yuv420p に変換して videoFrameQueue へ送る。デコード・描画と
// 並列に動くことで、各段が単独で実時間を維持できる。
void videoConvertThreadFunc(std::atomic<bool> &terminateFlag) {
  // swscale の状態はこのスレッドだけが持つ。以前はグローバルに置いていたため、
  // 変換中に別スレッド(reset())が sws_freeContext して解放済みポインタを
  // 使う可能性があった。
  SwsContext *swsContext = nullptr;
  AVPixelFormat swsSrcFormat = AV_PIX_FMT_NONE;
  int swsWidth = 0, swsHeight = 0;

  // テレシネ検出用。デコードスレッドではなくここでやるのは、10bit 素材が
  // yuv420p に揃うのが変換後だから。
  AVFrame *telecinePrevFrame = nullptr;
  // 5 フレーム周期のどこに repeated-top があるか (idet と同じく半減期を使う)
  double telecineDetectCounts[5] = {};
  // 👆を参照するためのカウンタ
  int telecineFrameCount = 0;

  while (!terminateFlag) {
    // 下流 (描画待ちの videoFrameQueue) が溜まっていたら抑制する。
    while (!terminateFlag) {
      size_t vq;
      int dropped;
      {
        std::lock_guard<std::mutex> lock(videoFrameMtx);
        dropped = dropUndisplayedVideoFrames(
            currentAudioPlaybackTime.load(std::memory_order_relaxed));
        vq = videoFrameQueue.size();
      }
      if (dropped > 0) {
        spdlog::debug("dropped {} undisplayed video frames", dropped);
      }
      if (vq <= MAX_VIDEO_FRAME_QUEUE_SIZE) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    if (terminateFlag) {
      break;
    }

    AVFrame *raw = nullptr;
    {
      std::unique_lock<std::mutex> lock(videoConvertMtx);
      videoConvertCv.wait(
          lock, [&] { return !videoConvertQueue.empty() || terminateFlag; });
      if (terminateFlag) {
        break;
      }
      raw = videoConvertQueue.front();
      videoConvertQueue.pop_front();
    }

    AVFrame *outFrame = nullptr;
    if ((AVPixelFormat)raw->format != AV_PIX_FMT_YUV420P) {
      if (swsContext == nullptr || swsSrcFormat != (AVPixelFormat)raw->format ||
          swsWidth != raw->width || swsHeight != raw->height) {
        if (swsContext != nullptr) {
          sws_freeContext(swsContext);
        }
        swsContext =
            sws_getContext(raw->width, raw->height, (AVPixelFormat)raw->format,
                           raw->width, raw->height, AV_PIX_FMT_YUV420P,
                           SWS_POINT, nullptr, nullptr, nullptr);
        swsSrcFormat = (AVPixelFormat)raw->format;
        swsWidth = raw->width;
        swsHeight = raw->height;
      }
      if (swsContext != nullptr) {
        outFrame = av_frame_alloc();
        if (outFrame == nullptr) {
          spdlog::error("av_frame_alloc for conversion failed");
        } else {
          outFrame->format = AV_PIX_FMT_YUV420P;
          outFrame->width = raw->width;
          outFrame->height = raw->height;
          if (av_frame_get_buffer(outFrame, 0) < 0) {
            spdlog::error("av_frame_get_buffer for conversion failed");
            av_frame_free(&outFrame);
          } else {
            av_frame_copy_props(outFrame, raw);
            // 下流は time_base が有効である前提で PTS を時刻に直す。
            // av_frame_copy_props 頼みにせず明示的に移す。
            outFrame->time_base = raw->time_base;
            sws_scale(swsContext, raw->data, raw->linesize, 0, raw->height,
                      outFrame->data, outFrame->linesize);
          }
        }
      }
      if (outFrame == nullptr) {
        av_frame_free(&raw);
        continue;
      }
    } else {
      outFrame = av_frame_clone(raw);
    }
    av_frame_free(&raw);
    if (outFrame == nullptr) {
      continue;
    }

    if (detelecineMode.load(std::memory_order_relaxed) != DETELECINE_NEVER &&
        (AVPixelFormat)outFrame->format == AV_PIX_FMT_YUV420P) {
      detectTelecine(outFrame, telecinePrevFrame, telecineDetectCounts,
                     telecineFrameCount);
    } else if (telecinePrevFrame != nullptr) {
      av_frame_free(&telecinePrevFrame);
    }

    // 音声を捨てて時刻が飛んだ直後ぶん。デコードは参照のために続ける必要が
    // あるが、表示はしない (テレシネ検出の後で捨てるのは prev/cur の並びを
    // 崩さないため)。
    double skipUntil = videoSkipUntilPtsTime.load(std::memory_order_relaxed);
    if (skipUntil >= 0 && outFrame->pts != AV_NOPTS_VALUE) {
      double ptsTime = outFrame->pts * av_q2d(outFrame->time_base);
      // 10 秒以上離れているのは追いかけ遅れではなく PTS の不連続なので、
      // 目印を捨てる (さもないと二度と表示できなくなる)。
      if (ptsTime < skipUntil && ptsTime > skipUntil - 10.0) {
        av_frame_free(&outFrame);
        continue;
      }
      videoSkipUntilPtsTime.store(-1.0, std::memory_order_relaxed);
    }

    {
      std::lock_guard<std::mutex> lock(videoFrameMtx);
      videoFrameFound = true;
      videoFrameQueue.push_back(outFrame);
    }
  }

  av_frame_free(&telecinePrevFrame);

  if (swsContext != nullptr) {
    sws_freeContext(swsContext);
  }
}

// 音声を伸縮するフィルタグラフを作る。出力は常に 48000Hz/fltp/stereo。
// 失敗したら nullptr (呼び出し側は素通しに戻す)。
static AVFilterGraph *
allocAudioFilterGraph(double tempo, int sampleRate, AVSampleFormat format,
                      const AVChannelLayout &chLayout,
                      AVFilterContext *&abufferContext,
                      AVFilterContext *&abuffersinkContext) {
  const AVFilter *abuffer = avfilter_get_by_name("abuffer");
  const AVFilter *abuffersink = avfilter_get_by_name("abuffersink");
  const AVFilter *aformat = avfilter_get_by_name("aformat");
  const AVFilter *atempo = avfilter_get_by_name("atempo");
  if (!abuffer || !abuffersink || !aformat || !atempo) {
    spdlog::error("audio filter not found");
    return nullptr;
  }
  AVFilterGraph *graph = avfilter_graph_alloc();
  if (!graph) {
    return nullptr;
  }

  AVFilterContext *aformatContext;
  AVBPrint desc;
  av_bprint_init(&desc, 0, AV_BPRINT_SIZE_UNLIMITED);
  if (av_channel_layout_describe_bprint(&chLayout, &desc) < 0) {
    av_bprint_finalize(&desc, nullptr);
  } else {
    const char *fmtName = av_get_sample_fmt_name(format);
    if (!fmtName) {
      av_bprint_finalize(&desc, nullptr);
      avfilter_graph_free(&graph);
      return nullptr;
    }
    std::string args =
        fmt::format("sample_rate={}:sample_fmt={}:channel_layout={}",
                    sampleRate, fmtName, desc.str);
    av_bprint_finalize(&desc, nullptr);
    if (avfilter_graph_create_filter(&abufferContext, abuffer, "af_in",
                                     args.c_str(), nullptr, graph) >= 0 &&
        avfilter_graph_create_filter(&abuffersinkContext, abuffersink, "af_out",
                                     nullptr, nullptr, graph) >= 0 &&
        avfilter_graph_create_filter(
            &aformatContext, aformat, "af_format",
            "sample_rates=48000:sample_fmts=fltp:channel_layouts=stereo",
            nullptr, graph) >= 0) {
      AVFilterContext *atempoContext;
      if (avfilter_graph_create_filter(&atempoContext, atempo, "af_tempo",
                                       fmt::format("{}", tempo).c_str(),
                                       nullptr, graph) >= 0 &&
          avfilter_link(abufferContext, 0, atempoContext, 0) >= 0 &&
          avfilter_link(atempoContext, 0, aformatContext, 0) >= 0 &&
          avfilter_link(aformatContext, 0, abuffersinkContext, 0) >= 0 &&
          avfilter_graph_config(graph, nullptr) >= 0) {
        return graph;
      }
    }
  }
  avfilter_graph_free(&graph);
  return nullptr;
}

// 指定した音声ストリーム用にデコーダを開き直す。主/副の切替時に呼ぶ。
static bool openAudioDecoder(AVStream *stream) {
  if (audioCodecContext != nullptr) {
    avcodec_free_context(&audioCodecContext);
  }
  const AVCodec *audioCodec = avcodec_find_decoder(stream->codecpar->codec_id);
  if (audioCodec == nullptr) {
    spdlog::error("No supported decoder for Audio ...");
    return false;
  }
  audioCodecContext = avcodec_alloc_context3(audioCodec);
  if (audioCodecContext == nullptr) {
    spdlog::error("avcodec_alloc_context3 for audio failed");
    return false;
  }
  if (avcodec_parameters_to_context(audioCodecContext, stream->codecpar) < 0) {
    spdlog::error("avcodec_parameters_to_context failed");
    avcodec_free_context(&audioCodecContext);
    return false;
  }
  if (avcodec_open2(audioCodecContext, audioCodec, nullptr) != 0) {
    spdlog::error("avcodec_open2 failed");
    avcodec_free_context(&audioCodecContext);
    return false;
  }
  currentAudioSampleRate.store(stream->codecpar->sample_rate,
                               std::memory_order_relaxed);
  spdlog::info("audio decoder opened for stream index:{} codec:{} ch:{} "
               "sample_rate:{}",
               stream->index, avcodec_get_name(stream->codecpar->codec_id),
               stream->codecpar->ch_layout.nb_channels,
               stream->codecpar->sample_rate);
  return true;
}

void audioDecoderThreadFunc(std::atomic<bool> &terminateFlag) {
  int openedIndex = selectedAudioStreamIndex.load(std::memory_order_relaxed);
  AVStream *openedStream = selectedAudioStream();
  if (!openAudioDecoder(openedStream)) {
    return;
  }

  AVFrame *frame = av_frame_alloc();
  if (frame == nullptr) {
    spdlog::error("av_frame_alloc for audio failed");
    avcodec_free_context(&audioCodecContext);
    return;
  }

  // 等速のときはフィルタを通さず、今までどおりそのままキューへ積む。
  // 倍速のときだけ atempo のグラフを通し、48000Hz/fltp/stereo に揃えて積む
  // (メインループはそのまま AudioWorklet へ流せる)。
  double graphTempo = 1.0;
  int graphSampleRate = 0;
  int graphFormat = -1;
  AVChannelLayout graphChLayout = {};
  AVFilterGraph *filterGraph = nullptr;
  AVFilterContext *abufferContext = nullptr;
  AVFilterContext *abuffersinkContext = nullptr;
  AVFrame *filtFrame = av_frame_alloc();
  if (filtFrame == nullptr) {
    spdlog::error("av_frame_alloc for filtFrame failed");
    av_frame_free(&frame);
    avcodec_free_context(&audioCodecContext);
    return;
  }

  while (!terminateFlag) {
    // 主/副が切り替わったらそのストリーム用にデコーダを開き直す。積んである
    // 旧ストリームのパケットは別コンテキスト向けなので捨てる。
    int wantIndex = selectedAudioStreamIndex.load(std::memory_order_relaxed);
    if (wantIndex != openedIndex) {
      {
        std::lock_guard<std::mutex> lock(audioPacketMtx);
        while (!audioPacketQueue.empty()) {
          auto stale = audioPacketQueue.front();
          audioPacketQueue.pop_front();
          av_packet_free(&stale);
        }
      }
      openedIndex = wantIndex;
      openedStream = selectedAudioStream();
      if (!openAudioDecoder(openedStream)) {
        break;
      }
    }

    AVPacket *ppacket;
    {
      std::unique_lock<std::mutex> lock(audioPacketMtx);
      audioPacketCv.wait(
          lock, [&] { return !audioPacketQueue.empty() || terminateFlag; });
      if (terminateFlag) {
        break;
      }
      ppacket = audioPacketQueue.front();
      audioPacketQueue.pop_front();
    }
    // 待機中に主/副切替が起きた場合は旧デコーダへ新ストリームのパケットを
    // 投入せず、デコーダを開き直してから処理する。
    int currentWantIndex =
        selectedAudioStreamIndex.load(std::memory_order_relaxed);
    if (currentWantIndex != openedIndex) {
      openedIndex = currentWantIndex;
      openedStream = selectedAudioStream();
      if (!openAudioDecoder(openedStream)) {
        av_packet_free(&ppacket);
        break;
      }
    }
    if (ppacket->stream_index != openedStream->index) {
      av_packet_free(&ppacket);
      continue;
    }
    AVPacket &packet = *ppacket;

    int ret = avcodec_send_packet(audioCodecContext, &packet);
    if (ret != 0) {
      logSendPacketFailure(audioSendFailureLog, "audio", ret);
    }
    while (avcodec_receive_frame(audioCodecContext, frame) == 0) {
      // buf[1] はモノラル(=1プレーン)やパック形式では nullptr。引数は常に
      // 評価されるので frameBufSize() 経由で参照する。
      spdlog::debug("AudioFrame: format:{} pts:{} frame timebase:{} stream "
                    "timebase:{} buf[0].size:{} buf[1].size:{} nb_samples:{} "
                    "ch:{}",
                    frame->format, frame->pts, av_q2d(frame->time_base),
                    av_q2d(openedStream->time_base), frameBufSize(frame, 0),
                    frameBufSize(frame, 1), frame->nb_samples,
                    frame->ch_layout.nb_channels);
      if (frame->pts == AV_NOPTS_VALUE) {
        frame->pts = frame->best_effort_timestamp;
      }
      frame->time_base = openedStream->time_base;
      // 映像と同じ理由で、時刻が計算できないフレームは積まない。
      if (frame->time_base.den == 0 || frame->time_base.num == 0) {
        continue;
      }
      // 通常は最初の映像フレームが出るまで音声を積まない(起動時 A/V 同期)。
      // WebCodecs モードは映像を JS 側でデコードするため videoFrameFound が
      // 立たない。この場合は音声がクロックの基準になるので、映像を待たずに
      // 積む。
      if (videoFrameFound || webCodecsMode) {
        // 速度が変わったか、音声の形式が変わったらグラフを作り直す
        // (主/副の切替でも形式は変わり得る)。
        double tempo = targetAudioTempo.load(std::memory_order_relaxed);
        double appliedTempo = tempo * audioTempoDivisor(tempo);
        if (graphTempo != tempo || graphSampleRate != frame->sample_rate ||
            graphFormat != frame->format ||
            av_channel_layout_compare(&graphChLayout, &frame->ch_layout) != 0) {
          graphTempo = tempo;
          graphSampleRate = frame->sample_rate;
          graphFormat = frame->format;
          av_channel_layout_copy(&graphChLayout, &frame->ch_layout);
          avfilter_graph_free(&filterGraph);
          if (appliedTempo != 1.0) {
            filterGraph = allocAudioFilterGraph(
                appliedTempo, graphSampleRate, (AVSampleFormat)graphFormat,
                graphChLayout, abufferContext, abuffersinkContext);
            if (filterGraph == nullptr) {
              spdlog::error("allocAudioFilterGraph({}) failed", appliedTempo);
            }
          }
          // appliedTempo が 1.0 になる倍率 (0.25 など) では atempo が要らない。
          // グラフを作れなかったときだけ等速に戻す (でないと時計がずれる)。
          const bool tempoOk = appliedTempo == 1.0 || filterGraph != nullptr;
          currentAudioTempo.store(tempoOk ? tempo : 1.0,
                                  std::memory_order_relaxed);
          // フィルタを通すと 48000Hz になる。音声クロックの計算に使う。
          currentAudioSampleRate.store(filterGraph != nullptr ? 48000
                                                              : graphSampleRate,
                                       std::memory_order_relaxed);
        }

        if (filterGraph != nullptr) {
          // PTS はそのままで、サンプル数だけを増減させる。
          int64_t pts = frame->pts;
          int filtRet = av_buffersrc_add_frame(abufferContext, frame);
          if (filtRet < 0) {
            spdlog::error("av_buffersrc_add_frame(audio) failed: {} {}",
                          filtRet, av_err2str(filtRet));
          } else {
            while (av_buffersink_get_frame(abuffersinkContext, filtFrame) >=
                   0) {
              filtFrame->pts = pts;
              filtFrame->time_base = openedStream->time_base;
              AVFrame *cloneFrame = av_frame_clone(filtFrame);
              av_frame_unref(filtFrame);
              if (cloneFrame != nullptr) {
                std::lock_guard<std::mutex> lock(audioFrameMtx);
                audioFrameQueue.push_back(cloneFrame);
              }
            }
          }
        } else {
          AVFrame *cloneFrame = av_frame_clone(frame);
          if (cloneFrame != nullptr) {
            std::lock_guard<std::mutex> lock(audioFrameMtx);
            audioFrameQueue.push_back(cloneFrame);
          }
        }
      }
    }
    av_packet_free(&ppacket);
  }
  av_frame_free(&frame);
  av_frame_free(&filtFrame);
  avfilter_graph_free(&filterGraph);
  av_channel_layout_uninit(&graphChLayout);
  currentAudioTempo.store(1.0, std::memory_order_relaxed);
  spdlog::debug("freeing audioCodecContext");
  if (audioCodecContext != nullptr) {
    avcodec_free_context(&audioCodecContext);
  }
}

// 4K/8K の字幕アセットの subtitle_tag(FFmpeg のパッチがメタデータ
// arib_subtitle_tag に出す)。無ければ -1。
static int ttmlSubtitleTag(const AVStream *stream) {
  if (stream->codecpar->codec_id != AV_CODEC_ID_TTML) {
    return -1;
  }
  const AVDictionaryEntry *e =
      av_dict_get(stream->metadata, "arib_subtitle_tag", nullptr, 0);
  return e ? atoi(e->value) : -1;
}

static bool isDefaultSubtitleTag(int tag) {
  // 既定の字幕本文(0x30)と文字スーパー(0x38)。
  return tag == 0x30 || tag == 0x38;
}

// 既定以外の字幕アセットを捨てるか。同じ字幕を別の画面サイズで別アセット
// (0x31 など)にも送る放送があり、両方描くと同じ字幕が重なる。2K で
// tsreadex が 0x30/0x38 だけを選ぶのと同じにする。ただし既定のアセットが
// 無い放送では字幕が消えないよう、既定のアセットがあるときだけ捨てる。
static bool isAlternateTtmlStream(const AVFormatContext *formatContext,
                                  const AVStream *stream) {
  int tag = ttmlSubtitleTag(stream);
  if (tag < 0 || isDefaultSubtitleTag(tag)) {
    return false;
  }
  for (unsigned int i = 0; i < formatContext->nb_streams; i++) {
    if (isDefaultSubtitleTag(ttmlSubtitleTag(formatContext->streams[i]))) {
      return true;
    }
  }
  return false;
}

// decoder
void decoderThreadFunc(uint64_t resetSeq) {
  spdlog::info("Decoder Thread started.");
  // 前回の再生の後片付け。reset() を呼んだ JS はこれが終わるのを待っている。
  resetInternal();
  resetCompletedSeq.store(resetSeq, std::memory_order_release);
  AVFormatContext *formatContext = nullptr;
  AVIOContext *avioContext = nullptr;
  uint8_t *ibuf = nullptr;
  size_t ibufSize = 64 * 1024;

  // probe 失敗などの途中終了でも ffmpeg のコンテキストを取りこぼさない。
  // decoderThreadFunc() は initDecoder() のループから繰り返し呼ばれるので、
  // 1 回あたりの取りこぼしがそのまま累積する。
  auto releaseContexts = [&]() {
    if (formatContext != nullptr) {
      avformat_close_input(&formatContext);
    }
    if (avioContext != nullptr) {
      // ffmpeg がバッファを付け替えている場合があるので avioContext が今
      // 持っているものを解放する (元の ibuf ではなく)。
      av_freep(&avioContext->buffer);
      avio_context_free(&avioContext);
    }
  };

  // probe phase
  {
    // probe
    if (ibuf == nullptr) {
      ibuf = static_cast<uint8_t *>(av_malloc(ibufSize));
      if (ibuf == nullptr) {
        spdlog::error("av_malloc for probe buffer failed");
        return;
      }
    }
    if (avioContext == nullptr) {
      avioContext = avio_alloc_context(ibuf, ibufSize, 0, 0, &read_packet,
                                       nullptr, nullptr);
      if (avioContext == nullptr) {
        spdlog::error("avio_alloc_context failed");
        av_free(ibuf);
        return;
      }
    }
    if (formatContext == nullptr) {
      formatContext = avformat_alloc_context();
      if (formatContext == nullptr) {
        spdlog::error("avformat_alloc_context failed");
        releaseContexts();
        return;
      }
      formatContext->pb = avioContext;
      spdlog::debug("calling avformat_open_input");

      if (avformat_open_input(&formatContext, nullptr, nullptr, nullptr) != 0) {
        spdlog::error("avformat_open_input error");
        releaseContexts();
        return;
      }
      spdlog::debug("open success");
      formatContext->probesize = PROBE_SIZE;
    }

    if (avformat_find_stream_info(formatContext, nullptr) < 0) {
      spdlog::error("avformat_find_stream_info error");
      releaseContexts();
      return;
    }
    spdlog::debug("avformat_find_stream_info success");
    spdlog::debug("nb_streams:{}", formatContext->nb_streams);

    // find video/audio/caption stream
    for (int i = 0; i < (int)formatContext->nb_streams; ++i) {
      spdlog::debug(
          "stream[{}]: tag:{:x} codecName:{} video_delay:{} "
          "dim:{}x{}",
          i, formatContext->streams[i]->codecpar->codec_tag,
          avcodec_get_name(formatContext->streams[i]->codecpar->codec_id),
          formatContext->streams[i]->codecpar->video_delay,
          formatContext->streams[i]->codecpar->width,
          formatContext->streams[i]->codecpar->height);

      if (formatContext->streams[i]->codecpar->codec_type ==
              AVMEDIA_TYPE_VIDEO &&
          videoStream == nullptr) {
        videoStream = formatContext->streams[i];
      }
      if (formatContext->streams[i]->codecpar->codec_type ==
          AVMEDIA_TYPE_AUDIO) {
        audioStreamList.push_back(formatContext->streams[i]);
      }
      if (formatContext->streams[i]->codecpar->codec_type ==
              AVMEDIA_TYPE_SUBTITLE &&
          (formatContext->streams[i]->codecpar->codec_id ==
               AV_CODEC_ID_ARIB_CAPTION ||
           formatContext->streams[i]->codecpar->codec_id == AV_CODEC_ID_TTML) &&
          captionStream == nullptr) {
        captionStream = formatContext->streams[i];
        captionIsTtml =
            formatContext->streams[i]->codecpar->codec_id == AV_CODEC_ID_TTML;
      }
    }
    if (videoStream == nullptr) {
      spdlog::error("No video stream ...");
      releaseContexts();
      return;
    }
    if (audioStreamList.empty()) {
      spdlog::error("No audio stream ...");
      releaseContexts();
      return;
    }
    spdlog::info("Found video stream index:{} codec:{} dim:{}x{} "
                 "colorspace:{} colorrange:{} delay:{}",
                 videoStream->index,
                 avcodec_get_name(videoStream->codecpar->codec_id),
                 videoStream->codecpar->width, videoStream->codecpar->height,
                 av_color_space_name(videoStream->codecpar->color_space),
                 av_color_range_name(videoStream->codecpar->color_range),
                 videoStream->codecpar->video_delay);
    for (auto &&audioStream : audioStreamList) {
      spdlog::info("Found audio stream index:{} codecID:{} channels:{} "
                   "sample_rate:{}",
                   audioStream->index,
                   avcodec_get_name(audioStream->codecpar->codec_id),
                   audioStream->codecpar->ch_layout.nb_channels,
                   audioStream->codecpar->sample_rate);
    }

    if (captionStream) {
      spdlog::info("Found caption stream index:{} codecID:{} ttml:{}",
                   captionStream->index,
                   avcodec_get_name(captionStream->codecpar->codec_id),
                   captionIsTtml);
    }

    // WebCodecs を使うのは HEVC (BS4K/8K) と「プログレッシブの」H.264 のみ。
    //  - MPEG-2 (地デジ/BS 2K) はブラウザの WebCodecs が非対応。
    //  - 放送の 1080i H.264 (スカパープレミアム等) は、Chrome のハードウェア
    //    デコーダがインターレースを受け付けず(Decoding error)、ソフトウェア
    //    指定でもフィールド対の扱いで出力が得られない。WASM ソフトデコード
    //    なら WebGPU の yadif デインターレースも効くため、そちらへ回す。
    // 判定はスレッド起動前に行うため、以降の挙動は最初から
    // webCodecsMode=false と同じになる。
    if (webCodecsMode) {
      bool h264Progressive =
          videoStream->codecpar->codec_id == AV_CODEC_ID_H264 &&
          videoStream->codecpar->field_order == AV_FIELD_PROGRESSIVE;
      bool supported = videoStream->codecpar->codec_id == AV_CODEC_ID_HEVC ||
                       h264Progressive;
      if (!supported) {
        spdlog::info("WebCodecs unsupported for codec {} field_order {}. "
                     "fallback to software decode.",
                     avcodec_get_name(videoStream->codecpar->codec_id),
                     (int)videoStream->codecpar->field_order);
        webCodecsMode = false;
      }
    }
    // JS へ通知する映像ストリーム情報を積む(メインループが1回だけ届ける)。
    {
      std::lock_guard<std::mutex> lock(videoStreamInfoMtx);
      pendingVideoStreamInfo.codecName =
          avcodec_get_name(videoStream->codecpar->codec_id);
      pendingVideoStreamInfo.width = videoStream->codecpar->width;
      pendingVideoStreamInfo.height = videoStream->codecpar->height;
      pendingVideoStreamInfo.profile = videoStream->codecpar->profile;
      pendingVideoStreamInfo.level = videoStream->codecpar->level;
      pendingVideoStreamInfo.sarNum =
          videoStream->codecpar->sample_aspect_ratio.num;
      pendingVideoStreamInfo.sarDen =
          videoStream->codecpar->sample_aspect_ratio.den;
      pendingVideoStreamInfo.webCodecs = webCodecsMode;
      videoStreamInfoPending = true;
    }

    // 主/副の選択を新しいストリーム構成に合わせ直し、メインループが見る値を
    // 確定させる。ここから先、メインループは AVStream を触らずに済む。
    selectedAudioStreamIndex.store(
        dualMonoMode.load(std::memory_order_relaxed) %
            (int)audioStreamList.size(),
        std::memory_order_relaxed);
    currentAudioSampleRate.store(selectedAudioStream()->codecpar->sample_rate,
                                 std::memory_order_relaxed);
    streamsReady = true;
  }

  std::atomic<bool> videoTerminateFlag{false};
  std::atomic<bool> audioTerminateFlag{false};
  std::atomic<bool> convertTerminateFlag{false};
  // WebCodecs モードでは映像は JS 側でデコードするので、WASM の映像デコード/
  // 変換スレッドは起動しない。音声スレッドは共通で起動する。
  std::thread videoDecoderThread;
  std::thread videoConvertThread;
  if (!webCodecsMode) {
    videoDecoderThread =
        std::thread([&]() { videoDecoderThreadFunc(videoTerminateFlag); });
    videoConvertThread =
        std::thread([&]() { videoConvertThreadFunc(convertTerminateFlag); });
  }
  std::thread audioDecoderThread =
      std::thread([&]() { audioDecoderThreadFunc(audioTerminateFlag); });

  // decode phase
  bool eofReported = false;
  while (!resetedDecoder) {
    // デマルチプレクスの読み進み制御 (throttle)。
    //
    // 実時間ペーシングは「音声再生バッファ (bufferedAudioSamples)」で行う。
    // これは AudioWorklet が実時間で消費 (再生) するので、これが十分たまる
    // まで読み進め、たまったら止める、を繰り返すことでパイプライン全体が
    // 実時間に律速される。音声はバッファから再生され続けて減るのでデッド
    // ロックせず、供給過多による A/V ドリフトも起きない。
    //  - videoFrameQueue で律速すると、映像が速く溜まった時にデマルチプレ
    //    クスが止まり音声パケット供給まで止まってフリーズする (過去の不具合)。
    //  - パケット枚数だけで律速すると、音声先行でバッファが膨らみドリフト
    //    する (過去の不具合)。
    // パケットキューの上限は暴走防止の安全弁として高めに残す。
    const int audioBufferTarget = 48000; // 約1秒 @48kHz
    size_t videoPacketQueueSize;
    size_t audioPacketQueueSize;
    {
      std::lock_guard<std::mutex> lock(videoPacketMtx);
      videoPacketQueueSize = videoPacketQueue.size();
    }
    {
      std::lock_guard<std::mutex> lock(audioPacketMtx);
      audioPacketQueueSize = audioPacketQueue.size();
    }
    if (bufferedAudioSamples.load(std::memory_order_relaxed) >
            audioBufferTarget ||
        videoPacketQueueSize > 600 || audioPacketQueueSize > 600) {
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
      continue;
    }
    AVPacket *ppacket = av_packet_alloc();
    int ret = av_read_frame(formatContext, ppacket);
    if (ret != 0) {
      if (ret == AVERROR_EOF)
        demuxEnded = true;
      // 終端に達した後は同じログを出し続けないよう 1 回だけ記録する。
      if (ret != AVERROR_EOF || !eofReported) {
        spdlog::info("av_read_frame: {} {}", ret, av_err2str(ret));
        eofReported = eofReported || ret == AVERROR_EOF;
      }
      // 失敗しても確保済みパケットは必ず解放する (解放漏れのままリトライすると
      // 読み出しエラーが続く間ずっとリークし続ける)。
      av_packet_free(&ppacket);
      // エラーが続くときに CPU を食い潰さないよう少し待つ。終端に達した場合は
      // ここでスレッドを畳まない。畳むと次の周回の resetInternal() が、まだ
      // 再生していないキューのフレームまで捨ててしまう。デコード済みぶんを
      // 鳴らし切れるよう、そのまま待機して reset() を待つ。
      std::this_thread::sleep_for(
          std::chrono::milliseconds(ret == AVERROR_EOF ? 100 : 3));
      continue;
    }
    if (ppacket->stream_index == videoStream->index) {
      if (webCodecsMode) {
        // WebCodecs モード: HEVC アクセスユニット(mmttlv が Annex-B 形式で
        // 出力済み)をキューへ積む。実際に JS の VideoDecoder へ渡すのは
        // メインループ(メインスレッド)。
        VideoAu au;
        au.ptsSec = (ppacket->pts == AV_NOPTS_VALUE)
                        ? -1.0
                        : ppacket->pts * av_q2d(videoStream->time_base);
        au.key = (ppacket->flags & AV_PKT_FLAG_KEY) != 0;
        au.data.assign(ppacket->data, ppacket->data + ppacket->size);
        {
          std::lock_guard<std::mutex> lock(videoAuMtx);
          // 供給過多で暴走しないよう上限を設ける。ただし GOP の途中の AU を
          // 抜くと次のキーフレームまで映像が壊れるので、1個ずつ古いものを
          // 捨てるのではなく、まとめて捨てて次のキーフレームから作り直す。
          if (videoAuQueue.size() >= 300) {
            spdlog::warn("videoAuQueue overflow: drop {} AUs and resync at the "
                         "next key frame",
                         videoAuQueue.size());
            videoAuQueue.clear();
            videoAuDropUntilKey = true;
          }
          if (videoAuDropUntilKey && au.key) {
            videoAuDropUntilKey = false;
          }
          if (!videoAuDropUntilKey) {
            videoAuQueue.push_back(std::move(au));
          }
        }
      } else {
        AVPacket *clonePacket = av_packet_clone(ppacket);
        {
          std::lock_guard<std::mutex> lock(videoPacketMtx);
          videoPacketQueue.push_back(clonePacket);
          videoPacketCv.notify_all();
        }
      }
    }
    if (!audioStreamList.empty()) {
      // 主/副の選択を音声デコードスレッドへ伝える (向こうで開き直す)。
      int wantIndex = dualMonoMode.load(std::memory_order_relaxed) %
                      (int)audioStreamList.size();
      if (wantIndex !=
          selectedAudioStreamIndex.load(std::memory_order_relaxed)) {
        spdlog::info("audio stream select: {} -> {}",
                     selectedAudioStreamIndex.load(std::memory_order_relaxed),
                     wantIndex);
        selectedAudioStreamIndex.store(wantIndex, std::memory_order_relaxed);
      }
    }
    if (!audioStreamList.empty() &&
        ppacket->stream_index == selectedAudioStream()->index) {
      AVPacket *clonePacket = av_packet_clone(ppacket);
      {
        std::lock_guard<std::mutex> lock(audioPacketMtx);
        audioPacketQueue.push_back(clonePacket);
        audioPacketCv.notify_all();
      }
    }
    // [解][字] など複数の字幕アセットを持つ放送では、開始時のストリーム走査で
    // 最初に見つかる字幕ストリームが実データを運ばず(後から別の字幕ストリームが
    // 出現しそちらに字幕が流れる)、固定選択だと字幕が出ない。到着パケットの
    // codec
    // で字幕を判定し、実際に届いたストリームを字幕として扱う(必要なら乗り換える)。
    AVStream *pktCapStream = formatContext->streams[ppacket->stream_index];
    bool pktIsCaption =
        pktCapStream->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE &&
        (pktCapStream->codecpar->codec_id == AV_CODEC_ID_ARIB_CAPTION ||
         pktCapStream->codecpar->codec_id == AV_CODEC_ID_TTML);
    if (pktIsCaption && isAlternateTtmlStream(formatContext, pktCapStream)) {
      spdlog::debug("Skip alternate subtitle asset index:{} tag:{:#x}",
                    pktCapStream->index, ttmlSubtitleTag(pktCapStream));
      pktIsCaption = false;
    }
    if (pktIsCaption) {
      bool pktIsTtml = pktCapStream->codecpar->codec_id == AV_CODEC_ID_TTML;
      if (captionStream != pktCapStream) {
        // 字幕本文と文字スーパーが別ストリームで交互に届くと毎回ここを通る。
        // 間引きの状態はストリームごとに持つので、ここでは捨てない。
        captionStream = pktCapStream;
        captionIsTtml = pktIsTtml;
        spdlog::debug("Caption stream -> index:{} codec:{}",
                      pktCapStream->index,
                      avcodec_get_name(pktCapStream->codecpar->codec_id));
      }
      if (pktIsTtml) {
        // 4K/8K の ARIB-TTML 字幕。PTS を持たない(AV_NOPTS_VALUE)。表示時刻は
        // 字幕アセットの TMD と reference_start_time(FFmpeg のパッチが
        // ストリームのメタデータに出す)を起点にした begin/end で表され、
        // JS 側で再生時刻に合わせる。放送は同一 TTML を繰り返し送るので
        // 直前と同一のものは間引く。
        std::string ttml(reinterpret_cast<const char *>(ppacket->data),
                         ppacket->size);
        int tmd = -1;
        int resolution = -1;
        double referenceStartTime = NAN;
        if (const AVDictionaryEntry *e =
                av_dict_get(pktCapStream->metadata, "arib_tmd", nullptr, 0)) {
          tmd = atoi(e->value);
        }
        if (const AVDictionaryEntry *e = av_dict_get(
                pktCapStream->metadata, "arib_resolution", nullptr, 0)) {
          resolution = atoi(e->value);
        }
        if (const AVDictionaryEntry *e =
                av_dict_get(pktCapStream->metadata, "arib_reference_start_time",
                            nullptr, 0)) {
          referenceStartTime = (double)strtoll(e->value, nullptr, 10) / 1e6;
        }
        bool changed = false;
        {
          std::lock_guard<std::mutex> lock(ttmlMtx);
          // 同じ本文でも TMD や基準時刻が変われば別の字幕として JS 側へ
          // 渡す(時間軸が変わっている)。初めてのストリームは必ず渡す。
          auto [it, inserted] =
              lastTtmlByStream.try_emplace(pktCapStream->index);
          LastTtml &last = it->second;
          bool sameReference = (std::isnan(referenceStartTime) &&
                                std::isnan(last.referenceStartTime)) ||
                               referenceStartTime == last.referenceStartTime;
          if (inserted || ttml != last.ttml || tmd != last.tmd ||
              !sameReference) {
            last.ttml = ttml;
            last.tmd = tmd;
            last.referenceStartTime = referenceStartTime;
            changed = true;
          }
        }
        if (changed && ppacket->size > 0 &&
            hasCaptionCallback.load(std::memory_order_relaxed)) {
          std::vector<uint8_t> buffer(ppacket->data,
                                      ppacket->data + ppacket->size);
          std::lock_guard<std::mutex> lock(captionDataMtx);
          captionDataQueue.push_back(CaptionData{
              0, pktCapStream->index, pktCapStream->time_base, true, tmd,
              referenceStartTime, resolution, std::move(buffer)});
        }
      } else {
        // 16進ダンプの生成は debug 出力時だけに限定する (毎字幕パケットで
        // 文字列を組み立てるとログレベルに関わらずコストがかかる)。空パケット
        // では data[0] を参照しない。
        if (spdlog::should_log(spdlog::level::debug)) {
          std::string str;
          for (int i = 0; i < ppacket->size; i++) {
            if (i > 0) {
              str += ' ';
            }
            str += fmt::format("{:02x}", ppacket->data[i]);
          }
          spdlog::debug("CaptionPacket received. size: {} data: [{}]",
                        ppacket->size, str);
        }
        if (ppacket->size > 0 &&
            hasCaptionCallback.load(std::memory_order_relaxed)) {
          std::vector<uint8_t> buffer(ppacket->data,
                                      ppacket->data + ppacket->size);
          {
            std::lock_guard<std::mutex> lock(captionDataMtx);
            captionDataQueue.push_back(CaptionData{
                ppacket->pts, pktCapStream->index, pktCapStream->time_base,
                false, -1, NAN, -1, std::move(buffer)});
          }
        }
      }
    }
    av_packet_free(&ppacket);
  }

  spdlog::debug("decoderThreadFunc breaked.");

  {
    std::lock_guard<std::mutex> lock(videoPacketMtx);
    videoTerminateFlag = true;
    videoPacketCv.notify_all();
  }
  {
    std::lock_guard<std::mutex> lock(videoConvertMtx);
    convertTerminateFlag = true;
    videoConvertCv.notify_all();
  }
  {
    std::lock_guard<std::mutex> lock(audioPacketMtx);
    audioTerminateFlag = true;
    audioPacketCv.notify_all();
  }
  spdlog::debug("join to videoDecoderThread");
  if (videoDecoderThread.joinable()) {
    videoDecoderThread.join();
  }
  spdlog::debug("join to videoConvertThread");
  if (videoConvertThread.joinable()) {
    videoConvertThread.join();
  }
  spdlog::debug("join to audioDecoderThread");
  audioDecoderThread.join();

  spdlog::debug("freeing avformat/avio context");
  releaseContexts();

  spdlog::debug("decoderThreadFunc end.");
}

std::thread decoderThread;

// FFmpeg のログを spdlog 経由(=stdout)に集約する。既定の av_log は stderr へ
// 出力され、ブラウザのコンソールでは全て赤いエラー扱いになるため、ARIB の
// 5.1ch AAC が毎フレーム吐く "audio config changed" などが大量のエラーに
// 見えてしまう。レベルを spdlog にマッピングしつつ、直前と同一のメッセージは
// 間引いてノイズを抑える。
static void tsLiveAvLogCallback(void *avcl, int level, const char *fmt,
                                va_list vl) {
  if (level > av_log_get_level()) {
    return;
  }
  char line[1024];
  int printPrefix = 1;
  int ret = av_log_format_line2(avcl, level, fmt, vl, line, sizeof(line),
                                &printPrefix);
  if (ret <= 0) {
    return;
  }
  // 末尾の改行を除去
  size_t len = strlen(line);
  while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
    line[--len] = '\0';
  }
  if (len == 0) {
    return;
  }

  // 毎フレーム繰り返される同一メッセージ(例: aac_latm の "audio config
  // changed")を間引く。連続で同一の場合は 500 回に 1 回だけ出力する。
  static std::mutex logMtx;
  static std::string lastLine;
  static long repeatCount = 0;
  {
    std::lock_guard<std::mutex> lock(logMtx);
    if (lastLine == line) {
      if (++repeatCount % 500 != 0) {
        return;
      }
    } else {
      lastLine = line;
      repeatCount = 0;
    }
  }

  // 受信エラー中は "ac-tex damaged at x y" のように毎回違う行がマクロブロック
  // ごとに出るので、上の同一行の間引きでは減らない。1 秒あたりの行数で絞る。
  // info 以下は量が少なく、デバッグで全部見たいので対象外。
  if (level <= AV_LOG_WARNING) {
    static LogRateLimiter warnLimiter(20, std::chrono::seconds(1));
    long suppressed = 0;
    if (!warnLimiter.allow(suppressed)) {
      return;
    }
    if (suppressed > 0) {
      spdlog::warn("[ffmpeg] ({} messages suppressed)", suppressed);
    }
  }

  switch (level) {
  case AV_LOG_PANIC:
  case AV_LOG_FATAL:
    spdlog::critical("[ffmpeg] {}", line);
    break;
  case AV_LOG_ERROR:
    // stderr の赤エラー表示を避けるため warning に格下げして出す。
    spdlog::warn("[ffmpeg] {}", line);
    break;
  case AV_LOG_WARNING:
    spdlog::warn("[ffmpeg] {}", line);
    break;
  case AV_LOG_INFO:
    spdlog::info("[ffmpeg] {}", line);
    break;
  default:
    spdlog::debug("[ffmpeg] {}", line);
    break;
  }
}

void initDecoder() {
  // FFmpeg ログを spdlog に集約(コンソールの赤エラー抑制 + 繰り返し間引き)
  av_log_set_callback(tsLiveAvLogCallback);

  // デコーダスレッド起動
  spdlog::info("Starting decoder thread.");
  decoderThread = std::thread([]() {
    while (true) {
      uint64_t seq = resetRequestSeq.load(std::memory_order_acquire);
      resetedDecoder.store(false, std::memory_order_release);
      if (resetRequestSeq.load(std::memory_order_acquire) != seq) {
        resetedDecoder.store(true, std::memory_order_release);
        continue;
      }
      decoderThreadFunc(seq);
      // probe に失敗した場合 decoderThreadFunc() は即座に戻る。そのまま回すと
      // CPU を食い潰すので少し待ってから再挑戦する。
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  });

  servicefilter.SetProgramNumberOrIndex(-1);
  servicefilter.SetAudio1Mode(13);
  servicefilter.SetAudio2Mode(7);
  // 字幕(component 0x30)と文字スーパー(0x38)を残し、それぞれ PID 0x130 /
  // 0x138 に固定する(1=残す・無ければ補う、2=除去)。同じ字幕を別の画面
  // サイズで送る 0x31/0x39 などは tsreadex が捨てる。
  servicefilter.SetCaptionMode(1);
  servicefilter.SetSuperimposeMode(1);
}

SwrContext *swr = nullptr;
uint8_t *swrOutput[2] = {nullptr, nullptr};
int swrOutputSize = 0;
AVChannelLayout swrChannelLayout = {};
int sample_rate = 0;
// swr を構成したときの入力サンプル形式。以前は FLTP 決め打ちで、実際の
// frame->format と食い違うと変換結果が壊れていた。
AVSampleFormat swrInputFormat = AV_SAMPLE_FMT_NONE;
static constexpr int AUDIO_WORKLET_SAMPLE_RATE = 48000;

static void resetSwr() {
  if (swr) {
    swr_free(&swr);
  }
  av_channel_layout_uninit(&swrChannelLayout);
  sample_rate = 0;
  swrInputFormat = AV_SAMPLE_FMT_NONE;
}

// 現在再生中の音声 PTS(秒)の推定値。AudioWorklet に積まれている未再生ぶんを
// フレームの PTS から引く。AudioWorklet は 48000Hz 固定のため分母も 48000
// 固定。
static double estimateAudioPlayTime(const AVFrame *audioFrame,
                                    int bufferedSamples) {
  if (audioFrame->pts == AV_NOPTS_VALUE || audioFrame->time_base.den == 0 ||
      audioFrame->time_base.num == 0) {
    return -1.0;
  }
  double audioPtsTime = audioFrame->pts * av_q2d(audioFrame->time_base);
  // 倍速中はサンプル 1 つが tempo 倍のメディア時間に相当する。
  double tempo = currentAudioTempo.load(std::memory_order_relaxed);
  return audioPtsTime -
         (double)bufferedSamples * tempo / AUDIO_WORKLET_SAMPLE_RATE;
}

// 再生時刻を PTS の進みぶんだけ進める。メインスレッドからのみ呼ぶ。
static void advancePlaybackTime(double ptsTimeSec) {
  if (!std::isfinite(ptsTimeSec) || ptsTimeSec < 0 || ptsTimeSec > 1e12) {
    return;
  }
  int64_t ptsTime = (int64_t)(ptsTimeSec * 1000);
  if (currentPlaybackPtsTime < 0 || currentPlaybackPtsTime < ptsTime - 1000 ||
      currentPlaybackPtsTime > ptsTime + 1000) {
    // 基準なし、または不連続(切替・シーク・PTSの一周)なので基準を取り直す
    currentPlaybackPtsTime = ptsTime;
  } else if (currentPlaybackPtsTime < ptsTime) {
    currentPlaybackTime += ptsTime - currentPlaybackPtsTime;
    currentPlaybackPtsTime = ptsTime;
  }
}

// 音声クロックのゆらぎを均す。メインスレッドからのみ呼ぶ。
//
// 実測値はバッファ残量から計算するが、その通知は AudioWorklet から 20 レンダー
// ぶん(約53ms)おきにしか来ないので、毎フレーム見ると階段状に動く。
// このクロックは WASM 描画の表示判定にも、JS 側 WebCodecs 描画ループの
// 表示判定にも使われるので、ゆらぎはそのまま描画間隔のムラになる。
//
// 前回値と経過時間から予測した値を主に使い、実測とのずれが小さいうちは実測を
// 少しずつ混ぜて追従させる。ずれが大きいとき(切替・シーク・一時停止からの復帰)は
// 予測を捨てて実測へ飛ぶ。
static double smoothAudioPlayTime(double measured) {
  auto now = std::chrono::steady_clock::now();
  if (smoothedAudioPlayTime < 0) {
    smoothedAudioPlayTime = measured;
    smoothedAudioPlayTimeAt = now;
    return smoothedAudioPlayTime;
  }
  double tempo = currentAudioTempo.load(std::memory_order_relaxed);
  double elapsed =
      std::chrono::duration<double>(now - smoothedAudioPlayTimeAt).count();
  double predicted = smoothedAudioPlayTime + elapsed * tempo;
  smoothedAudioPlayTimeAt = now;
  if (predicted > measured - 0.5 && predicted < measured + 0.5) {
    smoothedAudioPlayTime = predicted * 0.9 + measured * 0.1;
  } else {
    smoothedAudioPlayTime = measured;
  }
  return smoothedAudioPlayTime;
}

void decoderMainloop() {
  const int currentBufferedAudioSamples =
      bufferedAudioSamples.load(std::memory_order_relaxed);
  size_t videoFrameQueueSize;
  size_t audioFrameQueueSize;
  size_t videoPacketQueueSize;
  size_t audioPacketQueueSize;
  {
    std::lock_guard<std::mutex> lock(videoFrameMtx);
    videoFrameQueueSize = videoFrameQueue.size();
  }
  {
    std::lock_guard<std::mutex> lock(audioFrameMtx);
    audioFrameQueueSize = audioFrameQueue.size();
  }
  {
    std::lock_guard<std::mutex> lock(videoPacketMtx);
    videoPacketQueueSize = videoPacketQueue.size();
  }
  {
    std::lock_guard<std::mutex> lock(audioPacketMtx);
    audioPacketQueueSize = audioPacketQueue.size();
  }
  // wasm のヒープは伸びる一方なので、伸びたときだけ残す。INITIAL_MEMORY を
  // 決めるための実測用 (これを下回る値にすると再生中に拡張が走る)。
  {
    static size_t lastHeapSize = 0;
    size_t heapSize = emscripten_get_heap_size();
    if (heapSize != lastHeapSize) {
      spdlog::info("wasm heap: {:.1f} MB", heapSize / 1048576.0);
      lastHeapSize = heapSize;
    }
  }

  spdlog::debug("decoderMainloop videoFrameQueue:{} audioFrameQueue:{} "
                "videoPacketQueue:{} audioPacketQueue:{}",
                videoFrameQueueSize, audioFrameQueueSize, videoPacketQueueSize,
                audioPacketQueueSize);

  // reset() の後片付けが終わるまでは何も出さない。前番組のキューに残った音声を
  // AudioWorklet へ流してしまうと、reset() で捨てた意味がなくなる。
  if (!isResetCompleted()) {
    return;
  }

  // probe 済みの映像ストリーム情報を JS へ通知する(1回)。JS はこれを見て
  // VideoDecoder を構成するため、下の AU 受け渡しより必ず先に届ける。
  if (videoStreamInfoPending && !videoStreamInfoCallback.isNull()) {
    VideoStreamInfo info;
    bool deliver = false;
    {
      std::lock_guard<std::mutex> lock(videoStreamInfoMtx);
      // 取り出しと同時にフラグを降ろす (降ろせなければ既に配信済み)。
      deliver = videoStreamInfoPending.exchange(false);
      info = pendingVideoStreamInfo;
    }
    if (deliver) {
      auto obj = emscripten::val::object();
      obj.set("codec", info.codecName);
      obj.set("width", info.width);
      obj.set("height", info.height);
      obj.set("profile", info.profile);
      obj.set("level", info.level);
      obj.set("sarNum", info.sarNum);
      obj.set("sarDen", info.sarDen);
      obj.set("webCodecs", info.webCodecs);
      videoStreamInfoCallback(obj);
    }
  }

  // 一時停止中は、映像の取り出し・描画も、字幕の排出も、AudioWorklet への
  // 音声供給も行わない。音声が供給されない = 再生時刻が進まないので、映像は
  // 現在のフレームで止まる。デマルチプレクス/デコードは各キューの上限に当たって
  // 自然に停止し、解除すれば続きから再開する。
  if (paused) {
    return;
  }

  // WebCodecs モード: 溜まったアクセスユニット(HEVC/H.264)を JS の
  // VideoDecoder へ渡す。ここはメインスレッドなので VideoDecoder を安全に
  // 触れる。
  if (webCodecsMode && !videoAuCallback.isNull()) {
    for (;;) {
      VideoAu au;
      {
        std::lock_guard<std::mutex> lock(videoAuMtx);
        if (videoAuQueue.empty()) {
          break;
        }
        au = std::move(videoAuQueue.front());
        videoAuQueue.pop_front();
      }
      emscripten::val data(emscripten::typed_memory_view<uint8_t>(
          au.data.size(), au.data.data()));
      videoAuCallback(data, au.ptsSec, au.key);
    }
  }

  if (streamsReady && !statsCallback.isNull()) {
    auto data = emscripten::val::object();
    data.set("time", currentPlaybackTime / 1000.0);
    data.set("VideoFrameQueueSize", videoFrameQueueSize);
    data.set("AudioFrameQueueSize", audioFrameQueueSize);
    data.set("AudioWorkletBufferSize", currentBufferedAudioSamples);
    size_t inputBufferSize;
    {
      std::lock_guard<std::mutex> lock(inputBufferMtx);
      inputBufferSize = inputBufferWriteIndex - inputBufferReadIndex;
    }
    data.set("InputBufferSize", inputBufferSize / 1000000.0);
    size_t captionDataQueueSize;
    {
      std::lock_guard<std::mutex> lock(captionDataMtx);
      captionDataQueueSize = captionDataQueue.size();
    }
    if (detelecineMode.load(std::memory_order_relaxed) != DETELECINE_NEVER) {
      data.set("TelecineFlag", telecineFlag);
    }
    data.set("HeapSizeMB", emscripten_get_heap_size() / 1048576.0);
    data.set("CaptionDataQueueSize", captionDataQueueSize);
    statsBuffer.push_back(std::move(data));
    if (statsBuffer.size() >= 6) {
      auto statsArray = emscripten::val::array();
      for (int i = 0; i < statsBuffer.size(); i++) {
        statsArray.set(i, statsBuffer[i]);
      }
      statsBuffer.clear();
      statsCallback(statsArray);
    }
  }

  // キューに入っているのは time_base が有効なフレームだけ (不正フレームは
  // デコードスレッド側で捨てている)。
  AVFrame *currentFrame = nullptr;
  {
    std::lock_guard<std::mutex> lock(videoFrameMtx);
    if (!videoFrameQueue.empty()) {
      currentFrame = videoFrameQueue.front();
    }
  }
  AVFrame *audioFrame = nullptr;
  {
    std::lock_guard<std::mutex> lock(audioFrameMtx);
    if (!audioFrameQueue.empty()) {
      audioFrame = audioFrameQueue.front();
    }
  }

  // 音声クロック(推定再生時刻)を映像の有無に依らず更新する。WebCodecs モード
  // では映像フレームが videoFrameQueue に来ない(JS 側でデコード)ため、ここで
  // 独立に計算しておき、JS の映像表示同期に使わせる。
  // この周回ぶんの値はここで一度だけ求め、以降の表示判定・字幕の時刻合わせでも
  // 使い回す (平滑化しているので、都度計算すると値がずれる)。
  // TODO: クロック一回転したときの処理
  double estimatedAudioPlayTime = -1.0;
  if (audioFrame) {
    double rawAudioPlayTime =
        estimateAudioPlayTime(audioFrame, currentBufferedAudioSamples);
    if (rawAudioPlayTime >= 0) {
      estimatedAudioPlayTime = smoothAudioPlayTime(rawAudioPlayTime);
    }
  }
  if (audioFrame && estimatedAudioPlayTime >= 0 &&
      currentAudioSampleRate.load(std::memory_order_relaxed) > 0) {
    currentAudioPlaybackTime.store(estimatedAudioPlayTime,
                                   std::memory_order_relaxed);
    // 映像フレームのPTSではなく、この音声クロックを基準にする。
    // WebCodecs モードでは映像フレームが videoFrameQueue を
    // 通らない(JS側でデコードする)ため、映像基準にすると
    // 4K/2K のハードウェアデコード時に再生時刻が進まなくなる。
    advancePlaybackTime(estimatedAudioPlayTime);
    // 音声を捨てた直後の周回。ここでのクロックが飛んだ先なので、これより前の
    // 映像は出さないことにする。
    if (estimatedAudioPlayTime >= 0 &&
        audioDiscarded.exchange(false, std::memory_order_relaxed)) {
      videoSkipUntilPtsTime.store(estimatedAudioPlayTime,
                                  std::memory_order_relaxed);
    }
  }

  if (secondFieldPending) {
    // 倍レート出力の 2 枚目。取り込み済みのテクスチャをもう一方のパリティで
    // 読み直すだけなので、フレームは要らないしキューからも取らない。
    secondFieldPending = false;
    const DeinterlaceMode mode =
        deinterlaceMode.load(std::memory_order_relaxed);
    drawWebGpu(nullptr, true, mode != DeinterlaceMode::NONE, isBwdif(mode));
    displayedFrameCount.fetch_add(1, std::memory_order_relaxed);
  } else if (currentFrame && audioFrame) {
    // 次のVideoFrameをまずは見る（条件を満たせばpopする）
    // AudioFrameは完全に見るだけ
    // spdlog::info("found Current Frame {}x{} bufferSize:{}",
    // currentFrame->width,
    //              currentFrame->height, bufferSize);
    size_t queuedAudioFrames;
    {
      std::lock_guard<std::mutex> lock(audioFrameMtx);
      queuedAudioFrames = audioFrameQueue.size();
    }
    spdlog::debug(
        "VideoFrame@mainloop pts:{} time_base:{} {}/{} AudioQueueSize:{}",
        currentFrame->pts, av_q2d(currentFrame->time_base),
        currentFrame->time_base.num, currentFrame->time_base.den,
        queuedAudioFrames);

    // WindowSize確認＆リサイズ
    // TODO:
    // if (ww != videoStream->codecpar->width ||
    //     wh != videoStream->codecpar->height) {
    //   set_style(videoStream->codecpar->width);
    // }

    // 再生時刻を過ぎたフレームはまとめて取り出し、最後の 1 枚だけを描画して
    // 残りは捨てる。1 回の呼び出しで 1 枚しか進めないと、メインループが遅く
    // なった間に溜まったフレームを「1枚/呼び出し」で消化することになり、映像が
    // 早送りで音声に追いつく動きになる。
    // 大量に溜まるぶんは変換スレッド側 (dropUndisplayedVideoFrames) で捨てて
    // いるので、ここで捨てるのはキュー長ぶんの端数だけ。
    AVFrame *frameToShow = nullptr;
    int droppedFrames = 0;
    {
      std::lock_guard<std::mutex> lock(videoFrameMtx);
      while (!videoFrameQueue.empty()) {
        AVFrame *head = videoFrameQueue.front();
        // まだ再生時刻に達していないフレームはキューに残す。
        // videoPtsAdjustment のぶんずらすのは、表示されるのが「1つ前に
        // 取り込んだフレーム」だから (yadif も passthru も cur を出す)。
        if (head->pts * av_q2d(head->time_base) + videoPtsAdjustment >=
            estimatedAudioPlayTime) {
          break;
        }
        videoFrameQueue.pop_front();
        if (frameToShow != nullptr) {
          // 一つ前に取り出したものは既に表示時刻を過ぎているので捨てる。
          av_frame_free(&frameToShow);
          droppedFrames++;
        }
        frameToShow = head;
      }
    }

    if (frameToShow != nullptr) {
      if (droppedFrames > 0) {
        spdlog::debug("dropped {} late video frames", droppedFrames);
      }

      // このフレームが本来表示されるべき長さ。外れ値と不連続は捨てる。
      double ptsTime = frameToShow->pts * av_q2d(frameToShow->time_base);
      double frameDuration = 0;
      if (lastShownVideoPtsTime >= 0) {
        double diff = ptsTime - lastShownVideoPtsTime;
        frameDuration = diff < 0 ? 0 : diff > 0.2 ? 0.2 : diff;
      }
      lastShownVideoPtsTime = ptsTime;

      // 逆テレシネ: 5 フレームのうち重複している 1 枚を画面に出さないことで
      // 24fps 相当に戻す。取り込み自体は行う (prev/cur/next を崩さないため)。
      bool renderFlag = true;
      telecineFlag = false;
      const int detelecine = detelecineMode.load(std::memory_order_relaxed);
      if (detelecine != DETELECINE_NEVER) {
        AVDictionaryEntry *entry = av_dict_get(
            frameToShow->metadata, "ts-live.frame_cycle", nullptr, 0);
        if (entry != nullptr) {
          telecineFlag =
              detelecine == DETELECINE_FORCE ||
              av_dict_get(frameToShow->metadata, "ts-live.is_telecine", nullptr,
                          0) != nullptr;
          if (telecineFlag) {
            // 残る 4 枚が等間隔に出るよう、表示判定のずらし量を周期で変える
            long cycle = strtol(entry->value, nullptr, 10);
            videoPtsAdjustment =
                frameDuration * ((cycle == 0 ? 5 : cycle * 2) - 8) / 8;
            renderFlag = cycle != 1;
          }
        }
      }
      if (!telecineFlag) {
        videoPtsAdjustment = -frameDuration;
      }

      // 10bit→8bit 変換は映像デコーダースレッド側で済ませてあるので、
      // メインループ(=描画スレッド)は描画に専念する。ここで 4K の swscale を
      // やると描画レートが実時間を割り、映像が音声から遅れていく。
      const DeinterlaceMode mode =
          deinterlaceMode.load(std::memory_order_relaxed);
      drawWebGpu(frameToShow, renderFlag, mode != DeinterlaceMode::NONE,
                 isBwdif(mode));
      if (renderFlag) {
        displayedFrameCount.fetch_add(1, std::memory_order_relaxed);
        // 倍レート出力なら、次の呼び出しでもう一方のフィールドを出す。
        // 逆テレシネ中は 24fps に戻すのが目的なので倍には増やさない。
        secondFieldPending = !telecineFlag && isSendField(mode);
      }

      av_frame_free(&frameToShow);
    }
  }

  // 字幕項目は stream 固有の time_base/codec 種別を保持する。キュー滞留中に
  // 字幕アセットが乗り換わっても、最新のグローバル状態で誤処理しない。
  if (!captionCallback.isNull() && audioFrame) {
    for (;;) {
      CaptionData p;
      {
        std::lock_guard<std::mutex> lock(captionDataMtx);
        if (captionDataQueue.empty()) {
          break;
        }
        p = std::move(captionDataQueue.front());
        captionDataQueue.pop_front();
      }
      double pts = (double)p.pts;
      std::vector<uint8_t> &buffer = p.data;
      double ptsTime = pts * av_q2d(p.timeBase);

      auto data = emscripten::val(
          emscripten::typed_memory_view<uint8_t>(buffer.size(), buffer.data()));
      if (p.isTtml) {
        // TTML(4K/8K)は PTS を持たず、表示時刻は TTML 内の begin/end で表現
        // される。pts には begin/end の起点(reference_start_time, Unix 秒。
        // 無ければ NaN)を、ptsTime には同じ時計での現在の再生メディア時刻
        // (音声再生時刻・秒)を渡す。あわせて字幕アセットの stream index、
        // TMD と解像度を渡し、JS 側が時間軸の乗り換え・時刻制御の有無・
        // 座標系を判断できるようにする。
        captionCallback(p.referenceStartTime, estimatedAudioPlayTime, data,
                        p.streamIndex, p.tmd, p.resolution);
      } else {
        captionCallback(pts, ptsTime - estimatedAudioPlayTime, data,
                        p.streamIndex, -1, -1);
      }
    }
  }

  // AudioFrameはVideoFrame処理でのPTS参照用に1個だけキューに残す
  for (;;) {
    AVFrame *frame = nullptr;
    {
      std::lock_guard<std::mutex> lock(audioFrameMtx);
      if (audioFrameQueue.size() <= 1) {
        break;
      }
      frame = audioFrameQueue.front();
      audioFrameQueue.pop_front();
    }
    spdlog::debug("AudioFrame@mainloop pts:{} time_base:{} nb_samples:{} ch:{}",
                  frame->pts, av_q2d(frame->time_base), frame->nb_samples,
                  frame->ch_layout.nb_channels);

    const int inChannels = frame->ch_layout.nb_channels;
    const AVSampleFormat inFormat = (AVSampleFormat)frame->format;
    // AudioWorklet へそのまま渡せるのは「48kHz / 2ch のプレーナ float」だけ。
    // それ以外 (44.1kHz 等や 22.2ch/5.1ch、パック形式) は swresample
    // で変換する。
    const bool directFeed = frame->sample_rate == AUDIO_WORKLET_SAMPLE_RATE &&
                            inChannels == 2 && inFormat == AV_SAMPLE_FMT_FLTP &&
                            frame->data[1];

    if (frame->sample_rate <= 0 || inChannels <= 0) {
      spdlog::warn("skip audio frame: sample_rate:{} channels:{}",
                   frame->sample_rate, inChannels);
      av_frame_free(&frame);
      continue;
    }

    // 0.5 倍未満は atempo の範囲外。範囲に収まるぶんはフィルタで伸ばし、
    // 残りはここで無音を水増しして引き伸ばす (音は出ないが映像は追従する)。
    const int tempoDiv =
        audioTempoDivisor(currentAudioTempo.load(std::memory_order_relaxed));
    if (tempoDiv > 1) {
      int outSamples =
          (int)av_rescale_rnd(frame->nb_samples, AUDIO_WORKLET_SAMPLE_RATE,
                              frame->sample_rate, AV_ROUND_UP);
      static std::vector<float> silence;
      if ((int)silence.size() < outSamples) {
        silence.assign(outSamples, 0.0f);
      }
      for (int i = 0; i < tempoDiv; i++) {
        feedAudioData(silence.data(), silence.data(), outSamples);
      }
      av_frame_free(&frame);
      continue;
    }

    if (!directFeed) {
      AVChannelLayout inLayout = {};
      if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
        // レイアウトが未指定のままだと swr_init が失敗する。チャンネル数から
        // 既定のレイアウトを当てる。
        av_channel_layout_default(&inLayout, inChannels);
      } else {
        av_channel_layout_copy(&inLayout, &frame->ch_layout);
      }
      if (!swr ||
          av_channel_layout_compare(&swrChannelLayout, &inLayout) != 0 ||
          sample_rate != frame->sample_rate || swrInputFormat != inFormat) {
        const char *fromName = av_get_sample_fmt_name(swrInputFormat);
        const char *toName = av_get_sample_fmt_name(inFormat);
        spdlog::info("SWR {}: sample_rate:{}->{} channels:{}->{} format:{}->{}",
                     swr ? "Changed" : "Initialized", sample_rate,
                     frame->sample_rate, swrChannelLayout.nb_channels,
                     inChannels, fromName ? fromName : "none",
                     toName ? toName : "none");
        resetSwr();

        AVChannelLayout outLayout = AV_CHANNEL_LAYOUT_STEREO;
        int ret =
            swr_alloc_set_opts2(&swr,       // we're allocating a new context
                                &outLayout, // out_ch_layout (downmix to stereo)
                                AV_SAMPLE_FMT_FLTP,        // out_sample_fmt
                                AUDIO_WORKLET_SAMPLE_RATE, // out_sample_rate
                                &inLayout,                 // in_ch_layout
                                inFormat,                  // in_sample_fmt
                                frame->sample_rate,        // in_sample_rate
                                0,                         // log_offset
                                nullptr);                  // log_ctx
        if (ret >= 0) {
          ret = swr_init(swr);
        }
        if (ret < 0) {
          // 初期化に失敗したまま変換すると、そのまま雑音を再生してしまう。
          spdlog::error("swr init failed: {} {}", ret, av_err2str(ret));
          av_channel_layout_uninit(&inLayout);
          resetSwr();
          av_frame_free(&frame);
          continue;
        }
        av_channel_layout_copy(&swrChannelLayout, &inLayout);
        sample_rate = frame->sample_rate;
        swrInputFormat = inFormat;
      }
      av_channel_layout_uninit(&inLayout);

      int out_samples = (int)av_rescale_rnd(
          swr_get_delay(swr, frame->sample_rate) + frame->nb_samples, 48000,
          frame->sample_rate, AV_ROUND_UP);
      if (swrOutputSize != out_samples) {
        if (swrOutput[0]) {
          av_freep(&swrOutput[0]);
        }
        int linesize;
        int ret = av_samples_alloc(swrOutput, &linesize, 2, out_samples,
                                   AV_SAMPLE_FMT_FLTP, 0);
        spdlog::info("swr out_samples:{}->{} in_samples:{} linesize:{}",
                     swrOutputSize, out_samples, frame->nb_samples, linesize);
        if (ret < 0) {
          spdlog::error("av_samples_alloc failed: {} {}", ret, av_err2str(ret));
          swrOutput[0] = nullptr;
          swrOutput[1] = nullptr;
          swrOutputSize = 0;
          av_frame_free(&frame);
          continue;
        }
        swrOutputSize = out_samples;
      }

      // 22.2ch (24プレーン) のようにチャンネル数が AV_NUM_DATA_POINTERS(8) を
      // 超えるプレーナ音声では、frame->data には先頭 8 プレーンしか入らず、全
      // プレーンは extended_data からしか辿れない。data を渡すと 9 番目以降と
      // してフレーム構造体の隣 (linesize 配列など) を音声データとして読むため、
      // 雑音が出続ける。
      out_samples = swr_convert(swr, swrOutput, out_samples,
                                (const uint8_t **)frame->extended_data,
                                frame->nb_samples);
      if (out_samples < 0) {
        spdlog::error("swr_convert failed: {} {}", out_samples,
                      av_err2str(out_samples));
      } else if (out_samples > 0) {
        feedAudioData(reinterpret_cast<float *>(swrOutput[0]),
                      reinterpret_cast<float *>(swrOutput[1]), out_samples);
      }
    } else {
      if (swr) {
        spdlog::info("swr free (now 2ch audio).");
        resetSwr();
      }
      feedAudioData(reinterpret_cast<float *>(frame->data[0]),
                    reinterpret_cast<float *>(frame->data[1]),
                    frame->nb_samples);
    }

    av_frame_free(&frame);
  }
}

// 戻り値: まだ続きがあるなら true、終端に達したら false。
static bool downloadNextRange(const std::string &url, uint64_t &downloadCount) {
  emscripten_fetch_attr_t attr;
  emscripten_fetch_attr_init(&attr);
  strcpy(attr.requestMethod, "GET");
  attr.attributes =
      EMSCRIPTEN_FETCH_LOAD_TO_MEMORY | EMSCRIPTEN_FETCH_SYNCHRONOUS;
  std::string range = fmt::format("bytes={}-{}", downloadCount,
                                  downloadCount + donwloadRangeSize - 1);
  const char *headers[] = {"Range", range.c_str(), NULL};
  attr.requestHeaders = headers;
  // 同期 fetch は中断できない。応答が止まると reset() の join が終わらず、
  // JS 側のリセット完了待ちも次の再生も止まったままになるので上限を置く。
  attr.timeoutMSecs = 30 * 1000;

  spdlog::debug("request {} Range: {}", url, range);
  emscripten_fetch_t *fetch = emscripten_fetch(&attr, url.c_str());
  if (!fetch) {
    spdlog::error("could not start fetch for {}", url);
    return false;
  }
  if (resetedDownloader) {
    emscripten_fetch_close(fetch);
    return false;
  }
  bool hasMore = true;
  if (fetch->status == 416) {
    // Range が範囲外 = ちょうど読み切っていた。
    spdlog::info("fetch reached the end of {} ({} bytes)", url, downloadCount);
    emscripten_fetch_close(fetch);
    return false;
  }
  if (fetch->status == 206) {
    spdlog::debug("fetch success size: {}", fetch->numBytes);
    {
      std::lock_guard<std::mutex> lock(inputBufferMtx);
      if (inputBufferWriteIndex + fetch->numBytes >= MAX_INPUT_BUFFER) {
        size_t remainSize = inputBufferWriteIndex - inputBufferReadIndex;
        // 詰め直しは領域が重なりうるので memmove を使う (memcpy は UB)。
        memmove(&inputBuffer[0], &inputBuffer[inputBufferReadIndex],
                remainSize);
        inputBufferReadIndex = 0;
        inputBufferWriteIndex = remainSize;
      }
      // 詰め直してもなお入らない場合は書かずに捨てる。ここで書き込むと
      // 入力リングバッファの外へはみ出す。次のループで消費を待って再取得する。
      if (inputBufferWriteIndex + fetch->numBytes >= MAX_INPUT_BUFFER) {
        spdlog::warn("input buffer full: drop fetched {} bytes (offset {})",
                     fetch->numBytes, downloadCount);
        emscripten_fetch_close(fetch);
        // 消費待ち。まだ終端ではないので、同じ Range をやり直す。
        return true;
      }
      memcpy(&inputBuffer[inputBufferWriteIndex], &fetch->data[0],
             fetch->numBytes);
      inputBufferWriteIndex += fetch->numBytes;
      downloadCount += fetch->numBytes;
      waitCv.notify_all();
    }
    // 要求より短いチャンクが返ってきたら、それが最後のチャンク。
    if (fetch->numBytes < donwloadRangeSize) {
      spdlog::info("fetch reached the end of {} ({} bytes)", url,
                   downloadCount);
      hasMore = false;
    }
  } else {
    spdlog::error("fetch failed URL: {} status code: {}", url, fetch->status);
    hasMore = false;
  }
  emscripten_fetch_close(fetch);
  return hasMore;
}

static void downloadFile(const std::string &url) {
  uint64_t downloadCount = 0;
  while (!resetedDownloader) {
    size_t remainSize;
    {
      std::lock_guard<std::mutex> lock(inputBufferMtx);
      remainSize = inputBufferWriteIndex - inputBufferReadIndex;
    }
    if (remainSize < donwloadRangeSize / 2) {
      if (!downloadNextRange(url, downloadCount)) {
        // 全部落とし終えた。デマルチプレクサへ終端を伝えて、このスレッドは
        // 役目を終える (残りはバッファから再生される)。
        if (!resetedDownloader) {
          setInputEnded();
        }
        return;
      }
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
}

void playFile(std::string url) {
  spdlog::info("playFile: {}", url);
  std::lock_guard<std::mutex> lock(downloaderThreadMtx);
  if (downloaderThread.joinable()) {
    resetedDownloader = true;
    downloaderThread.join();
  }
  resetedDownloader = false;
  downloaderThread = std::thread([url = std::move(url)] { downloadFile(url); });
}
