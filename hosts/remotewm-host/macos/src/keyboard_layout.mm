#import "keyboard_layout.h"

#import <Carbon/Carbon.h>

#include "mac_util.h"
#include "remotewm/base/log.h"

namespace remotewm::host::mac {

namespace {

// The layout source to translate with. Input methods (Japanese, Chinese, ...) have no 'uchr' data of their own:
// TISCopyCurrentKeyboardLayoutInputSource returns the keyboard layout they type through, and the ASCII-capable
// layout is the last resort.
// https://developer.apple.com/documentation/carbon/1390811-tiscopycurrentkeyboardlayoutinpu (Carbon, TextInputSources.h)
TISInputSourceRef copyLayoutSource(CFDataRef& data) {
    data = nullptr;
    TISInputSourceRef src = TISCopyCurrentKeyboardLayoutInputSource();
    if (src) data = static_cast<CFDataRef>(TISGetInputSourceProperty(src, kTISPropertyUnicodeKeyLayoutData));
    if (!data) {
        if (src) CFRelease(src);
        src = TISCopyCurrentASCIICapableKeyboardLayoutInputSource();
        if (src) data = static_cast<CFDataRef>(TISGetInputSourceProperty(src, kTISPropertyUnicodeKeyLayoutData));
    }
    return src;
}

std::string sourceIdOf(TISInputSourceRef src) {
    if (!src) return {};
    auto ident = static_cast<CFStringRef>(TISGetInputSourceProperty(src, kTISPropertyInputSourceID));
    return ident ? toStd((__bridge NSString*)ident) : std::string();
}

}  // namespace

const LayoutMap& KeyboardLayout::current() {
    CFDataRef data = nullptr;
    TISInputSourceRef src = copyLayoutSource(data);
    const std::string id = sourceIdOf(src);
    if (built_ && id == sourceId_) {
        if (src) CFRelease(src);
        return map_;
    }
    sourceId_ = id;
    built_ = true;
    if (!data) {
        map_ = LayoutMap{};  // every character then goes in as Unicode text
        log::warn("host.mac", "keyboard.no_layout_data");
        if (src) CFRelease(src);
        return map_;
    }
    const auto* layout = reinterpret_cast<const UCKeyboardLayout*>(CFDataGetBytePtr(data));
    const UInt32 kbdType = LMGetKbdType();
    // UCKeyTranslate(layout, virtualKeyCode, keyAction, modifierKeyState, keyboardType, options, deadKeyState*,
    //                maxStringLength, actualStringLength*, unicodeString[])
    // modifierKeyState = (Carbon EventModifiers >> 8) & 0xFF. Dead keys are left ON (no kUCKeyTranslateNoDeadKeysMask)
    // so a dead key returns an empty string and a non-zero state that the next call consumes.
    // https://developer.apple.com/documentation/coreservices/1390584-uckeytranslate
    map_ = LayoutMap::build([&](std::uint16_t vk, LayoutMods mods, std::uint32_t dead) -> Translation {
        UInt32 state = dead;
        UniChar chars[8] = {};
        UniCharCount n = 0;
        const OSStatus st = UCKeyTranslate(layout, vk, kUCKeyActionDown, layoutModsCarbon(mods), kbdType, 0, &state, 8, &n, chars);
        if (st != noErr) return {};
        Translation t;
        t.deadState = state;
        t.text.assign(reinterpret_cast<const char16_t*>(chars), static_cast<std::size_t>(n));
        return t;
    });
    log::info("host.mac", "keyboard.layout", {{"characters", map_.size()}});
    if (src) CFRelease(src);
    return map_;
}

}  // namespace remotewm::host::mac
