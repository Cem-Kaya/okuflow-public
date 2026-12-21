#pragma once

#include "okuflow/cuda/uct_row_layout.hpp"
#include "uct_recognizer_width.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <stdexcept>
#include <vector>

namespace okuflow::uct::packing {

// Avoid mixing unrelated labels, punctuation and ordinary sentences. A
// narrow distribution alone is insufficient: the post-CTC check below also
// requires agreement on the number of characters in the detected fields.
inline bool UniformWidths(std::span<const int> widths)
{
    if (widths.size() < kMinimumLabels || widths.size() > kMaxSlots) return false;
    recognizer_width::Spread widthsSeen;
    for (const auto w : widths) {
        if (w < kMinimumLabelWidth || w > kMaximumLabelWidth) return false;
        widthsSeen.Add(w);
    }
    return widthsSeen.Uniform();
}

// Only short runs can share a recognizer row. Long lines, window seams and
// curved crops retain their own canvas. A zero width vetoes the whole region.
inline std::vector<Layout> PackRows(std::span<const int> widths)
{
    constexpr int gap = 64, maxWidth = 192, usefulLimit = 640;
    if (widths.size() < 16 || widths.size() > kMaxSlots ||
        std::any_of(widths.begin(), widths.end(), [](int w) { return w < 1 || w > maxWidth; }))
        return {};

    std::vector<Layout> result;
    int next = 0;
    while (next < int(widths.size())) {
        auto& layout = result.emplace_back();
        layout.first = next;
        while (next < int(widths.size()) && layout.rows < kRows) {
            const int row = layout.rows++;
            int column = 0, useful = 0;
            while (next < int(widths.size())) {
                const int width = widths[next];
                if (column + width > kCanvas || useful + width > usefulLimit) break;
                layout.crops[layout.count++] = {row, column, width};
                ++next;
                column += (width + kStride - 1) / kStride * kStride + gap;
                useful += width;
            }
            layout.begin[layout.rows] = layout.count;
        }
    }
    return result;
}

// Blank, invalid or gap-contaminated spans get one independent read. The
// isolated result always replaces the packed one, including an empty result.
template<class Token>
inline bool NeedsRetry(const Token* tokens, int count, int width)
{
    if (count < 2 || count > 4 || count * 64 < width) return true;
    float sum = 0;
    for (int i = 0; i < count; ++i) {
        const auto score = tokens[i].confidence;
        if (!std::isfinite(score) || score < .97f) return true;
        sum += score;
    }
    return sum < .994f * count;
}

// A few individual outliers may be isolated. Many uncertain results indicate
// a mixed or poorly resolved region: replay the original independent groups.
inline bool Mixed(int uncertain, int count)
{
    return 20 * uncertain > count;
}

} // namespace okuflow::uct::packing

namespace okuflow::uct::recognition {

// One selection per recognizer. The native Medium pair, fixed N8 profile
// and actual output stride are checked separately after engine setup.
inline constexpr char kReplay[] = "OKUFLOW_UCT_TRT_GRAPH";
inline constexpr char kPack[] = "OKUFLOW_UCT_TRT_PACK";
inline constexpr char kExtend[] = "OKUFLOW_UCT_TRT_DENSE";
struct Acceleration {
    bool replay{}, pack{}, extend{};
    bool Any() const { return replay || pack || extend; }
};

inline std::optional<Acceleration> SelectAcceleration(
    std::string_view replay, std::string_view pack, std::string_view extend, bool defaults)
{
    for (auto value : {replay, pack, extend})
        if (!value.empty() && value != "0" && value != "1") return std::nullopt;
    const auto enabled = [defaults](std::string_view value) {
        return value.empty() ? defaults : value == "1";
    };
    return Acceleration{enabled(replay), enabled(pack), enabled(extend)};
}

struct Group {
    int first{}, count{}, width{};
    const packing::Layout* layout{};
    int Rows() const { return layout ? layout->rows : count; }
};

inline std::vector<Group> Groups(int count, int size, const int* widths)
{
    if (count<0 || count>recognizer_width::kMaximumCrops || (size!=8 && size!=16))
        throw std::runtime_error("Invalid OCR work limit.");
    std::vector<Group> groups;
    groups.reserve((count+size-1)/size);
    for (int first=0; first<count; first+=size) {
        const int width=widths ? widths[first/size] : recognizer_width::kMaximum;
        if (!recognizer_width::IsCanvas(width)) throw std::runtime_error("Invalid ordered-group recognizer canvas.");
        groups.push_back({first,std::min(size,count-first),width});
    }
    return groups;
}

// Replays are bounded by the original full-width groups. A mixed region
// keeps each original shape. For isolated outliers, trim trusted edges of
// each group without copying, reordering or reusing any detector quad.
inline std::vector<Group> Retries(std::span<const unsigned char> failed, int size)
{
    if ((size!=8 && size!=16) || failed.size()>recognizer_width::kMaximumCrops)
        throw std::runtime_error("Invalid OCR retry bound.");
    std::vector<Group> groups;
    for (int first=0; first<int(failed.size()); first+=size) {
        const int end = std::min(first + size, int(failed.size()));
        int begin = first, stop = end;
        while (begin < stop && !failed[begin]) ++begin;
        while (stop > begin && !failed[stop-1]) --stop;
        if (begin < stop) groups.push_back({begin,stop-begin,recognizer_width::kMaximum});
    }
    return groups;
}

// Only an explicit count can mark an independent overflow read. An ordinary
// prefix may exceed 128 when it includes the windows of a long line.
inline std::span<const Group> RegularGroups(std::span<const Group> groups, int extra)
{
    if (!extra) return groups;
    constexpr int prefix = packing::kMaxSlots / packing::kRows;
    if (extra < 0 || groups.size() <= prefix || groups[prefix].first != packing::kMaxSlots ||
        groups.back().first + groups.back().count - packing::kMaxSlots != extra)
        throw std::runtime_error("Invalid OCR label extension.");
    return groups.first(prefix);
}

// Packing needs matching content across tiles. Density is independent:
// a currency sign or an uncertain first digit must not hide the bottom of
// a table. No recognition rows are shared when reading an overflow.
class LabelScene {
public:
    explicit LabelScene(bool enabled) : enabled_(enabled) {}
    bool Enabled() const { return enabled_; }
    int Digits() const { return digits_; }
    void Complete(int digits) {
        if (!digits || (digits_ && digits_ != digits)) enabled_ = false;
        digits_ = digits;
    }

private:
    bool enabled_;
    int digits_{};
};

class OverflowBudget {
public:
    explicit OverflowBudget(bool enabled) : remaining_(enabled ? 2 : 0) {}
    // When tiles exist the first region is an overview. Spend the budget
    // on the higher-resolution tiles, never twice on the overview.
    bool Available(int index, bool tiled) const { return remaining_ && (index != 0 || !tiled); }
    void Consume() {
        if (!remaining_) throw std::runtime_error("OCR overflow budget exceeded.");
        --remaining_;
    }
private:
    int remaining_;
};

// One isolated probe, one pass in detector order, then at most one isolated
// replay per original group. A speculative result is never merged until its
// retry decision is final. All arrays refer only to the regular prefix.
class LabelRegion final {
public:
    LabelRegion(std::span<const int> widths, std::span<const int> hints)
        : widths_(widths), hints_(hints) {
        if (widths.size() > packing::kMaxSlots || hints.size() != widths.size()) throw std::runtime_error("OCR label metadata mismatch.");
    }
    LabelRegion(const LabelRegion&) = delete;
    LabelRegion& operator=(const LabelRegion&) = delete;
    bool CanProbe() const { return packing::UniformWidths(widths_); }
    bool Packed() const { return !layouts_.empty(); }
    int PackedCrops() const { return Packed() ? int(widths_.size()) - packing::kRows : 0; }
    int PackedRows() const { return rows_; }

