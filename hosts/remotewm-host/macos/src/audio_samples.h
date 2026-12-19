#pragma once
#import <CoreMedia/CoreMedia.h>
#include "playback.h"

namespace remotewm::host::mac {
inline bool decodeAudio(CMSampleBufferRef sample, PlaybackBuffer& samples) {
    auto desc = CMSampleBufferGetFormatDescription(sample);
    const auto* format = desc ? CMAudioFormatDescriptionGetStreamBasicDescription(desc) : nullptr;
    if (!format || format->mFormatID != kAudioFormatLinearPCM || format->mSampleRate != 48000 ||
        format->mChannelsPerFrame != 2 || format->mBitsPerChannel != 32 ||
        !(format->mFormatFlags & kAudioFormatFlagIsFloat) || (format->mFormatFlags & kAudioFormatFlagIsBigEndian))
        return false;
    const bool planar = format->mFormatFlags & kAudioFormatFlagIsNonInterleaved;
    const auto frames = CMSampleBufferGetNumSamples(sample);
    if (frames < 1 || frames > 48000 || format->mBytesPerFrame != (planar ? 4u : 8u)) return false;
    alignas(AudioBufferList) unsigned char storage[sizeof(AudioBufferList) + sizeof(AudioBuffer)]{};
    auto* list = reinterpret_cast<AudioBufferList*>(storage);
    CMBlockBufferRef block = nullptr;
    // CoreMedia expects the exact list size for this layout, even when the
    // backing allocation can accommodate two planes.
    const auto size = planar ? sizeof(storage) : sizeof(AudioBufferList);
    if (CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(sample, nullptr, list, size,
        nullptr, nullptr, kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &block) != noErr) return false;
    auto plane = [&](unsigned i) -> std::span<const float> {
        const auto& b = list->mBuffers[i];
        if (!b.mData || b.mNumberChannels != (planar ? 1u : 2u) || b.mDataByteSize % sizeof(float)) return {};
        return {static_cast<const float*>(b.mData), b.mDataByteSize / sizeof(float)};
    };
    bool ok = false;
    if (list->mNumberBuffers == (planar ? 2u : 1u)) {
        if (!planar || !plane(1).empty())
            ok = samples.append(static_cast<std::size_t>(frames), plane(0), planar ? plane(1) : std::span<const float>{});
    }
    if (block) CFRelease(block);
    return ok;
}
}  // namespace remotewm::host::mac
