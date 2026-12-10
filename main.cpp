// mini_player: FFmpeg でデコードし SDL2 + OpenGL で表示・再生する最小構成の動画プレイヤー
#include <SDL2/SDL.h>
// 関数の型を decltype で取るためだけに宣言を出す。実体は SDL_GL_GetProcAddress で取り出す
#define GL_GLEXT_PROTOTYPES
#include <SDL2/SDL_opengl.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef ICON_PATH
#define ICON_PATH "icon.png"
#endif

// アイコンは実行ファイルに埋め込み、どこへ移しても付いて回るようにする
__asm__(".section .rodata\n"
        ".global mini_player_icon_start\n"
        ".global mini_player_icon_end\n"
        ".balign 16\n"
        "mini_player_icon_start:\n"
        ".incbin \"" ICON_PATH "\"\n"
        "mini_player_icon_end:\n"
        ".previous\n");
extern "C" const uint8_t mini_player_icon_start[];
extern "C" const uint8_t mini_player_icon_end[];

namespace {

constexpr size_t kMaxQueueBytes = 16 * 1024 * 1024;
constexpr size_t kMinPackets = 32;
constexpr size_t kFrameQueueCap = 3;
constexpr double kSeekStep = 5.0;
constexpr int kVolumeStepPct = 1;     // ↑↓・ホイール 1 回で変える音量（%）
constexpr double kVolumeOsdSec = 2.0;  // 音量を変えてから、画面右上の音量表示を出しておく時間
constexpr double kVolumeOsdFadeSec = 0.3;  // そのうち最後に薄くしていく時間
constexpr double kBarVisibleSec = 1.5;
constexpr double kCursorHideSec = 2.0;
// シークバーの寸法（ウィンドウ座標の px。高 DPI では描画時に拡大する）
constexpr int kBarHitHeight = 32;     // 下端からこの高さまでをバーの操作領域にする
constexpr int kBarBottom = 14;        // 下端からバー中心まで
constexpr int kBarSideMargin = 12;    // バーの左右の余白
constexpr float kBarThick = 4.0f;
constexpr float kBarThickHover = 6.0f;
constexpr float kKnobRadius = 7.0f;
constexpr float kKnobRadiusHover = 9.0f;
constexpr int kShadeHeight = 72;      // バーの背後に敷く暗いグラデーションの高さ
constexpr int kThumbWidth = 240;
// 240x134 の yuv420p で 1 枚約 48KB。600 枚（10 分ぶん）で約 29MB に抑える
constexpr size_t kThumbCacheMax = 600;
constexpr int kThumbPrefetch = 5;

double now_sec() { return av_gettime_relative() / 1e6; }

// 元画像が大きくても、ウィンドウマネージャに渡すのはこの大きさで足りる
constexpr int kIconSize = 128;

struct Icon {
    std::vector<uint8_t> rgba;
    int w = 0;
    int h = 0;
};

std::string av_err(int err);

// 埋め込んだ PNG をデコードし、kIconSize に収まる RGBA 画像へ縮小する
Icon decode_icon() {
    Icon icon;
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_PNG);
    AVCodecContext* ctx = codec ? avcodec_alloc_context3(codec) : nullptr;
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    SwsContext* sws = nullptr;
    int r = (ctx && pkt && frame) ? avcodec_open2(ctx, codec, nullptr) : AVERROR(ENOMEM);
    if (r >= 0) {
        pkt->data = const_cast<uint8_t*>(mini_player_icon_start);
        pkt->size = (int)(mini_player_icon_end - mini_player_icon_start);
        r = avcodec_send_packet(ctx, pkt);
    }
    if (r >= 0) r = avcodec_receive_frame(ctx, frame);
    if (r >= 0) {
        double scale = (double)kIconSize / std::max(frame->width, frame->height);
        icon.w = std::max(1, (int)std::lround(frame->width * scale));
        icon.h = std::max(1, (int)std::lround(frame->height * scale));
        sws = sws_getContext(frame->width, frame->height, (AVPixelFormat)frame->format, icon.w, icon.h,
                             AV_PIX_FMT_RGBA, SWS_AREA, nullptr, nullptr, nullptr);
        if (sws) {
            icon.rgba.resize((size_t)icon.w * icon.h * 4);
            uint8_t* dst[] = {icon.rgba.data()};
            int dst_stride[] = {icon.w * 4};
            sws_scale(sws, frame->data, frame->linesize, 0, frame->height, dst, dst_stride);
        } else {
            std::fprintf(stderr, "アイコンを縮小できません\n");
            icon = {};
        }
    } else {
        std::fprintf(stderr, "アイコンを読み込めません: %s\n", av_err(r).c_str());
    }
    sws_freeContext(sws);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    return icon;
}

std::string av_err(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(err, buf, sizeof(buf));
    return buf;
}

// 再生位置の基準時計。音声があれば音声コールバックが、なければ映像側が値を入れ、
// 更新の合間は経過時間で補間する
class Clock {
public:
    double get() {
        std::lock_guard<std::mutex> lk(m_);
        if (paused_ || serial_ < 0) return pts_;
        return pts_ + (now_sec() - last_);
    }
    int serial() {
        std::lock_guard<std::mutex> lk(m_);
        return serial_;
    }
    void set(double pts, int serial, double at) {
        std::lock_guard<std::mutex> lk(m_);
        pts_ = pts;
        last_ = at;
        serial_ = serial;
    }
    void set_paused(bool paused) {
        std::lock_guard<std::mutex> lk(m_);
        if (paused == paused_) return;
        double now = now_sec();
        if (paused && serial_ >= 0) pts_ += now - last_;
        last_ = now;
        paused_ = paused;
    }

private:
    std::mutex m_;
    double pts_ = 0.0;
    double last_ = 0.0;
    int serial_ = -1;
    bool paused_ = false;
};

// serial はシークの世代番号。古い世代のパケット・フレームを捨てる判定に使う
class PacketQueue {
public:
    struct Entry {
        AVPacket* pkt;  // nullptr はデコーダの吐き出し（EOF）要求
        int serial;
    };

    ~PacketQueue() { flush(); }

    void push(AVPacket* pkt, int serial) {
        {
            std::lock_guard<std::mutex> lk(m_);
            q_.push_back({pkt, serial});
            if (pkt) bytes_ += pkt->size;
        }
        cv_.notify_one();
    }

    // 音声コールバック内で待つと音が途切れるので、そちらは block=false で呼ぶ
    bool pop(Entry& e, bool block) {
        std::unique_lock<std::mutex> lk(m_);
        if (block) cv_.wait(lk, [&] { return aborted_ || !q_.empty(); });
        if (aborted_ || q_.empty()) return false;
        e = q_.front();
        q_.pop_front();
        if (e.pkt) bytes_ -= e.pkt->size;
        return true;
    }

    void flush() {
        std::lock_guard<std::mutex> lk(m_);
        for (auto& e : q_) av_packet_free(&e.pkt);
        q_.clear();
        bytes_ = 0;
    }

    void abort() {
        {
            std::lock_guard<std::mutex> lk(m_);
            aborted_ = true;
        }
        cv_.notify_all();
    }

    size_t size() {
        std::lock_guard<std::mutex> lk(m_);
        return q_.size();
    }

    size_t bytes() {
        std::lock_guard<std::mutex> lk(m_);
        return bytes_;
    }

private:
    std::deque<Entry> q_;
    std::mutex m_;
    std::condition_variable cv_;
    size_t bytes_ = 0;
    bool aborted_ = false;
};

// 取り出し（pop）はメインスレッドだけが行う。peek で得たフレームは pop するまで有効
class FrameQueue {
public:
    struct Entry {
        AVFrame* frame;
        double pts;
        int serial;
    };

    ~FrameQueue() {
        for (auto& e : q_) av_frame_free(&e.frame);
    }

    bool push(AVFrame* src, double pts, int serial) {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [&] { return aborted_ || q_.size() < kFrameQueueCap; });
        if (aborted_) return false;
        AVFrame* f = av_frame_alloc();
        if (!f) return false;
        av_frame_move_ref(f, src);
        q_.push_back({f, pts, serial});
        return true;
    }

    bool peek(size_t idx, Entry& e) {
        std::lock_guard<std::mutex> lk(m_);
        if (q_.size() <= idx) return false;
        e = q_[idx];
        return true;
    }

    void pop() {
        {
            std::lock_guard<std::mutex> lk(m_);
            if (q_.empty()) return;
            av_frame_free(&q_.front().frame);
            q_.pop_front();
        }
        cv_.notify_one();
    }

    void abort() {
        {
            std::lock_guard<std::mutex> lk(m_);
            aborted_ = true;
        }
        cv_.notify_all();
    }

private:
    std::deque<Entry> q_;
    std::mutex m_;
    std::condition_variable cv_;
    bool aborted_ = false;
};

struct HwDevice {
    AVBufferRef* ref = nullptr;
    AVHWDeviceType type = AV_HWDEVICE_TYPE_NONE;
};

struct Player {
    AVFormatContext* fmt = nullptr;
    int vidx = -1;
    int aidx = -1;
    AVStream* vst = nullptr;
    AVStream* ast = nullptr;
    AVCodecContext* vdec = nullptr;
    AVCodecContext* adec = nullptr;
    double start_sec = 0.0;
    double duration = 0.0;  // 0 は長さ不明
    double frame_dur = 1.0 / 30;

    PacketQueue vq;
    PacketQueue aq;
    FrameQueue fq;
    Clock clock;
    std::atomic<int> serial{1};
    std::atomic<bool> quit{false};
    std::atomic<bool> audio_on{false};
    std::atomic<float> volume{1.0f};

    std::mutex seek_m;
    bool seek_pending = false;
    double seek_target = 0.0;
    // シーク後、この時刻より前のフレームは表示・再生せずに捨てる
    std::atomic<double> drop_until{-INFINITY};

    // 映像・音声をそれぞれ末尾まで出し切ったときの終了時刻と、そのシーク世代。
    // 両方が終わったら時計をここで止める（止めないと経過時間で進み続け、末尾からの相対シークや時刻表示がずれる）。
    // コンテナの duration は TS や mp3 では推定値のことがあり、それで止めると最後のフレームが出ないことがある
    std::mutex end_m;
    int video_end_serial = -1;
    double video_end = NAN;
    int audio_end_serial = -1;
    double audio_end = NAN;

    // ここから下は音声コールバック専用の状態
    SDL_AudioDeviceID adev = 0;
    SDL_AudioSpec aspec{};
    AVFrame* aframe = nullptr;
    SwrContext* swr = nullptr;
    AVChannelLayout swr_layout{};
    int swr_fmt = -1;
    int swr_rate = 0;
    std::vector<float> abuf;
    size_t abuf_len = 0;
    size_t abuf_pos = 0;
    int abuf_serial = -1;
    int adec_serial = -1;
    double audio_drop_until = -INFINITY;
    double audio_end_pts = NAN;

    std::thread demux_th;
    std::thread video_th;
    // 起動直後から別スレッドで作る HW デバイス。受け取った映像スレッドが hw_device に保持する
    std::future<HwDevice> hw_future;
    AVBufferRef* hw_device = nullptr;
};

// ハードウェアデコードを試す順。どれも使えなければソフトウェアデコードで再生する
constexpr AVHWDeviceType kHwDeviceTypes[] = {AV_HWDEVICE_TYPE_VAAPI, AV_HWDEVICE_TYPE_CUDA};

// opaque に入れた HW 画素形式を選ぶ。HW 側が非対応のプロファイルなどでは候補から外れて呼び直されるので、
// そのときはソフトウェア形式に落とす
AVPixelFormat pick_hw_format(AVCodecContext* ctx, const AVPixelFormat* fmts) {
    const auto want = static_cast<AVPixelFormat>(reinterpret_cast<intptr_t>(ctx->opaque));
    for (const AVPixelFormat* f = fmts; *f != AV_PIX_FMT_NONE; ++f) {
        if (*f == want) return *f;
    }
    for (const AVPixelFormat* f = fmts; *f != AV_PIX_FMT_NONE; ++f) {
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(*f);
        if (desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
            // シークのたびに呼び直されるので、通知は 1 回だけにする
            static std::atomic<bool> warned{false};
            if (!warned.exchange(true)) {
                std::fprintf(stderr, "この動画はハードウェアデコードできないため、ソフトウェアデコードに切り替えます\n");
            }
            return *f;
        }
    }
    return AV_PIX_FMT_NONE;
}

// VAAPI で使うレンダーノードを選ぶ。NVIDIA の GPU は除外する。nvidia-vaapi-driver はドライバとの
// 組み合わせによってデコード開始時に失敗し、1 スレッドデコードではドライバ内で処理が返らず固まることがあるため、
// NVIDIA では CUDA に任せる
std::string find_vaapi_render_node() {
    namespace fs = std::filesystem;
    std::vector<std::string> nodes;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator("/dev/dri", ec)) {
        std::string name = entry.path().filename().string();
        if (name.rfind("renderD", 0) == 0) nodes.push_back(name);
    }
    std::sort(nodes.begin(), nodes.end());
    for (const auto& name : nodes) {
        fs::path driver = fs::read_symlink(fs::path("/sys/class/drm") / name / "device" / "driver", ec);
        if (ec || driver.filename() == "nvidia") continue;
        return (fs::path("/dev/dri") / name).string();
    }
    return {};
}

// CUDA の初期化は 100ms 前後かかるので、ファイルに依存しないこの処理は起動直後に別スレッドで始める
HwDevice create_hw_device() {
    for (AVHWDeviceType type : kHwDeviceTypes) {
        AVDictionary* opts = nullptr;
        std::string device;
        if (type == AV_HWDEVICE_TYPE_VAAPI) {
            device = find_vaapi_render_node();
            if (device.empty()) {
                std::fprintf(stderr, "vaapi: NVIDIA 以外の GPU が見つからないため使いません\n");
                continue;
            }
            // X11 を経由させない。SDL がメインスレッドで X11 を初期化している最中に別の接続を作るのを避けるため。
            // フレームはシステムメモリへ転送して使うので、表示側との接続は要らない
            av_dict_set(&opts, "connection_type", "drm", 0);
        }
        AVBufferRef* ref = nullptr;
        int r = av_hwdevice_ctx_create(&ref, type, device.empty() ? nullptr : device.c_str(), opts, 0);
        av_dict_free(&opts);
        if (r >= 0) return {ref, type};
        std::fprintf(stderr, "%s は使えません: %s\n", av_hwdevice_get_type_name(type), av_err(r).c_str());
    }
    return {};
}

// 成功したら HW デバイスの種類名を返す。コーデックが非対応なら nullptr
const char* attach_hw_device(AVCodecContext* ctx, const AVCodec* codec, const HwDevice& dev) {
    if (!dev.ref) return nullptr;
    for (int i = 0;; ++i) {
        const AVCodecHWConfig* cfg = avcodec_get_hw_config(codec, i);
        if (!cfg) return nullptr;
        if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) && cfg->device_type == dev.type) {
            ctx->hw_device_ctx = av_buffer_ref(dev.ref);
            if (!ctx->hw_device_ctx) return nullptr;
            ctx->opaque = reinterpret_cast<void*>(static_cast<intptr_t>(cfg->pix_fmt));
            ctx->get_format = pick_hw_format;
            return av_hwdevice_get_type_name(dev.type);
        }
    }
}

// hw_dev を渡したときは HW デコーダとして開く。コーデックが HW 非対応なら nullptr を返す
AVCodecContext* open_decoder(AVStream* st, bool video, const HwDevice* hw_dev) {
    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) {
        std::fprintf(stderr, "デコーダが見つかりません: %s\n", avcodec_get_name(st->codecpar->codec_id));
        return nullptr;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) return nullptr;
    int r = avcodec_parameters_to_context(ctx, st->codecpar);
    if (r >= 0) {
        ctx->pkt_timebase = st->time_base;
        if (video) {
            ctx->thread_count = 0;
            ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
            ctx->flags2 |= AV_CODEC_FLAG2_FAST;
        }
        if (hw_dev && !attach_hw_device(ctx, codec, *hw_dev)) {
            std::fprintf(stderr, "このコーデックは HW デコードできないため、ソフトウェアのまま再生します\n");
            avcodec_free_context(&ctx);
            return nullptr;
        }
        r = avcodec_open2(ctx, codec, nullptr);
    }
    if (r < 0) {
        std::fprintf(stderr, "デコーダを開けません: %s\n", av_err(r).c_str());
        avcodec_free_context(&ctx);
    }
    return ctx;
}

