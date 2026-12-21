#include "uct_text_internal.hpp"

namespace okuflow::uct {


TextQuad FitOrientedWordInk(const QImage& image, const RecognizedWord& word, const LineColors& colors,
                            bool* fitted)
{
    if (fitted) *fitted = false;
    const TextQuad detected = word.quadPx;
    const TextQuad search = word.inkSearchQuadPx.valid ? word.inkSearchQuadPx : detected;
    if (QuadArea(detected) <= 0.0 || QuadArea(search) <= 0.0 || image.isNull()) return detected;
    const auto luma = [](const QColor& color) {
        return (77 * color.red() + 150 * color.green() + 29 * color.blue()) / 256;
    };
    const int ink = luma(colors.foreground), paper = luma(colors.background);
    if (std::abs(ink - paper) < 24) return detected;
    const int threshold = (ink + paper) / 2;
    const color_policy::Rgb localInk{{colors.foreground.red(), colors.foreground.green(), colors.foreground.blue()}};
    const QPointF origin = search.points[0];
    const double width = QuadWidth(search), height = QuadHeight(search);
    if (!(width >= 1.0) || !(height >= 1.0) || !std::isfinite(width) || !std::isfinite(height)) return detected;
    const QPointF u = (search.points[1] - origin) / width, v = (search.points[3] - origin) / height;
    const QPointF warp = search.points[2] - search.points[1] - search.points[3] + origin;
    const auto at = [&](double x, double y) { return origin + u * x + v * y + warp * ((x / width) * (y / height)); };
    // Same bounded sample budget as the rectangle fit, on the rotated grid.
    const int step = std::max({1, static_cast<int>(std::ceil(std::sqrt(width * height / 16384.0))),
                               static_cast<int>(std::ceil(height / 4096.0)),
                               static_cast<int>(std::ceil(width / 8192.0))});
    const int columns = static_cast<int>(std::ceil(width / step)), rowsCount = static_cast<int>(std::ceil(height / step));
    if (columns * rowsCount > 32768) return detected;
    QVector<int> rows(rowsCount, 0);
    int total = 0;
    const auto rawInkAt = [&](int iu, int iv) {
        const double du = double(iu) * step, dv = double(iv) * step;
        const QPointF point = at(du, dv);
        const int x = static_cast<int>(std::floor(point.x()));
        const int y = static_cast<int>(std::floor(point.y()));
        if (x < 0 || y < 0 || x >= image.width() || y >= image.height()) return false;
        const auto* pixel = image.constScanLine(y) + x * 4;
        const int value = Luma(pixel);
        return ink < paper ? value < threshold : value > threshold;
    };
    // A button's surround can have the exact color of its letters. Remove
    // only connected ink spanning opposite search edges in the word frame.
    // A legitimate glyph/dot touching one edge (or one corner) is retained.
    QVector<quint8> mask(columns * rowsCount, 0);
    for (int iv = 0; iv < rowsCount; ++iv)
        for (int iu = 0; iu < columns; ++iu) if (rawInkAt(iu, iv)) {
            mask[iv * columns + iu] = 1;
        }
    QVector<int> component;
    for (int seed = 0; seed < mask.size(); ++seed) {
        if (mask[seed] != 1) continue;
        component.clear(); component.push_back(seed); mask[seed] = 2;
        unsigned sides = 0;
        bool compatible = false, interior = false;
        for (int next = 0; next < component.size(); ++next) {
            const int iu = component[next] % columns, iv = component[next] / columns;
            const auto point = at(double(iu) * step, double(iv) * step);
            compatible = compatible || color_policy::Compatible(
                image.constScanLine(int(std::floor(point.y()))) + int(std::floor(point.x())) * 4, localInk);
            interior = interior || (iu && iv && iu < columns - 1 && iv < rowsCount - 1);
            sides |= (!iu ? 1u : 0u) | (iu == columns - 1 ? 2u : 0u) |
                     (!iv ? 4u : 0u) | (iv == rowsCount - 1 ? 8u : 0u);
            for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                const int x = iu + dx, y = iv + dy;
                if (x < 0 || y < 0 || x >= columns || y >= rowsCount) continue;
                const int index = y * columns + x;
                if (mask[index] == 1) { mask[index] = 2; component.push_back(index); }
            }
        }
        const bool exterior = (sides & 3) == 3 || (sides & 12) == 12 ||
                              (!compatible && (sides & (sides - 1)) != 0);
        const bool anchored = compatible || sides == 0; // Local paper encloses an interior glyph.
        // A wholly different interior stroke could be a darker/lighter glyph
        // missed by the representative ink quartile. Keep detector geometry
        // rather than silently fitting the remaining letters without it.
        if (!exterior && !anchored && interior && component.size() >= 8) return detected;
        for (const int index : component) mask[index] = !exterior && anchored ? 4 : 3;
    }
    const auto inkAt = [&](int iu, int iv) {
        const auto value = mask[iv * columns + iu];
        return value == 4;
    };
    for (int iv = 0; iv < rowsCount; ++iv)
        for (int iu = 0; iu < columns; ++iu)
            if (inkAt(iu, iv)) { ++rows[iv]; ++total; }
    if (total < 8) return detected;
    struct Run { int top, bottom, mass; };
    QVector<Run> runs;
    for (int iv = 0; iv < rowsCount; ++iv) {
        if (!rows[iv]) continue;
        if (runs.isEmpty() || iv - runs.last().bottom > 2) runs.push_back({iv, iv, rows[iv]});
        else { runs.last().bottom = iv; runs.last().mass += rows[iv]; }
    }
    int main = 0;
    for (int i = 1; i < runs.size(); ++i)
        if (runs[i].mass > runs[main].mass) main = i;
    if (runs[main].mass < total * .55) return detected;
    int top = runs[main].top, bottom = runs[main].bottom;
    bool detachedMarks = word.text.contains(QLatin1Char('i'), Qt::CaseInsensitive) ||
                         word.text.contains(QLatin1Char('j'), Qt::CaseInsensitive);
    for (QChar c : word.text.normalized(QString::NormalizationForm_D))
        detachedMarks = detachedMarks || c.isMark() || QStringLiteral("!?:;").contains(c);
    if (detachedMarks)
        for (int i = 0; i < runs.size(); ++i) {
            if (i == main || runs[i].mass > runs[main].mass * .3) continue;
            const int gap = std::max({top - runs[i].bottom, runs[i].top - bottom, 0}) * step;
            if (gap <= std::max(2.0, height * .22)) {
                top = std::min(top, runs[i].top);
                bottom = std::max(bottom, runs[i].bottom);
            }
        }
    int left = columns, right = -1;
    for (int iv = top; iv <= bottom; ++iv)
        for (int iu = 0; iu < columns; ++iu)
            if (inkAt(iu, iv)) { left = std::min(left, iu); right = std::max(right, iu); }
    if (right < left) return detected;
    const double u0 = double(left) * step, u1 = std::min(width, double(right) * step + step);
    const double v0 = double(top) * step, v1 = std::min(height, double(bottom) * step + step);
    const double detectedWidth = QuadWidth(detected);
    // Detector padding can be more than three times the actual small-print
    // ink height. Keep the width guard, but admit a complete quarter-height
    // body; four source pixels still reject isolated dots and thin rules.
    if (u1 - u0 < detectedWidth * .35 || v1 - v0 < std::max(4.0, height * .25)) return detected;
    TextQuad result;
    result.points = {at(u0, v0), at(u1, v0), at(u1, v1), at(u0, v1)};
    result.valid = true;
    if (fitted) *fitted = true;
    return result;
}

