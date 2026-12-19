#pragma once
#import <Foundation/Foundation.h>
#import <Security/Security.h>

namespace remotewm::host::mac {
// Check before stopping the live Host. An ad-hoc build has a hash-specific
// requirement, so migration to certificate signing needs a separate first step.
inline bool compatibleUpdate(NSURL* installed, NSURL* candidate) {
    SecStaticCodeRef oldCode = nullptr, newCode = nullptr;
    if (SecStaticCodeCreateWithPath((__bridge CFURLRef)candidate, kSecCSDefaultFlags, &newCode) != errSecSuccess)
        return false;
    bool ok = SecStaticCodeCheckValidity(newCode, kSecCSDefaultFlags, nullptr) == errSecSuccess;
    if (ok && installed) {
        ok = SecStaticCodeCreateWithPath((__bridge CFURLRef)installed, kSecCSDefaultFlags, &oldCode) == errSecSuccess;
        CFDictionaryRef info = nullptr;
        if (ok) ok = SecCodeCopySigningInformation(oldCode, kSecCSSigningInformation, &info) == errSecSuccess;
        NSDictionary* details = CFBridgingRelease(info);
        NSNumber* flags = details[(__bridge NSString*)kSecCodeInfoFlags];
        if (!flags) ok = false;
        if (ok && !(flags.unsignedIntValue & kSecCodeSignatureAdhoc)) {
            SecRequirementRef requirement = nullptr;
            ok = SecCodeCopyDesignatedRequirement(oldCode, kSecCSDefaultFlags, &requirement) == errSecSuccess &&
                 SecStaticCodeCheckValidity(newCode, kSecCSDefaultFlags, requirement) == errSecSuccess;
            if (requirement) CFRelease(requirement);
        }
        if (oldCode) CFRelease(oldCode);
    }
    CFRelease(newCode);
    return ok;
}
}  // namespace remotewm::host::mac