bool open_media(Player& p, const char* path) {
    int r = avformat_open_input(&p.fmt, path, nullptr, nullptr);
    if (r < 0) {
        std::fprintf(stderr, "ファイルを開けません: %s: %s\n", path, av_err(r).c_str());
        return false;
    }
    r = avformat_find_stream_info(p.fmt, nullptr);
    if (r < 0) {
        std::fprintf(stderr, "ストリーム情報を取得できません: %s\n", av_err(r).c_str());
        return false;
    }

    p.vidx = av_find_best_stream(p.fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    // 音楽ファイルのジャケット画像は動画として扱わない
    if (p.vidx >= 0 && (p.fmt->streams[p.vidx]->disposition & AV_DISPOSITION_ATTACHED_PIC)) p.vidx = -1;
    p.aidx = av_find_best_stream(p.fmt, AVMEDIA_TYPE_AUDIO, -1, p.vidx, nullptr, 0);
    if (p.vidx < 0 && p.aidx < 0) {
        std::fprintf(stderr, "再生できるストリームがありません\n");
        return false;
    }
    // 使わないストリーム（字幕・別音声など）はデマックス段階で読み捨てさせる
    for (unsigned i = 0; i < p.fmt->nb_streams; ++i) {
        if ((int)i != p.vidx && (int)i != p.aidx) p.fmt->streams[i]->discard = AVDISCARD_ALL;
    }

    if (p.vidx >= 0) {
        p.vst = p.fmt->streams[p.vidx];
        // HW デバイスの準備（CUDA だと 100ms 前後）を待たず、まずソフトウェアで再生を始める
        p.vdec = open_decoder(p.vst, true, nullptr);
        if (!p.vdec) p.vidx = -1;
        AVRational fr = av_guess_frame_rate(p.fmt, p.vst, nullptr);
        if (fr.num > 0 && fr.den > 0) p.frame_dur = av_q2d(av_inv_q(fr));
    }
    if (p.aidx >= 0) {
        p.ast = p.fmt->streams[p.aidx];
        p.adec = open_decoder(p.ast, false, nullptr);
        if (!p.adec) p.aidx = -1;
    }
    if (p.vidx < 0 && p.aidx < 0) return false;

    p.audio_on = p.aidx >= 0;
    if (p.fmt->start_time != AV_NOPTS_VALUE) p.start_sec = p.fmt->start_time / (double)AV_TIME_BASE;
    if (p.fmt->duration != AV_NOPTS_VALUE) p.duration = p.fmt->duration / (double)AV_TIME_BASE;
    return true;
}

void request_seek(Player& p, double target) {
    double hi = p.duration > 0 ? p.start_sec + p.duration : INFINITY;
    target = std::clamp(target, p.start_sec, hi);
    std::lock_guard<std::mutex> lk(p.seek_m);
    p.seek_target = target;
    p.seek_pending = true;
}

// end が NaN なら、終わったことだけを記録する（フレームが 1 枚も出なかった場合など）
void mark_stream_end(Player& p, bool video, double end, int serial) {
    std::lock_guard<std::mutex> lk(p.end_m);
    (video ? p.video_end : p.audio_end) = end;
    (video ? p.video_end_serial : p.audio_end_serial) = serial;
}

// 再生位置。末尾まで再生し終えたら、そこで止まった値を返す
double media_clock(Player& p) {
    double now = p.clock.get();
    const int serial = p.serial;
    std::lock_guard<std::mutex> lk(p.end_m);
    const bool has_video = p.vidx >= 0, has_audio = p.audio_on;
    if (has_video && p.video_end_serial != serial) return now;
    if (has_audio && p.audio_end_serial != serial) return now;
    double end = -INFINITY;
    if (has_video && std::isfinite(p.video_end)) end = std::max(end, p.video_end);
    if (has_audio && std::isfinite(p.audio_end)) end = std::max(end, p.audio_end);
    return std::isfinite(end) ? std::min(now, end) : now;
}

// 映像・音声とも今の serial で末尾まで出し切り、時計が末尾に届いたか
bool reached_end(Player& p) {
    const int serial = p.serial;
    const bool clock_current = p.clock.serial() == serial;
    const double now = p.clock.get();
    std::lock_guard<std::mutex> lk(p.end_m);
    const bool has_video = p.vidx >= 0, has_audio = p.audio_on;
    if (!has_video && !has_audio) return false;
    if (has_video && p.video_end_serial != serial) return false;
    if (has_audio && p.audio_end_serial != serial) return false;
    double end = -INFINITY;
    if (has_video && std::isfinite(p.video_end)) end = std::max(end, p.video_end);
    if (has_audio && std::isfinite(p.audio_end)) end = std::max(end, p.audio_end);
    // 末尾ちょうどへシークした場合など、1 つも出力せずに終わると時計が合わせ直されないので、それも末尾とみなす
    if (!std::isfinite(end)) return true;
    return clock_current && now >= end;
}

void seek_relative(Player& p, double incr) {
    double base = NAN;
    {
        std::lock_guard<std::mutex> lk(p.seek_m);
        // 連打したとき、未処理のシーク先を起点にして送り幅を積み上げる
        if (p.seek_pending) base = p.seek_target;
    }
    if (std::isnan(base)) base = media_clock(p);
    request_seek(p, base + incr);
}

// target 以前のキーフレームへシークする。MPEG-TS のようにキーフレームの索引が無い形式は時刻で二分探索するため、
// 目標より後のキーフレームに着地することがある（そのままだと目標の手前を出せず、コマ戻しが先へ進んでしまう）。
// その場合は手前へずらして探し直す。確認のために読んだパケットは keep に入れて返す
bool seek_before(Player& p, double target, AVPacket* pkt, std::vector<AVPacket*>& keep) {
    constexpr int kMaxRetry = 8;
    const double tb = p.vidx >= 0 ? av_q2d(p.vst->time_base) : 0.0;
    double pos = target;
    double back = 1.0;
    for (int attempt = 0;; ++attempt) {
        int r = av_seek_frame(p.fmt, -1, (int64_t)(pos * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
        if (r < 0) {
            std::fprintf(stderr, "シークに失敗しました: %s\n", av_err(r).c_str());
            return false;
        }
        // 開始時刻より手前を指定すればファイルの先頭に着地する。そこまで戻した、または探し直しすぎた場合はそれ以上戻らない。
        // 開始時刻ちょうどを指定すると、二分探索が先頭のキーフレームのわずかに後へ着地することがあるため、手前を指定する
        if (p.vidx < 0 || attempt == kMaxRetry || pos < p.start_sec) return true;

        bool late = false;
        bool found_key = false;
        while (!p.quit) {
            r = av_read_frame(p.fmt, pkt);
            if (r < 0) {
                // 終端までキーフレームが無ければ、最後のキーフレームより後（GOP の途中）に着地していて何も出せない
                late = !found_key;
                break;
            }
            const bool key = pkt->stream_index == p.vidx && (pkt->flags & AV_PKT_FLAG_KEY);
            if (key) {
                found_key = true;
                int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
                late = ts != AV_NOPTS_VALUE && ts * tb > target + p.frame_dur * 0.5;
            }
            if (late) {
                av_packet_unref(pkt);
                break;
            }
            AVPacket* owned = av_packet_alloc();
            if (!owned) {
                av_packet_unref(pkt);
                break;
            }
            av_packet_move_ref(owned, pkt);
            keep.push_back(owned);
            if (key) break;
        }
        if (p.quit) return false;
        if (!late) return true;
        for (AVPacket*& k : keep) av_packet_free(&k);
        keep.clear();
        pos -= back;
        back *= 2;
    }
}

void demux_thread(Player& p) {
    AVPacket* pkt = av_packet_alloc();
    if (!pkt) return;
    std::vector<AVPacket*> keep;
    bool eof = false;
    while (!p.quit) {
        double target = NAN;
        {
            std::lock_guard<std::mutex> lk(p.seek_m);
            if (p.seek_pending) {
                target = p.seek_target;
                p.seek_pending = false;
            }
        }
        if (!std::isnan(target)) {
            // 目標以前のキーフレームへ戻り、そこから目標までのフレームはデコーダ側で捨てる。
            // キーフレーム単位で止めると、キーフレーム間隔の長い動画で狙った位置に行けない
            if (seek_before(p, target, pkt, keep)) {
                // serial より先に書く。新しい serial を見たスレッドが必ずこの値を読めるようにするため
                p.drop_until = target;
                ++p.serial;
                p.vq.flush();
                p.aq.flush();
                eof = false;
                for (AVPacket* k : keep) {
                    if (k->stream_index == p.vidx) {
                        p.vq.push(k, p.serial);
                    } else if (k->stream_index == p.aidx && p.audio_on) {
                        p.aq.push(k, p.serial);
                    } else {
                        av_packet_free(&k);
                    }
                }
            } else {
                for (AVPacket*& k : keep) av_packet_free(&k);
            }
            keep.clear();
        }

        bool video_full = p.vidx < 0 || p.vq.size() >= kMinPackets;
        bool audio_full = !p.audio_on || p.aq.size() >= kMinPackets;
        if (eof || p.vq.bytes() + p.aq.bytes() > kMaxQueueBytes || (video_full && audio_full)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        int r = av_read_frame(p.fmt, pkt);
        if (r < 0) {
            if (r != AVERROR_EOF) std::fprintf(stderr, "読み込みエラー: %s\n", av_err(r).c_str());
            int s = p.serial;
            if (p.vidx >= 0) p.vq.push(nullptr, s);
            if (p.audio_on) p.aq.push(nullptr, s);
            eof = true;
            continue;
        }
        PacketQueue* q = nullptr;
        if (pkt->stream_index == p.vidx) q = &p.vq;
        else if (pkt->stream_index == p.aidx && p.audio_on) q = &p.aq;
        if (!q) {
            av_packet_unref(pkt);
            continue;
        }
        AVPacket* owned = av_packet_alloc();
        if (!owned) {
            av_packet_unref(pkt);
            continue;
        }
        av_packet_move_ref(owned, pkt);
        q->push(owned, p.serial);
    }
    av_packet_free(&pkt);
}

// HW デコードしたフレームはメインスレッドでそのまま扱えないので、ここでシステムメモリへ転送する。
// 転送は表示するフレームだけに行い、シーク時に読み飛ばすフレームでは行わない
bool download_frame(AVFrame* src, AVFrame* dst) {
    if (!src->hw_frames_ctx) {
        av_frame_move_ref(dst, src);
        return true;
    }
    int r = av_hwframe_transfer_data(dst, src, 0);
    if (r >= 0) r = av_frame_copy_props(dst, src);
    av_frame_unref(src);
    if (r < 0) {
        std::fprintf(stderr, "HW フレームを転送できません: %s\n", av_err(r).c_str());
        av_frame_unref(dst);
        return false;
    }
    return true;
}

void video_thread(Player& p) {
    AVFrame* fr = av_frame_alloc();
    if (!fr) return;
    AVFrame* sw = av_frame_alloc();
    if (!sw) {
        av_frame_free(&fr);
        return;
    }
    // 目標時刻が最終フレームより後だった場合に何も映らないのを避けるため、最後に捨てたフレームを持っておく
    AVFrame* held = av_frame_alloc();
    if (!held) {
        av_frame_free(&sw);
        av_frame_free(&fr);
        return;
    }
    bool pushed = false;
    double pushed_pts = NAN;  // この世代で最後に送ったフレームの時刻
    double held_pts = NAN;
    int dec_serial = -1;
    double drop_until = -INFINITY;
    double last_pts = NAN;
    const double tb = av_q2d(p.vst->time_base);
    // HW デバイスの準備ができたら開いておき、次のキーフレームで差し替える
    AVCodecContext* hw_next = nullptr;
    bool hw_waiting = p.hw_future.valid();

    // デコーダから出てくるフレームを全部受け取ってキューへ送る。終了要求で false。
    // at_stream_end は本当の終端のときだけ true にする。デコーダ切り替えの出し切りで held を出さないため
    auto receive_frames = [&](bool at_stream_end) -> bool {
        int r;
        while ((r = avcodec_receive_frame(p.vdec, fr)) == 0) {
            double pts;
            if (fr->best_effort_timestamp != AV_NOPTS_VALUE) pts = fr->best_effort_timestamp * tb;
            else pts = std::isnan(last_pts) ? p.start_sec : last_pts + p.frame_dur;
            last_pts = pts;
            if (pts + p.frame_dur * 0.5 < drop_until) {
                av_frame_unref(held);
                av_frame_move_ref(held, fr);
                held_pts = pts;
                continue;
            }
            if (!download_frame(fr, sw)) continue;
            pushed = true;
            pushed_pts = pts;
            if (!p.fq.push(sw, pts, dec_serial)) return false;
        }
        if (r == AVERROR_EOF && at_stream_end && !pushed && held->buf[0]) {
            pushed = true;
            pushed_pts = held_pts;
            if (download_frame(held, sw) && !p.fq.push(sw, held_pts, dec_serial)) return false;
        }
        if (r == AVERROR_EOF && at_stream_end) {
            mark_stream_end(p, true, std::isnan(pushed_pts) ? NAN : pushed_pts + p.frame_dur, dec_serial);
        } else if (r != AVERROR(EAGAIN) && r != AVERROR_EOF) {
            std::fprintf(stderr, "映像デコードエラー: %s\n", av_err(r).c_str());
        }
        return true;
    };

    PacketQueue::Entry e{};
    while (p.vq.pop(e, true)) {
        if (e.serial != p.serial) {
            av_packet_free(&e.pkt);
            continue;
        }
        if (hw_waiting && p.hw_future.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            hw_waiting = false;
            HwDevice hw = p.hw_future.get();
            p.hw_device = hw.ref;
            if (hw.ref) hw_next = open_decoder(p.vst, true, &hw);
        }
        // キーフレームからなら新しいデコーダでも欠けずに続きを出せる
        if (hw_next && e.pkt && (e.pkt->flags & AV_PKT_FLAG_KEY)) {
            if (e.serial == dec_serial) {
                // 同じ世代なら、旧デコーダが抱えている（並べ替え待ちの）フレームを出し切ってから替える
                avcodec_send_packet(p.vdec, nullptr);
                if (!receive_frames(false)) {
                    av_packet_free(&e.pkt);
                    break;
                }
            }
            avcodec_free_context(&p.vdec);
            p.vdec = hw_next;
            hw_next = nullptr;
            std::fprintf(stderr, "映像デコード: %s に切り替えました\n",
                         av_hwdevice_get_type_name(((AVHWDeviceContext*)p.hw_device->data)->type));
        }
        if (e.serial != dec_serial) {
            avcodec_flush_buffers(p.vdec);
            dec_serial = e.serial;
            drop_until = p.drop_until;
            last_pts = NAN;
            pushed = false;
            pushed_pts = NAN;
            av_frame_unref(held);
        }
        int r = avcodec_send_packet(p.vdec, e.pkt);
        av_packet_free(&e.pkt);
        if (r < 0 && r != AVERROR_EOF) std::fprintf(stderr, "映像デコードエラー: %s\n", av_err(r).c_str());
        if (!receive_frames(true)) break;
    }
    avcodec_free_context(&hw_next);
    av_frame_free(&held);
    av_frame_free(&sw);
    av_frame_free(&fr);
}

// 受け取った音声フレームをデバイス形式（float ステレオ）に変換して abuf に詰める
bool convert_audio(Player& p, AVFrame* f) {
    if (f->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
        int n = f->ch_layout.nb_channels;
        av_channel_layout_uninit(&f->ch_layout);
        av_channel_layout_default(&f->ch_layout, n);
    }
    if (!p.swr || f->format != p.swr_fmt || f->sample_rate != p.swr_rate ||
        av_channel_layout_compare(&f->ch_layout, &p.swr_layout) != 0) {
        swr_free(&p.swr);
        AVChannelLayout out = AV_CHANNEL_LAYOUT_STEREO;
        int r = swr_alloc_set_opts2(&p.swr, &out, AV_SAMPLE_FMT_FLT, p.aspec.freq, &f->ch_layout,
                                    (AVSampleFormat)f->format, f->sample_rate, 0, nullptr);
        if (r >= 0) r = swr_init(p.swr);
        if (r < 0) {
            std::fprintf(stderr, "音声変換の初期化に失敗しました: %s\n", av_err(r).c_str());
            swr_free(&p.swr);
            return false;
        }
        av_channel_layout_uninit(&p.swr_layout);
        av_channel_layout_copy(&p.swr_layout, &f->ch_layout);
        p.swr_fmt = f->format;
        p.swr_rate = f->sample_rate;
    }
    int max_out = swr_get_out_samples(p.swr, f->nb_samples);
    if (max_out < 0) return false;
    p.abuf.resize((size_t)max_out * 2);
    uint8_t* out[] = {reinterpret_cast<uint8_t*>(p.abuf.data())};
    int n = swr_convert(p.swr, out, max_out, const_cast<const uint8_t**>(f->extended_data), f->nb_samples);
    if (n < 0) {
        std::fprintf(stderr, "音声変換に失敗しました: %s\n", av_err(n).c_str());
        return false;
    }
    p.abuf_len = (size_t)n * 2;
    p.abuf_pos = 0;
    p.abuf_serial = p.adec_serial;
    double pts = f->pts != AV_NOPTS_VALUE ? f->pts * av_q2d(p.ast->time_base) : p.audio_end_pts;
    p.audio_end_pts = pts + (double)f->nb_samples / f->sample_rate;
    return true;
}

// 次の音声データを abuf に用意する。手元に無ければ待たずに false を返す
bool audio_decode(Player& p) {
    for (;;) {
        int r = avcodec_receive_frame(p.adec, p.aframe);
        if (r == 0) {
            AVFrame* f = p.aframe;
            bool before_target = f->pts != AV_NOPTS_VALUE && f->sample_rate > 0 &&
                                 f->pts * av_q2d(p.ast->time_base) + (double)f->nb_samples / f->sample_rate <=
                                     p.audio_drop_until;
            bool ok = !before_target && p.adec_serial == p.serial && convert_audio(p, f);
            av_frame_unref(p.aframe);
            if (ok) return true;
            continue;
        }
        if (r == AVERROR_EOF && p.adec_serial == p.serial) mark_stream_end(p, false, p.audio_end_pts, p.adec_serial);
        if (r == AVERROR_EOF && p.vidx < 0 && p.adec_serial == p.serial && p.clock.serial() != p.adec_serial &&
            std::isfinite(p.audio_drop_until)) {
            // 音声のみで末尾を越えてシークすると全フレームが捨てられ時計が古いまま残るので、シーク先に合わせる
            p.clock.set(p.audio_drop_until, p.adec_serial, now_sec());
        } else if (r != AVERROR(EAGAIN) && r != AVERROR_EOF) {
            std::fprintf(stderr, "音声デコードエラー: %s\n", av_err(r).c_str());
        }
        PacketQueue::Entry e{};
        if (!p.aq.pop(e, false)) return false;
        if (e.serial != p.serial) {
            av_packet_free(&e.pkt);
            continue;
        }
        if (e.serial != p.adec_serial) {
            avcodec_flush_buffers(p.adec);
            p.adec_serial = e.serial;
            p.audio_drop_until = p.drop_until;
            p.audio_end_pts = NAN;
        }
        r = avcodec_send_packet(p.adec, e.pkt);
        av_packet_free(&e.pkt);
        if (r < 0 && r != AVERROR_EOF) std::fprintf(stderr, "音声デコードエラー: %s\n", av_err(r).c_str());
    }
}

void audio_callback(void* userdata, Uint8* stream, int len) {
    Player& p = *static_cast<Player*>(userdata);
    const double called_at = now_sec();
    float* out = reinterpret_cast<float*>(stream);
    size_t n = (size_t)len / sizeof(float);
    const float vol = p.volume;
    bool produced = false;
    while (n > 0) {
        if (p.abuf_serial != p.serial || p.abuf_pos >= p.abuf_len) {
            if (!audio_decode(p)) {
                std::fill(out, out + n, 0.0f);
                break;
            }
            continue;
        }
        size_t k = std::min(n, p.abuf_len - p.abuf_pos);
        const float* src = p.abuf.data() + p.abuf_pos;
        for (size_t i = 0; i < k; ++i) out[i] = src[i] * vol;
        out += k;
        n -= k;
        p.abuf_pos += k;
        produced = true;
    }
    // 無音で埋めた回は時計を更新しない。古い値で止めるより経過時間で進めた方が映像が止まらない
    if (produced && p.abuf_serial == p.serial && !std::isnan(p.audio_end_pts)) {
        const double rate = p.aspec.freq * 2.0;
        double buffered = (p.abuf_len - p.abuf_pos) / rate;
        // SDL 側にも 2 バッファ分ほど溜まっている
        double hw = 2.0 * p.aspec.samples / p.aspec.freq;
        p.clock.set(p.audio_end_pts - buffered - hw, p.abuf_serial, called_at);
    }
}

bool open_audio(Player& p) {
    p.aframe = av_frame_alloc();
    if (!p.aframe) return false;
    SDL_AudioSpec want{};
    want.freq = p.adec->sample_rate > 0 ? p.adec->sample_rate : 48000;
    want.format = AUDIO_F32SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = audio_callback;
    want.userdata = &p;
    p.adev = SDL_OpenAudioDevice(nullptr, 0, &want, &p.aspec, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (!p.adev) {
        std::fprintf(stderr, "音声デバイスを開けません（音声なしで再生します）: %s\n", SDL_GetError());
        return false;
    }
    return true;
}

// シークバーのドラッグ中に出すサムネイルを作る。再生用とは別にファイルを開き直し、
// 再生中のデコーダや読み込み位置に影響を与えないようにする。
// サムネイルは 1 秒単位で作って覚えておき、同じ秒をもう一度要求されたら即座に返す
class Thumbnailer {
public:
    Thumbnailer(std::string path, int stream_index, double start_sec, double frame_dur)
        : path_(std::move(path)), idx_(stream_index), start_(start_sec), frame_dur_(frame_dur) {
        th_ = std::thread(&Thumbnailer::run, this);
    }

    ~Thumbnailer() {
        {
            std::lock_guard<std::mutex> lk(m_);
            quit_ = true;
        }
        cv_.notify_all();
        th_.join();
        av_frame_free(&ready_);
    }

    // 古い要求は捨て、最後の要求だけを処理する
    void request(double target) {
        {
            std::lock_guard<std::mutex> lk(m_);
            target_ = target;
            has_request_ = true;
        }
        cv_.notify_one();
    }

    // 新しいサムネイル（yuv420p）があれば渡す。受け取った側が av_frame_free する
    AVFrame* take() {
        std::lock_guard<std::mutex> lk(m_);
        AVFrame* f = ready_;
        ready_ = nullptr;
        return f;
    }

private:
    struct Cached {
        AVFrame* thumb;
        uint64_t last_use;
    };

    bool interrupted() {
        std::lock_guard<std::mutex> lk(m_);
        return quit_ || has_request_;
    }

    bool open() {
        int r = avformat_open_input(&fmt_, path_.c_str(), nullptr, nullptr);
        if (r >= 0) r = avformat_find_stream_info(fmt_, nullptr);
        if (r < 0 || idx_ >= (int)fmt_->nb_streams) {
            std::fprintf(stderr, "サムネイル用にファイルを開けません: %s\n", av_err(r).c_str());
            return false;
        }
        for (unsigned i = 0; i < fmt_->nb_streams; ++i) {
            if ((int)i != idx_) fmt_->streams[i]->discard = AVDISCARD_ALL;
        }
        st_ = fmt_->streams[idx_];
        tb_ = av_q2d(st_->time_base);
        const AVCodec* codec = avcodec_find_decoder(st_->codecpar->codec_id);
        dec_ = codec ? avcodec_alloc_context3(codec) : nullptr;
        if (!dec_) return false;
        r = avcodec_parameters_to_context(dec_, st_->codecpar);
        if (r >= 0) {
            dec_->pkt_timebase = st_->time_base;
            dec_->thread_count = 0;
            dec_->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
            dec_->flags2 |= AV_CODEC_FLAG2_FAST;
            // 小さく縮めて見せるだけなので、ループフィルタを省いて目標フレームまでのデコードを速める
            dec_->skip_loop_filter = AVDISCARD_ALL;
            r = avcodec_open2(dec_, codec, nullptr);
        }
        if (r < 0) {
            std::fprintf(stderr, "サムネイル用のデコーダを開けません: %s\n", av_err(r).c_str());
            return false;
        }
        AVRational sar = av_guess_sample_aspect_ratio(fmt_, st_, nullptr);
        double aspect = (double)dec_->width * (sar.num > 0 && sar.den > 0 ? av_q2d(sar) : 1.0) /
                        std::max(1, dec_->height);
        thumb_w_ = kThumbWidth;
        // yuv420p の色差は 2 画素単位なので偶数にそろえる
        thumb_h_ = std::max(2, (int)std::lround(kThumbWidth / std::max(aspect, 0.01)) & ~1);
        pkt_ = av_packet_alloc();
        frame_ = av_frame_alloc();
        return pkt_ && frame_;
    }

    AVFrame* make_thumb(const AVFrame* f) {
        sws_ = sws_getCachedContext(sws_, f->width, f->height, (AVPixelFormat)f->format, thumb_w_, thumb_h_,
                                    AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
        AVFrame* out = av_frame_alloc();
        if (!sws_ || !out) {
            std::fprintf(stderr, "サムネイルを縮小できません\n");
            av_frame_free(&out);
            return nullptr;
        }
        out->format = AV_PIX_FMT_YUV420P;
        out->width = thumb_w_;
        out->height = thumb_h_;
        int r = av_frame_get_buffer(out, 0);
        if (r < 0) {
            std::fprintf(stderr, "サムネイルのバッファを確保できません: %s\n", av_err(r).c_str());
            av_frame_free(&out);
            return nullptr;
        }
        sws_scale(sws_, f->data, f->linesize, 0, f->height, out->data, out->linesize);
        return out;
    }

    void publish(const AVFrame* thumb, int key) {
        // ドラッグで同じ秒の要求が続いたとき、同じ絵を何度も転送しない
        if (key >= 0 && key == published_key_) return;
        AVFrame* copy = av_frame_clone(thumb);
        if (!copy) return;
        published_key_ = key;
        std::lock_guard<std::mutex> lk(m_);
        av_frame_free(&ready_);
        ready_ = copy;
    }

    AVFrame* lookup(int key) {
        auto it = cache_.find(key);
        if (it == cache_.end()) return nullptr;
        it->second.last_use = ++use_counter_;
        return it->second.thumb;
    }

    void store(int key, AVFrame* thumb) {
        auto it = cache_.find(key);
        if (it != cache_.end()) {
            av_frame_free(&it->second.thumb);
            it->second = {thumb, ++use_counter_};
            return;
        }
        if (cache_.size() >= kThumbCacheMax) {
            auto oldest = std::min_element(cache_.begin(), cache_.end(), [](const auto& a, const auto& b) {
                return a.second.last_use < b.second.last_use;
            });
            av_frame_free(&oldest->second.thumb);
            cache_.erase(oldest);
        }
        cache_.emplace(key, Cached{thumb, ++use_counter_});
    }

    // フレームが k 秒ちょうどの位置を受け持っていれば、その秒のサムネイルとして覚える
    void cache_if_second_boundary(const AVFrame* f, double pts) {
        double slot_begin = pts - frame_dur_ * 0.5 - start_;
        int key = (int)std::ceil(slot_begin);
        if (key < 0 || key >= slot_begin + frame_dur_ || cache_.count(key)) return;
        if (AVFrame* thumb = make_thumb(f)) store(key, thumb);
    }

    void seek_to(double t) {
        int r = av_seek_frame(fmt_, idx_, (int64_t)(t / tb_), AVSEEK_FLAG_BACKWARD);
        if (r < 0) std::fprintf(stderr, "サムネイル位置へシークできません: %s\n", av_err(r).c_str());
        avcodec_flush_buffers(dec_);
        dec_pos_ = -INFINITY;
        positioned_ = r >= 0;
    }

    // シークし直すより、今の位置から続けてデコードした方が安く済むか
    bool can_continue_to(double t) {
        if (!positioned_ || dec_pos_ >= t) return false;
        int i = av_index_search_timestamp(st_, (int64_t)(t / tb_), AVSEEK_FLAG_BACKWARD);
        const AVIndexEntry* e = i >= 0 ? avformat_index_get_entry(st_, i) : nullptr;
        // シーク先になるキーフレームを既に越えていれば、そこから戻ってやり直すのは無駄
        if (e) return dec_pos_ >= e->timestamp * tb_ - frame_dur_ * 0.5;
        return t - dec_pos_ < 2.0;
    }

    // t の位置まで前へデコードし、途中の秒の区切りをすべて覚える。新しい要求が来たら false
    bool decode_until(double t, int key, bool publish_target, bool publish_first) {
        for (;;) {
            if (interrupted()) return false;
            int rr = av_read_frame(fmt_, pkt_);
            if (rr >= 0 && pkt_->stream_index != idx_) {
                av_packet_unref(pkt_);
                continue;
            }
            int r = avcodec_send_packet(dec_, rr >= 0 ? pkt_ : nullptr);
            av_packet_unref(pkt_);
            if (r < 0 && r != AVERROR_EOF && r != AVERROR(EAGAIN)) {
                std::fprintf(stderr, "サムネイルのデコードエラー: %s\n", av_err(r).c_str());
            }
            while (avcodec_receive_frame(dec_, frame_) == 0) {
                double pts = frame_->best_effort_timestamp != AV_NOPTS_VALUE ? frame_->best_effort_timestamp * tb_
                                                                              : dec_pos_ + frame_dur_;
                dec_pos_ = pts;
                cache_if_second_boundary(frame_, pts);
                bool reached = pts + frame_dur_ * 0.5 >= t;
                if (reached && !lookup(key)) {
                    if (AVFrame* thumb = make_thumb(frame_)) store(key, thumb);
                }
                if (reached) {
                    if (publish_target) {
                        if (AVFrame* thumb = lookup(key)) publish(thumb, key);
                    }
                    av_frame_unref(frame_);
                    return true;
                }
                if (publish_first) {
                    // 目標まで時間がかかるかもしれないので、まず手前のキーフレームを見せておく
                    if (AVFrame* thumb = make_thumb(frame_)) {
                        publish(thumb, -1);
                        av_frame_free(&thumb);
                    }
                    publish_first = false;
                }
                av_frame_unref(last_);
                av_frame_move_ref(last_, frame_);
            }
            if (rr < 0) {
                // 目標が最終フレームより後なら、最後のフレームで代用する
                if (last_->buf[0] && !lookup(key)) {
                    if (AVFrame* thumb = make_thumb(last_)) store(key, thumb);
                }
                if (publish_target) {
                    if (AVFrame* thumb = lookup(key)) publish(thumb, key);
                }
                // 吐き出し済みのデコーダは続きに使えない
                positioned_ = false;
                return true;
            }
        }
    }

    void serve(double target) {
        int key = std::max(0, (int)std::lround(target - start_));
        if (AVFrame* thumb = lookup(key)) {
            publish(thumb, key);
        } else {
            double t = start_ + key;
            bool fresh_seek = !can_continue_to(t);
            if (fresh_seek) {
                seek_to(t);
                if (!positioned_) return;
                av_frame_unref(last_);
            }
            if (!decode_until(t, key, true, fresh_seek)) return;
        }
        // 手を止めている間に先の数秒を作っておく。新しい要求が来たら中断される
        for (int k = key + 1; k <= key + kThumbPrefetch; ++k) {
            if (lookup(k)) continue;
            double t = start_ + k;
            if (!can_continue_to(t)) break;
            if (!decode_until(t, k, false, false)) return;
        }
    }

    void run() {
        bool ok = open();
        last_ = av_frame_alloc();
        ok = ok && last_;
        for (;;) {
            double target;
            {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait(lk, [&] { return quit_ || has_request_; });
                if (quit_) break;
                target = target_;
                has_request_ = false;
            }
            if (ok) serve(target);
        }
        for (auto& kv : cache_) av_frame_free(&kv.second.thumb);
        cache_.clear();
        sws_freeContext(sws_);
        av_frame_free(&frame_);
        av_frame_free(&last_);
        av_packet_free(&pkt_);
        avcodec_free_context(&dec_);
        avformat_close_input(&fmt_);
    }

    const std::string path_;
    const int idx_;
    const double start_;
    const double frame_dur_;
    AVFormatContext* fmt_ = nullptr;
    AVStream* st_ = nullptr;
    double tb_ = 0.0;
    AVCodecContext* dec_ = nullptr;
    SwsContext* sws_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVFrame* frame_ = nullptr;
    AVFrame* last_ = nullptr;
    int thumb_w_ = kThumbWidth;
    int thumb_h_ = kThumbWidth * 9 / 16;
    // デコーダの現在位置（最後に出てきたフレームの時刻）。positioned_ が false なら続きに使えない
    double dec_pos_ = -INFINITY;
    bool positioned_ = false;
    std::unordered_map<int, Cached> cache_;
    uint64_t use_counter_ = 0;
    int published_key_ = -2;

    std::mutex m_;
    std::condition_variable cv_;
    bool quit_ = false;
    bool has_request_ = false;
    double target_ = 0.0;
    AVFrame* ready_ = nullptr;
    std::thread th_;
};

// 画面に出す再生位置（絶対時刻）。シークを受け付けてから新しい位置の映像・音声が出るまでは
// 時計がまだ古い位置を指しているので、その間はシーク先を返す。でないと離した直後につまみが一瞬戻る
double display_pos(Player& p) {
    {
        std::lock_guard<std::mutex> lk(p.seek_m);
        if (p.seek_pending) return p.seek_target;
    }
    double last_target = p.drop_until;
    if (std::isfinite(last_target) && p.clock.serial() != p.serial) return last_target;
    return media_clock(p);
}

struct Drag {
    bool active = false;
    double frac = 0.0;  // バー上の位置（0〜1）
};

// OpenGL の関数は SDL 経由で実行時に取り出す。libGL を直接リンクしないので依存が増えない
#define GL_FUNCS(X)                                                                                            \
    X(glGetError) X(glViewport) X(glClearColor) X(glClear) X(glEnable) X(glBlendFuncSeparate) X(glPixelStorei) \
    X(glGenTextures) X(glDeleteTextures) X(glBindTexture) X(glActiveTexture) X(glTexParameteri)              \
    X(glTexImage2D) X(glTexSubImage2D) X(glCreateShader) X(glShaderSource) X(glCompileShader)                \
    X(glGetShaderiv) X(glGetShaderInfoLog) X(glDeleteShader) X(glCreateProgram) X(glAttachShader)            \
    X(glLinkProgram) X(glGetProgramiv) X(glGetProgramInfoLog) X(glDeleteProgram) X(glUseProgram)             \
    X(glGetUniformLocation) X(glUniform1i) X(glUniform2f) X(glUniform2i) X(glUniform3fv) X(glUniform4f) X(glUniform4fv) X(glUniform2fv) \
    X(glUniformMatrix3fv) X(glGenVertexArrays) X(glBindVertexArray) X(glDeleteVertexArrays) X(glGenBuffers)  \
    X(glBindBuffer) X(glBufferData) X(glDeleteBuffers) X(glVertexAttribPointer)                              \
    X(glEnableVertexAttribArray) X(glDrawArrays) X(glUniform1f) X(glGenFramebuffers) X(glBindFramebuffer)       \
    X(glFramebufferTexture2D) X(glCheckFramebufferStatus) X(glDeleteFramebuffers)

struct GlApi {
#define X(name) decltype(&::name) name = nullptr;
    GL_FUNCS(X)
#undef X
};
GlApi gl;

bool load_gl() {
#define X(name)                                                                       \
    gl.name = reinterpret_cast<decltype(gl.name)>(SDL_GL_GetProcAddress(#name));     \
    if (!gl.name) {                                                                   \
        std::fprintf(stderr, "OpenGL の関数 %s を取得できません\n", #name);             \
        return false;                                                                 \
    }
    GL_FUNCS(X)
#undef X
    return true;
}

constexpr const char* kUiVertexShader = R"(#version 330 core
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec4 a_color;
uniform vec2 u_viewport;
out vec4 v_color;
void main() {
    gl_Position = vec4(a_pos.x / u_viewport.x * 2.0 - 1.0, 1.0 - a_pos.y / u_viewport.y * 2.0, 0.0, 1.0);
    v_color = a_color;
}
)";

constexpr const char* kUiFragmentShader = R"(#version 330 core
in vec4 v_color;
out vec4 o_color;
void main() { o_color = v_color; }
)";

// 頂点データを持たず、gl_VertexID から描画先の四角形の 4 隅を作る
constexpr const char* kVideoVertexShader = R"(#version 330 core
uniform vec2 u_viewport;
uniform vec4 u_dst;       // 描画先の x, y, 幅, 高さ（画素）
uniform vec2 u_src_size;  // 輝度面の幅と高さ
uniform vec4 u_map;       // 回転・反転（Orient の m と off）
uniform vec2 u_map_off;
out vec2 v_pos;           // 輝度面の画素座標（画素 i の中心が i + 0.5）
void main() {
    vec2 corner = vec2(gl_VertexID & 1, gl_VertexID >> 1);
    vec2 p = u_dst.xy + corner * u_dst.zw;
    gl_Position = vec4(p.x / u_viewport.x * 2.0 - 1.0, 1.0 - p.y / u_viewport.y * 2.0, 0.0, 1.0);
    v_pos = vec2(dot(u_map.xy, corner) + u_map_off.x, dot(u_map.zw, corner) + u_map_off.y) * u_src_size;
}
)";

// 動画本体は Lanczos3（a = 3）を横と縦の 2 回に分けて掛ける（1 画素あたり 6×6 点 → 6＋6 点）。
// 縮小時はカーネルを縮小率ぶん広げてモアレを抑える（広げるのは 2 倍まで。タップ数が増えすぎるため）
constexpr const char* kLanczosGlsl = R"(
const float PI = 3.14159265358979;
float lanczos3(float x) {
    x = abs(x);
    if (x < 1e-5) return 1.0;
    if (x >= 3.0) return 0.0;
    float a = PI * x;
    return 3.0 * sin(a) * sin(a / 3.0) / (a * a);
}
// t の 1 行（横）または 1 列（縦）に沿って pos の位置を補間する。
// line は固定する側の座標、horizontal で向きを選ぶ
vec2 lanczos_1d(sampler2D t, float pos, int line, bool horizontal, float ks, int r) {
    ivec2 size = textureSize(t, 0);
    int n = horizontal ? size.x : size.y;
    pos -= 0.5;
    float base = floor(pos);
    float f = pos - base;
    vec2 sum = vec2(0.0);
    float wsum = 0.0;
    for (int i = 0; i < 2 * r; ++i) {
        float w = lanczos3((float(i - r + 1) - f) / ks);
        int k = clamp(int(base) + i - r + 1, 0, n - 1);
        sum += w * texelFetch(t, horizontal ? ivec2(k, line) : ivec2(line, k), 0).rg;
        wsum += w;
    }
    return sum / wsum;
}
)";

// 1 回目: 横方向だけ補間し、出力の幅 × 元の行数の中間テクスチャに書く
constexpr const char* kPassVertexShader = R"(#version 330 core
void main() {
    vec2 corner = vec2(gl_VertexID & 1, gl_VertexID >> 1);
    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
)";

constexpr const char* kHorizontalFragmentShader = R"(
out vec4 o_color;
uniform sampler2D u_y;
uniform sampler2D u_c1;
uniform sampler2D u_c2;
uniform int u_nv12;
uniform int u_chroma;   // 0 なら輝度、1 なら色差を処理する
uniform float u_step;   // 出力 1 画素あたりの輝度画素数
uniform float u_shift;  // 色差の標本位置の横のずれ（色差面の画素単位）
uniform float u_ks;
uniform int u_r;
void main() {
    float x = gl_FragCoord.x * u_step;
    int row = int(gl_FragCoord.y);
    if (u_chroma == 0) {
        o_color = vec4(lanczos_1d(u_y, x, row, true, u_ks, u_r).r, 0.0, 0.0, 1.0);
    } else {
        float cx = x * 0.5 + u_shift;
        vec2 c = u_nv12 != 0 ? lanczos_1d(u_c1, cx, row, true, u_ks, u_r)
                             : vec2(lanczos_1d(u_c1, cx, row, true, u_ks, u_r).r,
                                    lanczos_1d(u_c2, cx, row, true, u_ks, u_r).r);
        o_color = vec4(c, 0.0, 1.0);
    }
}
)";

// 2 回目: 中間テクスチャを縦方向に補間し、RGB にして画面に描く。
// 頂点シェーダーは kVideoVertexShader を使い、v_pos は（中間テクスチャの列, 輝度面の行座標）になる
constexpr const char* kVerticalFragmentShader = R"(
in vec2 v_pos;
out vec4 o_color;
uniform sampler2D u_ty;
uniform sampler2D u_tc;
uniform float u_ks_y;
uniform float u_ks_c;
uniform int u_r_y;
uniform int u_r_c;
uniform float u_shift;  // 色差の標本位置の縦のずれ
uniform mat3 u_matrix;
uniform vec3 u_offset;
void main() {
    int col = int(v_pos.x);
    float y = lanczos_1d(u_ty, v_pos.y, col, false, u_ks_y, u_r_y).r;
    vec2 uv = lanczos_1d(u_tc, v_pos.y * 0.5 + u_shift, col, false, u_ks_c, u_r_c);
    // Lanczos の負のローブで範囲外になる分はここで切る
    o_color = vec4(clamp(u_matrix * (vec3(y, uv) - u_offset), 0.0, 1.0), 1.0);
}
)";

// 1 回で縦横を補間する版。サムネイルの双線形表示と、Lanczos の結果の検証に使う
constexpr const char* kVideoFragmentShader = R"(#version 330 core
in vec2 v_pos;
out vec4 o_color;
uniform sampler2D u_y;
uniform sampler2D u_c1;  // yuv420p では U、NV12 では UV
uniform sampler2D u_c2;  // yuv420p の V
uniform int u_nv12;
uniform int u_lanczos;   // 0 なら双線形（サムネイル用）
uniform vec2 u_ks_y;     // カーネルの広げ率（拡大時は 1）
uniform vec2 u_ks_c;
uniform ivec2 u_r_y;     // 片側のタップ数
uniform ivec2 u_r_c;
uniform vec2 u_chroma_shift;
uniform mat3 u_matrix;
uniform vec3 u_offset;

const float PI = 3.14159265358979;
const int MAX_TAPS = 12;

float kernel(float x) {
    x = abs(x);
    if (u_lanczos == 0) return max(0.0, 1.0 - x);
    if (x < 1e-5) return 1.0;
    if (x >= 3.0) return 0.0;
    float a = PI * x;
    return 3.0 * sin(a) * sin(a / 3.0) / (a * a);
}

// 縦横に分けて重みを先に求め、2 次元の畳み込みを行う
vec2 filtered(sampler2D t, vec2 pos, vec2 ks, ivec2 r) {
    ivec2 size = textureSize(t, 0);
    pos -= 0.5;
    vec2 base = floor(pos);
    vec2 f = pos - base;
    float wx[MAX_TAPS];
    float wy[MAX_TAPS];
    float sx = 0.0;
    float sy = 0.0;
    for (int i = 0; i < 2 * r.x; ++i) {
        wx[i] = kernel((float(i - r.x + 1) - f.x) / ks.x);
        sx += wx[i];
    }
    for (int j = 0; j < 2 * r.y; ++j) {
        wy[j] = kernel((float(j - r.y + 1) - f.y) / ks.y);
        sy += wy[j];
    }
    ivec2 b = ivec2(base) - r + 1;
    vec2 sum = vec2(0.0);
    for (int j = 0; j < 2 * r.y; ++j) {
        int y = clamp(b.y + j, 0, size.y - 1);
        vec2 row = vec2(0.0);
        for (int i = 0; i < 2 * r.x; ++i) {
            row += wx[i] * texelFetch(t, ivec2(clamp(b.x + i, 0, size.x - 1), y), 0).rg;
        }
        sum += wy[j] * row;
    }
    return sum / (sx * sy);
}

void main() {
    float y = filtered(u_y, v_pos, u_ks_y, u_r_y).r;
    vec2 cpos = v_pos * 0.5 + u_chroma_shift;
    vec2 uv = u_nv12 != 0 ? filtered(u_c1, cpos, u_ks_c, u_r_c)
                          : vec2(filtered(u_c1, cpos, u_ks_c, u_r_c).r, filtered(u_c2, cpos, u_ks_c, u_r_c).r);
    // Lanczos の負のローブで範囲外になる分はここで切る
    o_color = vec4(clamp(u_matrix * (vec3(y, uv) - u_offset), 0.0, 1.0), 1.0);
}
)";

// YUV→RGB の変換係数と、色差の標本位置
struct YuvColor {
    float matrix[9] = {1, 1, 1, 0, 0, 0, 0, 0, 0};  // 列優先（GLSL の mat3 と同じ並び）
    float offset[3] = {0, 0, 0};
    float chroma_shift[2] = {0, 0};  // 色差面の画素単位
};

bool is_yuvj(int fmt) {
    return fmt == AV_PIX_FMT_YUVJ420P || fmt == AV_PIX_FMT_YUVJ422P || fmt == AV_PIX_FMT_YUVJ444P;
}

YuvColor yuv_color(AVColorSpace space, int height, bool full_range, AVChromaLocation loc) {
    double kr, kb;
    switch (space) {
    case AVCOL_SPC_BT709: kr = 0.2126, kb = 0.0722; break;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL: kr = 0.2627, kb = 0.0593; break;
    case AVCOL_SPC_SMPTE240M: kr = 0.212, kb = 0.087; break;
    case AVCOL_SPC_FCC: kr = 0.30, kb = 0.11; break;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M: kr = 0.299, kb = 0.114; break;
    default:
        // PNG 保存（sws_colorspace_of）と同じく、指定が無ければ解像度で決める
        if (height > 576) {
            kr = 0.2126, kb = 0.0722;
        } else {
            kr = 0.299, kb = 0.114;
        }
    }
    const double kg = 1.0 - kr - kb;
    const double ys = full_range ? 1.0 : 255.0 / 219.0;
    const double cs = full_range ? 1.0 : 255.0 / 224.0;
    YuvColor c;
    const double m[9] = {ys, ys, ys, 0, -cs * 2 * kb * (1 - kb) / kg, cs * 2 * (1 - kb),
                         cs * 2 * (1 - kr), -cs * 2 * kr * (1 - kr) / kg, 0};
    for (int i = 0; i < 9; ++i) c.matrix[i] = (float)m[i];
    c.offset[0] = full_range ? 0.0f : 16.0f / 255.0f;
    c.offset[1] = c.offset[2] = 128.0f / 255.0f;
    // 色差の標本が輝度の画素と同じ位置にある（left / top）ぶん、色差面の座標を 1/4 画素ずらす。
    // H.264 などの 4:2:0 は指定が無ければ left が既定
    switch (loc) {
    case AVCHROMA_LOC_UNSPECIFIED:
    case AVCHROMA_LOC_LEFT: c.chroma_shift[0] = 0.25f; break;
    case AVCHROMA_LOC_TOPLEFT: c.chroma_shift[0] = 0.25f, c.chroma_shift[1] = 0.25f; break;
    case AVCHROMA_LOC_TOP: c.chroma_shift[1] = 0.25f; break;
    case AVCHROMA_LOC_BOTTOMLEFT: c.chroma_shift[0] = 0.25f, c.chroma_shift[1] = -0.25f; break;
    case AVCHROMA_LOC_BOTTOM: c.chroma_shift[1] = -0.25f; break;
    default: break;
    }
    return c;
}

// メタ情報の回転・反転。画面上の正規化座標 (u, v) から元画像の正規化座標 (s, t) への写像で、
// s = m[0] * u + m[1] * v + off[0]、t = m[2] * u + m[3] * v + off[1]
struct Orient {
    float m[4] = {1, 0, 0, 1};
    float off[2] = {0, 0};
    bool swaps() const { return m[0] == 0; }  // 90 / 270 度で縦横が入れ替わるか
    bool identity() const { return m[0] == 1 && m[3] == 1 && m[1] == 0 && m[2] == 0; }
};

// ffmpeg コマンドの自動回転（fftools の get_rotation と、それに続く transpose / hflip / vflip の選び方）に合わせる
Orient orient_of(const AVCodecParameters* cp) {
    const AVPacketSideData* sd =
        av_packet_side_data_get(cp->coded_side_data, cp->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    if (!sd || sd->size < 9 * sizeof(int32_t)) return {};
    const int32_t* dm = reinterpret_cast<const int32_t*>(sd->data);
    double theta = -std::round(av_display_rotation_get(dm));
    if (std::isnan(theta)) return {};
    theta -= 360 * std::floor(theta / 360 + 0.9 / 360);
    auto make = [](float m0, float m1, float m2, float m3, float o0, float o1) {
        Orient o;
        o.m[0] = m0, o.m[1] = m1, o.m[2] = m2, o.m[3] = m3, o.off[0] = o0, o.off[1] = o1;
        return o;
    };
    if (std::fabs(theta - 90) < 1.0) {
        // 時計回りに 90 度。dm[3] > 0 なら転置（反時計回り 90 度＋上下反転）
        return dm[3] > 0 ? make(0, 1, 1, 0, 0, 0) : make(0, 1, -1, 0, 0, 1);
    }
    if (std::fabs(theta - 270) < 1.0) {
        // 反時計回りに 90 度。dm[3] < 0 なら時計回り 90 度＋上下反転
        return dm[3] < 0 ? make(0, -1, -1, 0, 1, 1) : make(0, -1, 1, 0, 1, 0);
    }
    if (std::fabs(theta - 180) < 1.0) {
        const bool h = dm[0] < 0, v = dm[4] < 0;
        return make(h ? -1 : 1, 0, 0, v ? -1 : 1, h ? 1 : 0, v ? 1 : 0);
    }
    if (std::fabs(theta) < 1.0) return dm[4] < 0 ? make(1, 0, 0, -1, 0, 1) : Orient{};
    std::fprintf(stderr, "%.0f 度の回転には対応していないため、回転せずに表示します\n", theta);
    return {};
}

// yuv420p（3 面）または NV12（2 面）を面ごとのテクスチャで持つ。補間はシェーダーで行う
struct YuvTex {
    GLuint planes[3] = {0, 0, 0};
    int w = 0;
    int h = 0;
    bool nv12 = false;
    YuvColor color;
    Orient orient;
};

struct UiVertex {
    float x, y;
    Uint8 r, g, b, a;
};

struct Gpu {
    SDL_GLContext ctx = nullptr;
    GLuint ui_prog = 0;
    GLuint ui_vao = 0;
    GLuint ui_vbo = 0;
    GLint ui_viewport = -1;
    GLuint video_prog = 0;
    GLuint video_vao = 0;  // コア プロファイルでは頂点属性が無くても VAO が要る
    struct {
        GLint viewport, dst, src_size, nv12, lanczos, ks_y, ks_c, r_y, r_c, chroma_shift, matrix, offset, map, map_off;
    } vu{};
    GLuint h_prog = 0;
    struct {
        GLint nv12, chroma, step, shift, ks, r;
    } hu{};
    GLuint v_prog = 0;
    struct {
        GLint viewport, dst, src_size, ks_y, ks_c, r_y, r_c, shift, matrix, offset, map, map_off;
    } vvu{};
    GLuint fbo = 0;
    GLuint tmp_y = 0;  // 横だけ補間した輝度（出力の幅 × 元の高さ）
    GLuint tmp_c = 0;  // 横だけ補間した色差（出力の幅 × 色差の高さ）
    int tmp_w = 0;
    int tmp_hy = 0;
    int tmp_hc = 0;
    int vw = 0;  // 描画先の画素数
    int vh = 0;
    std::vector<UiVertex> tris;  // まだ描いていない UI の三角形
};

void destroy_yuv(YuvTex& t) {
    if (t.planes[0]) gl.glDeleteTextures(3, t.planes);
    t = YuvTex{};
}

GLuint compile_shader(GLenum type, const char* src) {
    GLuint sh = gl.glCreateShader(type);
    gl.glShaderSource(sh, 1, &src, nullptr);
    gl.glCompileShader(sh);
    GLint ok = 0;
    gl.glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        gl.glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        std::fprintf(stderr, "シェーダーをコンパイルできません:\n%s\n", log);
        gl.glDeleteShader(sh);
        return 0;
    }
    return sh;
}

GLuint link_program(const char* vs_src, const char* fs_src) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = vs ? compile_shader(GL_FRAGMENT_SHADER, fs_src) : 0;
    if (!fs) {
        if (vs) gl.glDeleteShader(vs);
        return 0;
    }
    GLuint prog = gl.glCreateProgram();
    gl.glAttachShader(prog, vs);
    gl.glAttachShader(prog, fs);
    gl.glLinkProgram(prog);
    gl.glDeleteShader(vs);
    gl.glDeleteShader(fs);
    GLint ok = 0;
    gl.glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        gl.glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        std::fprintf(stderr, "シェーダーをリンクできません:\n%s\n", log);
        gl.glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

bool init_gpu(Gpu& g, SDL_Window* win) {
    g.ctx = SDL_GL_CreateContext(win);
    if (!g.ctx) {
        std::fprintf(stderr, "OpenGL 3.3 のコンテキストを作成できません: %s\n", SDL_GetError());
        return false;
    }
    if (!load_gl()) return false;
    if (SDL_GL_SetSwapInterval(1) != 0) {
        std::fprintf(stderr, "垂直同期を有効にできません（ちらつくことがあります）: %s\n", SDL_GetError());
    }
    g.ui_prog = link_program(kUiVertexShader, kUiFragmentShader);
    g.video_prog = link_program(kVideoVertexShader, kVideoFragmentShader);
    const std::string head = std::string("#version 330 core\n") + kLanczosGlsl;
    g.h_prog = link_program(kPassVertexShader, (head + kHorizontalFragmentShader).c_str());
    g.v_prog = link_program(kVideoVertexShader, (head + kVerticalFragmentShader).c_str());
    if (!g.ui_prog || !g.video_prog || !g.h_prog || !g.v_prog) return false;

    g.ui_viewport = gl.glGetUniformLocation(g.ui_prog, "u_viewport");
    GLuint vp = g.video_prog;
    g.vu = {gl.glGetUniformLocation(vp, "u_viewport"), gl.glGetUniformLocation(vp, "u_dst"),
            gl.glGetUniformLocation(vp, "u_src_size"), gl.glGetUniformLocation(vp, "u_nv12"),
            gl.glGetUniformLocation(vp, "u_lanczos"), gl.glGetUniformLocation(vp, "u_ks_y"),
            gl.glGetUniformLocation(vp, "u_ks_c"), gl.glGetUniformLocation(vp, "u_r_y"),
            gl.glGetUniformLocation(vp, "u_r_c"), gl.glGetUniformLocation(vp, "u_chroma_shift"),
            gl.glGetUniformLocation(vp, "u_matrix"), gl.glGetUniformLocation(vp, "u_offset"),
            gl.glGetUniformLocation(vp, "u_map"), gl.glGetUniformLocation(vp, "u_map_off")};
    gl.glUseProgram(vp);
    gl.glUniform1i(gl.glGetUniformLocation(vp, "u_y"), 0);
    gl.glUniform1i(gl.glGetUniformLocation(vp, "u_c1"), 1);
    gl.glUniform1i(gl.glGetUniformLocation(vp, "u_c2"), 2);

    GLuint hp = g.h_prog;
    g.hu = {gl.glGetUniformLocation(hp, "u_nv12"), gl.glGetUniformLocation(hp, "u_chroma"),
            gl.glGetUniformLocation(hp, "u_step"), gl.glGetUniformLocation(hp, "u_shift"),
            gl.glGetUniformLocation(hp, "u_ks"), gl.glGetUniformLocation(hp, "u_r")};
    gl.glUseProgram(hp);
    gl.glUniform1i(gl.glGetUniformLocation(hp, "u_y"), 0);
    gl.glUniform1i(gl.glGetUniformLocation(hp, "u_c1"), 1);
    gl.glUniform1i(gl.glGetUniformLocation(hp, "u_c2"), 2);

    GLuint vvp = g.v_prog;
    g.vvu = {gl.glGetUniformLocation(vvp, "u_viewport"), gl.glGetUniformLocation(vvp, "u_dst"),
             gl.glGetUniformLocation(vvp, "u_src_size"), gl.glGetUniformLocation(vvp, "u_ks_y"),
             gl.glGetUniformLocation(vvp, "u_ks_c"), gl.glGetUniformLocation(vvp, "u_r_y"),
             gl.glGetUniformLocation(vvp, "u_r_c"), gl.glGetUniformLocation(vvp, "u_shift"),
             gl.glGetUniformLocation(vvp, "u_matrix"), gl.glGetUniformLocation(vvp, "u_offset"),
             gl.glGetUniformLocation(vvp, "u_map"), gl.glGetUniformLocation(vvp, "u_map_off")};
    gl.glUseProgram(vvp);
    gl.glUniform1i(gl.glGetUniformLocation(vvp, "u_ty"), 0);
    gl.glUniform1i(gl.glGetUniformLocation(vvp, "u_tc"), 1);
    gl.glGenFramebuffers(1, &g.fbo);

    gl.glGenVertexArrays(1, &g.video_vao);
    gl.glGenVertexArrays(1, &g.ui_vao);
    gl.glGenBuffers(1, &g.ui_vbo);
    gl.glBindVertexArray(g.ui_vao);
    gl.glBindBuffer(GL_ARRAY_BUFFER, g.ui_vbo);
    gl.glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(UiVertex), (void*)offsetof(UiVertex, x));
    gl.glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(UiVertex), (void*)offsetof(UiVertex, r));
    gl.glEnableVertexAttribArray(0);
    gl.glEnableVertexAttribArray(1);

    gl.glEnable(GL_BLEND);
    gl.glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    if (GLenum e = gl.glGetError(); e != GL_NO_ERROR) {
        std::fprintf(stderr, "OpenGL の初期化に失敗しました (0x%x)\n", e);
        return false;
    }
    return true;
}