TextQuad RefineWordSurface(const QImage& image,const RecognizedWord& word,
                          const LineColors& colors,bool* fitted)
{
    if(fitted)*fitted=false;
    const TextQuad original=word.quadPx.valid?word.quadPx:TextQuad::FromRect(word.boundsPx);
    const double w=QuadWidth(original),h=QuadHeight(original);
    if(!word.inkFitted||QuadArea(original)<=0||image.isNull()||w<=0||h<=0||
        (image.format()!=QImage::Format_ARGB32&&image.format()!=QImage::Format_RGB32&&
         image.format()!=QImage::Format_ARGB32_Premultiplied))return original;
    const auto origin=original.points[0],u=(original.points[1]-origin)/w,v=(original.points[3]-origin)/h;
    const auto warp=original.points[2]-original.points[1]-original.points[3]+origin;
    if(std::hypot(warp.x(),warp.y())>std::min(w,h)*.002)return original;
    const auto sample=[&](double x,double y,surface_geometry::Rgb& rgb){
        const auto point=origin+u*x+v*y;
        if(point.x()<0||point.y()<0||point.x()>=image.width()||point.y()>=image.height())return false;
        const auto* pixel=image.constScanLine(int(std::floor(point.y())))+int(std::floor(point.x()))*4;
        rgb={pixel[2],pixel[1],pixel[0]};return true;
    };
    surface_geometry::Scratch scratch;
    const auto q=surface_geometry::Refine(w,h,{colors.foreground.red(),colors.foreground.green(),colors.foreground.blue()},
        {colors.background.red(),colors.background.green(),colors.background.blue()},sample,scratch);
    if(!q.fitted)return original;
    TextQuad result;result.valid=true;
    for(int i=0;i<4;++i)result.points[i]=origin+u*q.quad[i].x+v*q.quad[i].y;
    if(QuadArea(result)<=0)return original;
    if(fitted)*fitted=true;return result;
}

void SplitDistantTextRuns(RecognitionOutput& output)
{
    if (output.lines.size() >= 1024) return;
    QVector<RecognizedLine> split;
    split.reserve(output.lines.size());
    int remaining = 1024 - int(output.lines.size());
    for (auto& line : output.lines) {
        RecognizedLine run;
        for (auto& word : line.words) {
            bool separate = false;
            if (remaining > 0 && !run.words.isEmpty()) {
                const auto& previous = run.words.back();
                const auto shape = [](const RecognizedWord& w) {
                    return w.quadPx.valid ? w.quadPx : TextQuad::FromRect(w.boundsPx);
                };
                const auto a = shape(previous), b = shape(word);
                const double height = std::max(QuadHeight(a), QuadHeight(b));
                // Use the preceding baseline, not screen x: rotated reading
                // stays ordered. Never split through an omission's envelope.
                const QPointF axis = a.points[1] - a.points[0];
                const double length = std::hypot(axis.x(), axis.y());
                if (QuadArea(a) > 0 && QuadArea(b) > 0 && height > 0 && length > 0) {
                    const auto extent = [&](const TextQuad& q) {
                        double lo = std::numeric_limits<double>::max(), hi = -lo;
                        for (const auto& p : q.points) {
                            const double t = QPointF::dotProduct(p, axis) / length;
                            lo = std::min(lo,t); hi = std::max(hi,t);
                        }
                        return std::pair{lo,hi};
                    };
                    const auto [al,ar] = extent(a); const auto [bl,br] = extent(b);
                    const auto protection = [](const RecognizedWord& w) {
                        return w.protectedBoundsPx.isEmpty() ? w.boundsPx : w.protectedBoundsPx;
                    };
                    separate = std::max({0., bl-ar, al-br}) > 3 * height &&
                        !protection(previous).intersects(protection(word));
                }
            }
            if (separate) { split.push_back(std::move(run)); run = {}; --remaining; }
            run.words.push_back(std::move(word));
        }
        split.push_back(std::move(run));
    }
    output.lines = std::move(split);
}

void FinalizeRecognizedGeometry(RecognitionOutput& output)
{
    const auto candidate = [](const RecognizedWord& word) {
        return word.disposition == TokenDisposition::kCandidate;
    };
    for (auto& line : output.lines)
        for (auto& word : line.words) {
            if (word.quadPx.valid && QuadArea(word.quadPx) <= 0.0)
                word.disposition = TokenDisposition::kInvalidGeometry;
            else if (candidate(word) && word.paddedBounds && !word.inkFitted &&
                     (word.text.size() == 1 || (word.text.size() == 2 &&
                       word.text[0].isHighSurrogate() && word.text[1].isLowSurrogate())) &&
                     (word.fromRibbon || QuadIsRotated(word.quadPx)) && std::abs(std::cos(QuadAngle(word.quadPx))) < .5)
                // An isolated scalar has no reliable reading direction in a
                // near-vertical padded box when ink fitting failed. Preserve
                // the original symbol rather than stretching a guessed X/4.
                word.disposition = TokenDisposition::kHighRisk;
        }
    // Two observations of the same text that fitting resolved onto the same
    // ink are one word. Keep the more confident one; never merge different text.
    QHash<QString, QVector<std::pair<int, int>>> byText;
    for (int i = 0; i < output.lines.size(); ++i)
        for (int j = 0; j < output.lines[i].words.size(); ++j)
            if (candidate(output.lines[i].words[j])) byText[output.lines[i].words[j].text].push_back({i, j});
    QSet<std::pair<int, int>> removed;
    const auto geometry = [](const RecognizedWord& word) {
        return word.quadPx.valid ? word.quadPx : TextQuad::FromRect(word.boundsPx);
    };
    for (const auto& occurrences : std::as_const(byText)) {
        for (qsizetype a = 0; a < occurrences.size(); ++a) {
            if (removed.contains(occurrences[a])) continue;
            for (qsizetype b = a + 1; b < occurrences.size(); ++b) {
                if (removed.contains(occurrences[b])) continue;
                const auto& first = output.lines[occurrences[a].first].words[occurrences[a].second];
                const auto& second = output.lines[occurrences[b].first].words[occurrences[b].second];
                const TextQuad ga = geometry(first), gb = geometry(second);
                const double smaller = std::min(QuadArea(ga), QuadArea(gb));
                const double larger = std::max(QuadArea(ga), QuadArea(gb));
                // Post-fit duplicates must describe the same ink, not merely
                // overlap a neighbouring identical word or a different size.
                if (smaller <= 0.0 || QuadIntersectionArea(ga, gb) < larger * .9 ||
                    (!first.inkFitted && !second.inkFitted && ga != gb)) continue;
                if (second.confidence > first.confidence) { removed.insert(occurrences[a]); break; }
                removed.insert(occurrences[b]);
            }
        }
    }
    if (removed.isEmpty()) return;
    for (int i = 0; i < output.lines.size(); ++i) {
        auto& words = output.lines[i].words;
        for (int j = static_cast<int>(words.size()) - 1; j >= 0; --j)
            if (removed.contains({i, j})) words.removeAt(j);
    }
}

// --- Pixel hand-off -----------------------------------------------------------

std::shared_ptr<PixelPool> PixelPool::Create(int capacity)
{
    return std::shared_ptr<PixelPool>(new PixelPool(std::max(1, capacity)));
}

std::vector<std::uint8_t> PixelPool::Take(std::size_t minimumSize)
{
    std::lock_guard lock(mutex_);
    for (auto it = free_.begin(); it != free_.end(); ++it) {
        if (it->size() >= minimumSize) {
            std::vector<std::uint8_t> bytes = std::move(*it);
            free_.erase(it);
            return bytes;
        }
    }
    return {};
}

void PixelPool::Give(std::vector<std::uint8_t>&& bytes)
{
    std::lock_guard lock(mutex_);
    if (static_cast<int>(free_.size()) < capacity_ && !bytes.empty()) {
        free_.push_back(std::move(bytes));
    }
}

SharedPixels PixelPool::Wrap(PixelBuffer* buffer)
{
    std::weak_ptr<PixelPool> weak = weak_from_this();
    return SharedPixels(buffer, [weak](const PixelBuffer* owned) {
        auto* mutableBuffer = const_cast<PixelBuffer*>(owned);
        if (const std::shared_ptr<PixelPool> pool = weak.lock()) {
            pool->Give(std::move(mutableBuffer->bytes));
        }
        delete mutableBuffer;
    });
}

