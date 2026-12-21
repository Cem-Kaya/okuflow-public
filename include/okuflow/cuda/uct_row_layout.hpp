#pragma once

// Compact launch argument shared by the host planner and CUDA. Slots remain in
// detector order. Each row owns a contiguous range [begin[r], begin[r + 1]).
namespace okuflow::uct::packing {

inline constexpr int kCanvas = 1024, kStride = 8, kSteps = kCanvas / kStride;
inline constexpr int kRows = 8, kMaxSlots = 128;
inline constexpr int kMinimumLabels = 32, kMinimumLabelWidth = 24, kMaximumLabelWidth = 128;

struct Slot {
    int row, column, width;
};
struct Layout {
    int first, rows, count;
    int begin[kRows + 1];
    Slot crops[kMaxSlots];
};
static_assert(sizeof(Layout) <= 2048);

inline bool Valid(const Layout& layout, int capacity) noexcept
{
    if (capacity < 0 || layout.count < 1 || layout.count > kMaxSlots || layout.first < 0 ||
        layout.first > capacity - layout.count || layout.rows < 1 || layout.rows > kRows ||
        layout.begin[0] != 0 || layout.begin[layout.rows] != layout.count)
        return false;
    for (int row = 0; row < layout.rows; ++row) {
        const int start = layout.begin[row], end = layout.begin[row + 1];
        if (end <= start || end > layout.count) return false;
        int next = 0;
        for (int i = start; i < end; ++i) {
            const auto& crop = layout.crops[i];
            if (crop.row != row || crop.column < next || crop.column % kStride ||
                crop.width < 1 || crop.width > kCanvas || crop.column > kCanvas - crop.width)
                return false;
            next = crop.column + crop.width + kStride;
        }
    }
    return true;
}

} // namespace okuflow::uct::packing