void destroy_gpu(Gpu& g) {
    if (!g.ctx) return;
    if (gl.glDeleteProgram) {
        gl.glDeleteProgram(g.ui_prog);
        gl.glDeleteProgram(g.video_prog);
        gl.glDeleteProgram(g.h_prog);
        gl.glDeleteProgram(g.v_prog);
        gl.glDeleteFramebuffers(1, &g.fbo);
        GLuint tmp[2] = {g.tmp_y, g.tmp_c};
        gl.glDeleteTextures(2, tmp);
        gl.glDeleteBuffers(1, &g.ui_vbo);
        gl.glDeleteVertexArrays(1, &g.ui_vao);
        gl.glDeleteVertexArrays(1, &g.video_vao);
    }
    SDL_GL_DeleteContext(g.ctx);
    g.ctx = nullptr;
}

// f は yuv420p / yuvj420p / NV12 のどれか
bool upload_yuv(YuvTex& t, const AVFrame* f) {
    const bool nv12 = f->format == AV_PIX_FMT_NV12;
    const int n = nv12 ? 2 : 3;
    const int cw = (f->width + 1) / 2;
    const int ch = (f->height + 1) / 2;
    for (int i = 0; i < n; ++i) {
        if (f->linesize[i] <= 0) {
            std::fprintf(stderr, "上下反転したフレームには対応していません\n");
            return false;
        }
    }
    if (!t.planes[0] || t.w != f->width || t.h != f->height || t.nv12 != nv12) {
        destroy_yuv(t);
        gl.glGenTextures(n, t.planes);
        for (int i = 0; i < n; ++i) {
            const bool rg = nv12 && i == 1;
            gl.glBindTexture(GL_TEXTURE_2D, t.planes[i]);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl.glTexImage2D(GL_TEXTURE_2D, 0, rg ? GL_RG8 : GL_R8, i ? cw : f->width, i ? ch : f->height, 0,
                            rg ? GL_RG : GL_RED, GL_UNSIGNED_BYTE, nullptr);
        }
        if (GLenum e = gl.glGetError(); e != GL_NO_ERROR) {
            std::fprintf(stderr, "テクスチャを作成できません (0x%x)\n", e);
            destroy_yuv(t);
            return false;
        }
        t.w = f->width;
        t.h = f->height;
        t.nv12 = nv12;
    }
    gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for (int i = 0; i < n; ++i) {
        const bool rg = nv12 && i == 1;
        gl.glBindTexture(GL_TEXTURE_2D, t.planes[i]);
        gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, f->linesize[i] / (rg ? 2 : 1));
        gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, i ? cw : f->width, i ? ch : f->height, rg ? GL_RG : GL_RED,
                           GL_UNSIGNED_BYTE, f->data[i]);
    }
    gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    if (GLenum e = gl.glGetError(); e != GL_NO_ERROR) {
        std::fprintf(stderr, "テクスチャを更新できません (0x%x)\n", e);
        return false;
    }
    return true;
}