SharedPixels PixelPool::Adopt(std::vector<std::uint8_t>& bytes, int width, int height, int strideBytes)
{
    const std::size_t needed = static_cast<std::size_t>(std::max(0, strideBytes)) *
                               static_cast<std::size_t>(std::max(0, height));
    if (width <= 0 || height <= 0 || strideBytes < width * 4 || bytes.size() < needed) {
        return {};
    }
    auto* buffer = new PixelBuffer;
    buffer->bytes.swap(bytes);
    buffer->width = width;
    buffer->height = height;
    buffer->strideBytes = strideBytes;
    // A recycled vector of the same size makes the presenter's next resize()
    // a no-op; otherwise it allocates once, as before.
    bytes = Take(needed);
    if (bytes.empty()) {
        std::lock_guard lock(mutex_);
        ++allocations_; // the caller's next fill allocates once
    }
    if (bytes.size() > needed) {
        bytes.resize(needed);
    }
    return Wrap(buffer);
}

SharedPixels PixelPool::Copy(const std::uint8_t* bgra, int width, int height, int strideBytes)
{
    if (!bgra || width <= 0 || height <= 0 || strideBytes < width * 4) {
        return {};
    }
    const std::size_t rowBytes = static_cast<std::size_t>(width) * 4;
    const std::size_t needed = rowBytes * static_cast<std::size_t>(height);
    auto* buffer = new PixelBuffer;
    buffer->bytes = Take(needed);
    if (buffer->bytes.size() < needed) {
        std::lock_guard lock(mutex_);
        ++allocations_;
    }
    buffer->bytes.resize(needed);
    for (int y = 0; y < height; ++y) {
        std::copy_n(bgra + static_cast<std::size_t>(y) * strideBytes, rowBytes,
                    buffer->bytes.data() + static_cast<std::size_t>(y) * rowBytes);
    }
    buffer->width = width;
    buffer->height = height;
    buffer->strideBytes = static_cast<int>(rowBytes);
    return Wrap(buffer);
}

std::uint64_t PixelPool::Allocations() const
{
    std::lock_guard lock(mutex_);
    return allocations_;
}

QImage WrapPixels(const SharedPixels& pixels)
{
    if (!pixels || !pixels->IsValid()) {
        return {};
    }
    // Read-only constructor: any non-const access deep-copies instead of
    // writing into the shared buffer.
    auto* keepAlive = new SharedPixels(pixels);
    return QImage(
        static_cast<const uchar*>(pixels->bytes.data()), pixels->width, pixels->height, pixels->strideBytes,
        QImage::Format_ARGB32, [](void* info) { delete static_cast<SharedPixels*>(info); }, keepAlive);
}

// --- Geometry ----------------------------------------------------------------

std::optional<std::uint64_t> EvidenceAcquisition(const SourceStamp& stamp)
{
    // The same consistency ApplyHoldProvenance enforces, checked again here
    // so a hand-built or stale stamp cannot name an acquisition it never had.
    switch (stamp.holdDisplay) {
    case HoldDisplay::NotHeld:
        return stamp.frameSeq;
    case HoldDisplay::Live:
        if (stamp.holdAcquisition == stamp.frameSeq) return stamp.frameSeq;
        break;
    case HoldDisplay::Held:
        if (stamp.holdAcquisition < stamp.frameSeq) return stamp.holdAcquisition;
        break;
    case HoldDisplay::Crossfade:
    case HoldDisplay::Unknown:
        break;
    }
    return std::nullopt;
}

void ApplyHoldProvenance(SourceStamp& stamp, const HoldProvenance& hold)
{
    // Live pixels are exactly this capture's frame; held pixels were acquired
    // strictly earlier. Anything else cannot name its acquisition.
    const bool consistent =
        (hold.display == HoldDisplay::Live && hold.acquisition == stamp.frameSeq) ||
        (hold.display == HoldDisplay::Held && hold.acquisition < stamp.frameSeq) ||
        hold.display == HoldDisplay::Crossfade;
    stamp.holdDisplay = consistent ? hold.display : HoldDisplay::Unknown;
    stamp.holdAcquisition =
        consistent && hold.display != HoldDisplay::Crossfade ? hold.acquisition : 0;
}

bool ViewPixelToScene(const ViewTransform& t, double width, double height,
                      const QPointF& viewPixel, QPointF& scenePoint)
{
    if (!UsableTransform(t, width, height)) {
        return false;
    }
    const double u = viewPixel.x() / width;
    const double v = viewPixel.y() / height;
    scenePoint = {t.sourceX + (u - t.destinationX) / t.destinationWidth * t.sourceWidth,
                  t.sourceY + (v - t.destinationY) / t.destinationHeight * t.sourceHeight};
    return true;
}

QPointF SceneToViewPixel(const ViewTransform& t, double width, double height,
                         const QPointF& scenePoint)
{
    if (!UsableTransform(t, width, height)) {
        return {};
    }
    const double u = t.destinationX + (scenePoint.x() - t.sourceX) / t.sourceWidth * t.destinationWidth;
    const double v = t.destinationY + (scenePoint.y() - t.sourceY) / t.sourceHeight * t.destinationHeight;
    return {u * width, v * height};
}

QRectF ViewRectToScene(const ViewTransform& t, double width, double height, const QRectF& viewRect)
{
    QPointF a, b;
    if (!ViewPixelToScene(t, width, height, viewRect.topLeft(), a) ||
        !ViewPixelToScene(t, width, height, viewRect.bottomRight(), b)) {
        return {};
    }
    return QRectF(a, b).normalized();
}

QRectF SceneRectToView(const ViewTransform& t, double width, double height, const QRectF& sceneRect)
{
    if (!UsableTransform(t, width, height)) {
        return {};
    }
    return QRectF(SceneToViewPixel(t, width, height, sceneRect.topLeft()),
                  SceneToViewPixel(t, width, height, sceneRect.bottomRight()))
        .normalized();
}

TextQuad TextQuad::FromRect(const QRectF& rect)
{
    TextQuad quad;
    quad.points = {rect.topLeft(), rect.topRight(), rect.bottomRight(), rect.bottomLeft()};
    quad.valid = !rect.isEmpty();
    return quad;
}

QRectF TextQuad::Bounds() const
{
    if (!valid) return {};
    double left = points[0].x(), right = left, top = points[0].y(), bottom = top;
    for (const QPointF& point : points) {
        left = std::min(left, point.x()); right = std::max(right, point.x());
        top = std::min(top, point.y()); bottom = std::max(bottom, point.y());
    }
    return QRectF(QPointF(left, top), QPointF(right, bottom));
}

QPointF TextQuad::Center() const
{
    return (points[0] + points[1] + points[2] + points[3]) / 4.0;
}

TextQuad TextQuad::Translated(const QPointF& offset) const
{
    TextQuad quad = *this;
    for (QPointF& point : quad.points) point += offset;
    return quad;
}

double QuadWidth(const TextQuad& quad)
{
    return quad.valid ? std::hypot(quad.points[1].x() - quad.points[0].x(),
                                   quad.points[1].y() - quad.points[0].y()) : 0.0;
}

double QuadHeight(const TextQuad& quad)
{
    return quad.valid ? std::hypot(quad.points[3].x() - quad.points[0].x(),
                                   quad.points[3].y() - quad.points[0].y()) : 0.0;
}

double QuadAngle(const TextQuad& quad)
{
    return quad.valid ? std::atan2(quad.points[1].y() - quad.points[0].y(),
                                   quad.points[1].x() - quad.points[0].x()) : 0.0;
}

bool QuadIsRotated(const TextQuad& pixelQuad)
{
    const double angle = QuadAngle(pixelQuad);
    if (!pixelQuad.valid || !std::isfinite(angle)) return false;
    const auto& p = pixelQuad.points;
    const double h = QuadHeight(pixelQuad), w = QuadWidth(pixelQuad);
    // A small angle across a wide word still moves its ends by several
    // source pixels. Keep that geometry instead of switching between an
    // upright fit and a rectified fit as adjacent frames cross two degrees.
    constexpr double halfSourcePixel = .5;
    return std::abs(angle) >= kOrientedTextMinimumRadians ||
        std::abs(p[1].y() - p[0].y()) > halfSourcePixel ||
        std::abs(p[2].y() - p[3].y()) > halfSourcePixel ||
        std::abs(p[3].x() - p[0].x()) > halfSourcePixel ||
        std::abs(p[2].x() - p[1].x()) > halfSourcePixel ||
        std::abs(p[3].x() - p[0].x()) > h * kOrientedTextMinimumRadians ||
        std::hypot((p[2] - p[1] - p[3] + p[0]).x(), (p[2] - p[1] - p[3] + p[0]).y()) >
            std::min(w, h) * kOrientedTextMinimumRadians;
}



