#pragma once

#include "okuflow/common/uct_paddle.hpp"
#include <optional>
#include <vector>

namespace okuflow::uct::detail {

// One accumulator per recognition job. The output is readable after each
// append, but only the accumulator can edit it until the last crop is merged.
// None of this state crosses a source, scene, worker job or proof boundary.
class PaddleMergeAccumulator final {
public:
    explicit PaddleMergeAccumulator(QVector<RecognizedLine>& lines) : output(lines) {}
    PaddleMergeAccumulator(const PaddleMergeAccumulator&)=delete;
    PaddleMergeAccumulator& operator=(const PaddleMergeAccumulator&)=delete;
    enum class Priority { PreferConfidence, FillGaps };
    void Append(RecognizedLine line, QRect region, QSize source, Priority priority = Priority::PreferConfidence);

private:
    struct WordGeometry {
        TextQuad shape;
        QRectF bounds;
        std::optional<double> area;
        double angle{}, height{};
        QPointF center;
        bool rowReady{}, overlap{};
    };
    struct Row {
        std::vector<WordGeometry> words;
        // Conservative envelope. Deletion need not shrink it. Rejection
        // only avoids work, it never establishes a match.
        QRectF bounds;
        bool bounded{true}, sorted{};
        void Include(const QRectF& rect);
        bool MayOverlap(const QRectF& rect) const { return !bounded || bounds.intersects(rect); }
        bool BeyondBaseline(QPointF center, QPointF across, double distance) const;
    };
    QVector<RecognizedLine>& output;
    std::vector<Row> cache;
    std::size_t cachedWords{}, cachedCapacity{};
    bool cached{true}, initialized{};
};

} // namespace okuflow::uct::detail