void flush_ui(Gpu& g) {
    if (g.tris.empty()) return;
    gl.glUseProgram(g.ui_prog);
    gl.glUniform2f(g.ui_viewport, (float)g.vw, (float)g.vh);
    gl.glBindVertexArray(g.ui_vao);
    gl.glBindBuffer(GL_ARRAY_BUFFER, g.ui_vbo);
    gl.glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(g.tris.size() * sizeof(UiVertex)), g.tris.data(), GL_STREAM_DRAW);
    gl.glDrawArrays(GL_TRIANGLES, 0, (GLsizei)g.tris.size());
    g.tris.clear();
}

GLuint make_tmp_texture(GLenum internal, GLenum format, int w, int h) {
    GLuint tex = 0;
    gl.glGenTextures(1, &tex);
    gl.glBindTexture(GL_TEXTURE_2D, tex);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.glTexImage2D(GL_TEXTURE_2D, 0, internal, w, h, 0, format, GL_FLOAT, nullptr);
    return tex;
}

// 中間テクスチャは出力の幅と元の高さで決まるので、ウィンドウの大きさか動画の解像度が変わったときだけ作り直す
bool ensure_tmp(Gpu& g, int w, int hy, int hc) {
    if (g.tmp_y && g.tmp_w == w && g.tmp_hy == hy && g.tmp_hc == hc) return true;
    GLuint old[2] = {g.tmp_y, g.tmp_c};
    gl.glDeleteTextures(2, old);
    // 半精度でも 8 ビット出力には十分な精度があり、帯域が半分で済む
    g.tmp_y = make_tmp_texture(GL_R16F, GL_RED, w, hy);
    g.tmp_c = make_tmp_texture(GL_RG16F, GL_RG, w, hc);
    g.tmp_w = w;
    g.tmp_hy = hy;
    g.tmp_hc = hc;
    if (GLenum e = gl.glGetError(); e != GL_NO_ERROR) {
        std::fprintf(stderr, "中間テクスチャを作成できません (0x%x)\n", e);
        g.tmp_w = 0;
        return false;
    }
    return true;
}