double QuadArea(const TextQuad& quad)
{
    if (!quad.valid || !FinitePoints(quad)) return 0.0;
    double turn = 0.0;
    for (int i = 0; i < 4; ++i) {
        const auto a = quad.points[(i + 1) % 4] - quad.points[i];
        const auto b = quad.points[(i + 2) % 4] - quad.points[(i + 1) % 4];
        const double cross = a.x() * b.y() - a.y() * b.x();
        if (cross == 0.0 || (turn != 0.0 && std::signbit(cross) != std::signbit(turn))) return 0.0;
        turn = cross;
    }
    return PolygonArea(quad.points);
}

double QuadIntersectionArea(const TextQuad& a, const TextQuad& b)
{
    if (!a.Bounds().intersects(b.Bounds())) return 0.0;
    if (QuadArea(a) <= 0.0 || QuadArea(b) <= 0.0) return 0.0;
    // Convex clipping; both inputs are convex rectangles/parallelograms. The
    // clip polygon's winding decides which side is inside.
    // Each input vertex emits at most two vertices per edge, even with
    // overflow/NaN intermediates. Four edges therefore need at most 4*2^4
    // points, without relying on the ideal convex-intersection bound of eight.
    // Keep the original clipping arithmetic, emission and summation order.
    std::array<QPointF, 64> storageA, storageB;
    auto* subject = &storageA;
    auto* next = &storageB;
    std::copy(a.points.begin(), a.points.end(), subject->begin());
    std::size_t count = 4;
    const auto& clip = b.points;
    double winding = 0.0;
    for (int i = 0; i < 4; ++i) {
        const QPointF& p = clip[i];
        const QPointF& q = clip[(i + 1) % 4];
        winding += p.x() * q.y() - q.x() * p.y();
    }
    if (winding == 0.0) return 0.0;
    const double sign = winding > 0.0 ? 1.0 : -1.0;
    for (int edge = 0; edge < 4 && count != 0; ++edge) {
        const QPointF p = clip[edge], q = clip[(edge + 1) % 4];
        const auto side = [&](const QPointF& r) {
            return sign * ((q.x() - p.x()) * (r.y() - p.y()) - (q.y() - p.y()) * (r.x() - p.x()));
        };
        std::size_t nextCount = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const QPointF& current = (*subject)[i];
            const QPointF& previous = (*subject)[(i + count - 1) % count];
            const double sc = side(current), sp = side(previous);
            if (sc >= 0.0) {
                if (sp < 0.0) (*next)[nextCount++] = previous + (current - previous) * (sp / (sp - sc));
                (*next)[nextCount++] = current;
            } else if (sp >= 0.0) {
                (*next)[nextCount++] = previous + (current - previous) * (sp / (sp - sc));
            }
        }
        std::swap(subject, next);
        count = nextCount;
    }
    return count < 3 ? 0.0 : PolygonArea(std::span(subject->data(), count));
}

TextQuad ViewQuadToScene(const ViewTransform& t, double width, double height, const TextQuad& viewQuad)
{
    TextQuad scene;
    if (!viewQuad.valid) return scene;
    for (int i = 0; i < 4; ++i)
        if (!ViewPixelToScene(t, width, height, viewQuad.points[i], scene.points[i])) return {};
    scene.valid = FinitePoints(scene);
    return scene;
}

TextQuad SceneQuadToView(const ViewTransform& t, double width, double height, const TextQuad& sceneQuad)
{
    TextQuad view;
    if (!sceneQuad.valid || !UsableTransform(t, width, height)) return view;
    for (int i = 0; i < 4; ++i) view.points[i] = SceneToViewPixel(t, width, height, sceneQuad.points[i]);
    view.valid = FinitePoints(view);
    return view;
}

// --- Detector input planning ----------------------------------------------------

QSize DetectorInputSize(QSize region, double maximumMagnification, int maximumLongEdge)
{
    if (region.isEmpty())
        return {};
    const double bound = std::isfinite(maximumMagnification)
        ? std::clamp(maximumMagnification, 1.0, kMaximumDetailMagnification) : 1.0;
    const int edge = std::clamp(maximumLongEdge / 32, 1, 30) * 32;
    const double scale = std::min(bound, double(edge) / std::max(region.width(), region.height()));
    if (bound > 1.0) {
        // Alignment must not round an explicit detail bound upward. Preserve
        // the established rounding policy for ordinary full-scene jobs.
        return {std::max(32, static_cast<int>(std::floor(region.width() * scale / 32)) * 32),
                std::max(32, static_cast<int>(std::floor(region.height() * scale / 32)) * 32)};
    }
    return {std::max(32, static_cast<int>(std::round(region.width() * scale / 32)) * 32),
            std::max(32, static_cast<int>(std::round(region.height() * scale / 32)) * 32)};
}

QVector<QRect> DetectorRegions(QSize source)
{
    if (source.isEmpty()) return {};
    const QRect whole(QPoint{},source);
    QVector<QRect> regions{whole};
    // Explicit CPU images historically supported larger extents. Keep their
    // bounded whole-scene pass rather than report successful empty OCR.
    if(source.width()>8192 || source.height()>8192) return regions;
    constexpr int overlap=160, desiredEdge=1280;
    const auto count=[](int extent) {
        return std::clamp((extent-overlap+desiredEdge-overlap-1)/(desiredEdge-overlap),1,4);
    };
    const int columns=count(source.width()), rows=count(source.height());
    if(columns==1 && rows==1) return regions;
    const int width=(source.width()+(columns-1)*overlap+columns-1)/columns;
    const int height=(source.height()+(rows-1)*overlap+rows-1)/rows;
    for(int y=0;y<rows;++y) for(int x=0;x<columns;++x) {
        const int left=std::min(x*(width-overlap),source.width()-width);
        const int top=std::min(y*(height-overlap),source.height()-height);
        regions.push_back(QRect(left,top,width,height));
    }
    return regions;
}

double DetailMagnification(const DetailFocus& focus)
{
    return std::isfinite(focus.maximumMagnification)
        ? std::clamp(focus.maximumMagnification, 1.0, kMaximumDetailMagnification) : 1.0;
}

QRect DetailRegion(QSize source, const DetailFocus& focus)
{
    if (source.isEmpty() || source.width() > 8192 || source.height() > 8192) return {};
    const QRect image(QPoint{}, source);
    QRect region = focus.regionPx.normalized().intersected(image);
    if (region.isEmpty()) return {};
    // A smaller visible area would need more enlargement than the bound
    // permits. Keep the bound and spend the fixed detector input on context
    // around the visible centre instead of on interpolated pixels.
    const int edge = std::clamp(focus.detectorLongEdge / 32, 1, 30) * 32;
    const int minimumLongEdge = static_cast<int>(std::ceil(double(edge) / DetailMagnification(focus)));
    const int longEdge = std::max(region.width(), region.height());
    if (longEdge < minimumLongEdge) {
        const double factor = double(minimumLongEdge) / longEdge;
        const int width = std::min(source.width(), static_cast<int>(std::ceil(region.width() * factor)));
        const int height = std::min(source.height(), static_cast<int>(std::ceil(region.height() * factor)));
        const QPointF centre = QRectF(region).center();
        const int left = std::clamp(static_cast<int>(std::lround(centre.x() - width / 2.0)), 0, source.width() - width);
        const int top = std::clamp(static_cast<int>(std::lround(centre.y() - height / 2.0)), 0, source.height() - height);
        region = QRect(left, top, width, height);
    }
    return region;
}

double EstablishedDetectorScale(QSize source, const QPointF& point)
{
    double best = 0.0;
    for (const QRect& region : DetectorRegions(source))
        if (QRectF(region).contains(point))
            best = std::max(best, double(DetectorInputSize(region.size()).width()) / region.width());
    return best;
}

