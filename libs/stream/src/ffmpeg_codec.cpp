// H.264 / HEVC / AV1 through an LGPL-only FFmpeg build (tools/stream-host/build-ffmpeg-lgpl.sh):
//   encode: VAAPI (h264_vaapi, hevc_vaapi, av1_vaapi) or OpenH264 (BSD) for software H.264;
//   decode: FFmpeg's native decoders with VAAPI or D3D11VA acceleration (or in software).
// Delay-oriented settings, each one justified:
//   max_b_frames = 0          B-frames need future frames: +1 frame of delay per B-frame.
//   async_depth = 1           one frame in flight in the VAAPI encoder: the packet is returned for the frame just sent.
//   gop = "infinite"          no periodic keyframe bursts; IDR only when the receiver asks after an unrecoverable loss.
//   rc_buffer_size = N frames small VBV: a frame never takes more than ~N frame-times to transmit at the target rate.
//   decoder LOW_DELAY, 1 thread (hw) / slice threads (sw): frame threading would add (threads-1) frames of delay.
// Not exposed through FFmpeg's VAAPI wrapper (would need libva directly): rolling intra refresh, sub-frame slice
// output. See libs/stream/README.md "Remaining work".
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
}

#include <cstdlib>
#include <cstring>

#include "remotewm/stream/codec.h"
#include "remotewm/stream/color.h"
#include "remotewm/stream/packetizer.h"
#include "remotewm/stream/parallel.h"

