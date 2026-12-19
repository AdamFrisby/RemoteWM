#pragma once
#import <Foundation/Foundation.h>

namespace remotewm::host::mac {

inline NSString* const kAppAudioPreference = @"ShareApplicationAudio";

// The original menu was session-only and never wrote the default. Treat a
// stored false (including a manually configured opt-out) as deliberate.
inline bool allowsApplicationAudio(id value) {
    if (!value) return true;
    return [value isKindOfClass:NSNumber.class] && [value boolValue];
}

}  // namespace remotewm::host::mac