ProbeFrame MakeProbeFrame(const std::uint8_t* bgra, int width, int height, int strideBytes,
                          int decimation, const SourceStamp& stamp)
{
    ProbeFrame probe;
    if (!bgra || width <= 0 || height <= 0 || strideBytes < width * 4 || decimation < 1 ||
        !stamp.viewTransform.valid) {
        return probe;
    }
    const int ow = width / decimation;
    const int oh = height / decimation;
    if (ow < 8 || oh < 8) {
        return probe;
    }
    QImage luma(ow, oh, QImage::Format_Grayscale8);
    if (luma.isNull()) {
        return probe;
    }
    // At most 3x3 samples per block keep the cost proportional to the probe
    // size rather than the viewport resolution.
    const int step = std::max(1, decimation / 2);
    const int perAxis = (decimation + step - 1) / step;
    const int area = perAxis * perAxis;
    for (int y = 0; y < oh; ++y) {
        uchar* out = luma.scanLine(y);
        for (int x = 0; x < ow; ++x) {
            int sum = 0;
            for (int dy = 0; dy < decimation; dy += step) {
                const std::uint8_t* row = bgra + static_cast<std::size_t>(y * decimation + dy) * strideBytes;
                for (int dx = 0; dx < decimation; dx += step) {
                    sum += Luma(row + static_cast<std::size_t>(x * decimation + dx) * 4);
                }
            }
            out[x] = static_cast<uchar>(sum / area);
        }
    }
    // Summed-area table with a zero first row/column, (ow + 1) x (oh + 1).
    QVector<quint32> integral((ow + 1) * (oh + 1), 0u);
    for (int y = 0; y < oh; ++y) {
        const uchar* row = luma.constScanLine(y);
        quint32 rowSum = 0;
        for (int x = 0; x < ow; ++x) {
            rowSum += row[x];
            integral[(y + 1) * (ow + 1) + x + 1] = integral[y * (ow + 1) + x + 1] + rowSum;
        }
    }
    probe.stamp = stamp;
    probe.luma = std::move(luma);
    probe.integral = std::move(integral);
    return probe;
}

// --- Validation primitives ---------------------------------------------------

int ProbeFrame::Width() const noexcept { return resident ? resident->Width() : luma.width(); }
int ProbeFrame::Height() const noexcept { return resident ? resident->Height() : luma.height(); }

ReferencePatch PlanQuadReference(const SourceStamp& stamp, int width, int height, const TextQuad& quad)
{
    ReferencePatch patch;
    if(!UsableTransform(stamp.viewTransform,width,height) || QuadArea(quad)<=0) return patch;
    const auto pixels=SceneQuadToView(stamp.viewTransform,width,height,quad);
    const double qw=QuadWidth(pixels),qh=QuadHeight(pixels);
    if(!std::isfinite(qw) || !std::isfinite(qh) || qw<1 || qh<1) return patch;
    const auto at=[&](double u,double v) {
        return pixels.points[0]*((1-u)*(1-v))+pixels.points[1]*(u*(1-v))+
               pixels.points[2]*(u*v)+pixels.points[3]*((1-u)*v);
    };
    const double margin=.15*qh/qw;
    TextQuad padded{{at(-margin,-.3),at(1+margin,-.3),at(1+margin,1.3),at(-margin,1.3)},true};
    if(QuadArea(padded)<=0 || !QRectF(1,1,width-2,height-2).contains(padded.Bounds())) return patch;
    patch.sceneQuad=ViewQuadToScene(stamp.viewTransform,width,height,padded);
    patch.sceneRect=patch.sceneQuad.Bounds();
    patch.columns=std::clamp(int(std::lround(QuadWidth(padded))),8,64);
    patch.rows=std::clamp(int(std::lround(QuadHeight(padded))),4,12);
    return patch;
}

ReferencePatch BuildQuadReferencePatch(const ProbeFrame& reference,const TextQuad& quad)
{
    if(reference.resident) {
        const auto patches=reference.resident->QuadReferences(reference.stamp,{quad});
        return patches.size()==1 ? patches.front() : ReferencePatch{};
    }
    if(!reference.IsValid()) return {};
    auto patch=PlanQuadReference(reference.stamp,reference.Width(),reference.Height(),quad);
    if(!patch.sceneQuad.valid) return {};
    const auto geometry=ProjectPatch(patch,reference);
    double sum=0,sumSq=0;
    for(const auto& p:geometry.probePixels) {
        float value{};
        if(!BoxAverage(reference,p.x(),p.y(),geometry.halfWidth,geometry.halfHeight,value)) return {};
        patch.values.push_back(value);sum+=value;sumSq+=double(value)*value;
    }
    const double mean=sum/patch.values.size();
    const double deviation=std::sqrt(std::max(0.,sumSq/patch.values.size()-mean*mean));
    if(deviation<6) return {};
    for(auto& value:patch.values) value=float((value-mean)/deviation);
    patch.valid=true;
    return patch;
}

ReferencePatch BuildReferencePatch(const ProbeFrame& reference, const QRectF& lineRect)
{
    if (reference.resident) return reference.resident->Reference(reference.stamp, lineRect);
    ReferencePatch patch;
    if (!reference.IsValid() || lineRect.isEmpty()) {
        return patch;
    }
    const double marginY = lineRect.height() * 0.3;
    const double marginX = lineRect.height() * 0.15;
    // Margins never reach beyond the copy; the line itself must be inside.
    const double w = reference.luma.width();
    const double h = reference.luma.height();
    const QRectF visible = ViewRectToScene(reference.stamp.viewTransform, w, h,
                                           QRectF(1.0, 1.0, w - 2.0, h - 2.0));
    if (!visible.contains(lineRect)) {
        return patch;
    }
    patch.sceneRect = lineRect.adjusted(-marginX, -marginY, marginX, marginY).intersected(visible);
    const QRectF px = SceneRectToView(reference.stamp.viewTransform, reference.luma.width(),
                                      reference.luma.height(), patch.sceneRect);
    patch.columns = std::clamp(static_cast<int>(std::lround(px.width())), 8, 64);
    patch.rows = std::clamp(static_cast<int>(std::lround(px.height())), 4, 12);
    PatchGeometry g = ProjectPatch(patch, reference);
    patch.values.reserve(g.probePixels.size());
    double sum = 0.0, sumSq = 0.0;
    for (const QPointF& p : g.probePixels) {
        float v = 0.0f;
        if (!BoxAverage(reference, p.x(), p.y(), g.halfWidth, g.halfHeight, v)) {
            return {};
        }
        patch.values.push_back(v);
        sum += v;
        sumSq += static_cast<double>(v) * v;
    }
    const double n = patch.values.size();
    const double mean = sum / n;
    const double variance = std::max(0.0, sumSq / n - mean * mean);
    const double deviation = std::sqrt(variance);
    // Printed text gives strong local contrast; a flat area is untrackable.
    if (deviation < 6.0) {
        return {};
    }
    for (float& v : patch.values) {
        v = static_cast<float>((v - mean) / deviation);
    }
    patch.valid = true;
    return patch;
}

