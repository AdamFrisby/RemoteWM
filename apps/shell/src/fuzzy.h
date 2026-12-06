#pragma once
#include <QString>

namespace remotewm::shell {
// Case-insensitive subsequence match. Returns <0 when `query` is not a subsequence of `text`;
// otherwise a score where consecutive and word-start matches rank higher. Empty query scores 0.
int fuzzyScore(const QString& query, const QString& text);
}  // namespace remotewm::shell