namespace remotewm::stream {
namespace {

std::string averr(int e) {
    char b[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(e, b, sizeof b);
    return b;
}

#ifdef _WIN32
constexpr auto kHardwareFormat = AV_PIX_FMT_D3D11;
constexpr auto kHardwareDevice = AV_HWDEVICE_TYPE_D3D11VA;
constexpr auto kAcceleration = "D3D11VA";
#else
constexpr auto kHardwareFormat = AV_PIX_FMT_VAAPI;
constexpr auto kHardwareDevice = AV_HWDEVICE_TYPE_VAAPI;
constexpr auto kAcceleration = "VAAPI";

const char* hwEncoderName(Codec c) {
    switch (c) {
        case Codec::H264:
            return "h264_vaapi";
        case Codec::Hevc:
            return "hevc_vaapi";
        case Codec::Av1:
            return "av1_vaapi";
        default:
            return nullptr;
    }
}

#endif

AVCodecID codecId(Codec c) {
    switch (c) {
        case Codec::H264:
            return AV_CODEC_ID_H264;
        case Codec::Hevc:
            return AV_CODEC_ID_HEVC;
        case Codec::Av1:
            return AV_CODEC_ID_AV1;
        default:
            return AV_CODEC_ID_NONE;
    }
}

#ifndef _WIN32
class FfEncoder final : public Encoder {
public:
    ~FfEncoder() override {
        av_packet_free(&pkt_);
        av_frame_free(&sw_);
        avcodec_free_context(&ctx_);
        av_buffer_unref(&frames_);
        av_buffer_unref(&dev_);
    }

    static Result<std::unique_ptr<Encoder>> create(const EncoderConfig& c) {
        auto e = std::unique_ptr<FfEncoder>(new FfEncoder(c));
        if (auto s = e->init(); !s)
            return std::unexpected(s.error());
        return std::unique_ptr<Encoder>(std::move(e));
    }

    std::string describe() const override { return desc_; }

    Result<EncodedFrame> encode(const RawFrame& f, bool forceKey) override {
        if (f.width != cfg_.width || f.height != cfg_.height)
            return fail(ErrorCode::InvalidArgument, "frame size changed");
        EncodedFrame out;
        out.encodeStartNs = nowNs();
        if (int r = av_frame_make_writable(sw_); r < 0)
            return fail(ErrorCode::Internal, "frame not writable: " + averr(r));
        if (sw_->format == AV_PIX_FMT_NV12)
            bgrxToNv12(f.pixels, f.stride, f.width, f.height, sw_->data[0],
                       static_cast<std::uint32_t>(sw_->linesize[0]), sw_->data[1],
                       static_cast<std::uint32_t>(sw_->linesize[1]), &pool_);
        else
            bgrxToI420(f.pixels, f.stride, f.width, f.height, sw_->data[0],
                       static_cast<std::uint32_t>(sw_->linesize[0]), sw_->data[1],
                       static_cast<std::uint32_t>(sw_->linesize[1]), sw_->data[2],
                       static_cast<std::uint32_t>(sw_->linesize[2]), &pool_);
        const std::uint64_t t1 = nowNs();
        out.convertNs = t1 - out.encodeStartNs;
        AVFrame* in = sw_;
        AVFrame* hw = nullptr;
        if (frames_) {
            hw = av_frame_alloc();
            if (int r = av_hwframe_get_buffer(frames_, hw, 0); r < 0) {
                av_frame_free(&hw);
                return fail(ErrorCode::Internal, "hw surface: " + averr(r));
            }
            if (int r = av_hwframe_transfer_data(hw, sw_, 0); r < 0) {
                av_frame_free(&hw);
                return fail(ErrorCode::Internal, "upload: " + averr(r));
            }
            in = hw;
        }
        out.uploadNs = nowNs() - t1;
        in->pts = pts_++;
        in->pict_type = forceKey ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        if (forceKey)
            in->flags |= AV_FRAME_FLAG_KEY;
        else
            in->flags &= ~AV_FRAME_FLAG_KEY;
        const int sr = avcodec_send_frame(ctx_, in);
        av_frame_free(&hw);
        if (sr < 0)
            return fail(ErrorCode::Internal, "send_frame: " + averr(sr));
        for (;;) {
            const int r = avcodec_receive_packet(ctx_, pkt_);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF)
                break;
            if (r < 0)
                return fail(ErrorCode::Internal, "receive_packet: " + averr(r));
            out.payload.insert(out.payload.end(), pkt_->data, pkt_->data + pkt_->size);
            out.keyframe = out.keyframe || (pkt_->flags & AV_PKT_FLAG_KEY);
            av_packet_unref(pkt_);
        }
        out.encodeDoneNs = nowNs();
        return out;
    }

private:
    explicit FfEncoder(const EncoderConfig& c) : cfg_(c), pool_(std::max<std::uint32_t>(1, c.threads)) {}

    remotewm::Status init() {
        if (cfg_.width % 2 || cfg_.height % 2)
            return fail(ErrorCode::InvalidArgument, "video codecs need even dimensions");
        const bool hwPath = cfg_.hardware;
        const char* name = hwPath ? hwEncoderName(cfg_.codec) : (cfg_.codec == Codec::H264 ? "libopenh264" : nullptr);
        if (!name)
            return fail(ErrorCode::Unsupported,
                        std::string("no encoder for ") + codecName(cfg_.codec) + (hwPath ? "" : " in software"));
        const AVCodec* codec = avcodec_find_encoder_by_name(name);
        if (!codec)
            return fail(ErrorCode::Unsupported, std::string(name) + " not in this FFmpeg build");
        ctx_ = avcodec_alloc_context3(codec);
        ctx_->width = static_cast<int>(cfg_.width);
        ctx_->height = static_cast<int>(cfg_.height);
        ctx_->time_base = AVRational{1, static_cast<int>(cfg_.fps)};
        ctx_->framerate = AVRational{static_cast<int>(cfg_.fps), 1};
        ctx_->max_b_frames = 0;
        ctx_->gop_size = hwPath ? 1 << 30 : 1 << 30;
        ctx_->bit_rate = std::int64_t{cfg_.bitrateKbps} * 1000;
        ctx_->rc_max_rate = ctx_->bit_rate;
        ctx_->rc_buffer_size = static_cast<int>(
            std::min<std::int64_t>(INT32_MAX, ctx_->bit_rate * std::max<std::uint32_t>(1, cfg_.vbvFrames) / cfg_.fps));
        ctx_->color_range = AVCOL_RANGE_MPEG;
        ctx_->colorspace = AVCOL_SPC_BT709;
        ctx_->color_primaries = AVCOL_PRI_BT709;
        ctx_->color_trc = AVCOL_TRC_BT709;
        ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx_->slices = static_cast<int>(cfg_.slices);
        if (hwPath) {
            if (int r = av_hwdevice_ctx_create(&dev_, AV_HWDEVICE_TYPE_VAAPI, cfg_.device.c_str(), nullptr, 0); r < 0)
                return fail(ErrorCode::Unavailable, "VAAPI device " + cfg_.device + ": " + averr(r));
            frames_ = av_hwframe_ctx_alloc(dev_);
            auto* fc = reinterpret_cast<AVHWFramesContext*>(frames_->data);
            fc->format = AV_PIX_FMT_VAAPI;
            fc->sw_format = AV_PIX_FMT_NV12;
            fc->width = ctx_->width;
            fc->height = ctx_->height;
            fc->initial_pool_size = 4;
            if (int r = av_hwframe_ctx_init(frames_); r < 0)
                return fail(ErrorCode::Unavailable, "hw frames: " + averr(r));
            ctx_->pix_fmt = AV_PIX_FMT_VAAPI;
            ctx_->hw_frames_ctx = av_buffer_ref(frames_);
            av_opt_set_int(ctx_->priv_data, "async_depth", 1, 0);
            av_opt_set(ctx_->priv_data, "rc_mode", cfg_.rateControl.c_str(), 0);
            if (cfg_.rateControl == "CQP") {
                ctx_->global_quality = static_cast<int>(cfg_.qp);
                av_opt_set_int(ctx_->priv_data, "qp", cfg_.qp, 0);
            }
            if (cfg_.codec == Codec::H264)
                av_opt_set(ctx_->priv_data, "profile", "high", 0);
        } else {
            ctx_->pix_fmt = AV_PIX_FMT_YUV420P;
            av_opt_set_int(ctx_->priv_data, "allow_skip_frames", 0, 0);
            av_opt_set(ctx_->priv_data, "rc_mode", "bitrate", 0);
            av_opt_set_int(ctx_->priv_data, "loopfilter", 1, 0);
            ctx_->thread_count = static_cast<int>(cfg_.threads);
        }
        // Experiments: REMOTEWM_STREAM_ENC_OPTS="quality=0:coder=cavlc" (FFmpeg private options of the chosen encoder).
        AVDictionary* extra = nullptr;
        if (const char* eo = std::getenv("REMOTEWM_STREAM_ENC_OPTS"); eo && *eo)
            av_dict_parse_string(&extra, eo, "=", ":", 0);
        const int openRc = avcodec_open2(ctx_, codec, &extra);
        av_dict_free(&extra);
        if (openRc < 0)
            return fail(ErrorCode::Unavailable, std::string("open ") + name + ": " + averr(openRc));
        sw_ = av_frame_alloc();
        sw_->format = hwPath ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
        sw_->width = ctx_->width;
        sw_->height = ctx_->height;
        if (int r = av_frame_get_buffer(sw_, 64); r < 0)
            return fail(ErrorCode::Internal, "frame buffer: " + averr(r));
        pkt_ = av_packet_alloc();
        desc_ = std::string(name) + " " + std::to_string(cfg_.width) + "x" + std::to_string(cfg_.height) + " " +
                cfg_.rateControl + " " + std::to_string(cfg_.bitrateKbps) + " kbit/s vbv " +
                std::to_string(cfg_.vbvFrames) + " frame(s), no B, async 1";
        return {};
    }

    EncoderConfig cfg_;
    ParallelFor pool_;
    AVBufferRef* dev_ = nullptr;
    AVBufferRef* frames_ = nullptr;
    AVCodecContext* ctx_ = nullptr;
    AVFrame* sw_ = nullptr;
    AVPacket* pkt_ = nullptr;
    std::int64_t pts_ = 0;
    std::string desc_;
};

#endif

class FfDecoder final : public Decoder {
public:
    ~FfDecoder() override {
        av_packet_free(&pkt_);
        av_frame_free(&frame_);
        av_frame_free(&sw_);
        avcodec_free_context(&ctx_);
        av_buffer_unref(&dev_);
    }

