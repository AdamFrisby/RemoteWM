#include <gtest/gtest.h>
#include "audio_samples.h"
#include "audio_preference.h"

using namespace remotewm::host::mac;

TEST(MacPlayback, CoreMediaStereoLayoutsUseExactBufferListSize) {
    for (bool planar : {false, true}) {
        AudioStreamBasicDescription format{};
        format.mFormatID = kAudioFormatLinearPCM;
        format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
                              (planar ? kAudioFormatFlagIsNonInterleaved : 0u);
        format.mBitsPerChannel = 32;
        format.mSampleRate = 48000;
        format.mChannelsPerFrame = 2;
        format.mFramesPerPacket = 1;
        format.mBytesPerPacket = format.mBytesPerFrame = planar ? 4 : 8;
        CMAudioFormatDescriptionRef desc = nullptr;
        ASSERT_EQ(CMAudioFormatDescriptionCreate(nullptr, &format, 0, nullptr, 0, nullptr, nullptr, &desc), noErr);
        float stereo[]{-1, 1, 0.5, 0}, separate[]{-1, 0.5, 1, 0};
        CMBlockBufferRef data = nullptr;
        ASSERT_EQ(CMBlockBufferCreateWithMemoryBlock(nullptr, planar ? separate : stereo, sizeof(stereo), kCFAllocatorNull,
                                                     nullptr, 0, sizeof(stereo), 0, &data), noErr);
        CMSampleBufferRef sample = nullptr;
        const auto result = CMAudioSampleBufferCreateReadyWithPacketDescriptions(nullptr, data, desc, 2, kCMTimeZero,
                                                                                nullptr, &sample);
        CFRelease(data);
        CFRelease(desc);
        ASSERT_EQ(result, noErr);
        PlaybackBuffer buffer;
        EXPECT_TRUE(decodeAudio(sample, buffer));
        CFRelease(sample);
        EXPECT_EQ(buffer.take(), std::string("\x00\x80\xff\x7f\x00\x40\x00\x00", 8));
    }
}

TEST(MacPlayback, UnsetAllowsSelectionAndStoredOptOutSurvives) {
    EXPECT_TRUE(allowsApplicationAudio(nil));
    EXPECT_TRUE(allowsApplicationAudio(@YES));
    EXPECT_FALSE(allowsApplicationAudio(@NO));
    EXPECT_FALSE(allowsApplicationAudio(@"invalid"));
}
