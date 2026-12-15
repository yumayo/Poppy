#pragma once
#include <windows.h>
#include <algorithm>

namespace poppy {
// Precision touchpads and free-spinning wheels send deltas below WHEEL_DELTA.
// Keep the remainder so small steps add up to a notch instead of being
// truncated to zero, which made scrolling stick.
inline int wheelNotches(int& remainder, int delta) {
    remainder += delta;
    const int notches = remainder / WHEEL_DELTA; remainder %= WHEEL_DELTA;
    return notches;
}
// Rows to scroll for whole notches with the user's wheel setting. A setting of
// 0 disables wheel scrolling as in Windows; the 64-bit clamp keeps huge
// settings from overflowing. Positive notches move up.
inline int wheelRows(int notches, int page, int limit) {
    UINT lines = 3; SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
    limit = std::max(1, limit);
    const long long amount = lines == WHEEL_PAGESCROLL ? std::max(1, page) : std::min<long long>(lines, limit);
    return static_cast<int>(std::clamp<long long>(notches * amount, -limit, limit));
}
}
