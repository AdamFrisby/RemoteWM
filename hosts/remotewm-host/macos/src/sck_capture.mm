#import "sck_capture.h"

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <dlfcn.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "mac_util.h"
#include "remotewm/base/log.h"
#include "window_model.h"

// NOT at global scope: <MacTypes.h> (via CoreFoundation) declares global ::Rect, ::Point and ::Size.
namespace remotewm::host::mac {

using seamless::Rect;
using seamless::Size;

namespace {

constexpr const char* kLog = "host.mac.capture";
constexpr std::size_t kMaxRawDirty = 256;
constexpr std::uint64_t kIdleStopMs = 3000;
constexpr std::uint64_t kRetryMs = 2000;
constexpr int kMaxFailures = 3;

// Written by the sample handler queue, read by the engine thread.
struct FrameSlot {
    std::mutex m;
    CVPixelBufferRef buffer = nullptr;  // retained, newest complete frame
    RectD contentRect;
    bool haveContentRect = false;
    double scaleFactor = 1.0;
    std::vector<RectD> dirty;  // raw SCStreamFrameInfoDirtyRects since the last take
    bool dirtyUnknown = false; // a complete frame without dirty rects, or too many: full compare
    std::uint64_t seq = 0;
    bool stopped = false;
    long error = 0;
    ~FrameSlot() {
        if (buffer) CVPixelBufferRelease(buffer);
    }
};

RectD rectFromDict(id obj, bool& ok) {
    ok = false;
    if (![obj isKindOfClass:NSDictionary.class]) return {};
    CGRect r;
    if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)obj, &r)) return {};
    ok = true;
    return RectD{r.origin.x, r.origin.y, r.size.width, r.size.height};
}

using CreateImageFn = CGImageRef (*)(CGRect, CGWindowListOption, CGWindowID, CGWindowImageOption);

CreateImageFn legacyCreateImage() {
    static CreateImageFn fn = reinterpret_cast<CreateImageFn>(::dlsym(RTLD_DEFAULT, "CGWindowListCreateImage"));
    return fn;
}

}  // namespace
}  // namespace remotewm::host::mac

using remotewm::host::mac::FrameSlot;

@interface RemoteWMStreamSink : NSObject <SCStreamOutput, SCStreamDelegate>
- (instancetype)initWithSlot:(std::shared_ptr<FrameSlot>)slot;
@end

@implementation RemoteWMStreamSink {
    std::shared_ptr<FrameSlot> _slot;
}

- (instancetype)initWithSlot:(std::shared_ptr<FrameSlot>)slot {
    if ((self = [super init])) _slot = std::move(slot);
    return self;
}

// https://developer.apple.com/documentation/screencapturekit/scstreamoutput/3928182-stream
- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sampleBuffer)) return;
    CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
    if (!atts || CFArrayGetCount(atts) < 1) return;
    NSDictionary* info = (__bridge NSDictionary*)CFArrayGetValueAtIndex(atts, 0);
    // SCFrameStatusIdle = nothing changed since the previous frame; Blank/Suspended/Started/Stopped carry no pixels.
    NSNumber* status = info[SCStreamFrameInfoStatus];
    if (![status isKindOfClass:NSNumber.class] || status.integerValue != SCFrameStatusComplete) return;
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!pb) return;
    bool okRect = false;
    const remotewm::host::mac::RectD content = remotewm::host::mac::rectFromDict(info[SCStreamFrameInfoContentRect], okRect);
    NSNumber* sf = info[SCStreamFrameInfoScaleFactor];
    id dirtyObj = info[SCStreamFrameInfoDirtyRects];
    std::lock_guard lock(_slot->m);
    if (_slot->buffer) CVPixelBufferRelease(_slot->buffer);
    _slot->buffer = CVPixelBufferRetain(pb);
    _slot->haveContentRect = okRect;
    _slot->contentRect = content;
    _slot->scaleFactor = [sf isKindOfClass:NSNumber.class] ? sf.doubleValue : 1.0;
    if ([dirtyObj isKindOfClass:NSArray.class]) {
        for (id d in (NSArray*)dirtyObj) {
            bool ok = false;
            const auto r = remotewm::host::mac::rectFromDict(d, ok);
            if (ok) _slot->dirty.push_back(r);
        }
        if (_slot->dirty.size() > remotewm::host::mac::kMaxRawDirty) {
            _slot->dirty.clear();
            _slot->dirtyUnknown = true;
        }
    } else {
        _slot->dirtyUnknown = true;
    }
    ++_slot->seq;
}

