#pragma once

#include "okuflow/common/ultra_clear_text.hpp"
#include "okuflow/common/uct_paddle.hpp"
#include "okuflow/common/uct_region_planner.hpp"
#include "okuflow/common/uct_ink_outline.hpp"
#include "uct_color_policy.hpp"
#include "uct_surface_geometry.hpp"
#include <QCryptographicHash>

#include <QElapsedTimer>
#include <QScopeGuard>
#include <QHash>
#include <QLineF>
#include <QSet>

#include <algorithm>
#include <array>
#include <set>
#include <span>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace okuflow::uct {

namespace {

using ProtectionKey = std::array<double, 4>;

ProtectionKey MaskKey(const QRectF& rect)
{
    return {rect.x(), rect.y(), rect.width(), rect.height()};
}

std::set<ProtectionKey> MaskKeys(const QVector<QRectF>& rects, QPointF offset = {})
{
    std::set<ProtectionKey> keys;
    for (const auto& rect : rects) {
        const auto key = MaskKey(rect.translated(offset));
        if (std::all_of(key.begin(), key.end(), [](double v) { return std::isfinite(v); })) keys.insert(key);
    }
    return keys;
}

QVector<QRectF> MaskRects(const std::set<ProtectionKey>& keys)
{
    QVector<QRectF> rects;
    rects.reserve(static_cast<qsizetype>(keys.size()));
    for (const auto& key : keys) rects.push_back({key[0], key[1], key[2], key[3]});
    return rects;
}

timing::Values TimingOutput(const RecognitionOutput& output, bool device, bool current,
                            std::uint64_t relatedJob = 0)
{
    std::uint32_t flags = (output.cancelled ? timing::Cancelled : 0u) |
        (output.inputFault ? timing::InputFault : 0u) | (output.backendPreparing ? timing::Preparing : 0u) |
        (output.compositeInput ? timing::Composite : 0u) | (device ? timing::DeviceInput : 0u) |
        (current ? timing::Current : timing::Stale) | (relatedJob ? timing::Corroboration : 0u);
    if (!output.ok && !output.cancelled && !output.inputFault && !output.backendPreparing && !output.compositeInput)
        flags |= timing::Failed;
    return {0, static_cast<std::uint32_t>(output.lines.size()), flags, relatedJob};
}

bool UsableTransform(const ViewTransform& t, double width, double height)
{
    return t.valid && width > 0.0 && height > 0.0 && t.sourceWidth > 0.0f &&
           t.sourceHeight > 0.0f && t.destinationWidth > 0.0f && t.destinationHeight > 0.0f;
}

int Luma(const uchar* bgra)
{
    return (29 * bgra[0] + 150 * bgra[1] + 77 * bgra[2]) >> 8;
}

// Summed-area value at a fractional lattice position (bilinear in the table).
double IntegralAt(const ProbeFrame& probe, double x, double y)
{
    const int w = probe.luma.width();
    const int h = probe.luma.height();
    x = std::clamp(x, 0.0, static_cast<double>(w));
    y = std::clamp(y, 0.0, static_cast<double>(h));
    const int x0 = std::min(static_cast<int>(x), w);
    const int y0 = std::min(static_cast<int>(y), h);
    const int x1 = std::min(x0 + 1, w);
    const int y1 = std::min(y0 + 1, h);
    const double ax = x - x0;
    const double ay = y - y0;
    const int stride = w + 1;
    const quint32* s = probe.integral.constData();
    const double top = s[y0 * stride + x0] + (static_cast<double>(s[y0 * stride + x1]) - s[y0 * stride + x0]) * ax;
    const double bottom = s[y1 * stride + x0] + (static_cast<double>(s[y1 * stride + x1]) - s[y1 * stride + x0]) * ax;
    return top + (bottom - top) * ay;
}

// Box-filtered luma over a probe-pixel rectangle centred at (cx, cy). Cells
// cover the same scene area in every probe, so values stay comparable when
// the zoom differs between the recognized copy and a later probe.
bool BoxAverage(const ProbeFrame& probe, double cx, double cy, double halfW, double halfH, float& value)
{
    halfW = std::max(halfW, 0.5);
    halfH = std::max(halfH, 0.5);
    const double x0 = cx - halfW;
    const double x1 = cx + halfW;
    const double y0 = cy - halfH;
    const double y1 = cy + halfH;
    // Roundoff at a shared scene edge is not missing image content. IntegralAt
    // clamps this sub-millionth-pixel allowance on both CPU and GPU.
    constexpr double edge = 1e-7;
    if (x0 < -edge || y0 < -edge || x1 > probe.luma.width() + edge || y1 > probe.luma.height() + edge) {
        return false;
    }
    const double sum = IntegralAt(probe, x1, y1) - IntegralAt(probe, x0, y1) -
                       IntegralAt(probe, x1, y0) + IntegralAt(probe, x0, y0);
    value = static_cast<float>(sum / ((x1 - x0) * (y1 - y0)));
    return true;
}

double PixelsPerSceneX(const ProbeFrame& probe)
{
    const ViewTransform& t = probe.stamp.viewTransform;
    return static_cast<double>(t.destinationWidth) * probe.luma.width() / t.sourceWidth;
}

double PixelsPerSceneY(const ProbeFrame& probe)
{
    const ViewTransform& t = probe.stamp.viewTransform;
    return static_cast<double>(t.destinationHeight) * probe.luma.height() / t.sourceHeight;
}

struct PatchGeometry {
    QVector<QPointF> probePixels; // cell centres in probe pixels
    double halfWidth{};           // cell half extent in probe pixels
    double halfHeight{};
    double sceneUnitsPerPixelX{};
    double sceneUnitsPerPixelY{};
};

PatchGeometry ProjectPatch(const ReferencePatch& patch, const ProbeFrame& probe)
{
    PatchGeometry g;
    const double w = probe.luma.width();
    const double h = probe.luma.height();
    const ViewTransform& t = probe.stamp.viewTransform;
    g.probePixels.reserve(patch.columns * patch.rows);
    const auto quad = patch.sceneQuad.valid ? SceneQuadToView(t, w, h, patch.sceneQuad) : TextQuad{};
    const auto point = [](const TextQuad& q, double u, double v) {
        return q.points[0] * ((1-u)*(1-v)) + q.points[1] * (u*(1-v)) +
               q.points[2] * (u*v) + q.points[3] * ((1-u)*v);
    };
    for (int r = 0; r < patch.rows; ++r) {
        for (int c = 0; c < patch.columns; ++c) {
            if(quad.valid) {
                g.probePixels.push_back(point(quad, (c+.5)/patch.columns, (r+.5)/patch.rows));
                continue;
            }
            const QPointF scene(
                patch.sceneRect.x() + (c + 0.5) / patch.columns * patch.sceneRect.width(),
                patch.sceneRect.y() + (r + 0.5) / patch.rows * patch.sceneRect.height());
            g.probePixels.push_back(SceneToViewPixel(t, w, h, scene));
        }
    }
    g.halfWidth = 0.5 * patch.sceneRect.width() / patch.columns * PixelsPerSceneX(probe);
    g.halfHeight = 0.5 * patch.sceneRect.height() / patch.rows * PixelsPerSceneY(probe);
    if(quad.valid) {
        const double cw=std::min(QLineF(quad.points[0],quad.points[1]).length(),
                                 QLineF(quad.points[3],quad.points[2]).length())/patch.columns;
        const double ch=std::min(QLineF(quad.points[0],quad.points[3]).length(),
                                 QLineF(quad.points[1],quad.points[2]).length())/patch.rows;
        g.halfWidth=g.halfHeight=.5*std::min(cw,ch);
    }
    g.sceneUnitsPerPixelX = 1.0 / PixelsPerSceneX(probe);
    g.sceneUnitsPerPixelY = 1.0 / PixelsPerSceneY(probe);
    return g;
}

struct Correlation {
    double score{-1.0};
    double visibleFraction{};
};

Correlation Correlate(const ReferencePatch& patch, const PatchGeometry& g, const ProbeFrame& probe,
                      double dx, double dy, int stride)
{
    Correlation out;
    const int n = patch.values.size();
    if (n == 0 || stride <= 0) {
        return out;
    }
    double sumA = 0.0, sumB = 0.0, sumAA = 0.0, sumBB = 0.0, sumAB = 0.0;
    int considered = 0;
    int visible = 0;
    for (int i = 0; i < n; i += stride) {
        ++considered;
        float v = 0.0f;
        const QPointF& p = g.probePixels[i];
        if (!BoxAverage(probe, p.x() + dx, p.y() + dy, g.halfWidth, g.halfHeight, v)) {
            continue;
        }
        ++visible;
        const double a = patch.values[i];
        sumA += a;
        sumB += v;
        sumAA += a * a;
        sumBB += static_cast<double>(v) * v;
        sumAB += a * v;
    }
    out.visibleFraction = considered ? static_cast<double>(visible) / considered : 0.0;
    if (visible < 8) {
        return out;
    }
    const double count = visible;
    const double covariance = sumAB - sumA * sumB / count;
    const double varA = sumAA - sumA * sumA / count;
    const double varB = sumBB - sumB * sumB / count;
    // A flat probe region cannot confirm printed text.
    if (varA <= 1e-9 || varB <= count * 9.0) {
        out.score = 0.0;
        return out;
    }
    out.score = covariance / std::sqrt(varA * varB);
    return out;
}

double Iou(const QRectF& a, const QRectF& b)
{
    const QRectF i = a.intersected(b);
    if (i.isEmpty()) {
        return 0.0;
    }
    const double inter = i.width() * i.height();
    const double uni = a.width() * a.height() + b.width() * b.height() - inter;
    return uni > 0.0 ? inter / uni : 0.0;
}

LineColors MeasureLineColors(const QImage& image, const QRect& bounds, const TextQuad* quad = nullptr)
{
    using namespace color_policy;
    LineColors colors;
    if (quad && (QuadArea(*quad) <= 0.0 || QuadWidth(*quad) < 1 || QuadHeight(*quad) < 1)) quad = nullptr;
    const double width = quad ? QuadWidth(*quad) : 0, height = quad ? QuadHeight(*quad) : 0;
    const QRect box = quad ? QRect(0, 0, int(std::ceil(width)), int(std::ceil(height)))
                           : bounds.intersected(image.rect());
    if (box.isEmpty()) return colors;
    // Body, corners and both exterior rings live in the detected word frame.
    // An axis-aligned perimeter can cross a tilted button into its dark panel.
    const QPointF origin = quad ? quad->points[0] : QPointF{};
    const QPointF u = quad ? (quad->points[1] - origin) / width : QPointF{};
    const QPointF v = quad ? (quad->points[3] - origin) / height : QPointF{};
    const QPointF warp = quad ? quad->points[2] - quad->points[1] - quad->points[3] + origin : QPointF{};
    const auto pixel = [&](int x, int y) -> const uchar* {
        if (quad) {
            const QPointF p = origin + u * x + v * y + warp * ((x / width) * (y / height));
            if (!(p.x() >= 0 && p.y() >= 0 && p.x() < image.width() && p.y() < image.height())) return nullptr;
            x = int(std::floor(p.x())); y = int(std::floor(p.y()));
        }
        return x >= 0 && y >= 0 && x < image.width() && y < image.height()
            ? image.constScanLine(y) + x * 4 : nullptr;
    };
    const int bodyStep = BodySampleStep(box.width(), box.height());
    long long lumaSum = 0;
    unsigned count = 0;
    for (int y = box.top(); y <= box.bottom(); y += bodyStep)
        for (int x = box.left(); x <= box.right(); x += bodyStep) {
            const auto* px = pixel(x, y);
            if (!px) continue;
            lumaSum += Luma(px);
            ++count;
        }
    if (!count) return colors;
    const int threshold = static_cast<int>(lumaSum / count);
    unsigned histogram[2][3][256]{}, lumaHistogram[2][256]{}, bodyCounts[2]{};
    for (int y = box.top(); y <= box.bottom(); y += bodyStep)
        for (int x = box.left(); x <= box.right(); x += bodyStep) {
            const uchar* px = pixel(x, y);
            if (!px) continue;
            const int value = Luma(px), side = value < threshold ? 0 : 1;
            ++bodyCounts[side]; ++lumaHistogram[side][value];
            for (int channel = 0; channel < 3; ++channel)
                ++histogram[side][channel][px[2 - channel]];
        }
    if (!bodyCounts[0] || !bodyCounts[1]) return colors;
    Rgb body[2];
    int endpoint[2];
    for (int side = 0; side < 2; ++side) {
        for (int channel = 0; channel < 3; ++channel)
            body[side].channel[channel] = Median(histogram[side][channel], bodyCounts[side]);
        endpoint[side] = Endpoint(lumaHistogram[side], bodyCounts[side], side);
    }
    unsigned cornerVotes[2]{};
    if (box.width() >= 3 && box.height() >= 3)
        for (int corner = 0; corner < 4; ++corner) {
            const int left = corner % 2 ? box.right() - 2 : box.left();
            const int top = corner / 2 ? box.bottom() - 2 : box.top();
            unsigned matches[2]{};
            for (int y = top; y < top + 3; ++y)
                for (int x = left; x < left + 3; ++x) {
                    const uchar* px = pixel(x, y);
                    if (!px) continue;
                    const int side = Luma(px) < threshold ? 0 : 1;
                    if (Compatible(px, body[side])) ++matches[side];
                }
            for (int side = 0; side < 2; ++side)
                if (matches[side] >= 5) ++cornerVotes[side];
        }
    // First consult the immediately adjacent 1px perimeter. Dense E/H-like
    // glyphs can touch all four in-box corners: those corners are ink, while
    // the touching exterior is still paper. A button's 1px padding is also
    // local paper, independently of the page beyond its narrow boundary.
    const QRect adjacent[4]{
        QRect(box.left(), box.top() - 1, box.width(), quad || box.top() > 0 ? 1 : 0),
        QRect(box.left(), box.bottom() + 1, box.width(), quad || box.bottom() + 1 < image.height() ? 1 : 0),
        QRect(box.left() - 1, box.top(), quad || box.left() > 0 ? 1 : 0, box.height()),
        QRect(box.right() + 1, box.top(), quad || box.right() + 1 < image.width() ? 1 : 0, box.height())};
    std::memset(histogram, 0, sizeof(histogram));
    unsigned sideCounts[4][2]{}, sideTotals[4]{}, ringCounts[2]{};
    const auto sampleSides = [&](const QRect (&sides)[4]) {
        for (int s = 0; s < 4; ++s)
            for (int y = sides[s].top(); y <= sides[s].bottom(); y += 2)
                for (int x = sides[s].left(); x <= sides[s].right(); x += 2) {
                    const uchar* px = pixel(x, y);
                    if (!px) continue;
                    const int side = Luma(px) < threshold ? 0 : 1;
                    ++sideTotals[s];
                    if (!Compatible(px, body[side])) continue;
                    ++sideCounts[s][side]; ++ringCounts[side];
                    for (int channel = 0; channel < 3; ++channel)
                        ++histogram[side][channel][px[2 - channel]];
                }
    };
    sampleSides(adjacent);
    int bg = AdjacentBackground(sideCounts, sideTotals);
    Rgb paper;
    if (bg >= 0) {
        for (int channel = 0; channel < 3; ++channel)
            paper.channel[channel] = Median(histogram[bg][channel], ringCounts[bg]);
    } else {
        // Each expanded exterior side has one vote, never an area-weighted
        // vote. Exclude expanded corners and require local RGB agreement.
        const int margin = std::clamp(box.height() / 6, 2, 12);
        const int x0 = quad ? box.left() - margin : std::max(0, box.left() - margin);
        const int y0 = quad ? box.top() - margin : std::max(0, box.top() - margin);
        const int x1 = quad ? box.right() + 1 + margin : std::min(image.width(), box.right() + 1 + margin);
        const int y1 = quad ? box.bottom() + 1 + margin : std::min(image.height(), box.bottom() + 1 + margin);
        const QRect sides[4]{
            QRect(box.left(), y0, box.width(), box.top() - y0),
            QRect(box.left(), box.bottom() + 1, box.width(),
                  y1 - box.bottom() - 1),
            QRect(x0, box.top(), box.left() - x0, box.height()),
            QRect(box.right() + 1, box.top(),
                  x1 - box.right() - 1, box.height())};
        std::memset(histogram, 0, sizeof(histogram));
        std::memset(sideCounts, 0, sizeof(sideCounts));
        std::memset(sideTotals, 0, sizeof(sideTotals));
        std::memset(ringCounts, 0, sizeof(ringCounts));
        sampleSides(sides);
        bool useRing = false;
        bg = Background(bodyCounts, sideCounts, sideTotals, cornerVotes, useRing);
        paper = body[bg];
        if (useRing && ringCounts[bg] >= 8)
            for (int channel = 0; channel < 3; ++channel)
                paper.channel[channel] = Median(histogram[bg][channel], ringCounts[bg]);
    }
    const int fg = 1 - bg;
    std::memset(histogram, 0, sizeof(histogram));
    unsigned inkCount = 0;
    for (int y = box.top(); y <= box.bottom(); y += bodyStep)
        for (int x = box.left(); x <= box.right(); x += bodyStep) {
            const uchar* px = pixel(x, y);
            if (!px) continue;
            const int value = Luma(px);
            if ((value < threshold ? 0 : 1) != fg ||
                (fg == 0 ? value > endpoint[fg] : value < endpoint[fg])) continue;
            ++inkCount;
            for (int channel = 0; channel < 3; ++channel)
                ++histogram[fg][channel][px[2 - channel]];
        }
    colors.foreground = QColor(Median(histogram[fg][0], inkCount),
                               Median(histogram[fg][1], inkCount),
                               Median(histogram[fg][2], inkCount));
    colors.background = QColor(paper.channel[0], paper.channel[1], paper.channel[2]);
    return colors;
}

LineColors StableLineColors(LineColors measured, const LineColors *previous = nullptr) {
    // A fixed 64-level brightness grid, not a per-frame fitted palette. Scaling
    // RGB together retains hue; the camera image itself is never posterized.
    const int value = std::max(
        {measured.background.red(), measured.background.green(), measured.background.blue()});
    if (value > 0) {
        const int snapped =
            static_cast<int>(std::lround(std::round(value * 63.0 / 255.0) * 255.0 / 63.0));
        measured.background = QColor(measured.background.red() * snapped / value,
                                     measured.background.green() * snapped / value,
                                     measured.background.blue() * snapped / value);
    }
    if (previous) {
        const auto difference = [](const QColor &a, const QColor &b) {
            return std::max({std::abs(a.red() - b.red()), std::abs(a.green() - b.green()),
                             std::abs(a.blue() - b.blue())});
        };
        const auto polarity = [](const LineColors &pair) {
            return qGray(pair.foreground.rgb()) < qGray(pair.background.rgb());
        };
        if (polarity(measured) == polarity(*previous) &&
            difference(measured.foreground, previous->foreground) <= 8 &&
            difference(measured.background, previous->background) <= 8)
            return *previous;
    }
    return measured;
}

QRectF RefineWordInkBounds(const QImage &image, const RecognizedWord &word,
                           const LineColors &colors) {
    const QRectF detected = word.boundsPx;
    const QRect box = (word.inkSearchPx.isEmpty() ? detected : word.inkSearchPx)
                          .toAlignedRect()
                          .intersected(image.rect());
    if (box.isEmpty())
        return detected;
    const auto luma = [](const QColor &color) {
        return (77 * color.red() + 150 * color.green() + 29 * color.blue()) / 256;
    };
    const int ink = luma(colors.foreground), paper = luma(colors.background);
    if (std::abs(ink - paper) < 24)
        return detected;
    const int threshold = (ink + paper) / 2;
    // Detector unclip and CTC spans include background padding. Fit to the
    // visible source ink, not that padded rectangle, after inference completes.
    // Bound work for unusually large boxes; all scanning stays on the worker.
    const int step = std::max(1, static_cast<int>(std::ceil(std::sqrt(
                                     static_cast<double>(box.width()) * box.height() / 16384.0))));
    // Hysteresis preserves connected antialiasing without promoting a blur
    // halo or an adjacent word to representative ink. A component needs a
    // midpoint-strength core inside the original detector. Detached marks may
    // anchor in the same bounded vertical allowance used by run selection.
    const int fringeThreshold = (threshold + paper) / 2;
    const int columns = (box.width() + step - 1) / step;
    const int rowCount = (box.height() + step - 1) / step;
    if (box.width() > 8192 || box.height() > 4096 || columns * rowCount > 32768)
        return detected;
    bool detachedMarks = word.text.contains(QLatin1Char('i'), Qt::CaseInsensitive) ||
                         word.text.contains(QLatin1Char('j'), Qt::CaseInsensitive);
    for (QChar c : word.text.normalized(QString::NormalizationForm_D))
        detachedMarks = detachedMarks || c.isMark() || QStringLiteral("!?:;").contains(c);
    const double markMargin = detachedMarks ? std::max(2.0, detected.height() * .22) : 0.0;
    QVector<quint8> mask(columns * rowCount, 0);
    for (int iv = 0; iv < rowCount; ++iv)
        for (int iu = 0; iu < columns; ++iu) {
            const int x = box.left() + iu * step, y = box.top() + iv * step;
            const int value = Luma(image.constScanLine(y) + x * 4);
            if (ink < paper ? value < fringeThreshold : value > fringeThreshold)
                mask[iv * columns + iu] = 1;
        }
    QVector<int> component;
    for (int seed = 0; seed < mask.size(); ++seed) {
        if (mask[seed] != 1) continue;
        component.clear(); component.push_back(seed); mask[seed] = 2;
        unsigned sides = 0;
        bool anchored = false, mark = false, detectorSupport = false;
        for (int next = 0; next < component.size(); ++next) {
            const int iu = component[next] % columns, iv = component[next] / columns;
            const int x = box.left() + iu * step, y = box.top() + iv * step;
            const int value = Luma(image.constScanLine(y) + x * 4);
            const bool core = ink < paper ? value < threshold : value > threshold;
            const bool withinX = x + .5 >= detected.left() && x + .5 < detected.right();
            const bool withinY = y + .5 >= detected.top() && y + .5 < detected.bottom();
            detectorSupport = detectorSupport || (withinX && withinY);
            anchored = anchored || (core && withinX && withinY);
            mark = mark || (core && withinX && detachedMarks &&
                y + .5 >= detected.top() - markMargin && y + .5 < detected.bottom() + markMargin);
            sides |= (!iu ? 1u : 0u) | (iu == columns - 1 ? 2u : 0u) |
                     (!iv ? 4u : 0u) | (iv == rowCount - 1 ? 8u : 0u);
            for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                const int u = iu + dx, v = iv + dy;
                if (u < 0 || v < 0 || u >= columns || v >= rowCount) continue;
                const int index = v * columns + u;
                if (mask[index] == 1) { mask[index] = 2; component.push_back(index); }
            }
        }
        const bool spanning = (sides & 3) == 3 || (sides & 12) == 12;
        // Do not silently discard an anchored glyph spanning the search box.
        // Unanchored rules/adjacent lines can be excluded independently.
        if (spanning && (anchored || mark) && detectorSupport) return detected;
        // A complete lighter glyph may occupy the AA range without reaching
        // the representative ink midpoint. Preserve the whole detector rather
        // than silently fit the remaining letters without that component.
        if (!spanning && !anchored && !mark && detectorSupport && component.size() >= 8)
            return detected;
        for (const int index : component)
            mask[index] = !spanning && (anchored || mark) ? 4 : 3;
    }