    static Result<std::unique_ptr<Decoder>> create(Codec c, std::uint32_t w, std::uint32_t h, bool hw,
                                                   const std::string& device, std::uint32_t threads) {
        auto d = std::unique_ptr<FfDecoder>(new FfDecoder(threads));
        if (auto s = d->init(c, w, h, hw, device, threads); !s)
            return std::unexpected(s.error());
        return std::unique_ptr<Decoder>(std::move(d));
    }

    std::string describe() const override { return desc_; }

    Result<DecodeResult> decode(std::span<const std::uint8_t> payload, bool, const DecodeTarget& t) override {
        if (t.width != w_ || t.height != h_)
            return fail(ErrorCode::InvalidArgument, "target size mismatch");
        if (payload.empty() || payload.size() > kMaxFrameBytes)
            return fail(ErrorCode::ProtocolError, "empty frame");
        padded_.resize(payload.size() + AV_INPUT_BUFFER_PADDING_SIZE);
        std::memcpy(padded_.data(), payload.data(), payload.size());
        std::memset(padded_.data() + payload.size(), 0, AV_INPUT_BUFFER_PADDING_SIZE);
        pkt_->data = padded_.data();
        pkt_->size = static_cast<int>(payload.size());
        if (int r = avcodec_send_packet(ctx_, pkt_); r < 0)
            return fail(ErrorCode::ProtocolError, "send_packet: " + averr(r));
        DecodeResult res;
        res.produced = false;
        for (;;) {
            const int r = avcodec_receive_frame(ctx_, frame_);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF)
                break;
            if (r < 0)
                return fail(ErrorCode::ProtocolError, "receive_frame: " + averr(r));
            // Some encoders (AV1 on VCN) code a padded size; anything smaller or far larger is refused.
            if (frame_->width < static_cast<int>(w_) || frame_->height < static_cast<int>(h_) ||
                frame_->width > static_cast<int>(w_) + 64 || frame_->height > static_cast<int>(h_) + 64) {
                av_frame_unref(frame_);
                return fail(ErrorCode::ProtocolError, "decoded size differs from the stream size");
            }
            const std::uint64_t c0 = nowNs();
            AVFrame* src = frame_;
            if (frame_->format == kHardwareFormat) {
#ifdef _WIN32
                if (t.shareTexture && t.shareTexture(t.sink, frame_->data[0],
                                                     reinterpret_cast<std::uintptr_t>(frame_->data[1]))) {
                    res.convertNs += nowNs() - c0;
                    res.produced = true;
                    av_frame_unref(frame_);
                    continue;
                }
#endif
                av_frame_unref(sw_);
                int e = -1;
                if (mapReadback_) {  // vaDeriveImage + map: no copy, but the CPU reads GPU memory directly
                    sw_->format = AV_PIX_FMT_NV12;
                    e = av_hwframe_map(sw_, frame_, AV_HWFRAME_MAP_READ);
                    if (e < 0) {
                        av_frame_unref(sw_);
                        mapReadback_ = false;
                    }
                }
                if (e < 0)
                    e = av_hwframe_transfer_data(sw_, frame_, 0);  // vaGetImage: GPU copy into a CPU buffer
                if (e < 0) {
                    av_frame_unref(frame_);
                    return fail(ErrorCode::Internal, "readback: " + averr(e));
                }
                src = sw_;
                res.readbackNs += nowNs() - c0;
            }
            if (src->format == AV_PIX_FMT_NV12)
                nv12ToBgrx(src->data[0], static_cast<std::uint32_t>(src->linesize[0]), src->data[1],
                           static_cast<std::uint32_t>(src->linesize[1]), w_, h_, t.pixels, t.stride, &pool_);
            else if (src->format == AV_PIX_FMT_YUV420P || src->format == AV_PIX_FMT_YUVJ420P)
                i420ToBgrx(src->data[0], static_cast<std::uint32_t>(src->linesize[0]), src->data[1],
                           static_cast<std::uint32_t>(src->linesize[1]), src->data[2],
                           static_cast<std::uint32_t>(src->linesize[2]), w_, h_, t.pixels, t.stride, &pool_);
            else {
                av_frame_unref(frame_);
                return fail(ErrorCode::Unsupported, std::string("decoded pixel format ") +
                                                        av_get_pix_fmt_name(static_cast<AVPixelFormat>(src->format)));
            }
            res.convertNs += nowNs() - c0;
            res.produced = true;
            av_frame_unref(sw_);
            av_frame_unref(frame_);
        }
        res.full = true;
        return res;
    }

private:
    explicit FfDecoder(std::uint32_t threads) : pool_(std::max<std::uint32_t>(1, threads)) {
        const char* rb = std::getenv("REMOTEWM_STREAM_READBACK");  // map | transfer (default)
        mapReadback_ = kHardwareFormat == AV_PIX_FMT_VAAPI && rb && std::string(rb) == "map";
    }