// https://developer.apple.com/documentation/screencapturekit/scstreamdelegate/3928181-stream
- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    (void)stream;
    std::lock_guard lock(_slot->m);
    _slot->stopped = true;
    _slot->error = error ? static_cast<long>(error.code) : -1;
}
@end

namespace remotewm::host::mac {

using seamless::Rect;
using seamless::Size;

struct SckCapture::Impl {
    struct Stream {
        SCStream* stream = nil;
        RemoteWMStreamSink* sink = nil;
        std::shared_ptr<FrameSlot> slot;
        Size configured;
        std::uint64_t lastUsed = 0, startedAt = 0, lastSeq = 0;
        Rect lastContent;
    };
    struct Health {
        int failures = 0;
        std::uint64_t retryAt = 0;
    };

    dispatch_queue_t queue = dispatch_queue_create("remotewm.host.sck", DISPATCH_QUEUE_SERIAL);
    std::map<std::uint32_t, Stream> streams;
    std::map<std::uint32_t, Health> health;
    const bool forceLegacy = [] {
        const char* v = std::getenv("REMOTEWM_HOST_MAC_CAPTURE");
        return v && std::strcmp(v, "cgwindow") == 0;
    }();

    // SCShareableContent cache, written by completion handlers on arbitrary queues. Shared so that a handler
    // firing after shutdown touches live memory.
    struct ContentCache {
        std::mutex m;
        NSDictionary<NSNumber*, SCWindow*>* windows = nil;
        bool fetching = false;
        bool stale = true;  // the window list changed since the last fetch
        std::uint64_t fetchedAt = 0;
        std::atomic<bool> denied{false};
    };
    std::shared_ptr<ContentCache> content = std::make_shared<ContentCache>();

    void requestContent(std::uint64_t now) {
        std::shared_ptr<ContentCache> cache = content;
        {
            std::lock_guard lock(cache->m);
            if (cache->fetching || now < cache->fetchedAt + 250) return;  // at most 4 fetches a second
            cache->fetching = true;
            cache->fetchedAt = now;
        }
        // https://developer.apple.com/documentation/screencapturekit/scshareablecontent/3916716-getshareablecontentexcludingdesk
        [SCShareableContent getShareableContentExcludingDesktopWindows:YES
                                                   onScreenWindowsOnly:NO
                                                     completionHandler:^(SCShareableContent* content, NSError* error) {
                                                       NSMutableDictionary<NSNumber*, SCWindow*>* map = nil;
                                                       if (!error && content) {
                                                           map = [NSMutableDictionary dictionaryWithCapacity:content.windows.count];
                                                           for (SCWindow* w in content.windows) map[@(w.windowID)] = w;
                                                       }
                                                       std::lock_guard lock(cache->m);
                                                       cache->fetching = false;
                                                       if (map) {
                                                           cache->windows = map;
                                                           cache->stale = false;
                                                           cache->denied = false;
                                                       } else if (error.code == SCStreamErrorUserDeclined) {
                                                           cache->denied = true;
                                                       }
                                                       if (error) log::warn(kLog, "content.failed", {{"code", static_cast<long>(error.code)}});
                                                     }];
    }

    SCWindow* lookup(std::uint32_t wid) {
        std::lock_guard lock(content->m);
        return content->windows ? content->windows[@(wid)] : nil;
    }

    static SCStreamConfiguration* config(Size px) {
        SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
        cfg.width = static_cast<size_t>(std::max(1, px.w));
        cfg.height = static_cast<size_t>(std::max(1, px.h));
        cfg.pixelFormat = kCVPixelFormatType_32BGRA;
        cfg.colorSpaceName = kCGColorSpaceSRGB;
        cfg.showsCursor = NO;           // the cursor goes to controllers as its own image (cursorImage)
        cfg.queueDepth = 3;             // the minimum: lowest latency, fewest surfaces held
        cfg.minimumFrameInterval = CMTimeMake(1, 30);
        cfg.capturesAudio = NO;
        if (@available(macOS 14.0, *)) cfg.ignoreShadowsSingleWindow = YES;
        return cfg;
    }