PatchMatch MatchPatch(const ReferencePatch& patch, const ProbeFrame& probe, const MatchTuning& tuning,
                      std::optional<QPointF> seedSceneOffset)
{
    PatchMatch match;
    // Resident matching is explicit worker work (CheckLines / corroboration).
    // Never make UI-thread admission wait for a GPU stream.
    if (probe.resident) return match;
    if (!patch.valid || !probe.IsValid() || patch.columns<1 || patch.columns>64 ||
        patch.rows<1 || patch.rows>12 || patch.values.size()!=patch.columns*patch.rows ||
        (patch.sceneQuad.valid && QuadArea(patch.sceneQuad)<=0)) {
        return match;
    }
    const PatchGeometry g = ProjectPatch(patch, probe);
    const Correlation zero = Correlate(patch, g, probe, 0.0, 0.0, 1);
    match.visible = zero.visibleFraction >= tuning.minimumVisibleFraction;
    if (!match.visible) {
        return match;
    }
    const double confident = tuning.minimumScore + 0.08;
    const int radius = std::clamp(tuning.searchRadiusPx, 0, 10);
    double bestScore = zero.score;
    double bestX = 0.0, bestY = 0.0;
    // Static fast path: an unmoved, unchanged line is the common case.
    if (radius > 0 && zero.score < confident) {
        double searchX = 0.0, searchY = 0.0;
        bool seeded = false;
        if (seedSceneOffset) {
            // Motion continuity: try the last validated offset first, but only
            // inside the same bounded window the grid would search.
            const double sx = std::round(seedSceneOffset->x() / g.sceneUnitsPerPixelX);
            const double sy = std::round(seedSceneOffset->y() / g.sceneUnitsPerPixelY);
            if ((sx != 0.0 || sy != 0.0) && std::abs(sx) <= radius && std::abs(sy) <= radius) {
                const Correlation c = Correlate(patch, g, probe, sx, sy, 1);
                if (c.visibleFraction >= tuning.minimumVisibleFraction && c.score >= confident) {
                    bestScore = c.score;
                    bestX = sx;
                    bestY = sy;
                    searchX = sx;
                    searchY = sy;
                    seeded = true;
                }
            }
        }
        if (!seeded) {
            // Coarse scores rank only coarse candidates. They must never
            // replace the already measured full-density zero hypothesis.
            double coarseScore = -1.0;
            double coarseBestX = 0.0, coarseBestY = 0.0;
            for (int dy = -radius; dy <= radius; dy += 2) {
                for (int dx = -radius; dx <= radius; dx += 2) {
                    const Correlation c = Correlate(patch, g, probe, dx, dy, 3);
                    if (c.visibleFraction >= tuning.minimumVisibleFraction && c.score > coarseScore) {
                        coarseScore = c.score;
                        coarseBestX = dx;
                        coarseBestY = dy;
                    }
                }
            }
            // A sparse proposal may have a poor dense centre but a valid
            // odd-pixel neighbor. Keep its neighborhood independently from
            // the best fully evaluated hypothesis.
            searchX = coarseBestX;
            searchY = coarseBestY;
            const Correlation dense = Correlate(patch, g, probe, coarseBestX, coarseBestY, 1);
            if (dense.visibleFraction >= tuning.minimumVisibleFraction && dense.score > bestScore) {
                bestScore = dense.score;
                bestX = coarseBestX;
                bestY = coarseBestY;
            }
        }
        const double coarseX = searchX, coarseY = searchY;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) {
                    continue;
                }
                const double x = coarseX + dx;
                const double y = coarseY + dy;
                if (std::abs(x) > radius + 1 || std::abs(y) > radius + 1) {
                    continue;
                }
                const Correlation c = Correlate(patch, g, probe, x, y, 1);
                if (c.visibleFraction >= tuning.minimumVisibleFraction && c.score > bestScore) {
                    bestScore = c.score;
                    bestX = x;
                    bestY = y;
                }
            }
        }
        // Sub-pixel parabolic refinement on each axis.
        const auto refine = [&](bool horizontal) {
            const double sx = horizontal ? 1.0 : 0.0;
            const double sy = horizontal ? 0.0 : 1.0;
            const Correlation left = Correlate(patch, g, probe, bestX - sx, bestY - sy, 1);
            const Correlation right = Correlate(patch, g, probe, bestX + sx, bestY + sy, 1);
            if (left.visibleFraction < tuning.minimumVisibleFraction ||
                right.visibleFraction < tuning.minimumVisibleFraction || left.score <= -1.0 || right.score <= -1.0) {
                return 0.0;
            }
            const double minus = left.score, plus = right.score;
            const double denominator = minus - 2.0 * bestScore + plus;
            if (denominator < -1e-9) {
                return std::clamp(0.5 * (minus - plus) / denominator, -0.5, 0.5);
            }
            return 0.0;
        };
        const double subX = refine(true);
        const double subY = refine(false);
        const Correlation refined = Correlate(patch, g, probe, bestX + subX, bestY + subY, 1);
        if (refined.visibleFraction >= tuning.minimumVisibleFraction && refined.score >= bestScore) {
            bestScore = refined.score;
            bestX += subX;
            bestY += subY;
        }
    }
    match.score = bestScore;
    match.matched = bestScore >= tuning.minimumScore;
    match.sceneOffset = {bestX * g.sceneUnitsPerPixelX, bestY * g.sceneUnitsPerPixelY};
    return match;
}

QVector<LineCheck> CheckLines(const QVector<LineReference>& lines, const ProbeFrame& probe,
                              const MatchTuning& tuning, double budgetMs,
                              const std::atomic<bool>* cancelled)
{
    QVector<LineCheck> checks;
    checks.reserve(lines.size());
    if (probe.resident && probe.IsValid()) {
        checks.resize(lines.size());
        for (int i = 0; i < lines.size(); ++i) checks[i].lineId = lines[i].lineId;
        QElapsedTimer timer;
        timer.start();
        constexpr int batchSize = 64;
        for (int offset = 0; offset < lines.size(); offset += batchSize) {
            if ((cancelled && cancelled->load(std::memory_order_relaxed)) ||
                (budgetMs > 0.0 && timer.nsecsElapsed() / 1e6 >= budgetMs)) break;
            const int count = std::min(batchSize, int(lines.size()) - offset);
            QVector<ReferencePatch> patches;
            QVector<QPointF> seeds;
            for (int i = 0; i < count; ++i) {
                patches.push_back(lines[offset + i].reference);
                seeds.push_back(lines[offset + i].lastSceneOffset);
            }
            const auto matches = probe.resident->Matches(probe.stamp, patches, tuning, seeds, cancelled);
            if (matches.size() != count) break;
            for (int i = 0; i < count; ++i) {
                checks[offset + i].checked = true;
                checks[offset + i].match = matches[i];
            }
        }
        return checks;
    }
    QElapsedTimer timer;
    timer.start();
    bool stopped = !probe.IsValid();
    for (const LineReference& line : lines) {
        LineCheck check;
        check.lineId = line.lineId;
        if (!stopped && ((cancelled && cancelled->load(std::memory_order_relaxed)) ||
                         (budgetMs > 0.0 && timer.nsecsElapsed() / 1e6 >= budgetMs))) {
            stopped = true;
        }
        if (!stopped) {
            check.checked = true;
            const bool hasSeed = line.lastSceneOffset != QPointF();
            const auto seed = hasSeed ? std::optional<QPointF>(line.lastSceneOffset) : std::nullopt;
            check.match = probe.resident
                ? probe.resident->Match(probe.stamp, line.reference, tuning, seed)
                : MatchPatch(line.reference, probe, tuning, seed);
        }
        checks.push_back(check);
    }
    return checks;
}

QRectF CurrentInputRegistrationBounds(const RecognizedWord &word)
{
    if (word.disposition == TokenDisposition::kCandidate)
        return word.boundsPx;
    if (word.disposition == TokenDisposition::kInvalidGeometry ||
        word.disposition == TokenDisposition::kLowConfidence ||
        word.disposition == TokenDisposition::kUnrecognized)
        return word.protectedBoundsPx.isEmpty() ? word.boundsPx : word.protectedBoundsPx;
    return {};
}

