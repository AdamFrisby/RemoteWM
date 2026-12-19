#pragma once
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"

namespace remotewm::clipboard {
Result<std::vector<std::uint8_t>> htmlToClipboardHtmlFormat(std::string_view fragment, std::size_t capBytes);
Result<std::string> clipboardHtmlFormatToHtml(std::span<const std::uint8_t> data, std::size_t capBytes);
}  // namespace remotewm::clipboard
