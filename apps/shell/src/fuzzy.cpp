#include "fuzzy.h"

namespace remotewm::shell {

int fuzzyScore(const QString& query, const QString& text) {
    if (query.isEmpty())
        return 0;
    int qi = 0, score = 0, streak = 0;
    for (int ti = 0; ti < text.size() && qi < query.size(); ++ti) {
        const QChar q = query[qi].toLower();
        if (q.isSpace()) {
            ++qi;
            --ti;
            streak = 0;
            continue;
        }
        if (text[ti].toLower() == q) {
            const bool wordStart = ti == 0 || !text[ti - 1].isLetterOrNumber();
            score += 10 + streak * 6 + (wordStart ? 14 : 0) + (ti == qi ? 4 : 0);
            ++streak;
            ++qi;
        } else {
            streak = 0;
        }
    }
    while (qi < query.size() && query[qi].isSpace())
        ++qi;
    if (qi < query.size())
        return -1;
    return score - static_cast<int>(text.size()) / 8;
}

}  // namespace remotewm::shell