    QVector<QPoint> samples;
    QVector<int> rows(box.height(), 0);
    for (int y = box.top(); y <= box.bottom(); y += step) {
        for (int x = box.left(); x <= box.right(); x += step) {
            if (mask[((y - box.top()) / step) * columns + (x - box.left()) / step] != 4)
                continue;
            samples.push_back(QPoint(x, y));
            ++rows[y - box.top()];
        }
    }
    if (samples.size() < 8)
        return detected;
    struct InkRun {
        int top;
        int bottom;
        int mass;
    };
    QVector<InkRun> runs;
    for (int y = 0; y < rows.size(); ++y) {
        if (!rows[y])
            continue;
        if (runs.isEmpty() || y - runs.last().bottom > step * 2)
            runs.push_back({y, y, rows[y]});
        else {
            runs.last().bottom = y;
            runs.last().mass += rows[y];
        }
    }
    int main = 0;
    for (int i = 1; i < runs.size(); ++i)
        if (runs[i].mass > runs[main].mass)
            main = i;
    // Separated substantial bands may be a multi-part glyph; leave ambiguous
    // layouts intact instead of mistaking one stroke for the entire word.
    if (runs[main].mass < samples.size() * .55)
        return detected;
    int top = runs[main].top + box.top(), bottom = runs[main].bottom + box.top();
    if (detachedMarks)
        for (int i = 0; i < runs.size(); ++i) {
            if (i == main || runs[i].mass > runs[main].mass * .3)
                continue;
            const int a = runs[i].top + box.top(), b = runs[i].bottom + box.top();
            const int gap = std::max({top - b, a - bottom, 0});
            if (gap <= std::max(2.0, detected.height() * .22)) {
                top = std::min(top, a);
                bottom = std::max(bottom, b);
            }
        }
    int left = box.right() + 1, right = box.left() - 1;
    for (const QPoint &sample : samples)
        if (sample.y() >= top && sample.y() <= bottom) {
            left = std::min(left, sample.x());
            right = std::max(right, sample.x());
        }
    const QRectF refined(QPointF(left, top), QPointF(std::min(box.right() + 1, right + step),
                                                     std::min(box.bottom() + 1, bottom + step)));
    // Tiny/ambiguous isolated marks are not evidence for shrinking a word.
    if (refined.width() < detected.width() * 0.35 || refined.height() < detected.height() * 0.35)
        return detected;
    return refined;
}