// 動画本体を Lanczos3 で描く。x, y, w, h は整数（中間テクスチャの列を出力の画素にそのまま対応させるため）
void draw_yuv_lanczos(Gpu& g, const YuvTex& t, int x, int y, int w, int h) {
    const int cw = (t.w + 1) / 2, ch = (t.h + 1) / 2;
    // 90 / 270 度回転では、元画像の横は画面の縦に並ぶ。中間テクスチャは元画像の向きのまま、その長さで作る
    const int ext_x = t.orient.swaps() ? h : w;
    const int ext_y = t.orient.swaps() ? w : h;
    if (!ensure_tmp(g, ext_x, t.h, ch)) return;
    auto spread = [](float src, float dst) { return std::clamp(src / dst, 1.0f, 2.0f); };
    auto taps = [](float ks) { return (int)std::ceil(3.0f * ks - 1e-4f); };
    const float ksx = spread((float)t.w, (float)ext_x), ksy = spread((float)t.h, (float)ext_y);
    const float kcx = spread((float)cw, (float)ext_x), kcy = spread((float)ch, (float)ext_y);

    for (int i = 0; i < (t.nv12 ? 2 : 3); ++i) {
        gl.glActiveTexture(GL_TEXTURE0 + i);
        gl.glBindTexture(GL_TEXTURE_2D, t.planes[i]);
    }
    gl.glUseProgram(g.h_prog);
    gl.glUniform1i(g.hu.nv12, t.nv12);
    gl.glUniform1f(g.hu.step, (float)t.w / ext_x);
    gl.glUniform1f(g.hu.shift, t.color.chroma_shift[0]);
    gl.glBindVertexArray(g.video_vao);
    gl.glBindFramebuffer(GL_FRAMEBUFFER, g.fbo);
    const struct {
        GLuint tex;
        int rows;
        float ks;
    } passes[2] = {{g.tmp_y, t.h, ksx}, {g.tmp_c, ch, kcx}};
    for (int i = 0; i < 2; ++i) {
        gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, passes[i].tex, 0);
        if (i == 0 && gl.glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            std::fprintf(stderr, "中間テクスチャに描画できません\n");
            gl.glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return;
        }
        gl.glViewport(0, 0, ext_x, passes[i].rows);
        gl.glUniform1i(g.hu.chroma, i);
        gl.glUniform1f(g.hu.ks, passes[i].ks);
        gl.glUniform1i(g.hu.r, taps(passes[i].ks));
        gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    gl.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    gl.glViewport(0, 0, g.vw, g.vh);

    gl.glUseProgram(g.v_prog);
    gl.glUniform2f(g.vvu.viewport, (float)g.vw, (float)g.vh);
    gl.glUniform4f(g.vvu.dst, (float)x, (float)y, (float)w, (float)h);
    gl.glUniform2f(g.vvu.src_size, (float)ext_x, (float)t.h);
    gl.glUniform4fv(g.vvu.map, 1, t.orient.m);
    gl.glUniform2fv(g.vvu.map_off, 1, t.orient.off);
    gl.glUniform1f(g.vvu.ks_y, ksy);
    gl.glUniform1f(g.vvu.ks_c, kcy);
    gl.glUniform1i(g.vvu.r_y, taps(ksy));
    gl.glUniform1i(g.vvu.r_c, taps(kcy));
    gl.glUniform1f(g.vvu.shift, t.color.chroma_shift[1]);
    gl.glUniformMatrix3fv(g.vvu.matrix, 1, GL_FALSE, t.color.matrix);
    gl.glUniform3fv(g.vvu.offset, 1, t.color.offset);
    gl.glActiveTexture(GL_TEXTURE0);
    gl.glBindTexture(GL_TEXTURE_2D, g.tmp_y);
    gl.glActiveTexture(GL_TEXTURE1);
    gl.glBindTexture(GL_TEXTURE_2D, g.tmp_c);
    gl.glActiveTexture(GL_TEXTURE0);
    gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// 1 回で縦横を補間する。lanczos が false なら双線形で、サムネイルのように元から小さく、ほぼ等倍で出すものに使う
void draw_yuv(Gpu& g, const YuvTex& t, float x, float y, float w, float h, bool lanczos) {
    if (!t.planes[0] || w <= 0 || h <= 0) return;
    flush_ui(g);  // 先に積んだ UI の上に重ねるため
    auto spread = [&](float src, float dst) { return lanczos ? std::clamp(src / dst, 1.0f, 2.0f) : 1.0f; };
    auto taps = [&](float ks) { return lanczos ? (int)std::ceil(3.0f * ks - 1e-4f) : 1; };
    const float ext_x = t.orient.swaps() ? h : w;
    const float ext_y = t.orient.swaps() ? w : h;
    const float ksx = spread((float)t.w, ext_x), ksy = spread((float)t.h, ext_y);
    const float kcx = spread((float)((t.w + 1) / 2), ext_x), kcy = spread((float)((t.h + 1) / 2), ext_y);
    gl.glUseProgram(g.video_prog);
    gl.glUniform2f(g.vu.viewport, (float)g.vw, (float)g.vh);
    gl.glUniform4f(g.vu.dst, x, y, w, h);
    gl.glUniform2f(g.vu.src_size, (float)t.w, (float)t.h);
    gl.glUniform4fv(g.vu.map, 1, t.orient.m);
    gl.glUniform2fv(g.vu.map_off, 1, t.orient.off);
    gl.glUniform1i(g.vu.nv12, t.nv12);
    gl.glUniform1i(g.vu.lanczos, lanczos);
    gl.glUniform2f(g.vu.ks_y, ksx, ksy);
    gl.glUniform2f(g.vu.ks_c, kcx, kcy);
    gl.glUniform2i(g.vu.r_y, taps(ksx), taps(ksy));
    gl.glUniform2i(g.vu.r_c, taps(kcx), taps(kcy));
    gl.glUniform2f(g.vu.chroma_shift, t.color.chroma_shift[0], t.color.chroma_shift[1]);
    gl.glUniformMatrix3fv(g.vu.matrix, 1, GL_FALSE, t.color.matrix);
    gl.glUniform3fv(g.vu.offset, 1, t.color.offset);
    for (int i = 0; i < (t.nv12 ? 2 : 3); ++i) {
        gl.glActiveTexture(GL_TEXTURE0 + i);
        gl.glBindTexture(GL_TEXTURE_2D, t.planes[i]);
    }
    gl.glActiveTexture(GL_TEXTURE0);
    gl.glBindVertexArray(g.video_vao);
    gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

struct View {
    SDL_Window* win = nullptr;
    Gpu gpu;
    YuvTex thumb;
    YuvColor thumb_color;      // サムネイルは縮小時に色情報が落ちるので、動画の情報から決めておく
    bool thumb_valid = false;  // 今回のドラッグ中に届いたものか
    YuvTex frame;
    Orient orient;
    double sar = 1.0;
    SwsContext* sws = nullptr;
    AVFrame* conv = nullptr;
    AVFrame* shown = nullptr;  // 画面に出ているフレーム（PNG 保存用に参照だけ持つ）
    double shown_pts = NAN;
};

bool upload_thumb(View& v, const AVFrame* f) {
    if (!upload_yuv(v.thumb, f)) return false;
    v.thumb.color = v.thumb_color;
    v.thumb.orient = v.orient;
    return true;
}

bool upload_frame(View& v, const AVFrame* f) {
    const AVFrame* src = f;
    bool full_range = f->color_range == AVCOL_RANGE_JPEG || is_yuvj(f->format);
    // 多くの動画は yuv420p / nv12 なので、変換せずそのまま GPU に渡す
    if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P && f->format != AV_PIX_FMT_NV12) {
        if (!v.conv || v.conv->width != f->width || v.conv->height != f->height) {
            av_frame_free(&v.conv);
            v.conv = av_frame_alloc();
            if (!v.conv) return false;
            v.conv->format = AV_PIX_FMT_YUV420P;
            v.conv->width = f->width;
            v.conv->height = f->height;
            int e = av_frame_get_buffer(v.conv, 0);
            if (e < 0) {
                std::fprintf(stderr, "変換バッファを確保できません: %s\n", av_err(e).c_str());
                av_frame_free(&v.conv);
                return false;
            }
        }
        v.sws = sws_getCachedContext(v.sws, f->width, f->height, (AVPixelFormat)f->format, f->width, f->height,
                                     AV_PIX_FMT_YUV420P, SWS_POINT, nullptr, nullptr, nullptr);
        if (!v.sws) {
            std::fprintf(stderr, "未対応の画素形式です: %s\n", av_get_pix_fmt_name((AVPixelFormat)f->format));
            return false;
        }
        sws_scale(v.sws, f->data, f->linesize, 0, f->height, v.conv->data, v.conv->linesize);
        src = v.conv;
        // swscale は yuvj 系を通常の範囲に直して出す。それ以外は範囲を変えない
        full_range = f->color_range == AVCOL_RANGE_JPEG && !is_yuvj(f->format);
    }
    if (!upload_yuv(v.frame, src)) return false;
    v.frame.color = yuv_color(f->colorspace, f->height, full_range, f->chroma_location);
    v.frame.orient = v.orient;
    return true;
}

// ドラッグ中の位置（絶対時刻）。サムネイルが 1 秒単位なので、表示する時刻とシーク先もそれに合わせて丸める
double drag_time(const Player& p, const Drag& d) {
    return p.start_sec + std::min((double)std::lround(d.frac * p.duration), p.duration);
}

// 時刻・音量表示用の 5x7 ドットのフォント（'0'〜'9' と ':'）。各行の下位 5 ビットが左から右の点。
// 表示するのは数字と記号だけなので、フォントライブラリを足さずに済ませる
constexpr uint8_t kGlyphs[11][7] = {
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00},
};
constexpr int kGlyphW = 5;
constexpr int kGlyphH = 7;