QVector<InkOutlineRequest> PlanInkOutlines(const RecognitionResult &result)
{
    QVector<InkOutlineRequest> requests;
    const auto mode = qEnvironmentVariable("OKUFLOW_UCT_INK_OUTLINE");
    if ((!mode.isEmpty() && mode != QStringLiteral("1")) || !EvidenceAcquisition(result.stamp) ||
        !result.stamp.viewTransform.valid)
        return requests;
    const int width = result.stamp.viewportWidth, height = result.stamp.viewportHeight;
    if (width < 1 || height < 1 || width > 8192 || height > 8192)
        return requests;
    int total = 0;
    for (int i = 0; i < result.output.lines.size(); ++i)
        for (const auto &word : result.output.lines[i].words)
        {
            if (word.disposition != TokenDisposition::kInvalidGeometry &&
                word.disposition != TokenDisposition::kLowConfidence &&
                word.disposition != TokenDisposition::kUnrecognized)
                continue;
            const auto box = word.protectedBoundsPx.isEmpty() ? word.boundsPx : word.protectedBoundsPx;
            if (!std::isfinite(box.x()) || !std::isfinite(box.y()) || !std::isfinite(box.width()) ||
                !std::isfinite(box.height()))
                continue;
            const int left = int(std::ceil(std::clamp(box.left(), 0., double(width)))),
                      top = int(std::ceil(std::clamp(box.top(), 0., double(height))));
            const int right = int(std::floor(std::clamp(box.right(), 0., double(width)))),
                      bottom = int(std::floor(std::clamp(box.bottom(), 0., double(height))));
            const auto colors =
                word.colors.value_or(i < result.lineColors.size() ? result.lineColors[i] : LineColors{});
            ink::Region region{
                left,
                top,
                right - left,
                bottom - top,
                {colors.foreground.red(), colors.foreground.green(), colors.foreground.blue()},
                {colors.background.red(), colors.background.green(), colors.background.blue()}};
            if (!ink::Valid(region) || total + region.w * region.h > ink::MaximumJobPixels)
                continue;
            const QRect rect(left, top, region.w, region.h);
            if (std::any_of(requests.begin(), requests.end(), [&](const auto &r) {
                    return QRect(r.region.x, r.region.y, r.region.w, r.region.h).intersects(rect);
                }))
                continue;
            requests.push_back({region, i});
            total += region.w * region.h;
            if (requests.size() == ink::MaximumRegions)
                return requests;
        }
    return requests;
}

QVector<PreparedLine> PrepareLines(const RecognitionResult& result, double minimumWordHeightPx)
{
    QVector<PreparedLine> prepared;
    prepared.reserve(result.output.lines.size());
    QVector<QRectF> referenceRects;
    const SourceStamp& stamp = result.stamp;
    const double width = stamp.viewportWidth;
    const double height = stamp.viewportHeight;
    for (const RecognizedLine& line : result.output.lines) {
        PreparedLine out;
        bool unmappedSpan = false;
        std::vector<double> ribbonY, ribbonHeights;
        double ribbonLeft=1e30, ribbonRight=-1e30;
        for (const RecognizedWord& word : line.words) {
            const QString text = word.text.trimmed();
            const QRectF scene = ViewRectToScene(stamp.viewTransform, width, height, word.boundsPx);
            const QRectF protectedScene = ViewRectToScene(stamp.viewTransform, width, height,
                word.protectedBoundsPx.isEmpty() ? word.boundsPx : word.protectedBoundsPx);
            TokenDisposition disposition = word.disposition;
            const auto usableRect = [](const QRectF& r) {
                return !r.isEmpty() && std::isfinite(r.x()) && std::isfinite(r.y()) &&
                       std::isfinite(r.width()) && std::isfinite(r.height());
            };
            // Only a genuinely rotated word carries an oriented shape forward;
            // near-horizontal words keep the established rectangle contract.
            const TextQuad sceneQuad = (word.fromRibbon || QuadIsRotated(word.quadPx))
                ? ViewQuadToScene(stamp.viewTransform, width, height, word.quadPx) : TextQuad{};
            // A tilted word's bounding box is taller than its text.
            const double textHeight = (word.fromRibbon || QuadIsRotated(word.quadPx)) ? QuadHeight(word.quadPx) : word.boundsPx.height();
            if (!usableRect(scene) || !usableRect(protectedScene) ||
                ((word.fromRibbon || QuadIsRotated(word.quadPx)) && !sceneQuad.valid)) {
                disposition = TokenDisposition::kInvalidGeometry;
                unmappedSpan = true;
            } else if (disposition == TokenDisposition::kCandidate) {
                if (!std::isfinite(word.confidence) || word.confidence < .7 || word.confidence > 1.0001)
                    disposition = TokenDisposition::kLowConfidence;
                else if (text.isEmpty()) disposition = TokenDisposition::kUnrecognized;
                else if (textHeight + 1e-5 < minimumWordHeightPx)
                    disposition = TokenDisposition::kTooSmall;
                else if (IsHighRiskToken(text)) disposition = TokenDisposition::kHighRisk;
            }
            const TextQuad registrationQuad = word.inkSearchQuadPx.valid
                ? ViewQuadToScene(stamp.viewTransform, width, height, word.inkSearchQuadPx) : TextQuad{};
            out.words.push_back({text, scene, disposition, word.confidence, protectedScene, word.colors,
                                 sceneQuad, registrationQuad,
                                 CanMeasureCover(stamp) && word.inkFitted && !sceneQuad.valid &&
                                     disposition == TokenDisposition::kCandidate && word.cover &&
                                     QRectF(word.cover->fit.x,word.cover->fit.y,word.cover->fit.width,
                                            word.cover->fit.height)==word.boundsPx ? word.cover : nullptr});
            if (word.fromRibbon && usableRect(protectedScene)) {
                const auto point=ViewRectToScene(stamp.viewTransform,width,height,
                    QRectF(word.ribbonReadingPointPx-QPointF(.5,.5),QSizeF(1,1))).center();
                ribbonY.push_back(point.y());
                ribbonHeights.push_back(QuadHeight(word.quadPx)/height*stamp.viewTransform.sourceHeight/
                    std::max(1e-9f,stamp.viewTransform.destinationHeight));
                ribbonLeft=std::min(ribbonLeft,protectedScene.left());ribbonRight=std::max(ribbonRight,protectedScene.right());
            }
            if (usableRect(protectedScene))
                out.sceneRect = out.sceneRect.isNull() ? protectedScene : out.sceneRect.united(protectedScene);
        }
        if (!ribbonY.empty()) {
            std::sort(ribbonY.begin(),ribbonY.end()); std::sort(ribbonHeights.begin(),ribbonHeights.end());
            const double center=ribbonY[ribbonY.size()/2],h=ribbonHeights[ribbonHeights.size()/2];
            out.ribbonReadingBand=QRectF(ribbonLeft,center-h*.5,ribbonRight-ribbonLeft,h);
        }
        for (const auto &outline : line.inkOutlines)
            if (outline.geometry)
            {
                auto scene = outline;
                scene.bounds = ViewRectToScene(stamp.viewTransform, width, height, outline.bounds);
                if (scene.bounds.isEmpty() || !out.sceneRect.contains(scene.bounds))
                    continue;
                auto geometry = std::make_shared<ink::Geometry>();
                geometry->path.setFillRule(Qt::WindingFill);
                for (const auto &loop : outline.geometry->loops)
                {
                    QPolygonF mapped;
                    mapped.reserve(loop.size());
                    for (const auto p : loop)
                        mapped.push_back(
                            ViewRectToScene(stamp.viewTransform, width, height, QRectF(p, QSizeF(1, 1)))
                                .topLeft());
                    geometry->loops.push_back(mapped);
                    geometry->path.addPolygon(mapped);
                    geometry->path.closeSubpath();
                }
                scene.geometry = std::move(geometry);
                out.inkOutlines.push_back(std::move(scene));
            }
        const bool trackable = !out.words.isEmpty() && !unmappedSpan;
        referenceRects.push_back(trackable?out.sceneRect:QRectF());
        if(trackable&&!result.reference.resident)out.reference=BuildReferencePatch(result.reference,out.sceneRect);
        prepared.push_back(std::move(out));
    }
    if(result.reference.resident){
        const auto references=result.reference.resident->References(stamp,referenceRects);
        if(references.size()==prepared.size())
            for(int i=0;i<prepared.size();++i)prepared[i].reference=references[i];
    }
    return prepared;
}