QImage ToOwnedArgb(const std::uint8_t* bgra, int width, int height, int stride)
{
    if (!bgra || width <= 0 || height <= 0 || stride < width * 4) {
        return {};
    }
    QImage owned(width, height, QImage::Format_ARGB32);
    if (owned.isNull()) {
        return {};
    }
    for (int y = 0; y < height; ++y) {
        std::copy_n(bgra + static_cast<std::size_t>(y) * stride, static_cast<std::size_t>(width) * 4,
                    owned.scanLine(y));
    }
    return owned;
}

QByteArray SourcePixelDigest(const QImage& pixels)
{
    if (pixels.isNull()) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    // Allocation padding is not source content and cannot establish distinct
    // evidence for two otherwise identical images.
    for (int y = 0; y < pixels.height(); ++y)
        hash.addData(QByteArrayView(reinterpret_cast<const char*>(pixels.constScanLine(y)),
                                    static_cast<qsizetype>(pixels.width()) * 4));
    return hash.result();
}

} // namespace

namespace {
double PolygonArea(std::span<const QPointF> polygon)
{
    double twice = 0.0;
    for (std::size_t i = 0; i < polygon.size(); ++i) {
        const QPointF& a = polygon[i];
        const QPointF& b = polygon[(i + 1) % polygon.size()];
        twice += a.x() * b.y() - b.x() * a.y();
    }
    return std::abs(twice) * 0.5;
}
bool FinitePoints(const TextQuad& quad)
{
    return std::all_of(quad.points.begin(), quad.points.end(), [](const QPointF& point) {
        return std::isfinite(point.x()) && std::isfinite(point.y());
    });
}
} // namespace

