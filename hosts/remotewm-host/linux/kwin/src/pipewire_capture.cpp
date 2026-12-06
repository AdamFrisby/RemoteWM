#include "remotewm/kwin/pipewire_capture.h"

#include <time.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wshadow"
#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/param.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>

namespace remotewm::kwin {

namespace {
std::uint64_t monoNs() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(ts.tv_nsec);
}
constexpr std::int32_t kMaxExtent = 16384;
constexpr std::int32_t kMaxCursor = 256;
constexpr int kMaxDamageRects = 16;
std::size_t cursorMetaSize(int w, int h) {
    return sizeof(spa_meta_cursor) + sizeof(spa_meta_bitmap) + static_cast<std::size_t>(w) * h * 4;
}
}  // namespace

// ---- PipeWireLoop -----------------------------------------------------------------------------------------------

struct PipeWireLoop::CoreListener {
    spa_hook hook{};
    PipeWireLoop* self = nullptr;
    static void onError(void* data, uint32_t id, int, int res, const char*) {
        auto* l = static_cast<CoreListener*>(data);
        if (id == PW_ID_CORE && res == -EPIPE)
            l->self->coreError_ = true;
    }
};

std::unique_ptr<PipeWireLoop> PipeWireLoop::create(std::string& error) {
    pw_init(nullptr, nullptr);
    std::unique_ptr<PipeWireLoop> l(new PipeWireLoop());
    l->loop_ = pw_loop_new(nullptr);
    if (!l->loop_) {
        error = "pw_loop_new failed";
        return nullptr;
    }
    l->context_ = pw_context_new(l->loop_, nullptr, 0);
    if (!l->context_) {
        error = "pw_context_new failed";
        return nullptr;
    }
    l->core_ = pw_context_connect(l->context_, nullptr, 0);
    if (!l->core_) {
        error = std::string("cannot connect to the PipeWire daemon: ") + std::strerror(errno);
        return nullptr;
    }
    l->coreListener_ = std::make_unique<CoreListener>();
    l->coreListener_->self = l.get();
    static const pw_core_events events = {
        .version = PW_VERSION_CORE_EVENTS,
        .error = CoreListener::onError,
    };
    pw_core_add_listener(l->core_, &l->coreListener_->hook, &events, l->coreListener_.get());
    return l;
}

PipeWireLoop::~PipeWireLoop() {
    if (coreListener_)
        spa_hook_remove(&coreListener_->hook);
    if (core_)
        pw_core_disconnect(core_);
    if (context_)
        pw_context_destroy(context_);
    if (loop_)
        pw_loop_destroy(loop_);
}

int PipeWireLoop::fd() const {
    return loop_ ? pw_loop_get_fd(loop_) : -1;
}

void PipeWireLoop::iterate() {
    if (!loop_)
        return;
    // Entered only for the iteration: pw_loop_enter takes the loop's lock for the calling thread, and the loop may be
    // created on one thread and driven from another (remotewm-stream-host: main thread vs capture thread).
    pw_loop_enter(loop_);
    pw_loop_iterate(loop_, 0);
    pw_loop_leave(loop_);
}

// ---- PipeWireStream ---------------------------------------------------------------------------------------------

struct PipeWireStream::Impl {
    PipeWireStream* owner = nullptr;
    pw_stream* stream = nullptr;
    spa_hook listener{};
    spa_video_info_raw info{};

    static void onState(void* data, pw_stream_state, pw_stream_state state, const char* error) {
        auto* o = static_cast<Impl*>(data)->owner;
        if (state == PW_STREAM_STATE_ERROR) {
            o->failed_ = true;
            o->error_ = error ? std::string(error).substr(0, 200) : std::string("stream error");
        } else if (state == PW_STREAM_STATE_UNCONNECTED && o->streaming_) {
            o->failed_ = true;
            o->error_ = "stream disconnected";
        }
        o->streaming_ = state == PW_STREAM_STATE_STREAMING;
    }