std::optional<double> SceneSimilarity(const ProbeFrame& a, const ProbeFrame& b)
{
    if (a.resident && b.resident)
        return a.resident->Similarity(a.stamp, *b.resident, b.stamp);
    if (a.resident || b.resident) return std::nullopt;
    if (!a.IsValid() || !b.IsValid()) {
        return std::nullopt;
    }
    const QRectF unit(0.0, 0.0, 1.0, 1.0);
    const QRectF va = ViewRectToScene(a.stamp.viewTransform, a.luma.width(), a.luma.height(),
                                      QRectF(0, 0, a.luma.width(), a.luma.height()))
                          .intersected(unit);
    const QRectF vb = ViewRectToScene(b.stamp.viewTransform, b.luma.width(), b.luma.height(),
                                      QRectF(0, 0, b.luma.width(), b.luma.height()))
                          .intersected(unit);
    const QRectF common = va.intersected(vb);
    if (common.isEmpty() || va.isEmpty() ||
        common.width() * common.height() < 0.25 * va.width() * va.height()) {
        return std::nullopt;
    }
    constexpr int kColumns = 48;
    constexpr int kRows = 27;
    const double cellW = common.width() / kColumns;
    const double cellH = common.height() / kRows;
    const double halfAX = 0.5 * cellW * PixelsPerSceneX(a);
    const double halfAY = 0.5 * cellH * PixelsPerSceneY(a);
    const double halfBX = 0.5 * cellW * PixelsPerSceneX(b);
    const double halfBY = 0.5 * cellH * PixelsPerSceneY(b);
    double sumA = 0, sumB = 0, sumAA = 0, sumBB = 0, sumAB = 0;
    int n = 0;
    for (int r = 0; r < kRows; ++r) {
        for (int c = 0; c < kColumns; ++c) {
            const QPointF scene(common.x() + (c + 0.5) / kColumns * common.width(),
                                common.y() + (r + 0.5) / kRows * common.height());
            const QPointF pa = SceneToViewPixel(a.stamp.viewTransform, a.luma.width(), a.luma.height(), scene);
            const QPointF pb = SceneToViewPixel(b.stamp.viewTransform, b.luma.width(), b.luma.height(), scene);
            float x = 0.0f, y = 0.0f;
            if (!BoxAverage(a, pa.x(), pa.y(), halfAX, halfAY, x) ||
                !BoxAverage(b, pb.x(), pb.y(), halfBX, halfBY, y)) {
                continue;
            }
            sumA += x;
            sumB += y;
            sumAA += static_cast<double>(x) * x;
            sumBB += static_cast<double>(y) * y;
            sumAB += static_cast<double>(x) * y;
            ++n;
        }
    }
    if (n < 64) {
        return std::nullopt;
    }
    const double varA = sumAA - sumA * sumA / n;
    const double varB = sumBB - sumB * sumB / n;
    if (varA < n * 16.0 && varB < n * 16.0) {
        // Two flat views: similar only when their brightness agrees.
        return std::abs(sumA / n - sumB / n) < 8.0 ? 1.0 : 0.0;
    }
    if (varA <= 1e-9 || varB <= 1e-9) {
        return 0.0;
    }
    return (sumAB - sumA * sumB / n) / std::sqrt(varA * varB);
}

QVector<RegionSimilarity> SceneRegionSimilarities(const ProbeFrame& a, const ProbeFrame& b,
                                                 const std::atomic<bool>* cancelled)
{
    QVector<RegionSimilarity> out;
    const auto first = EvidenceAcquisition(a.stamp), next = EvidenceAcquisition(b.stamp);
    if (!a.IsValid() || !b.IsValid() || !a.stamp.SameScene(b.stamp) ||
        !first || !next || *next <= *first || b.stamp.timestampMs < a.stamp.timestampMs ||
        (cancelled && cancelled->load())) return out;
    const auto visible = [](const ProbeFrame& p) {
        return ViewRectToScene(p.stamp.viewTransform,p.Width(),p.Height(),QRectF(0,0,p.Width(),p.Height()))
            .intersected(QRectF(0,0,1,1));
    };
    const QRectF va = visible(a), common = va.intersected(visible(b));
    if (common.isEmpty() || va.isEmpty() || common.width()*common.height() < .25*va.width()*va.height()) return out;
    QVector<double> scores;
    if (a.resident && b.resident) scores = a.resident->RegionalSimilarities(a.stamp,*b.resident,b.stamp,common);
    else if (a.resident || b.resident) return out;
    if ((a.resident && scores.size() != 64) || (cancelled && cancelled->load())) return out;
    out.reserve(64);
    const double w = common.width()/8, h = common.height()/8;
    for (int cell = 0; cell < 64; ++cell) {
        if (cancelled && cancelled->load()) return {};
        const QRectF r(common.x()+(cell%8)*w,common.y()+(cell/8)*h,w,h);
        double score = a.resident ? scores[cell] : 2.;
        if (!a.resident) {
            double u=0,v=0,uu=0,vv=0,uv=0,n=0;
            for (int i=0;i<12*8;++i) {
                const QPointF scene(r.x()+(i%12+.5)*w/12,r.y()+(i/12+.5)*h/8);
                const auto pa=SceneToViewPixel(a.stamp.viewTransform,a.Width(),a.Height(),scene);
                const auto pb=SceneToViewPixel(b.stamp.viewTransform,b.Width(),b.Height(),scene);
                float p=0,q=0;
                if (!BoxAverage(a,pa.x(),pa.y(),.5*w/12*PixelsPerSceneX(a),.5*h/8*PixelsPerSceneY(a),p) ||
                    !BoxAverage(b,pb.x(),pb.y(),.5*w/12*PixelsPerSceneX(b),.5*h/8*PixelsPerSceneY(b),q)) continue;
                u+=p;v+=q;uu+=double(p)*p;vv+=double(q)*q;uv+=double(p)*q;++n;
            }
            const double varA=uu-u*u/std::max(1.,n),varB=vv-v*v/std::max(1.,n);
            if(n>=64 && varA>=n*16 && varB>=n*16) score=(uv-u*v/n)/std::sqrt(varA*varB);
        }
        if (std::isfinite(score) && score >= -1.00001 && score <= 1.00001)
            out.push_back({r,std::clamp(score,-1.,1.)});
    }
    return out;
}

bool IsHighRiskToken(const QString& text)
{
    const QString token = text.trimmed();
    if (token.isEmpty()) {
        return true;
    }
    // Ordinary letters and ASCII digits, including isolated lookalikes, use
    // the same confidence, source-size and independent pixel-proof gates as
    // other printed text. Character shape alone is not a rejection rule.
    static const QString kPlainPunctuation =
        QStringLiteral(".,;:!?'\"()[]-/&%$+=*#@’‘“”–—€£");
    // Underscores and Windows separators in a conventional file token are
    // ordinary print, not subscript notation. Require a letter-only extension
    // so this exception cannot turn x_2 or a_b into accepted mathematics.
    const auto extensionAt = token.lastIndexOf('.');
    bool fileToken = extensionAt > 0 && token.size() - extensionAt >= 2 &&
                     token.size() - extensionAt <= 17;
    for (qsizetype i = extensionAt + 1; fileToken && i < token.size(); ++i)
        fileToken = (token[i] >= QChar('a') && token[i] <= QChar('z')) ||
                    (token[i] >= QChar('A') && token[i] <= QChar('Z'));
    for (const QChar ch : token) {
        // A bare vertical stroke remains ambiguous with I/l/1 in notation.
        if (ch == QChar('|')) return true;
        // A recognized mathematical glyph is not a layout reconstruction.
        // Keep its literal character; source geometry, font support and pixel
        // proof still decide whether it can be shown. In particular, Unicode
        // superscripts and fractions already carry their own glyph shape.
        if (ch.category() == QChar::Symbol_Math ||
            ch.category() == QChar::Number_Other || ch == QChar(0x25b3) || ch == QChar(0x00b0))
            continue;
        if (ch.isDigit()) {
            // Other decimal digit scripts retain the existing policy.
            if (ch.unicode() > 0x7f) {
                return true;
            }
            continue;
        }
        if (ch.isLetter()) {
            if (ch.category() == QChar::Letter_Modifier) {
                return true;
            }
            continue;
        }
        if (!kPlainPunctuation.contains(ch) &&
            !(fileToken && (ch == QChar('_') || ch == QChar('\\')))) {
            return true; // Unsupported/control characters keep their original pixels.
        }
    }
    return false;
}


} // namespace okuflow::uct