namespace {
// A paused source does not move. Its *neighbour* may have scrolled or rotated: validate
// the same recognized word there, without moving the selected-frame glyph.
// GPU references/samples remain resident and only bounded verdicts return.
QVector<QVector<bool>> MatchImmutableWords(const CorroborationRequest& request,
                                          const RecognitionResult& neighbor,
                                          const std::atomic<bool>& cancelled, bool& failed)
{
    failed = false;
    const auto unavailable = [&]() -> QVector<QVector<bool>> { failed = true; return {}; };
    QVector<QVector<bool>> out;
    if (!request.selectedJobId || !request.selectedReference.IsValid() ||
        !request.selectedReference.stamp.SameScene(neighbor.stamp) ||
        request.selectedReference.stamp.frameSeq == neighbor.stamp.frameSeq ||
        !ImmutableNeighbourAllowed(request.selectedReference.stamp, neighbor.stamp) ||
        request.selectedLines.size() > 1024) return out;
    qsizetype wordCount = 0;
    for (const auto& line : request.selectedLines) wordCount += line.words.size();
    if (wordCount > 8192) return out;
    struct WordGeometry { QRectF rect; TextQuad quad, registrationQuad; };
    QHash<QString, QVector<WordGeometry>> recognized;
    for (qsizetype i = 0; i < neighbor.prepared.size(); ++i) {
        if (neighbor.stamp.temporallySmoothed &&
            (neighbor.currentInputMatches.size() != neighbor.prepared.size() ||
             !neighbor.currentInputMatches[i])) continue;
        for (const auto& word : neighbor.prepared[i].words)
            if (word.disposition == TokenDisposition::kCandidate && !IsHighRiskToken(word.text))
                recognized[word.text].push_back({word.sceneRect,word.sceneQuad,word.registrationSceneQuad});
    }
    for (const auto& line : request.selectedLines) out.push_back(QVector<bool>(line.words.size(), false));
    // Ink fits are display geometry, not a stable registration frame. Try the
    // existing fitted patch first, then at most one original recognition-frame
    // patch for each remaining word. Both require the same independent text,
    // source identities, 75% size ratio, .94 NCC, .95 visibility and local search.
    for (const bool recognitionFrame : {false, true}) {
        QVector<QRectF> rects;
        QVector<QPointF> offsets;
        QVector<TextQuad> sourceQuads,targetQuads;
        QVector<QPair<int, int>> destinations;
        for (int i = 0; i < request.selectedLines.size(); ++i) {
            const auto& line = request.selectedLines[i];
            for (int j = 0; j < line.words.size(); ++j) {
                if (cancelled.load()) return unavailable();
                const auto& word = line.words[j];
                if (out[i][j] || word.disposition != TokenDisposition::kCandidate || IsHighRiskToken(word.text) ||
                    (recognitionFrame && !word.registrationSceneQuad.valid)) continue;
                const auto evidence = recognized.constFind(word.text);
                if (evidence == recognized.constEnd()) continue;
                // The ordinary completed line proof already covers static words.
                if (i < neighbor.corroborationMatches.size() && neighbor.corroborationMatches[i] &&
                    std::any_of(evidence->begin(), evidence->end(), [&](const WordGeometry& r) {
                        return Iou(word.sceneRect, r.rect) >= .5;
                    })) continue;
                std::optional<QPointF> best;
                TextQuad sourceQuad,targetQuad;
                double nearest = std::numeric_limits<double>::max();
                for (const auto& target : *evidence) {
                    const auto delta = target.rect.center() - word.sceneRect.center();
                    if (recognitionFrame && !target.registrationQuad.valid) continue;
                    const auto from=recognitionFrame ? word.registrationSceneQuad :
                        (word.sceneQuad.valid ? word.sceneQuad : TextQuad::FromRect(word.sceneRect));
                    const auto to=recognitionFrame ? target.registrationQuad :
                        (target.quad.valid ? target.quad : TextQuad::FromRect(target.rect));
                    const auto fromPx=SceneQuadToView(request.selectedReference.stamp.viewTransform,
                        request.selectedReference.Width(),request.selectedReference.Height(),from);
                    const auto toPx=SceneQuadToView(neighbor.stamp.viewTransform,
                        neighbor.reference.Width(),neighbor.reference.Height(),to);
                    const bool oriented=recognitionFrame || QuadIsRotated(fromPx) || QuadIsRotated(toPx);
                    const double sourceWidth=oriented?QuadWidth(fromPx):word.sceneRect.width();
                    const double sourceHeight=oriented?QuadHeight(fromPx):word.sceneRect.height();
                    const double targetWidth=oriented?QuadWidth(toPx):target.rect.width();
                    const double targetHeight=oriented?QuadHeight(toPx):target.rect.height();
                    if (std::abs(delta.x()) > .25 || std::abs(delta.y()) > .25 ||
                        std::min(targetWidth,sourceWidth) < .75*std::max(targetWidth,sourceWidth) ||
                        std::min(targetHeight,sourceHeight) < .75*std::max(targetHeight,sourceHeight)) continue;
                    const double distance = delta.x() * delta.x() + delta.y() * delta.y();
                    if (distance < nearest) {
                        nearest=distance;best=delta;
                        sourceQuad=oriented?from:TextQuad{};targetQuad=oriented?to:TextQuad{};
                    }
                }
                if (!best) continue;
                rects.push_back(word.sceneRect);
                offsets.push_back(*best);
                sourceQuads.push_back(sourceQuad);targetQuads.push_back(targetQuad);
                destinations.push_back({i, j});
            }
        }
        // Stronger than ordinary line tracking, with only two probe pixels of
        // local OCR-box refinement around the explicitly recognized destination.
        constexpr MatchTuning tuning{.94, .95, 2};
        for (qsizetype first = 0; first < rects.size(); first += 1024) {
            if (cancelled.load()) return unavailable();
            const int count=std::min<qsizetype>(1024,rects.size()-first);
            QVector<ReferencePatch> patches(count);
            QVector<QRectF> plain;QVector<TextQuad> shapes;
            QVector<int> plainIndices,shapeIndices;
            for(int i=0;i<count;++i) {
                if(sourceQuads[first+i].valid) {shapes.push_back(sourceQuads[first+i]);shapeIndices.push_back(i);}
                else {plain.push_back(rects[first+i]);plainIndices.push_back(i);}
            }
            QVector<ReferencePatch> plainPatches,shapePatches;
            if(request.selectedReference.resident) {
                if(!plain.isEmpty()) plainPatches=request.selectedReference.resident->References(request.selectedReference.stamp,plain);
                if(!shapes.isEmpty()) shapePatches=request.selectedReference.resident->QuadReferences(request.selectedReference.stamp,shapes);
            } else {
                for(const auto& rect:plain) plainPatches.push_back(BuildReferencePatch(request.selectedReference,rect));
                for(const auto& quad:shapes) shapePatches.push_back(BuildQuadReferencePatch(request.selectedReference,quad));
            }
            if(plainPatches.size()!=plain.size() || shapePatches.size()!=shapes.size()) return unavailable();
            for(int i=0;i<plainIndices.size();++i) {
                const int destination=plainIndices[i];patches[destination]=plainPatches[i];
                patches[destination].sceneRect.translate(offsets[first+destination]);
            }
            for(int i=0;i<shapeIndices.size();++i) {
                const int destination=shapeIndices[i];patches[destination]=shapePatches[i];
                const auto target=PlanQuadReference(neighbor.stamp,neighbor.reference.Width(),
                    neighbor.reference.Height(),targetQuads[first+destination]);
                patches[destination].sceneQuad=target.sceneQuad;patches[destination].sceneRect=target.sceneRect;
                patches[destination].valid &= target.sceneQuad.valid;
            }
            QVector<PatchMatch> matches;
            if (neighbor.reference.resident)
                matches = neighbor.reference.resident->Matches(neighbor.stamp, patches, tuning, {}, &cancelled);
            else for (const auto& patch : patches) {
                if (cancelled.load()) return unavailable();
                matches.push_back(MatchPatch(patch, neighbor.reference, tuning));
            }
            if (matches.size() != patches.size()) return unavailable();
            for (int i = 0; i < matches.size(); ++i) {
                const auto [line, word] = destinations[first + i];
                out[line][word] = matches[i].matched;
            }
        }
    }
    return out;
}
} // namespace

} // namespace okuflow::uct