    void stop(Stream& s) {
        SCStream* st = s.stream;
        RemoteWMStreamSink* sink = s.sink;
        if (st)
            [st stopCaptureWithCompletionHandler:^(NSError*) {
              (void)st;    // keep the stream and its output alive until it has stopped
              (void)sink;
            }];
        s.stream = nil;
        s.sink = nil;
    }

    bool start(std::uint32_t wid, SCWindow* window, Size px, std::uint64_t now) {
        Stream s;
        s.slot = std::make_shared<FrameSlot>();
        s.sink = [[RemoteWMStreamSink alloc] initWithSlot:s.slot];
        // https://developer.apple.com/documentation/screencapturekit/sccontentfilter/3919804-initwithdesktopindependentwindow
        SCContentFilter* filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:window];
        s.stream = [[SCStream alloc] initWithFilter:filter configuration:config(px) delegate:s.sink];
        NSError* err = nil;
        if (![s.stream addStreamOutput:s.sink type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&err]) {
            log::warn(kLog, "stream.output_failed", {{"window", wid}, {"code", static_cast<long>(err.code)}});
            return false;
        }
        std::shared_ptr<FrameSlot> slot = s.slot;
        [s.stream startCaptureWithCompletionHandler:^(NSError* error) {
          if (!error) return;
          std::lock_guard lock(slot->m);
          slot->stopped = true;
          slot->error = static_cast<long>(error.code);
        }];
        s.configured = px;
        s.lastUsed = s.startedAt = now;
        streams[wid] = std::move(s);
        log::debug(kLog, "stream.started", {{"window", wid}});
        return true;
    }

    std::optional<CapturedWindow> legacy(std::uint32_t wid) {
        CreateImageFn fn = legacyCreateImage();
        if (!fn) return std::nullopt;
        CGImageRef img = fn(CGRectNull, kCGWindowListOptionIncludingWindow, wid, kCGWindowImageBoundsIgnoreFraming | kCGWindowImageBestResolution);
        if (!img) return std::nullopt;
        const auto w = static_cast<std::int32_t>(CGImageGetWidth(img)), h = static_cast<std::int32_t>(CGImageGetHeight(img));
        auto rendered = renderCgImage(img, w, h, true);
        CGImageRelease(img);
        if (!rendered) return std::nullopt;
        CapturedWindow out;
        out.width = rendered->width;
        out.height = rendered->height;
        out.bgra = std::move(rendered->bgra);
        out.premultipliedAlpha = true;
        return out;
    }
};

SckCapture::SckCapture() : impl_(std::make_unique<Impl>()) {}

SckCapture::~SckCapture() { stopAll(); }

bool SckCapture::permissionDenied() const { return impl_->content->denied.load(); }

void SckCapture::windowsChanged() {
    std::lock_guard lock(impl_->content->m);
    impl_->content->stale = true;
}

void SckCapture::stopAll() {
    for (auto& [_, s] : impl_->streams) impl_->stop(s);
    impl_->streams.clear();
}

void SckCapture::collect(std::uint64_t now) {
    for (auto it = impl_->streams.begin(); it != impl_->streams.end();) {
        if (now > it->second.lastUsed + kIdleStopMs) {
            impl_->stop(it->second);
            it = impl_->streams.erase(it);
        } else {
            ++it;
        }
    }
    std::erase_if(impl_->health, [&](const auto& kv) { return kv.second.failures < kMaxFailures && now > kv.second.retryAt + 60000; });
}