    void Record(int index, int digits) {
        if (index >= 0 && index < int(widths_.size())) lengths_[index] = digits;
    }

    // The first eight reads use the existing engine and original neighbours.
    // A region can still supply isolated labels when its crop geometry leaves
    // too little margin for comparing confidence across overlapping tiles.
    void Plan(int expectedDigits, bool tiled) {
        const int digits = lengths_.front();
        if (widths_.size() < packing::kMinimumLabels || digits < 2 || digits > 4 || (expectedDigits && digits != expectedDigits) ||
            !std::all_of(lengths_.begin(), lengths_.begin() + packing::kRows,
                         [digits](int n) { return n == digits; })) return;
        int marginal = 0, different = 0;
        for (auto hint : hints_) {
            if (hint < 0) ++marginal;
            if (hint != digits && hint != -digits) ++different;
        }
        if (different * 5 > int(hints_.size())) return;
        digits_ = digits;
        if (packing::Mixed(different, int(hints_.size())) ||
            (tiled && packing::Mixed(marginal, int(hints_.size())))) return;

        layouts_ = packing::PackRows(widths_.subspan(packing::kRows));
        int next = packing::kRows;
        for (auto& layout : layouts_) {
            layout.first += packing::kRows;
            if (layout.first != next || !packing::Valid(layout, int(widths_.size())))
                throw std::runtime_error("Invalid label layout.");
            work_.push_back({layout.first, layout.count, packing::kCanvas, &layout});
            rows_ += layout.rows;
            next += layout.count;
        }
        if (next != int(widths_.size())) throw std::runtime_error("Incomplete label layout.");
    }

    std::span<const Group> Remaining(std::span<const Group> groups) const {
        return Packed() ? std::span<const Group>(work_) : groups.subspan(1);
    }

    // The whole prefix must support sharing rows on subsequent tiles.
    int ConfirmedDigits() const {
        const int n = int(widths_.size());
        const int matches = int(std::count(lengths_.begin(), lengths_.begin() + n, digits_));
        return digits_ && !packing::Mixed(n - matches, n) ? digits_ : 0;
    }
    std::vector<Group> Replays() const {
        if (!Packed()) return {};
        const int digits = ConfirmedDigits();
        std::array<unsigned char, packing::kMaxSlots> failed{};
        for (int i = packing::kRows; i < int(widths_.size()); ++i)
            failed[i] = !digits || lengths_[i] != digits ||
                        (hints_[i] != digits && hints_[i] != -digits);
        return Retries(std::span(failed).first(widths_.size()), packing::kRows);
    }

private:
    std::span<const int> widths_, hints_;
    std::array<int, packing::kMaxSlots> lengths_{};
    std::vector<packing::Layout> layouts_;
    std::vector<Group> work_;
    int digits_{}, rows_{};
};

} // namespace okuflow::uct::recognition