    static void onParam(void* data, uint32_t id, const spa_pod* param) {
        auto* self = static_cast<Impl*>(data);
        if (!param || id != SPA_PARAM_Format)
            return;
        uint32_t mediaType = 0, mediaSubtype = 0;
        if (spa_format_parse(param, &mediaType, &mediaSubtype) < 0 || mediaType != SPA_MEDIA_TYPE_video ||
            mediaSubtype != SPA_MEDIA_SUBTYPE_raw)
            return;
        if (spa_format_video_raw_parse(param, &self->info) < 0)
            return;
        auto* o = self->owner;
        o->damageAll_ = true;

        uint8_t buffer[1024];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
        const spa_pod* params[4];
        int n = 0;
        params[n++] = static_cast<const spa_pod*>(
            spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_dataType,
                                       SPA_POD_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr))));
        params[n++] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
            SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_header))));
        params[n++] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
            &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoDamage),
            SPA_PARAM_META_size,
            SPA_POD_CHOICE_RANGE_Int(sizeof(spa_meta_region) * kMaxDamageRects, sizeof(spa_meta_region) * 1,
                                     sizeof(spa_meta_region) * kMaxDamageRects)));
        params[n++] = static_cast<const spa_pod*>(
            spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
                                       SPA_POD_Id(SPA_META_Cursor), SPA_PARAM_META_size,
                                       SPA_POD_CHOICE_RANGE_Int(cursorMetaSize(64, 64), cursorMetaSize(1, 1),
                                                                cursorMetaSize(kMaxCursor, kMaxCursor))));
        pw_stream_update_params(self->stream, params, static_cast<uint32_t>(n));
    }

    void readCursor(spa_buffer* sb) {
        auto* mc =
            static_cast<spa_meta_cursor*>(spa_buffer_find_meta_data(sb, SPA_META_Cursor, sizeof(spa_meta_cursor)));
        if (!mc)
            return;
        PipeWireCursor& c = owner->cursor_;
        c.present = true;
        const bool visible = spa_meta_cursor_is_valid(mc);
        bool changed = visible != c.visible;
        c.visible = visible;
        if (!visible) {
            if (changed)
                ++owner->cursorSerial_;
            return;
        }
        if (c.x != mc->position.x || c.y != mc->position.y)
            changed = true;
        c.x = mc->position.x;
        c.y = mc->position.y;
        if (mc->bitmap_offset >= sizeof(spa_meta_cursor)) {
            auto* bm = SPA_PTROFF(mc, mc->bitmap_offset, spa_meta_bitmap);
            const auto w = static_cast<std::int32_t>(bm->size.width), h = static_cast<std::int32_t>(bm->size.height);
            if (w > 0 && h > 0 && w <= kMaxCursor && h <= kMaxCursor && bm->offset >= sizeof(spa_meta_bitmap) &&
                bm->stride >= w * 4) {
                const auto* src = SPA_PTROFF(bm, bm->offset, const uint8_t);
                c.width = w;
                c.height = h;
                c.hotX = mc->hotspot.x;
                c.hotY = mc->hotspot.y;
                c.bgra.resize(static_cast<std::size_t>(w) * h * 4);
                const bool rgba = bm->format == SPA_VIDEO_FORMAT_RGBA || bm->format == SPA_VIDEO_FORMAT_RGBx;
                for (std::int32_t y = 0; y < h; ++y) {
                    const uint8_t* s = src + static_cast<std::size_t>(y) * bm->stride;
                    uint8_t* d = c.bgra.data() + static_cast<std::size_t>(y) * w * 4;
                    for (std::int32_t x = 0; x < w; ++x, s += 4, d += 4) {
                        d[0] = rgba ? s[2] : s[0];
                        d[1] = s[1];
                        d[2] = rgba ? s[0] : s[2];
                        d[3] = s[3];
                    }
                }
                ++c.shapeSerial;
                changed = true;
            }
        }
        if (changed)
            ++owner->cursorSerial_;
    }

    void readDamage(spa_buffer* sb) {
        spa_meta* dm = spa_buffer_find_meta(sb, SPA_META_VideoDamage);
        if (!dm) {
            owner->damageAll_ = true;
            return;
        }
        spa_meta_region* r;
        spa_meta_for_each(r, dm) {
            if (!spa_meta_region_is_valid(r))
                break;
            if (owner->damage_.size() >= 64) {
                owner->damageAll_ = true;
                break;
            }
            owner->damage_.push_back({r->region.position.x, r->region.position.y,
                                      static_cast<std::int32_t>(r->region.size.width),
                                      static_cast<std::int32_t>(r->region.size.height)});
        }
    }

    void readPixels(spa_buffer* sb) {
        spa_data& d = sb->datas[0];
        if (!d.data || !d.chunk || d.chunk->size == 0)
            return;  // cursor-only update
        const auto w = static_cast<std::int32_t>(info.size.width), h = static_cast<std::int32_t>(info.size.height);
        if (w <= 0 || h <= 0 || w > kMaxExtent || h > kMaxExtent)
            return;
        const std::uint32_t stride =
            d.chunk->stride > 0 ? static_cast<std::uint32_t>(d.chunk->stride) : static_cast<std::uint32_t>(w) * 4;
        const std::uint64_t need = static_cast<std::uint64_t>(d.chunk->offset) +
                                   static_cast<std::uint64_t>(stride) * (h - 1) + static_cast<std::uint64_t>(w) * 4;
        if (stride < static_cast<std::uint32_t>(w) * 4 || need > d.maxsize)
            return;
        const auto fmt = info.format;
        const bool swap = fmt == SPA_VIDEO_FORMAT_RGBx || fmt == SPA_VIDEO_FORMAT_RGBA;
        const bool alpha = fmt == SPA_VIDEO_FORMAT_BGRA || fmt == SPA_VIDEO_FORMAT_RGBA;
        if (owner->width_ != w || owner->height_ != h)
            owner->damageAll_ = true;
        owner->width_ = w;
        owner->height_ = h;
        owner->alpha_ = alpha;
        owner->pixels_.resize(static_cast<std::size_t>(w) * h * 4);
        const auto* base = static_cast<const uint8_t*>(d.data) + d.chunk->offset;
        for (std::int32_t y = 0; y < h; ++y) {
            const uint8_t* s = base + static_cast<std::size_t>(y) * stride;
            uint8_t* o = owner->pixels_.data() + static_cast<std::size_t>(y) * w * 4;
            if (!swap && alpha) {
                std::memcpy(o, s, static_cast<std::size_t>(w) * 4);
                continue;
            }
            for (std::int32_t x = 0; x < w; ++x, s += 4, o += 4) {
                o[0] = swap ? s[2] : s[0];
                o[1] = s[1];
                o[2] = swap ? s[0] : s[2];
                o[3] = alpha ? s[3] : 0xff;
            }
        }
        ++owner->frames_;
        owner->lastFrameNs_ = monoNs();
        readDamage(sb);
    }

    static void onProcess(void* data) {
        auto* self = static_cast<Impl*>(data);
        while (pw_buffer* b = pw_stream_dequeue_buffer(self->stream)) {
            spa_buffer* sb = b->buffer;
            auto* hdr =
                static_cast<spa_meta_header*>(spa_buffer_find_meta_data(sb, SPA_META_Header, sizeof(spa_meta_header)));
            if (!(hdr && (hdr->flags & SPA_META_HEADER_FLAG_CORRUPTED)) && sb->n_datas > 0) {
                self->readCursor(sb);
                self->readPixels(sb);
            }
            pw_stream_queue_buffer(self->stream, b);
        }
    }
};

