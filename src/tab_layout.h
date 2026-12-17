#pragma once
#include <cstddef>
#include <vector>

namespace poppy {
struct TabSize { int width; bool pinned = false; };
struct TabPosition { int left, right; size_t row; };
struct TabLayout {
    std::vector<TabPosition> tabs;
    std::vector<size_t> starts;
    size_t firstRow = 0, rows = 0;
    bool overflow() const { return starts.size() > rows; }
};

// Every control shown beside the tabs (terminal add buttons, editor modes,
// paging) sits on the last visible row, to the right of its tabs. Only that
// row reserves space, so adding or removing a control never rewraps the rows
// above it. lastRowWidth is the width left after all those controls except
// paging.
TabLayout layoutTabs(const std::vector<TabSize>& tabs, int width, int lastRowWidth, int pagingWidth,
    size_t maxRows, size_t firstRow = 0, size_t selected = static_cast<size_t>(-1));
}