    static AVPixelFormat pickHardware(AVCodecContext*, const AVPixelFormat* fmts) {
        for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
            if (*p == kHardwareFormat)
                return *p;
        for (const auto* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
            if (const auto* desc = av_pix_fmt_desc_get(*p); desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL))
                return *p;
        return AV_PIX_FMT_NONE;
    }

    remotewm::Status init(Codec c, std::uint32_t w, std::uint32_t h, bool hw, const std::string& device,
                          std::uint32_t threads) {
        w_ = w;
        h_ = h;
        const AVCodec* codec = avcodec_find_decoder(codecId(c));
        if (!codec)
            return fail(ErrorCode::Unsupported, std::string("no decoder for ") + codecName(c));
        ctx_ = avcodec_alloc_context3(codec);
        ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
        if (hw) {
            // The default Linux render node does not name a Windows adapter.
            const char* adapter = kHardwareDevice == AV_HWDEVICE_TYPE_D3D11VA ? nullptr : device.c_str();
            if (int r = av_hwdevice_ctx_create(&dev_, kHardwareDevice, adapter, nullptr, 0); r < 0)
                return fail(ErrorCode::Unavailable, std::string(kAcceleration) + " device: " + averr(r));
            ctx_->hw_device_ctx = av_buffer_ref(dev_);
            ctx_->get_format = &FfDecoder::pickHardware;
            ctx_->thread_count = 1;
        } else {
            ctx_->thread_count = static_cast<int>(threads);
            ctx_->thread_type = FF_THREAD_SLICE;  // never FF_THREAD_FRAME: it delays output by (threads - 1) frames
        }
        if (int r = avcodec_open2(ctx_, codec, nullptr); r < 0)
            return fail(ErrorCode::Unavailable, "open decoder: " + averr(r));
        frame_ = av_frame_alloc();
        sw_ = av_frame_alloc();
        pkt_ = av_packet_alloc();
        desc_ = std::string(codec->name) + (hw ? std::string(" + ") + kAcceleration : " software") + ", low-delay";
        return {};
    }