int text_width(const std::string& text, int px) {
    return text.empty() ? 0 : (int)text.size() * (kGlyphW + 1) * px - px;
}

struct Rgba {
    Uint8 r, g, b, a;
};

// アイコンと同じネオン調の赤
constexpr Rgba kAccent{255, 64, 84, 255};

void push_tri(Gpu& g, UiVertex a, UiVertex b, UiVertex c) {
    g.tris.push_back(a);
    g.tris.push_back(b);
    g.tris.push_back(c);
}

void fill_rect(Gpu& g, float x, float y, float w, float h, Rgba c) {
    const UiVertex a{x, y, c.r, c.g, c.b, c.a}, b{x + w, y, c.r, c.g, c.b, c.a};
    const UiVertex d{x, y + h, c.r, c.g, c.b, c.a}, e{x + w, y + h, c.r, c.g, c.b, c.a};
    push_tri(g, a, b, e);
    push_tri(g, a, e, d);
}

void draw_text(Gpu& g, int x, int y, int px, const std::string& text, Rgba color) {
    for (char c : text) {
        int gi = c == ':' ? 10 : (c >= '0' && c <= '9' ? c - '0' : -1);
        if (gi >= 0) {
            for (int row = 0; row < kGlyphH; ++row) {
                for (int col = 0; col < kGlyphW; ++col) {
                    if ((kGlyphs[gi][row] >> (kGlyphW - 1 - col)) & 1) {
                        fill_rect(g, (float)(x + col * px), (float)(y + row * px), (float)px, (float)px, color);
                    }
                }
            }
        }
        x += (kGlyphW + 1) * px;
    }
}

std::string format_time(double sec);

// 角丸の四角形を 1 枚の三角形扇で塗る。四角と四隅の円を重ねて描くと、半透明のとき重なりが濃くなるため
void fill_round_rect(Gpu& g, float x, float y, float w, float h, float radius, Rgba c) {
    if (w <= 0 || h <= 0) return;
    radius = std::clamp(radius, 0.0f, std::min(w, h) * 0.5f);
    constexpr int kArcSeg = 8;
    constexpr float kHalfPi = 1.57079632679f;
    const UiVertex center{x + w * 0.5f, y + h * 0.5f, c.r, c.g, c.b, c.a};
    // 右下 → 左下 → 左上 → 右上 の順に角の弧をたどる
    const float cx[4] = {x + w - radius, x + radius, x + radius, x + w - radius};
    const float cy[4] = {y + h - radius, y + h - radius, y + radius, y + radius};
    UiVertex first{}, prev{};
    for (int corner = 0; corner < 4; ++corner) {
        for (int i = 0; i <= kArcSeg; ++i) {
            float a = kHalfPi * (corner + (float)i / kArcSeg);
            UiVertex cur{cx[corner] + radius * std::cos(a), cy[corner] + radius * std::sin(a), c.r, c.g, c.b, c.a};
            if (corner == 0 && i == 0) {
                first = cur;
            } else {
                push_tri(g, center, prev, cur);
            }
            prev = cur;
        }
    }
    push_tri(g, center, prev, first);
}

// 縁のギザギザを和らげるため、少し大きい半透明の形を下に敷いてから本体を塗る
void fill_round_rect_smooth(Gpu& g, float x, float y, float w, float h, float radius, Rgba c) {
    const float e = 0.75f;
    fill_round_rect(g, x - e, y - e, w + 2 * e, h + 2 * e, radius + e, {c.r, c.g, c.b, (Uint8)(c.a / 3)});
    fill_round_rect(g, x, y, w, h, radius, c);
}

void fill_circle(Gpu& g, float cx, float cy, float r, Rgba c) {
    fill_round_rect_smooth(g, cx - r, cy - r, r * 2, r * 2, r, c);
}

// 上が透明、下が暗いグラデーション。明るい映像の上でもバーと時刻が読めるようにする
void fill_bottom_shade(Gpu& g, int ow, int oh, int height) {
    const float y0 = (float)(oh - height);
    const UiVertex tl{0, y0, 0, 0, 0, 0}, tr{(float)ow, y0, 0, 0, 0, 0};
    const UiVertex bl{0, (float)oh, 0, 0, 0, 150}, br{(float)ow, (float)oh, 0, 0, 0, 150};
    push_tri(g, tl, tr, br);
    push_tri(g, tl, br, bl);
}

// 画面右上の音量表示。alpha は 0〜1（消える直前に薄くするため）
void draw_volume_osd(Gpu& g, int ow, int oh, double scale, int pct, float alpha) {
    auto fade = [&](Rgba c) { return Rgba{c.r, c.g, c.b, (Uint8)std::lround(c.a * alpha)}; };
    // 全画面でも小さくなりすぎないよう、描画先の高さに合わせて大きくする
    const int px = std::max((int)std::lround(5 * scale), (int)std::lround(oh / 100.0));
    const std::string label = std::to_string(pct);
    const float text_h = (float)(kGlyphH * px);
    const float icon_w = text_h * 0.75f;
    const float gap = px * 2.0f;
    const float pad_x = px * 3.0f, pad_y = px * 2.0f;
    const float box_w = pad_x * 2 + icon_w + gap + text_width(label, px);
    const float box_h = pad_y * 2 + text_h;
    const float margin = px * 4.0f;
    const float bx = ow - margin - box_w, by = margin;
    fill_round_rect_smooth(g, bx, by, box_w, box_h, box_h * 0.25f, fade({0, 0, 0, 160}));

    // スピーカーの形（四角の本体と台形の開口部）
    const Rgba white = fade({255, 255, 255, 255});
    const float ix = bx + pad_x, cy = by + box_h * 0.5f;
    const float body_w = icon_w * 0.35f, body_h = text_h * 0.38f;
    fill_rect(g, ix, cy - body_h * 0.5f, body_w, body_h, white);
    const UiVertex a{ix + body_w, cy - body_h * 0.5f, white.r, white.g, white.b, white.a};
    const UiVertex b{ix + icon_w, cy - text_h * 0.5f, white.r, white.g, white.b, white.a};
    const UiVertex c{ix + icon_w, cy + text_h * 0.5f, white.r, white.g, white.b, white.a};
    const UiVertex d{ix + body_w, cy + body_h * 0.5f, white.r, white.g, white.b, white.a};
    push_tri(g, a, b, c);
    push_tri(g, a, c, d);

    draw_text(g, (int)std::lround(ix + icon_w + gap), (int)std::lround(by + pad_y), px, label, white);
}

void render(View& v, Player& p, bool show_bar, const Drag& drag, bool bar_hover, float osd_alpha) {
    int ow = 0, oh = 0;
    SDL_GL_GetDrawableSize(v.win, &ow, &oh);
    Gpu& g = v.gpu;
    g.vw = ow;
    g.vh = oh;
    gl.glViewport(0, 0, ow, oh);
    gl.glClearColor(0, 0, 0, 1);
    gl.glClear(GL_COLOR_BUFFER_BIT);
    if (v.frame.planes[0] && v.frame.h > 0) {
        double aspect = v.frame.w * v.sar / v.frame.h;
        if (v.frame.orient.swaps()) aspect = 1.0 / aspect;
        int dw = ow;
        int dh = (int)std::lround(ow / aspect);
        if (dh > oh) {
            dh = oh;
            dw = (int)std::lround(oh * aspect);
        }
        if (dw > 0 && dh > 0) draw_yuv_lanczos(g, v.frame, (ow - dw) / 2, (oh - dh) / 2, dw, dh);
    }
    if (show_bar && p.duration > 0) {
        // 高 DPI 環境では描画先の画素数がウィンドウ座標より大きいので、固定サイズの部品はこの倍率で拡大する
        int win_w = 0, win_h = 0;
        SDL_GetWindowSize(v.win, &win_w, &win_h);
        const double scale = win_w > 0 ? (double)ow / win_w : 1.0;
        const float sc = (float)scale;
        const bool emphasized = drag.active || bar_hover;
        const float thick = (emphasized ? kBarThickHover : kBarThick) * sc;
        const float knob_r = (emphasized ? kKnobRadiusHover : kKnobRadius) * sc;
        const float cy = oh - kBarBottom * sc;
        const float x0 = kBarSideMargin * sc;
        const float track_w = std::max(1.0f, ow - 2 * x0);

        double pos = drag.active ? drag.frac : std::clamp((display_pos(p) - p.start_sec) / p.duration, 0.0, 1.0);
        const float kx = x0 + track_w * (float)pos;
        fill_bottom_shade(g, ow, oh, (int)std::lround(kShadeHeight * sc));
        fill_round_rect_smooth(g, x0, cy - thick / 2, track_w, thick, thick / 2, {255, 255, 255, 70});
        fill_round_rect_smooth(g, x0, cy - thick / 2, kx - x0, thick, thick / 2, kAccent);
        fill_circle(g, kx, cy + 1.5f * sc, knob_r + 1.0f * sc, {0, 0, 0, 90});
        fill_circle(g, kx, cy, knob_r, {255, 255, 255, 255});
        // 掴んでいる間は中心に赤い点を出し、操作中であることを分かるようにする
        if (drag.active) fill_circle(g, kx, cy, knob_r * 0.4f, kAccent);

        if (drag.active) {
            const float bottom = cy - knob_r - 10 * sc;  // サムネイルと時刻の下端
            const std::string label = format_time(drag_time(p, drag) - p.start_sec);
            const int px = std::max(1, (int)std::lround(2 * scale));
            const float pad_x = 7 * sc;
            const float pad_y = 4 * sc;
            const float lw = text_width(label, px) + pad_x * 2;
            const float lh = kGlyphH * px + pad_y * 2;
            const float edge = 6 * sc;  // 画面の端との最小の間隔
            float label_bottom = bottom;
            float label_cx = kx;

            if (v.thumb.planes[0] && v.thumb_valid) {
                // サムネイルの縦横比には SAR が反映済み。回転で縦長になる場合は向きを入れ替える
                const bool sw = v.thumb.orient.swaps();
                const float src_w = (float)(sw ? v.thumb.h : v.thumb.w), src_h = (float)(sw ? v.thumb.w : v.thumb.h);
                const float tw = std::min((float)std::lround(src_w * scale), ow * 0.5f);
                const float th = tw * src_h / src_w;
                const float border = 2 * sc;
                const float tx = std::clamp(kx - tw / 2, edge + border, std::max(edge + border, ow - tw - edge - border));
                const float ty = bottom - th;
                fill_round_rect(g, tx - border - 2 * sc, ty - border, tw + (border + 2 * sc) * 2,
                                th + border * 2 + 4 * sc, 9 * sc, {0, 0, 0, 70});
                fill_round_rect_smooth(g, tx - border, ty - border, tw + border * 2, th + border * 2, 6 * sc,
                                       {255, 255, 255, 235});
                draw_yuv(g, v.thumb, tx, ty, tw, th, false);
                // サムネイルの下端中央に重ねる
                label_bottom = ty + th - 6 * sc;
                label_cx = tx + tw / 2;
            }
            // サムネイルがまだ届いていなくても、時刻だけは先に出す
            const float lx = std::clamp(label_cx - lw / 2, edge, std::max(edge, ow - lw - edge));
            fill_round_rect_smooth(g, lx, label_bottom - lh, lw, lh, lh / 2, {0, 0, 0, 185});
            draw_text(g, (int)std::lround(lx + pad_x), (int)std::lround(label_bottom - lh + pad_y), px, label,
                      {255, 255, 255, 255});
        }
    }
    if (osd_alpha > 0) {
        int win_w = 0, win_h = 0;
        SDL_GetWindowSize(v.win, &win_w, &win_h);
        const double scale = win_w > 0 ? (double)ow / win_w : 1.0;
        draw_volume_osd(g, ow, oh, scale, (int)std::lround(p.volume * 100), osd_alpha);
    }
    flush_ui(g);
    SDL_GL_SwapWindow(v.win);
}