std::unique_ptr<PipeWireStream> PipeWireStream::connect(PipeWireLoop& loop, std::uint32_t node, const std::string& name,
                                                        std::string& error) {
    if (!loop.core()) {
        error = "no PipeWire connection";
        return nullptr;
    }
    std::unique_ptr<PipeWireStream> s(new PipeWireStream());
    s->impl_ = std::make_unique<Impl>();
    s->impl_->owner = s.get();
    pw_properties* props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
                                             PW_KEY_MEDIA_ROLE, "Screen", nullptr);
    s->impl_->stream = pw_stream_new(loop.core(), name.c_str(), props);
    if (!s->impl_->stream) {
        error = "pw_stream_new failed";
        return nullptr;
    }
    static const pw_stream_events events = {
        .version = PW_VERSION_STREAM_EVENTS,
        .state_changed = Impl::onState,
        .param_changed = Impl::onParam,
        .process = Impl::onProcess,
    };
    pw_stream_add_listener(s->impl_->stream, &s->impl_->listener, &events, s->impl_.get());

    uint8_t buffer[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
    spa_rectangle defSize{1920, 1080}, minSize{1, 1},
        maxSize{static_cast<uint32_t>(kMaxExtent), static_cast<uint32_t>(kMaxExtent)};
    spa_fraction defRate{0, 1}, minRate{0, 1}, maxRate{1000, 1};
    const spa_pod* format = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
        SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA,
                               SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&defSize, &minSize, &maxSize), SPA_FORMAT_VIDEO_framerate,
        SPA_POD_CHOICE_RANGE_Fraction(&defRate, &minRate, &maxRate)));
    const int rc = pw_stream_connect(
        s->impl_->stream, PW_DIRECTION_INPUT, node,
        static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), &format, 1);
    if (rc < 0) {
        error = std::string("pw_stream_connect failed: ") + spa_strerror(rc);
        return nullptr;
    }
    return s;
}

PipeWireStream::~PipeWireStream() {
    if (impl_ && impl_->stream) {
        spa_hook_remove(&impl_->listener);
        pw_stream_disconnect(impl_->stream);
        pw_stream_destroy(impl_->stream);
    }
}

std::optional<std::vector<DamageRect>> PipeWireStream::takeDamage() {
    if (damageAll_) {
        damageAll_ = false;
        damage_.clear();
        return std::nullopt;
    }
    std::vector<DamageRect> d;
    d.swap(damage_);
    return d;
}

}  // namespace remotewm::kwin
#pragma GCC diagnostic pop