std::optional<CapturedWindow> SckCapture::capture(std::uint32_t wid, Size px, std::uint64_t now) {
    Impl& d = *impl_;
    if (px.empty()) return std::nullopt;
    Impl::Health& h = d.health[wid];
    if (d.forceLegacy || h.failures >= kMaxFailures) return d.legacy(wid);
    auto it = d.streams.find(wid);
    if (it == d.streams.end()) {
        if (now < h.retryAt) return std::nullopt;
        SCWindow* w = d.lookup(wid);
        if (!w) {
            d.requestContent(now);  // a new window: not in the cached shareable content yet
            return std::nullopt;
        }
        if (!d.start(wid, w, px, now)) {
            ++h.failures;
            h.retryAt = now + kRetryMs;
        }
        return std::nullopt;
    }
    Impl::Stream& s = it->second;
    s.lastUsed = now;
    bool stopped = false;
    {
        std::lock_guard lock(s.slot->m);
        stopped = s.slot->stopped;
        if (stopped) {
            const long code = s.slot->error;
            if (code == SCStreamErrorUserDeclined) d.content->denied = true;
            else ++h.failures;
            h.retryAt = now + kRetryMs;
            log::warn(kLog, "stream.stopped", {{"window", wid}, {"code", code}, {"failures", h.failures}});
        }
    }
    if (stopped) {
        d.stop(s);
        d.streams.erase(it);
        return std::nullopt;
    }
    // Follow the window's size (the engine keyframes on a size change anyway).
    if (std::abs(px.w - s.configured.w) > 1 || std::abs(px.h - s.configured.h) > 1) {
        [s.stream updateConfiguration:Impl::config(px) completionHandler:^(NSError*) {}];
        s.configured = px;
    }
    CVPixelBufferRef buf = nullptr;
    std::vector<RectD> dirty;
    bool dirtyUnknown = false, haveContent = false;
    RectD contentRect;
    double scaleFactor = 1.0;
    std::uint64_t seq = 0;
    {
        std::lock_guard lock(s.slot->m);
        if (!s.slot->buffer) return std::nullopt;  // no complete frame yet
        buf = CVPixelBufferRetain(s.slot->buffer);
        dirty.swap(s.slot->dirty);
        dirtyUnknown = s.slot->dirtyUnknown;
        s.slot->dirtyUnknown = false;
        haveContent = s.slot->haveContentRect;
        contentRect = s.slot->contentRect;
        scaleFactor = s.slot->scaleFactor;
        seq = s.slot->seq;
    }
    CapturedWindow out;
    out.premultipliedAlpha = true;  // WindowServer surfaces are premultiplied BGRA: rounded corners stay transparent
    bool ok = false;
    Rect content;
    double mult = 1.0;
    if (CVPixelBufferLockBaseAddress(buf, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
        const auto w = static_cast<std::int32_t>(CVPixelBufferGetWidth(buf)), hh = static_cast<std::int32_t>(CVPixelBufferGetHeight(buf));
        const auto* base = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddress(buf));
        const std::size_t bpr = CVPixelBufferGetBytesPerRow(buf);
        if (CVPixelBufferGetPixelFormatType(buf) == kCVPixelFormatType_32BGRA) {
            mult = haveContent ? frameInfoMultiplier(contentRect, scaleFactor, w, hh) : 1.0;
            content = haveContent ? contentPixels(scaled(contentRect, mult), w, hh) : Rect{};
            if (content.empty()) content = Rect{0, 0, w, hh};
            ok = copyBgra(base, bpr, w, hh, content, out.bgra);
        }
        CVPixelBufferUnlockBaseAddress(buf, kCVPixelBufferLock_ReadOnly);
    }
    CVPixelBufferRelease(buf);
    if (!ok) return std::nullopt;
    if (s.lastSeq == 0 && std::getenv("REMOTEWM_HOST_MAC_DEBUG_FRAMES")) {
        // Opt-in (VERIFY.md 8.4): the raw frame-info geometry, to check frameInfoMultiplier. Off by default: logs
        // are metadata only.
        log::info(kLog, "stream.frameinfo", {{"window", wid}, {"content_w", contentRect.w}, {"content_h", contentRect.h},
                                             {"scale_factor", scaleFactor}, {"multiplier", mult}, {"crop_w", content.w},
                                             {"crop_h", content.h}, {"dirty_rects", dirty.size()}});
    }
    out.width = content.w;
    out.height = content.h;
    if (std::getenv("REMOTEWM_HOST_MAC_NO_DAMAGE") || s.lastSeq == 0 || dirtyUnknown || content != s.lastContent) {
        out.damage = std::nullopt;  // unknown: the engine compares tiles
    } else if (seq == s.lastSeq) {
        out.damage = std::vector<Rect>{};  // nothing new since the previous capture
    } else {
        for (RectD& r : dirty) r = scaled(r, mult);
        out.damage = mapDirtyRects(dirty, content);
    }
    s.lastSeq = seq;
    s.lastContent = content;
    return out;
}

}  // namespace remotewm::host::mac