bool is_fullscreen(SDL_Window* win) {
    return (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
}

// 画面モードを切り替えない FULLSCREEN_DESKTOP を使う。切り替えが一瞬で済み、解除時に画面が乱れない
void set_fullscreen(SDL_Window* win, bool on) {
    if (SDL_SetWindowFullscreen(win, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0) != 0) {
        std::fprintf(stderr, "全画面を切り替えられません: %s\n", SDL_GetError());
    }
}

void set_window_icon(SDL_Window* win, Icon& icon) {
    SDL_Surface* surf =
        SDL_CreateRGBSurfaceWithFormatFrom(icon.rgba.data(), icon.w, icon.h, 32, icon.w * 4, SDL_PIXELFORMAT_RGBA32);
    if (!surf) {
        std::fprintf(stderr, "アイコンを設定できません: %s\n", SDL_GetError());
        return;
    }
    SDL_SetWindowIcon(win, surf);
    SDL_FreeSurface(surf);
}

// 動画の色空間に合った YUV→RGB の係数を選ぶ。指定が無い動画は SDL の自動判定と同じく解像度で決める
int sws_colorspace_of(const AVFrame* f) {
    switch (f->colorspace) {
    case AVCOL_SPC_BT709: return SWS_CS_ITU709;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL: return SWS_CS_BT2020;
    case AVCOL_SPC_SMPTE240M: return SWS_CS_SMPTE240M;
    case AVCOL_SPC_FCC: return SWS_CS_FCC;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M: return SWS_CS_ITU601;
    default: return f->height > 576 ? SWS_CS_ITU709 : SWS_CS_ITU601;
    }
}

struct SaveResult {
    bool ok;
    std::string message;  // 成功なら保存したファイル名、失敗ならエラー内容
};

// フレームを元の解像度のまま PNG にする。同名のファイルがあれば上書きせず _1, _2 … を付ける
// RGB24 の画像を表示と同じ向きに並べ替える
AVFrame* orient_rgb(const AVFrame* in, const Orient& o) {
    AVFrame* out = av_frame_alloc();
    if (!out) return nullptr;
    out->format = AV_PIX_FMT_RGB24;
    out->width = o.swaps() ? in->height : in->width;
    out->height = o.swaps() ? in->width : in->height;
    if (av_frame_get_buffer(out, 0) < 0) {
        av_frame_free(&out);
        return nullptr;
    }
    for (int y = 0; y < out->height; ++y) {
        const float v = (y + 0.5f) / out->height;
        uint8_t* dst = out->data[0] + (ptrdiff_t)y * out->linesize[0];
        for (int x = 0; x < out->width; ++x) {
            const float u = (x + 0.5f) / out->width;
            int sx = (int)std::floor((o.m[0] * u + o.m[1] * v + o.off[0]) * in->width);
            int sy = (int)std::floor((o.m[2] * u + o.m[3] * v + o.off[1]) * in->height);
            sx = std::clamp(sx, 0, in->width - 1);
            sy = std::clamp(sy, 0, in->height - 1);
            std::memcpy(dst + x * 3, in->data[0] + (ptrdiff_t)sy * in->linesize[0] + sx * 3, 3);
        }
    }
    return out;
}

SaveResult save_png(AVFrame* src, const std::filesystem::path& dir, const std::string& base, Orient orient) {
    SaveResult res{false, {}};
    AVFrame* rgb = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    SwsContext* sws = nullptr;
    AVCodecContext* enc = nullptr;
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_PNG);
    int r = (rgb && pkt && codec) ? 0 : AVERROR(ENOMEM);
    if (r >= 0) {
        rgb->format = AV_PIX_FMT_RGB24;
        rgb->width = src->width;
        rgb->height = src->height;
        r = av_frame_get_buffer(rgb, 0);
    }
    if (r >= 0) {
        // 保存画像は表示と違って拡大して見られるので、色差の補間を丁寧に行う
        sws = sws_getContext(src->width, src->height, (AVPixelFormat)src->format, src->width, src->height,
                             AV_PIX_FMT_RGB24, SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, nullptr, nullptr,
                             nullptr);
        if (!sws) r = AVERROR(EINVAL);
    }
    if (r >= 0) {
        const AVPixelFormat sf = (AVPixelFormat)src->format;
        int src_full = src->color_range == AVCOL_RANGE_JPEG || sf == AV_PIX_FMT_YUVJ420P ||
                       sf == AV_PIX_FMT_YUVJ422P || sf == AV_PIX_FMT_YUVJ444P;
        sws_setColorspaceDetails(sws, sws_getCoefficients(sws_colorspace_of(src)), src_full,
                                 sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
        sws_scale(sws, src->data, src->linesize, 0, src->height, rgb->data, rgb->linesize);
        if (!orient.identity()) {
            AVFrame* turned = orient_rgb(rgb, orient);
            if (turned) {
                av_frame_free(&rgb);
                rgb = turned;
            } else {
                r = AVERROR(ENOMEM);
            }
        }
    }
    if (r >= 0) {
        enc = avcodec_alloc_context3(codec);
        if (!enc) r = AVERROR(ENOMEM);
    }
    if (r >= 0) {
        enc->width = rgb->width;
        enc->height = rgb->height;
        enc->pix_fmt = AV_PIX_FMT_RGB24;
        enc->time_base = {1, 1};
        r = avcodec_open2(enc, codec, nullptr);
    }
    if (r >= 0) r = avcodec_send_frame(enc, rgb);
    if (r >= 0) r = avcodec_receive_packet(enc, pkt);
    if (r < 0) {
        res.message = "PNG に変換できません: " + av_err(r);
    } else {
        for (int i = 0; i < 1000 && res.message.empty(); ++i) {
            std::string name = base + (i ? "_" + std::to_string(i) : "") + ".png";
            std::filesystem::path out = dir / name;
            // "x" で既存ファイルがあれば開かない（上書きしない）
            FILE* fp = std::fopen(out.c_str(), "wbx");
            if (!fp) {
                if (errno == EEXIST) continue;
                res.message = out.string() + " を作成できません: " + std::strerror(errno);
                break;
            }
            bool written = std::fwrite(pkt->data, 1, pkt->size, fp) == (size_t)pkt->size;
            if (std::fclose(fp) != 0) written = false;
            if (written) {
                res = {true, name};
            } else {
                res.message = out.string() + " への書き込みに失敗しました";
            }
        }
        if (res.message.empty()) res.message = "同じ名前のファイルが多すぎます";
    }
    avcodec_free_context(&enc);
    sws_freeContext(sws);
    av_packet_free(&pkt);
    av_frame_free(&rgb);
    av_frame_free(&src);
    return res;
}

std::string format_time(double sec) {
    // 開始時刻を引いた誤差で 5.9999… になった値を、5 秒と表示しないようにわずかに足す
    int s = (int)std::max(0.0, sec + 1e-6);
    char buf[32];
    if (s >= 3600) std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    else std::snprintf(buf, sizeof(buf), "%02d:%02d", s / 60, s % 60);
    return buf;
}

std::string base_name(const char* path) {
    const char* slash = std::strrchr(path, '/');
    return slash ? slash + 1 : path;
}

void shutdown_player(Player& p) {
    p.quit = true;
    p.vq.abort();
    p.aq.abort();
    p.fq.abort();
    // コールバックがデコーダを触るので、解放より先にデバイスを止める
    if (p.adev) SDL_CloseAudioDevice(p.adev);
    if (p.demux_th.joinable()) p.demux_th.join();
    if (p.video_th.joinable()) p.video_th.join();
    swr_free(&p.swr);
    av_channel_layout_uninit(&p.swr_layout);
    av_frame_free(&p.aframe);
    avcodec_free_context(&p.vdec);
    avcodec_free_context(&p.adec);
    avformat_close_input(&p.fmt);
    // 映像が無い・HW の準備前に終了した場合など、受け取られなかった HW デバイスもここで解放する
    if (p.hw_future.valid()) {
        HwDevice unused = p.hw_future.get();
        av_buffer_unref(&unused.ref);
    }
    av_buffer_unref(&p.hw_device);
}

// ランチャーからファイル指定なしで起動されたときに、zenity でファイルを選ばせる。
// 選ばれなかった（取り消し）場合は path を空にして true、zenity を使えなかった場合は false
// 前回の音量などを覚えておくファイル。XDG_CONFIG_HOME（無ければ ~/.config）の下に置く。
// どちらも分からなければ空を返し、覚えない
std::filesystem::path state_file_path() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    // 仕様上、相対パスの XDG_CONFIG_HOME は無効として扱う
    if (xdg && xdg[0] == '/') return std::filesystem::path(xdg) / "mini-player" / "state";
    const char* home = std::getenv("HOME");
    if (home && home[0] == '/') return std::filesystem::path(home) / ".config" / "mini-player" / "state";
    return {};
}

// 保存された音量を読む。ファイルが無い・壊れている・範囲外なら fallback を返す
float load_volume(const std::filesystem::path& file, float fallback) {
    if (file.empty()) return fallback;
    FILE* fp = std::fopen(file.c_str(), "r");
    if (!fp) {
        // 初回起動ではファイルが無いのが普通なので、それ以外の失敗だけ知らせる
        if (errno != ENOENT) std::fprintf(stderr, "%s を読めません: %s\n", file.c_str(), std::strerror(errno));
        return fallback;
    }
    float volume = fallback;
    char line[256];
    while (std::fgets(line, sizeof(line), fp)) {
        if (std::strncmp(line, "volume=", 7) != 0) continue;
        char* end = nullptr;
        double v = std::strtod(line + 7, &end);
        if (end != line + 7 && std::isfinite(v) && v >= 0.0 && v <= 1.0) {
            volume = (float)v;
        } else {
            std::fprintf(stderr, "%s の音量の値が不正なため無視します\n", file.c_str());
        }
    }
    std::fclose(fp);
    return volume;
}