    ParallelFor pool_;
    std::uint32_t w_ = 0, h_ = 0;
    AVBufferRef* dev_ = nullptr;
    AVCodecContext* ctx_ = nullptr;
    AVFrame* frame_ = nullptr;
    AVFrame* sw_ = nullptr;
    AVPacket* pkt_ = nullptr;
    std::vector<std::uint8_t> padded_;
    std::string desc_;
    bool mapReadback_ = false;
};

}  // namespace

std::unique_ptr<Encoder> makeTileEncoder(const EncoderConfig& c);
std::unique_ptr<Decoder> makeTileDecoder(Codec c, std::uint32_t w, std::uint32_t h, std::uint32_t threads);

// Shipping rule: never run against a GPL FFmpeg (Ubuntu's libavcodec is --enable-gpl).
static remotewm::Status lgplOnly() {
    const std::string lic = avcodec_license();
    if (lic.rfind("LGPL", 0) != 0)
        return fail(ErrorCode::PermissionDenied,
                    "refusing FFmpeg licensed as \"" + lic + "\" (need an LGPL-only build)");
    return {};
}

Result<std::unique_ptr<Encoder>> makeEncoder(const EncoderConfig& cfg) {
    if (cfg.width == 0 || cfg.height == 0 || cfg.width > kMaxDimension || cfg.height > kMaxDimension)
        return fail(ErrorCode::InvalidArgument, "bad dimensions");
    if (isTileCodec(cfg.codec))
        return makeTileEncoder(cfg);
    if (auto s = lgplOnly(); !s)
        return std::unexpected(s.error());
#ifdef _WIN32
    return fail(ErrorCode::Unsupported, "Windows Host sends lossless tiles only");
#else
    return FfEncoder::create(cfg);
#endif
}

Result<std::unique_ptr<Decoder>> makeDecoder(Codec codec, std::uint32_t width, std::uint32_t height, bool hardware,
                                             const std::string& device, std::uint32_t threads) {
    if (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension)
        return fail(ErrorCode::InvalidArgument, "bad dimensions");
    if (isTileCodec(codec))
        return makeTileDecoder(codec, width, height, threads);
    if (auto s = lgplOnly(); !s)
        return std::unexpected(s.error());
#ifdef _WIN32
    if (hardware) {
        auto accelerated = FfDecoder::create(codec, width, height, true, device, threads);
        if (accelerated)
            return accelerated;
        hardware = false;  // remote sessions and headless VMs may have no D3D11 video device
    }
#endif
    return FfDecoder::create(codec, width, height, hardware, device, threads);
}

}  // namespace remotewm::stream
