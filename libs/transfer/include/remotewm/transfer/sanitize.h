// Receiving-side name sanitisation (ADR 0012 "names sanitised for the receiving OS").
//
// Every manifest path is mapped to a local relative path that is safe on the receiving OS:
//   all OSes   control characters (U+0000-U+001F, U+007F, C1 U+0080-U+009F) and Unicode bidi overrides /
//              isolates (U+202A-U+202E, U+2066-U+2069, U+200E, U+200F) become '_'; invalid UTF-8 becomes '_';
//              "." and ".." become "_" / "__"; an empty result becomes "_".
//   Linux      '/' -> '_'; at most 255 BYTES per component (NAME_MAX), cut on a code point boundary keeping the
//              extension.
//   Windows    < > : " / \ | ? * -> '_'; trailing dots and spaces removed; reserved device names (CON, PRN, AUX,
//              NUL, COM1-COM9, LPT1-LPT9 and their superscript-digit forms COM¹²³ / LPT¹²³, with or without an
//              extension, any case) get a leading '_'; at most 255 UTF-16 units per component.
//   macOS      ':' and '/' -> '_'; at most 255 UTF-16 units. NOTE: HFS+/APFS normalise names (NFD / normalisation-
//              insensitive lookup). This library does not carry Unicode tables, so two names that differ only in
//              normalisation (e.g. NFC "é" vs NFD "é") are not detected as a collision here; the staging
//              writer creates files with O_EXCL / RENAME_NOREPLACE semantics so such a twin fails loudly
//              ("exists") instead of overwriting. Case-insensitivity is handled for ASCII.
// Collisions (after sanitisation; case-insensitive for ASCII on Windows and macOS) are resolved by appending
// " (2)", " (3)", ... before the extension (files) or at the end (directories); children follow their renamed
// directory.
#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/transfer/manifest.h"

namespace remotewm::transfer {

enum class TargetOs { Linux, Windows, MacOS };
TargetOs hostOs() noexcept;
const char* toString(TargetOs) noexcept;

// One component (no '/'). Never empty, never "." / "..".
std::string sanitizeName(std::string_view utf8Name, TargetOs os, std::size_t maxUnits = 255);
bool isWindowsReservedName(std::string_view name) noexcept;

// Local relative paths ('/'-separated) for every entry of a VALID manifest (validateManifest first), index-
// aligned with manifest.entries. The result never contains "..", absolute paths, or duplicates.
Result<std::vector<std::string>> localPaths(const Manifest& manifest, TargetOs os, std::size_t maxUnits = 255);

}  // namespace remotewm::transfer