// 一時ファイルに書いてから置き換える。書き込み途中で落ちても、前回のファイルが壊れずに残る
void save_volume(const std::filesystem::path& file, float volume) {
    if (file.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (ec) {
        std::fprintf(stderr, "%s を作成できません: %s\n", file.parent_path().c_str(), ec.message().c_str());
        return;
    }
    std::filesystem::path tmp = file;
    tmp += ".tmp" + std::to_string(getpid());
    FILE* fp = std::fopen(tmp.c_str(), "w");
    if (!fp) {
        std::fprintf(stderr, "%s を作成できません: %s\n", tmp.c_str(), std::strerror(errno));
        return;
    }
    bool ok = std::fprintf(fp, "volume=%.2f\n", volume) > 0;
    if (std::fclose(fp) != 0) ok = false;
    if (ok && std::rename(tmp.c_str(), file.c_str()) == 0) return;
    std::fprintf(stderr, "%s に音量を保存できません: %s\n", file.c_str(), std::strerror(errno));
    std::filesystem::remove(tmp, ec);
}

bool pick_file_with_dialog(std::string& path) {
    path.clear();
    FILE* pipe = popen("zenity --file-selection --title='動画を開く' "
                       "--file-filter='動画・音声 | *.mp4 *.MP4 *.m4v *.mkv *.MKV *.webm *.mov *.MOV *.avi *.AVI "
                       "*.wmv *.flv *.ts *.m2ts *.MTS *.mpg *.mpeg *.ogv *.3gp *.mp3 *.m4a *.aac *.flac *.wav "
                       "*.ogg *.opus' "
                       "--file-filter='すべてのファイル | *'",
                       "r");
    if (!pipe) {
        std::fprintf(stderr, "ファイル選択ダイアログを起動できません: %s\n", std::strerror(errno));
        return false;
    }
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), pipe)) > 0) path.append(buf, n);
    int status = pclose(pipe);
    if (status == -1 || !WIFEXITED(status)) {
        std::fprintf(stderr, "ファイル選択ダイアログが異常終了しました\n");
        path.clear();
        return false;
    }
    int code = WEXITSTATUS(status);
    // zenity は取り消しで 1 を返す。127 はシェルがコマンドを見つけられなかったとき
    if (code == 1) {
        path.clear();
        return true;
    }
    if (code != 0) {
        std::fprintf(stderr, "ファイル選択ダイアログを使えません（zenity の終了コード %d）\n", code);
        path.clear();
        return false;
    }
    while (!path.empty() && path.back() == '\n') path.pop_back();
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    // ランチャー（mini-player.desktop）の項目とウィンドウを結び付けるための名前。利用者が環境変数で
    // 指定していればそちらを優先する。getenv を使う他スレッドを起動する前に設定しておく
    setenv("SDL_VIDEO_X11_WMCLASS", "mini-player", 0);
    setenv("SDL_VIDEO_WAYLAND_WMCLASS", "mini-player", 0);

    std::string path;
    if (argc >= 2) {
        path = argv[1];
    } else {
        bool ok = pick_file_with_dialog(path);
        if (ok && path.empty()) return 0;
        if (!ok) {
            std::fprintf(stderr,
                         "使い方: %s [動画ファイル]（省略するとファイル選択ダイアログを開く）\n"
                         "  Space: 再生/一時停止   ←/→: 5秒戻る/進む   ↑/↓・ホイール: 音量\n"
                         "  クリック: 再生/一時停止   下端ドラッグ: 位置の変更   ダブルクリック: 全画面切替   Esc: 全画面解除\n"
                         "  一時停止中の ←/→: 1 フレーム移動   s: 表示中のフレームを PNG で保存   q: 終了\n",
                         argv[0]);
            return 1;
        }
    }

    Player p;
    const std::filesystem::path state_file = state_file_path();
    const float saved_volume = load_volume(state_file, 1.0f);
    p.volume = saved_volume;
    // CUDA の初期化と OpenGL コンテキストの作成は同じ GPU ドライバの初期化を取り合い、最初の表示を遅らせる。
    // HW への切り替えは急がないので、OpenGL の準備が終わるまで待ってから作り始める。
    // 映像スレッドは開始時に hw_future を確認するので、スレッド自体は先に起動しておく
    std::promise<void> gpu_ready;
    std::shared_future<void> gpu_ready_f = gpu_ready.get_future().share();
    p.hw_future = std::async(std::launch::async, [gpu_ready_f] {
        gpu_ready_f.wait();
        return create_hw_device();
    });
    std::future<Icon> icon_future = std::async(std::launch::async, decode_icon);
    std::promise<bool> audio_ready;  // SDL の音声の初期化が終わったか（値は使えるか）
    std::future<bool> audio_ready_f = audio_ready.get_future();
    bool opened = false;
    bool audio_opened = false;
    // SDL の初期化（ウィンドウ・GPU コンテキスト生成）とファイルのオープン・先読みデコードを並行させ、
    // 最初のフレームが出るまでの時間を縮める
    std::thread opener([&] {
        opened = open_media(p, path.c_str());
        if (!opened) return;
        p.demux_th = std::thread(demux_thread, std::ref(p));
        if (p.vidx >= 0) p.video_th = std::thread(video_thread, std::ref(p));
        // 音声デバイスを開くのも数十 ms かかるので、OpenGL の準備を待たずにここで開く（開くだけで鳴らさない）
        if (p.audio_on && audio_ready_f.get()) audio_opened = open_audio(p);
    });

    View v;
    bool sdl_ok = SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) == 0;
    // 音声は別に初期化する。まとめて初期化すると、音声ドライバが使えない環境で映像まで使えず起動できない
    bool audio_sys = false;
    if (sdl_ok) {
        audio_sys = SDL_InitSubSystem(SDL_INIT_AUDIO) == 0;
        if (!audio_sys) std::fprintf(stderr, "音声を初期化できません（音声なしで再生します）: %s\n", SDL_GetError());
    }
    audio_ready.set_value(audio_sys);
    if (sdl_ok) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        v.win = SDL_CreateWindow(base_name(path.c_str()).c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 640, 360,
                                 SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_OPENGL);
        if (!v.win) {
            std::fprintf(stderr, "ウィンドウを作成できません: %s\n", SDL_GetError());
            sdl_ok = false;
        } else if (!init_gpu(v.gpu, v.win)) {
            sdl_ok = false;
        }
    } else {
        std::fprintf(stderr, "SDL を初期化できません: %s\n", SDL_GetError());
    }
    // 失敗した場合も知らせる。待たせたままだと終了時に hw_future の破棄で止まってしまう
    gpu_ready.set_value();
    opener.join();

    if (!opened || !sdl_ok) {
        shutdown_player(p);
        destroy_gpu(v.gpu);
        if (v.win) SDL_DestroyWindow(v.win);
        SDL_Quit();
        return 1;
    }

    if (p.audio_on) {
        if (audio_opened) {
            SDL_PauseAudioDevice(p.adev, 0);
        } else {
            p.audio_on = false;
            p.aq.flush();
        }
    }
    if (p.vidx < 0 && !p.audio_on) {
        std::fprintf(stderr, "音声を再生できないため、このファイルは再生できません\n");
        shutdown_player(p);
        destroy_gpu(v.gpu);
        SDL_DestroyWindow(v.win);
        SDL_Quit();
        return 1;
    }

    // ファイラーなどでダブルクリックして起動したとき、クリックした場所に出す。
    // マルチモニタでは、カーソルのあるモニタを基準に大きさの上限と位置を決める
    int mouse_x = 0, mouse_y = 0;
    SDL_GetGlobalMouseState(&mouse_x, &mouse_y);
    int display = 0;
    for (int i = 0; i < SDL_GetNumVideoDisplays(); ++i) {
        SDL_Rect b;
        SDL_Point pt{mouse_x, mouse_y};
        if (SDL_GetDisplayBounds(i, &b) == 0 && SDL_PointInRect(&pt, &b)) {
            display = i;
            break;
        }
    }
    SDL_Rect usable{};
    bool have_usable = SDL_GetDisplayUsableBounds(display, &usable) == 0;
    if (!have_usable) std::fprintf(stderr, "画面の大きさを取得できません: %s\n", SDL_GetError());

    int win_w = 480, win_h = 80;
    if (p.vidx >= 0) {
        AVRational sar = av_guess_sample_aspect_ratio(p.fmt, p.vst, nullptr);
        if (sar.num > 0 && sar.den > 0) v.sar = av_q2d(sar);
        const AVCodecParameters* cp = p.vst->codecpar;
        v.thumb_color = yuv_color(cp->color_space, cp->height,
                                  cp->color_range == AVCOL_RANGE_JPEG && !is_yuvj(cp->format), cp->chroma_location);
        win_w = (int)std::lround(p.vst->codecpar->width * v.sar);
        win_h = p.vst->codecpar->height;
        v.orient = orient_of(cp);
        if (v.orient.swaps()) std::swap(win_w, win_h);
        if (win_w > 0 && win_h > 0 && have_usable) {
            double s = std::min({1.0, usable.w * 0.9 / win_w, usable.h * 0.9 / win_h});
            win_w = (int)(win_w * s);
            win_h = (int)(win_h * s);
        }
    }
    win_w = std::max(win_w, 160);
    win_h = std::max(win_h, 60);
    SDL_SetWindowSize(v.win, win_w, win_h);
    if (have_usable) {
        // ウィンドウの中心をカーソルに合わせ、はみ出す分は画面の内側へ寄せる
        int x = std::clamp(mouse_x - win_w / 2, usable.x, std::max(usable.x, usable.x + usable.w - win_w));
        int y = std::clamp(mouse_y - win_h / 2, usable.y, std::max(usable.y, usable.y + usable.h - win_h));
        SDL_SetWindowPosition(v.win, x, y);
    } else {
        SDL_SetWindowPosition(v.win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
    SDL_ShowWindow(v.win);

    const std::string name = base_name(path.c_str());
    bool paused = false;
    bool redraw = true;
    bool bar_was_visible = false;
    bool cursor_shown = true;
    double last_mouse = -1e9;
    double last_pointer_input = now_sec();  // 移動・クリック・ホイールのいずれか
    double last_redraw = 0.0;
    double volume_osd_until = 0.0;  // 音量表示を消す時刻
    bool volume_osd_shown = false;
    // 小数で足し引きすると誤差が溜まるので、% の整数で計算する
    auto change_volume = [&](int delta_pct) {
        int pct = std::clamp((int)std::lround(p.volume * 100) + delta_pct, 0, 100);
        p.volume = pct / 100.0f;
        volume_osd_until = now_sec() + kVolumeOsdSec;
        redraw = true;
    };
    std::string last_title;
    int step_pending = 0;          // 一時停止中に → で要求された、まだ出していないコマ送りの数
    bool stepped_forward = false;  // 一時停止中に映像だけ進めたか（音声とずれている）
    int rewound_serial = -1;       // 末尾で先頭へ戻したときの serial（シークが処理されるまで繰り返さないため）
    std::string status;            // タイトルに一時的に出す通知
    double status_until = 0.0;
    std::vector<std::future<SaveResult>> saving;
    const std::filesystem::path video_path(path);
    const std::filesystem::path save_dir =
        video_path.has_parent_path() ? video_path.parent_path() : std::filesystem::path(".");
    v.shown = av_frame_alloc();

    auto set_status = [&](std::string msg) {
        status = std::move(msg);
        status_until = now_sec() + 3.0;
    };

    // 今表示しているフレームの時刻。シークが処理中ならシーク先を返す（連打でコマ戻しを積み上げるため）
    auto current_frame_time = [&]() -> double {
        {
            std::lock_guard<std::mutex> lk(p.seek_m);
            if (p.seek_pending) return p.seek_target;
        }
        double last_target = p.drop_until;
        if (std::isfinite(last_target) && p.clock.serial() != p.serial) return last_target;
        return v.shown_pts;
    };

    auto step_backward = [&] {
        double base = current_frame_time();
        if (std::isnan(base)) return;
        step_pending = 0;
        // 1 つ前のフレームはデコーダに残っていないので、その時刻へ正確なシークをしてキーフレームから作り直す。
        // シークで音声も合わせ直されるので、映像だけ進んだ状態は解消される
        stepped_forward = false;
        request_seek(p, base - p.frame_dur);
        redraw = true;
    };

    auto save_current_frame = [&] {
        if (!v.shown || !v.shown->buf[0] || std::isnan(v.shown_pts)) {
            set_status("保存できるフレームがありません");
            return;
        }
        AVFrame* copy = av_frame_clone(v.shown);
        if (!copy) {
            set_status("保存に失敗しました（メモリ不足）");
            return;
        }
        long long ms = std::max(0LL, std::llround((v.shown_pts - p.start_sec) * 1000));
        char stamp[32];
        // コロンは他の OS でファイル名に使えないので区切りを - にする
        std::snprintf(stamp, sizeof(stamp), "%02lld-%02lld-%02lld.%03lld", ms / 3600000, ms / 60000 % 60,
                      ms / 1000 % 60, ms % 1000);
        std::string base = video_path.stem().string() + "_" + stamp;
        // PNG の圧縮は 1080p で百 ms 以上かかるので、再生を止めないよう別スレッドで行う
        saving.push_back(std::async(std::launch::async, save_png, copy, save_dir, base, v.orient));
        set_status("保存中…");
    };
    Drag drag;
    bool bar_hover = false;  // マウスがバーの操作領域の上にあるか
    // 最初にドラッグしたときに作る。起動時にファイルをもう一度開くと起動が遅くなるため
    std::unique_ptr<Thumbnailer> thumbnailer;
    auto drag_to = [&](int x, int w) {
        // 描画と同じく左右の余白を除いた範囲をバーとして扱う
        drag.frac = std::clamp((double)(x - kBarSideMargin) / std::max(1, w - 2 * kBarSideMargin), 0.0, 1.0);
        if (thumbnailer) thumbnailer->request(drag_time(p, drag));
        redraw = true;
    };

    auto set_paused = [&](bool on) {
        // コマ送りで映像だけ進めていたら、その位置へシークして音声を合わせ直してから再開する
        if (!on && stepped_forward && p.vidx >= 0 && !std::isnan(v.shown_pts)) request_seek(p, v.shown_pts);
        // 一時停止中に末尾へシークしてから再開した場合も、何も再生されずに止まらないよう先頭から再生する。
        // 音声だけのファイルは一時停止中に時計が進まず reached_end で判定できないので、位置でも判定する
        const bool at_end = reached_end(p) || (p.duration > 0 && display_pos(p) >= p.start_sec + p.duration - 1e-3);
        if (!on && at_end) {
            rewound_serial = p.serial;
            request_seek(p, p.start_sec);
        }
        stepped_forward = false;
        step_pending = 0;
        paused = on;
        p.clock.set_paused(on);
        if (p.adev) SDL_PauseAudioDevice(p.adev, on ? 1 : 0);
        redraw = true;
    };

    while (!p.quit) {
        int wait_ms = 10;

        // 大きな PNG のデコードには数十 ms かかるので、ウィンドウの表示は待たせず、できた時点で設定する
        if (icon_future.valid() && icon_future.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            Icon icon = icon_future.get();
            if (!icon.rgba.empty()) set_window_icon(v.win, icon);
        }

        if (p.vidx >= 0) {
            FrameQueue::Entry f{};
            while (p.fq.peek(0, f)) {
                if (f.serial != p.serial) {
                    p.fq.pop();
                    continue;
                }
                // シーク直後や開始直後は、音声より先にこのフレームの時刻へ時計を合わせる
                if (p.clock.serial() != f.serial) {
                    p.clock.set(f.pts, f.serial, now_sec());
                } else if (paused && step_pending > 0) {
                    // 一時停止中のコマ送り。止まった時計を次のフレームの時刻に進めて、そのフレームだけ出す
                    p.clock.set(f.pts, f.serial, now_sec());
                    --step_pending;
                    stepped_forward = true;
                }
                double now = media_clock(p);
                double diff = f.pts - now;
                if (diff > 0.002) {
                    wait_ms = std::clamp((int)(diff * 1000), 1, 10);
                    break;
                }
                FrameQueue::Entry next{};
                if (p.fq.peek(1, next) && next.serial == f.serial && next.pts <= now) {
                    // 表示が追いついていないので、間に合わないフレームは描かずに捨てる
                    p.fq.pop();
                    continue;
                }
                if (upload_frame(v, f.frame)) {
                    redraw = true;
                    av_frame_unref(v.shown);
                    if (av_frame_ref(v.shown, f.frame) < 0) std::fprintf(stderr, "表示中のフレームを保持できません\n");
                    v.shown_pts = f.pts;
                }
                p.fq.pop();
                break;
            }
        }

        // 最後まで再生したら、先頭に戻して一時停止する
        if (!paused && !drag.active && rewound_serial != p.serial && reached_end(p)) {
            bool seeking = false;
            {
                std::lock_guard<std::mutex> lk(p.seek_m);
                seeking = p.seek_pending;
            }
            if (!seeking) {
                rewound_serial = p.serial;
                set_paused(true);
                request_seek(p, p.start_sec);
            }
        }

        if (thumbnailer) {
            if (AVFrame* tf = thumbnailer->take()) {
                if (drag.active && upload_thumb(v, tf)) {
                    v.thumb_valid = true;
                    redraw = true;
                }
                av_frame_free(&tf);
            }
        }

        double t = now_sec();
        bool bar_visible = drag.active || paused || p.vidx < 0 || t - last_mouse < kBarVisibleSec;
        if (bar_visible != bar_was_visible) redraw = true;
        if (bar_visible && !paused && t - last_redraw > 0.2) redraw = true;
        bar_was_visible = bar_visible;
        // 消えていく間は毎回描き直し、消えたときにも 1 回描き直す
        const double osd_left = volume_osd_until - t;
        const bool osd_visible = osd_left > 0;
        if (osd_visible != volume_osd_shown || (osd_visible && osd_left < kVolumeOsdFadeSec)) redraw = true;
        volume_osd_shown = osd_visible;
        const float osd_alpha = osd_visible ? (float)std::min(1.0, osd_left / kVolumeOsdFadeSec) : 0.0f;

        // 全画面では映像の邪魔にならないよう、マウス操作が止まってしばらくしたら隠す。通常・最大化では常に出す
        bool want_cursor = !is_fullscreen(v.win) || t - last_pointer_input < kCursorHideSec;
        if (want_cursor != cursor_shown) {
            SDL_ShowCursor(want_cursor ? SDL_ENABLE : SDL_DISABLE);
            cursor_shown = want_cursor;
        }
        if (redraw) {
            render(v, p, bar_visible, drag, bar_hover, osd_alpha);
            redraw = false;
            last_redraw = t;
        }

        double pos = (drag.active ? drag_time(p, drag) : display_pos(p)) - p.start_sec;
        if (p.duration > 0) pos = std::min(pos, p.duration);
        int vol_pct = (int)std::lround(p.volume * 100);
        for (auto it = saving.begin(); it != saving.end();) {
            if (it->wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                ++it;
                continue;
            }
            SaveResult r = it->get();
            if (r.ok) {
                set_status("保存しました: " + r.message);
            } else {
                std::fprintf(stderr, "フレームの保存に失敗しました: %s\n", r.message.c_str());
                set_status("保存に失敗しました");
            }
            it = saving.erase(it);
        }
        std::string title = name + "  " + format_time(pos);
        if (p.duration > 0) title += " / " + format_time(p.duration);
        if (p.audio_on) title += "  音量 " + std::to_string(vol_pct) + "%";
        if (paused) title += "  [一時停止]";
        if (t < status_until) title += "  " + status;
        // 文字列は毎回作るが、ウィンドウマネージャへの通知は変わったときだけにする
        if (title != last_title) {
            last_title = title;
            SDL_SetWindowTitle(v.win, title.c_str());
        }

        SDL_Event ev;
        if (!SDL_WaitEventTimeout(&ev, wait_ms)) continue;
        do {
            if (ev.type == SDL_MOUSEMOTION || ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEBUTTONUP ||
                ev.type == SDL_MOUSEWHEEL) {
                last_pointer_input = now_sec();
            }
            switch (ev.type) {
            case SDL_QUIT:
                p.quit = true;
                break;
            case SDL_KEYDOWN:
                switch (ev.key.keysym.sym) {
                case SDLK_SPACE: set_paused(!paused); break;
                case SDLK_LEFT:
                    if (paused && p.vidx >= 0) step_backward();
                    else seek_relative(p, -kSeekStep);
                    break;
                case SDLK_RIGHT:
                    if (paused && p.vidx >= 0) ++step_pending;
                    else seek_relative(p, kSeekStep);
                    break;
                case SDLK_s: save_current_frame(); break;
                case SDLK_UP: change_volume(kVolumeStepPct); break;
                case SDLK_DOWN: change_volume(-kVolumeStepPct); break;
                case SDLK_q: p.quit = true; break;
                // 全画面を抜けるつもりで押し重ねても終了しないよう、Esc は全画面解除だけにする
                case SDLK_ESCAPE:
                    if (is_fullscreen(v.win)) set_fullscreen(v.win, false);
                    break;
                default: break;
                }
                break;
            case SDL_MOUSEWHEEL:
                if (ev.wheel.y > 0) change_volume(kVolumeStepPct);
                else if (ev.wheel.y < 0) change_volume(-kVolumeStepPct);
                break;
            case SDL_MOUSEMOTION: {
                last_mouse = now_sec();
                int mw = 0, mh = 0;
                SDL_GetWindowSize(v.win, &mw, &mh);
                bool hover = ev.motion.y >= mh - kBarHitHeight && ev.motion.y < mh;
                if (hover != bar_hover) {
                    bar_hover = hover;
                    redraw = true;
                }
                if (drag.active) drag_to(ev.motion.x, mw);
                break;
            }
            case SDL_MOUSEBUTTONUP:
                if (ev.button.button == SDL_BUTTON_LEFT && drag.active) {
                    // シークは離したときに 1 回だけ行う。ドラッグ中に毎回シークすると再生側のデコードが追いつかない
                    drag.active = false;
                    SDL_CaptureMouse(SDL_FALSE);
                    request_seek(p, drag_time(p, drag));
                    last_mouse = now_sec();
                    redraw = true;
                }
                break;
            case SDL_MOUSEBUTTONDOWN: {
                int w = 0, h = 0;
                SDL_GetWindowSize(v.win, &w, &h);
                if (ev.button.button != SDL_BUTTON_LEFT) break;
                bool on_bar = ev.button.y >= h - kBarHitHeight;
                // 画面全体をクリック対象にするとフォーカス目的のクリックでも飛んでしまうので下端だけにする
                if (on_bar && p.duration > 0 && w > 0) {
                    drag.active = true;
                    v.thumb_valid = false;
                    // ウィンドウの外までドラッグしても移動と離した瞬間を受け取れるようにする
                    SDL_CaptureMouse(SDL_TRUE);
                    if (!thumbnailer && p.vidx >= 0) {
                        thumbnailer = std::make_unique<Thumbnailer>(path, p.vidx, p.start_sec, p.frame_dur);
                    }
                    drag_to(ev.button.x, w);
                    last_mouse = now_sec();
                } else if (!on_bar && ev.button.clicks == 1) {
                    // ダブルクリックかどうかを待ってから切り替えると反応が遅れるので、すぐ切り替える
                    set_paused(!paused);
                } else if (!on_bar && ev.button.clicks == 2) {
                    // 1 回目のクリックで切り替えた再生／一時停止を元に戻し、全画面だけを切り替える。
                    // バー上の連続クリックはシーク操作なので、全画面切替の対象から外す
                    set_paused(!paused);
                    set_fullscreen(v.win, !is_fullscreen(v.win));
                }
                break;
            }
            case SDL_WINDOWEVENT:
                if (ev.window.event == SDL_WINDOWEVENT_LEAVE && bar_hover) {
                    bar_hover = false;
                    redraw = true;
                }
                if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || ev.window.event == SDL_WINDOWEVENT_EXPOSED) {
                    redraw = true;
                }
                break;
            default: break;
            }
        } while (SDL_PollEvent(&ev));
    }

    thumbnailer.reset();
    // 変えていなければ書かない（音量を触らずに使っただけでファイルを作らないため）
    if (p.volume != saved_volume) save_volume(state_file, p.volume);
    shutdown_player(p);
    destroy_yuv(v.thumb);
    destroy_yuv(v.frame);
    destroy_gpu(v.gpu);
    sws_freeContext(v.sws);
    av_frame_free(&v.conv);
    av_frame_free(&v.shown);
    if (v.win) SDL_DestroyWindow(v.win);
    SDL_Quit();
    return 0;
}
