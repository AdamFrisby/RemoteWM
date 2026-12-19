#import "sck_audio.h"
#import <CoreMedia/CoreMedia.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <atomic>
#include <mutex>
#include "mac_util.h"
#include "remotewm/base/log.h"
#include "audio_samples.h"

namespace {
struct AudioSlot {
    std::mutex mutex;
    remotewm::host::mac::PlaybackBuffer samples;
    SCContentFilter* filter = nil;
    std::atomic<bool> failed{false}, started{false}, cancelled{false};
};

}  // namespace

@interface RemoteWMAudioSink : NSObject <SCStreamDelegate, SCStreamOutput> {
@public
    std::shared_ptr<AudioSlot> slot;
}
@end

@implementation RemoteWMAudioSink
- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    (void)stream;
    if (slot->cancelled || slot->failed) return;
    if (type == SCStreamOutputTypeAudio && CMSampleBufferIsValid(sample) && CMSampleBufferDataIsReady(sample)
        && CMSampleBufferGetNumSamples(sample) > 0) {
        std::lock_guard lock(slot->mutex);
        if (!slot->cancelled && !remotewm::host::mac::decodeAudio(sample, slot->samples)) slot->failed = true;
    }
}
- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    (void)stream;
    (void)error;
    slot->failed = true;
}
@end

namespace remotewm::host::mac {

// Each selection owns its slot. Late callbacks cannot reach a subsequent listener.
struct SckAudio::Impl {
    std::shared_ptr<AudioSlot> slot = std::make_shared<AudioSlot>();
    SCStream* stream = nil;
    RemoteWMAudioSink* sink = nil;
    dispatch_queue_t queue = dispatch_queue_create("remotewm.host.audio", DISPATCH_QUEUE_SERIAL);
    std::uint32_t window, pid;
    std::uint64_t requested = monotonicMs();

    Impl(std::uint32_t wid, std::uint32_t owner) : window(wid), pid(owner) {
        auto state = slot;
        [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:NO
            completionHandler:^(SCShareableContent* content, NSError* error) {
                if (state->cancelled) return;
                if (!error && content.displays.count) {
                    for (SCWindow* w in content.windows) {
                        SCRunningApplication* app = w.owningApplication;
                        if (w.windowID != wid || !app || app.processID != static_cast<pid_t>(owner)) continue;
                        SCDisplay* display = nil;
                        for (SCDisplay* candidate in content.displays)
                            if (CGRectIntersectsRect(candidate.frame, w.frame)) { display = candidate; break; }
                        if (!display) break;
                        SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:display includingApplications:@[app]
                                                             exceptingWindows:@[]];
                        if (!filter) break;
                        if (@available(macOS 15.2, *)) {
                            NSArray<SCRunningApplication*>* included = filter.includedApplications;
                            if (included.count != 1 || included.firstObject.processID != app.processID) break;
                            for (SCWindow* selected in filter.includedWindows) {
                                if (selected.owningApplication.processID != app.processID) {
                                    state->failed = true;
                                    return;
                                }
                            }
                        }
                        std::lock_guard lock(state->mutex);
                        state->filter = filter;
                        return;
                    }
                }
                state->failed = true;
            }];
    }

    void start(SCContentFilter* filter) {
        SCStreamConfiguration* config = [SCStreamConfiguration new];
        config.capturesAudio = YES;
        config.excludesCurrentProcessAudio = YES;
        config.sampleRate = 48000;
        config.channelCount = 2;
        sink = [RemoteWMAudioSink new];
        sink->slot = slot;
        stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:sink];
        NSError* error = nil;
        if (![stream addStreamOutput:sink type:SCStreamOutputTypeAudio sampleHandlerQueue:queue error:&error]) {
            slot->failed = true;
            return;
        }
        auto state = slot;
        SCStream* st = stream;
        [st startCaptureWithCompletionHandler:^(NSError* err) {
            if (err) state->failed = true;
            else {
                state->started = true;
                if (state->cancelled) [st stopCaptureWithCompletionHandler:nil];
            }
        }];
    }

    ~Impl() {
        slot->cancelled = true;
        SCStream* st = stream;
        RemoteWMAudioSink* output = sink;
        if (st && slot->started) [st stopCaptureWithCompletionHandler:^(NSError*) { (void)st; (void)output; }];
    }
};

SckAudio::SckAudio() = default;
SckAudio::~SckAudio() = default;
void SckAudio::stop() { d_.reset(); }

std::string SckAudio::poll(std::uint32_t window, std::uint32_t pid, bool& failed) {
    if (!d_ || d_->window != window || d_->pid != pid) {
        stop();
        log::info("host.mac", "application_audio.source_selected", {});
        d_ = std::make_unique<Impl>(window, pid);
    }
    auto& slot = *d_->slot;
    failed = slot.failed || (!slot.started && monotonicMs() - d_->requested > 5000);
    if (failed) { stop(); return {}; }
    if (!d_->stream) {
        SCContentFilter* filter = nil;
        {
            std::lock_guard lock(slot.mutex);
            filter = slot.filter;
        }
        if (filter) d_->start(filter);
    }
    if (!slot.started || slot.failed) return {};
    std::lock_guard lock(slot.mutex);
    return slot.samples.take();
}

}  // namespace remotewm::host::mac
