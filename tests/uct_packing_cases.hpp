#pragma once

#include "../src/common/uct_recognition_plan.hpp"
#if OKUFLOW_ENABLE_CUDA
#include "../src/common/uct_inference_graph.hpp"
#endif

namespace uct_packing_test {

inline void Planner()
{
    using namespace okuflow::uct::packing;
    std::array<int, kMaxSlots + 1> widths{};
    widths.fill(57);
    QVERIFY(UniformWidths({widths.data(), 48}));
    QVERIFY(!UniformWidths({widths.data(), 31}));
    widths[3] = 0;
    QVERIFY(!UniformWidths({widths.data(), 48}));
    for (int i=0; i<48; ++i) widths[i] = i%2 ? 40 : 100;
    QVERIFY(!UniformWidths({widths.data(), 48}));
    QVERIFY(!Mixed(4,80)); QVERIFY(Mixed(5,80));
    widths.fill(57);
    QVERIFY(PackRows({widths.data(), 15}).empty());
    QVERIFY(PackRows(widths).empty());
    for (const int invalid : {-1, 0, 193, INT_MAX}) {
        widths[7] = invalid;
        QVERIFY(PackRows({widths.data(), kMaxSlots}).empty());
    }
    for (const int count : {16, 17, 63, 64, 127, kMaxSlots}) {
        for (int i = 0; i < count; ++i) widths[i] = 49 + (i * 17) % 144;
        const auto plan = PackRows({widths.data(), std::size_t(count)});
        QVERIFY(!plan.empty());
        int next = 0, rows = 0;
        for (const auto& layout : plan) {
            QVERIFY(Valid(layout, count));
            QCOMPARE(layout.first, next);
            for (int i = 0; i < layout.count; ++i) {
                const auto& slot = layout.crops[i];
                QCOMPARE(slot.width, widths[next++]);
                QCOMPARE(slot.column % kStride, 0);
                if (layout.begin[slot.row] == i) QCOMPARE(slot.column, 0);
                else QVERIFY(slot.column >= layout.crops[i-1].column + layout.crops[i-1].width + kStride);
            }
            rows += layout.rows;
        }
        QCOMPARE(next, count);
        QVERIFY(rows < count);
    }
    widths.fill(64);
    auto valid = PackRows({widths.data(), kMaxSlots}).front();
    QVERIFY(!Valid(valid, valid.count - 1));
    QVERIFY(!Valid(valid, INT_MIN));
    auto bad = valid; bad.begin[1] = bad.begin[0]; QVERIFY(!Valid(bad, kMaxSlots));
    bad = valid; bad.begin[1] = INT_MAX; QVERIFY(!Valid(bad, kMaxSlots));
    bad = valid; bad.rows = kRows + 1; QVERIFY(!Valid(bad, kMaxSlots));
    bad = valid; bad.crops[1].row = 1; QVERIFY(!Valid(bad, kMaxSlots));
    bad = valid; bad.crops[1].width = INT_MAX; QVERIFY(!Valid(bad, kMaxSlots));
    for (const int column : {-8, 48, 64, 73, 1024, INT_MAX}) {
        bad = valid; bad.crops[1].column = column; QVERIFY(!Valid(bad, kMaxSlots));
    }
    namespace plan = okuflow::uct::recognition;
    const auto work=plan::Groups(35,8,nullptr);
    QCOMPARE(work.size(),5u);
    QCOMPARE(work.back().first,32); QCOMPARE(work.back().count,3);
    std::array<unsigned char,35> weak{};
    weak[8]=weak[14]=weak[24]=1;
    const auto replays=plan::Retries(weak,8);
    QCOMPARE(replays.size(),2u);
    QCOMPARE(replays[0].first,8); QCOMPARE(replays[1].first,24);
    QCOMPARE(replays[0].count,7); QCOMPARE(replays[1].count,1);
    for (const auto& group : replays) {
        QCOMPARE(group.width,1024);
        QVERIFY(!group.layout);
    }
    weak.fill(0);
    QVERIFY(plan::Retries(weak,8).empty());
    weak[34]=1; // last item of a partial group
    const auto last=plan::Retries(weak,8);
    QCOMPARE(last.size(),1u); QCOMPARE(last.front().first,34); QCOMPARE(last.front().count,1);
    weak.fill(1);
    const auto replayAll=plan::Retries(weak,8);
    QCOMPARE(replayAll.size(),work.size());
    for (int i=0; i<int(work.size()); ++i) {
        QCOMPARE(replayAll[i].first,work[i].first);
        QCOMPARE(replayAll[i].count,work[i].count);
    }
    std::array<PaddleToken,2> tokens{{{1,0,1,.999f},{2,4,4,.999f}}};
    QVERIFY(!NeedsRetry(tokens.data(), 2, 96));
    QVERIFY(NeedsRetry(tokens.data(), 0, 64));
    QVERIFY(NeedsRetry(tokens.data(), -1, 64));
    QVERIFY(NeedsRetry(tokens.data(), 1, 144));
    tokens[1].confidence = .6f;
    QVERIFY(NeedsRetry(tokens.data(), 2, 96));
    tokens[1].confidence = std::numeric_limits<float>::quiet_NaN();
    QVERIFY(NeedsRetry(tokens.data(), 2, 96));
}

inline void LabelPolicy()
{
    using namespace okuflow::uct::packing;
    using namespace okuflow::uct::recognition;
    std::array<int, kMaxSlots> widths, hints;
    widths.fill(62);
    hints.fill(2);
    const auto work = Groups(kMaxSlots, kRows, nullptr);
    LabelScene scene(true);
    QVERIFY(scene.Enabled() && !scene.Digits());
    const auto observe = [&](LabelRegion& region, int good) {
        for (int i = 0; i < kMaxSlots; ++i) region.Record(i, i < good ? 2 : 0);
        region.Plan(scene.Digits(), true);
    };
    {
        LabelRegion region(widths, hints);
        QVERIFY(region.CanProbe());
        observe(region, kMaxSlots);
        QCOMPARE(region.ConfirmedDigits(), 2);
        QVERIFY(region.Packed());
        const auto packed = region.Remaining(work);
        QCOMPARE(packed.front().first, kRows);
        QCOMPARE(packed.back().first + packed.back().count, kMaxSlots);
        QVERIFY(region.PackedRows() < region.PackedCrops());
        QVERIFY(region.Replays().empty());
        scene.Complete(region.ConfirmedDigits());
        QCOMPARE(scene.Digits(), 2);
    }
    {
        // A single missing mark, including one confident CTC miss, only
        // replays that crop in isolation. The probe cannot be repeated.
        hints[20] = 0;
        LabelRegion region(widths, hints);
        observe(region, kMaxSlots - 1);
        const auto retry = region.Replays();
        QCOMPARE(retry.size(), 2u);
        QCOMPARE(retry.front().first, 20); QCOMPARE(retry.front().count, 1);
        QCOMPARE(retry.back().first, 127); QCOMPARE(retry.back().count, 1);
        QCOMPARE(region.ConfirmedDigits(), 2);
        hints[20] = 2;
    }
    {
        LabelRegion mixed(widths, hints);
        observe(mixed, 121); // seven failures exceed five percent of the prefix
        QCOMPARE(mixed.ConfirmedDigits(), 0);
        QCOMPARE(mixed.Replays().size(), work.size() - 1);
        LabelScene revoked = scene;
        revoked.Complete(0);
        QVERIFY(!revoked.Enabled());
    }
    {
        LabelRegion suspect(widths, hints);
        observe(suspect, 7);
        QVERIFY(!suspect.Packed() && !suspect.ConfirmedDigits());
        QCOMPARE(suspect.Remaining(work).size(), work.size() - 1);
    }
    {
        // Enough uncertain separators to make speculation unattractive.
        // Independent recognition can still confirm a real table.
        std::fill_n(hints.begin()+15, 7, 0);
        LabelRegion separators(widths, hints);
        observe(separators, kMaxSlots);
        QVERIFY(!separators.Packed());
        QCOMPARE(separators.ConfirmedDigits(), 2);
        hints.fill(-2);
        LabelRegion marginal(widths, hints);
        observe(marginal, kMaxSlots);
        QVERIFY(!marginal.Packed());
        QCOMPARE(marginal.ConfirmedDigits(), 2);
        LabelRegion letters(widths, hints);
        observe(letters, 100);
        QVERIFY(!letters.Packed() && !letters.ConfirmedDigits());
        hints.fill(0);
        LabelRegion dots(widths, hints);
        observe(dots, kMaxSlots);
        QVERIFY(!dots.Packed() && !dots.ConfirmedDigits());
    }
    scene.Complete(3);
    QVERIFY(!scene.Enabled());
    LabelScene disabled(false);
    QVERIFY(!disabled.Enabled());

    // Short independent reads may still recover rows on a mixed table.
    OverflowBudget overflow(true);
    QVERIFY(overflow.Available(0, false));
    QVERIFY(!overflow.Available(0, true));
    QVERIFY(overflow.Available(1, true));
    overflow.Consume();
    QVERIFY(overflow.Available(5, true));
    overflow.Consume();
    QVERIFY(!overflow.Available(6, true));
    QVERIFY_EXCEPTION_THROWN(overflow.Consume(), std::runtime_error);
    QVERIFY(!OverflowBudget(false).Available(1, true));
    widths.back() = 0; // seam or ribbon
    LabelRegion seam(widths, hints);
    QVERIFY(!seam.CanProbe());
    const auto dense = Groups(192, kRows, nullptr);
    const auto regular = RegularGroups(dense, 64);
    QCOMPARE(regular.size(), 16u);
    QCOMPARE(regular.back().first + regular.back().count, kMaxSlots);
    QCOMPARE(RegularGroups(dense, 0).size(), dense.size());
    QVERIFY_EXCEPTION_THROWN(RegularGroups(dense, 63), std::runtime_error);
    widths.fill(30);
    std::fill_n(widths.begin(), kMaxSlots / 2, 125);
    LabelRegion uneven(widths, hints);
    QVERIFY(!uneven.CanProbe());
    QCOMPARE(RegularGroups(dense, 64).size(), work.size());
}

#if OKUFLOW_ENABLE_CUDA
inline void Kernels()
{
    using namespace okuflow::uct::packing;
    int devices{};
    if (cudaGetDeviceCount(&devices) != cudaSuccess || !devices) QSKIP("No CUDA device.");
    // Deliberately leave the first detector crop out of this call.
    Layout layout{};
    layout.first = 1; layout.count = 3; layout.rows = 2;
    layout.begin[1] = 2; layout.begin[2] = 3;
    layout.crops[0] = {0, 0, 37};
    layout.crops[1] = {0, 104, 65};
    layout.crops[2] = {1, 0, 81};
    constexpr int classes = 9, pixelsPerRow = 3 * 48 * kCanvas;
    constexpr int steps = 2 * kSteps;
    std::array<gpu::Quad, 4> quads{};
    for (int i = 0; i < 4; ++i) {
        const float x = 5.f + i * 10.f;
        quads[i] = {{x,2,x+42,4,x+40,27,x-1,25},.99f,i ? layout.crops[i-1].width : 32,0};
    }
    std::array<int,kMaxSlots> widths{};
    std::array<int,4> counts{};
    std::array<gpu::Token, steps> tokens{};
    std::vector<float> probabilities(steps * classes), actual(2 * pixelsPerRow), single(pixelsPerRow);
    QImage source(101,34,QImage::Format_ARGB32);
    for (int y = 0; y < source.height(); ++y)
        for (int x = 0; x < source.width(); ++x)
            source.setPixel(x, y, qRgb(x * 2, y * 7, (x * 7 + y) % 256));
    int count = int(quads.size());
    GpuBuffer<gpu::Quad> boxes(quads.size()), windows(9 * quads.size());
    GpuBuffer<unsigned char> pixels(source.sizeInBytes());
    GpuBuffer<int> deviceCount(1), deviceWidths(widths.size()), ids(steps), n(counts.size());
    GpuBuffer<float> packed(actual.size()), scalar(single.size()), logits(probabilities.size()), scores(steps);
    GpuBuffer<gpu::Token> deviceTokens(steps);
    FixtureStream stream;
    const auto s = stream.value;
    QCOMPARE(cudaMemcpyAsync(pixels.data,source.constBits(),source.sizeInBytes(),cudaMemcpyHostToDevice,s),cudaSuccess);
    QCOMPARE(cudaMemcpyAsync(boxes.data,quads.data(),sizeof(quads),cudaMemcpyHostToDevice,s),cudaSuccess);
    QCOMPARE(cudaMemcpyAsync(deviceCount.data,&count,sizeof(count),cudaMemcpyHostToDevice,s),cudaSuccess);
    gpu::RecognitionWindows(boxes.data,deviceCount.data,windows.data,s,deviceWidths.data);
    QCOMPARE(cudaMemcpyAsync(widths.data(),deviceWidths.data,sizeof(widths),cudaMemcpyDeviceToHost,s),cudaSuccess);
    gpu::RectifyPacked(pixels.data,source.bytesPerLine(),source.width(),source.height(),windows.data,layout,packed.data,s);
    QCOMPARE(cudaMemcpyAsync(actual.data(),packed.data,actual.size()*sizeof(float),cudaMemcpyDeviceToHost,s),cudaSuccess);
    QCOMPARE(cudaStreamSynchronize(s),cudaSuccess);
    for (int i = 0; i < kMaxSlots; ++i)
        QCOMPARE(widths[i],i < count ? quads[i].validWidth : 0);
    for (int i = 0; i < layout.count; ++i) {
        const auto& slot = layout.crops[i];
        gpu::Rectify(pixels.data,source.bytesPerLine(),source.width(),source.height(),windows.data,
                     layout.first+i,scalar.data,kCanvas,s);
        QCOMPARE(cudaMemcpyAsync(single.data(),scalar.data,single.size()*sizeof(float),cudaMemcpyDeviceToHost,s),cudaSuccess);
        QCOMPARE(cudaStreamSynchronize(s),cudaSuccess);
        // Compare every useful channel and then every separator and tail.
        for (int y = 0; y < 3 * 48; ++y) {
            const auto start = actual.begin() + slot.row*pixelsPerRow + y*kCanvas + slot.column;
            QVERIFY(std::equal(start,start+slot.width,single.begin()+y*kCanvas));
            const int end = i+1 == layout.begin[slot.row+1] ? kCanvas : layout.crops[i+1].column;
            QVERIFY(std::all_of(start+slot.width,start+(end-slot.column),[](float v){return v==0;}));
        }
    }

    // CTC blank/repeat state and token positions must reset at every crop.
    for (int trial = 0; trial < 4; ++trial) {
        std::fill(probabilities.begin(), probabilities.end(), 0.f);
        const auto put = [&](int t,int id) { probabilities[t*classes+id]=.97f; };
        for (int i = 0; i < layout.count; ++i) {
            const auto& slot = layout.crops[i];
            const int start = slot.row*kSteps + slot.column/kStride;
            put(start,2); put(start+1,2); put(start+(slot.width-1)/kStride,2);
        }
        if (trial == 1) put(8,3); // in the separator, reject both neighbours
        if (trial == 2) probabilities[(kSteps-1)*classes+1]=std::numeric_limits<float>::quiet_NaN();
        if (trial == 3) put(steps-1,3); // suffix after the final crop
        QCOMPARE(cudaMemcpyAsync(logits.data,probabilities.data(),probabilities.size()*sizeof(float),cudaMemcpyHostToDevice,s),cudaSuccess);
        QCOMPARE(cudaMemsetAsync(n.data,0xff,sizeof(counts),s),cudaSuccess);
        gpu::DecodePacked(logits.data,classes,layout,ids.data,scores.data,deviceTokens.data,n.data,s);
        QCOMPARE(cudaMemcpyAsync(counts.data(),n.data,sizeof(counts),cudaMemcpyDeviceToHost,s),cudaSuccess);
        QCOMPARE(cudaMemcpyAsync(tokens.data(),deviceTokens.data,sizeof(tokens),cudaMemcpyDeviceToHost,s),cudaSuccess);
        QCOMPARE(cudaStreamSynchronize(s),cudaSuccess);
        QCOMPARE(counts[3], -1);
        for (int i = 0; i < layout.count; ++i) {
            const auto& slot = layout.crops[i];
            const bool refused = slot.row == 0 ? trial == 1 || trial == 2 : trial == 3;
            QCOMPARE(counts[i], refused ? -1 : 2);
            if (refused) continue;
            const auto* out = tokens.data() + slot.row*kSteps + slot.column/kStride;
            QCOMPARE(out[0].id,2); QCOMPARE(out[0].first,0); QCOMPARE(out[0].last,1);
            QCOMPARE(out[1].id,2); QCOMPARE(out[1].first,(slot.width-1)/kStride);
            QCOMPARE(out[1].last,out[1].first); QCOMPARE(out[1].confidence,.97f);
        }
    }
    layout.crops[1].column = 32;
    QVERIFY_EXCEPTION_THROWN(gpu::RectifyPacked(pixels.data,source.bytesPerLine(),source.width(),
        source.height(),windows.data,layout,packed.data,s), std::invalid_argument);
    QVERIFY_EXCEPTION_THROWN(gpu::DecodePacked(logits.data,classes,layout,ids.data,
        scores.data,deviceTokens.data,n.data,s), std::invalid_argument);
}

inline void DetectorConnectivity()
{
    // Test component identity at *every* coordinate, including one-pixel
    // diagonals, criss-crossing runs, partial warps and odd row boundaries.
    FixtureStream stream;
    for (const int w : {7, 31, 32, 33, 63, 65, 143, 257, 957}) {
        constexpr int h = 47;
        const int n = w * h;
        GpuBuffer<float> pixels(n);
        GpuBuffer<int> labels(n), count(1), offsets((n + 255) / 256);
        GpuBuffer<gpu::Component> components(n);
        GpuBuffer<gpu::Quad> boxes{int(gpu::DetectionLimit::Standard)};
        std::vector<float> map(n);
        std::vector<int> actual(n), expected(n), frontier;
        unsigned seed = w;
        for (int pattern = 0; pattern < 5; ++pattern) {
            for (int i = 0; i < n; ++i) {
                const int x = i % w, y = i / w;
                seed = seed * 1664525u + 1013904223u;
                const bool on = pattern == 0 ? (y % 3 == 0 || (y % 3 == 1 && x % 9 == 0)) :
                                pattern == 1 ? ((x + y) % 25 < 2 || (x - y) % 21 == 0) :
                                (seed >> 24) < unsigned(24 + (pattern - 2) * 55);
                map[i] = on ? .9f : .2f;
                if (i % 173 == 0) map[i] = std::numeric_limits<float>::infinity();
            }
            std::fill(expected.begin(), expected.end(), -1);
            const auto ink = [&](int i) { return std::isfinite(map[i]) && map[i] > .2f; };
            for (int i = 0; i < n; ++i) {
                if (!ink(i) || expected[i] >= 0) continue;
                frontier.clear();
                frontier.push_back(i);
                expected[i] = i;
                for (std::size_t j = 0; j < frontier.size(); ++j) {
                    const int x = frontier[j] % w, y = frontier[j] / w;
                    for (int row = std::max(y - 1, 0); row <= std::min(y + 1, h - 1); ++row)
                        for (int col = std::max(x - 1, 0); col <= std::min(x + 1, w - 1); ++col) {
                            const int p = row * w + col;
                            if (!ink(p) || expected[p] >= 0) continue;
                            expected[p] = i;
                            frontier.push_back(p);
                        }
                }
            }
            const auto s = stream.value;
            QCOMPARE(cudaMemcpyAsync(pixels.data, map.data(), n * sizeof(float), cudaMemcpyHostToDevice, s), cudaSuccess);
            gpu::Detect(pixels.data, w, h, w, h, labels.data, components.data, boxes.data, count.data, s, offsets.data);
            QCOMPARE(cudaGetLastError(), cudaSuccess);
            QCOMPARE(cudaMemcpyAsync(actual.data(), labels.data, n * sizeof(int), cudaMemcpyDeviceToHost, s), cudaSuccess);
            QCOMPARE(cudaStreamSynchronize(s), cudaSuccess);
            QVERIFY2(expected == actual, qPrintable(QString("Component mismatch at width %1, pattern %2").arg(w).arg(pattern)));
        }
    }
}

inline void LabelMetadata()
{
    using namespace okuflow::uct::packing;
    constexpr int dense = int(gpu::DetectionLimit::Dense);
    constexpr int width = 32, height = 32;
    FixtureStream stream;
    GpuBuffer<gpu::Quad> boxes(dense), windows(recognizer_width::kMaximumCrops);
    GpuBuffer<int> totals(2), deviceHints(kMaxSlots);
    GpuBuffer<QRgb> pixels(width * height);
    const auto s = stream.value;
    std::array<gpu::Quad, dense> quads;
    std::array<int, 2> counts{};
    std::array<int, kMaxSlots> hints{};
    std::array<QRgb, width * height> source;
    const auto read = [&](int n) {
        counts = {n, -1};
        QCOMPARE(cudaMemcpyAsync(pixels.data, source.data(), sizeof(source), cudaMemcpyHostToDevice, s), cudaSuccess);
        QCOMPARE(cudaMemcpyAsync(boxes.data, quads.data(), sizeof(quads), cudaMemcpyHostToDevice, s), cudaSuccess);
        QCOMPARE(cudaMemcpyAsync(totals.data, counts.data(), sizeof(counts), cudaMemcpyHostToDevice, s), cudaSuccess);
        gpu::RecognitionWindows(boxes.data, totals.data, windows.data, s, nullptr,
                                gpu::DetectionLimit::Dense, totals.data + 1);
        gpu::LabelHints(pixels.data, width * sizeof(QRgb), width, height, windows.data,
                        totals.data, deviceHints.data, s);
        QCOMPARE(cudaGetLastError(), cudaSuccess);
        QCOMPARE(cudaMemcpyAsync(counts.data(), totals.data, sizeof(counts), cudaMemcpyDeviceToHost, s), cudaSuccess);
        QCOMPARE(cudaMemcpyAsync(hints.data(), deviceHints.data, sizeof(hints), cudaMemcpyDeviceToHost, s), cudaSuccess);
        QCOMPARE(cudaStreamSynchronize(s), cudaSuccess);
    };
    const gpu::Quad q{{0,0,32,0,32,32,0,32},.99f,48,0};
    quads.fill(q);
    source.fill(qRgb(255,255,255));
    for (int y = 10; y < 22; ++y)
        for (int x : {6,7,23,24}) source[y * width + x] = qRgb(0,0,0);
    read(dense + 100);
    QCOMPARE(counts[0], dense);
    QCOMPARE(counts[1], dense - kMaxSlots);
    QCOMPARE(hints.front(), -2); // close to the minimum ink height
    for (int x : {6,7,23,24}) source[8 * width + x] = qRgb(0,0,0);
    read(kMaxSlots + 2);
    QCOMPARE(counts[0], kMaxSlots + 2);
    QCOMPARE(counts[1], 2);
    QCOMPARE(hints.back(), 2);
    source[21 * width + 15] = qRgb(0,0,0); // detached decimal point
    read(dense);
    QCOMPARE(hints.front(), 0);
    source[21 * width + 15] = qRgb(255,255,255);
    // Count and compact only simple overflow descriptors. Neither a
    // currency symbol nor one wide outlier should hide the rest of a row.
    quads[kMaxSlots].ribbon.unsupported = true;
    quads[kMaxSlots + 1].validWidth = 161;
    quads[kMaxSlots + 2].validWidth = 160;
    quads[kMaxSlots + 3].internalEdges = 1;
    quads.back().ribbon.valid = true;
    read(dense);
    QCOMPARE(counts[0], dense - 4);
    QCOMPARE(counts[1], dense - kMaxSlots - 4);
    gpu::Quad first{};
    QCOMPARE(cudaMemcpyAsync(&first, windows.data + kMaxSlots, sizeof(first), cudaMemcpyDeviceToHost, s), cudaSuccess);
    QCOMPARE(cudaStreamSynchronize(s), cudaSuccess);
    QCOMPARE(first.validWidth, 160);
    quads.fill(q);
    for (int i=0; i<kMaxSlots/2; ++i) quads[i].validWidth = 120;
    read(dense);
    QCOMPARE(counts[0], kMaxSlots);
    QCOMPARE(counts[1], 0); // a mixed page of short words is not a table
    quads.fill(q);
    for (int i=0; i<kRows; ++i) quads[i].validWidth = 200;
    read(dense);
    QCOMPARE(counts[0], dense);
    quads[kRows].validWidth = 200;
    read(dense);
    QCOMPARE(counts[0], kMaxSlots);
    QCOMPARE(counts[1], 0);
    quads.fill(q);
    quads[0] = {{0,0,630,0,630,10,0,10},.99f,3024,0};
    read(dense);
    QVERIFY(counts[0] > kMaxSlots);
    QCOMPARE(counts[1], 0); // seam windows are original work, never an extension
    QCOMPARE(hints[0], 0);
    quads[0] = q;
    quads[1].xy[2] = std::numeric_limits<float>::quiet_NaN();
    read(kMinimumLabels);
    QCOMPARE(hints[0], 2);
    QCOMPARE(hints[1], 0);
    QCOMPARE(hints[kMinimumLabels], 0);
    read(kMinimumLabels - 1);
    QVERIFY(std::all_of(hints.begin(), hints.end(), [](int n) { return !n; }));
}

inline void InferenceReplay()
{
    using Graph = okuflow::uct::detail::InferenceGraph;
    FixtureStream stream;
    GpuBuffer<int> in(1), out(1);
    const auto s = stream.value;
    std::atomic<bool> rejected{false};
    Graph graph(rejected);
    std::size_t free{}, total{};
    QCOMPARE(cudaMemGetInfo(&free, &total), cudaSuccess);
    if (free < 600ull * 1024 * 1024) QSKIP("Insufficient headroom for a capture test.");
    int calls = 0;
    const auto copy = [&]() noexcept {
        ++calls;
        return cudaMemcpyAsync(out.data, in.data, sizeof(int), cudaMemcpyDeviceToDevice, s) == cudaSuccess;
    };
    const auto visit = [&](int x, Graph::Action expected) {
        int y = -1;
        QCOMPARE(cudaMemcpyAsync(in.data, &x, sizeof(x), cudaMemcpyHostToDevice, s), cudaSuccess);
        const auto action = graph.Run(s, true, copy);
        QCOMPARE(cudaMemcpyAsync(&y, out.data, sizeof(y), cudaMemcpyDeviceToHost, s), cudaSuccess);
        QCOMPARE(cudaStreamSynchronize(s), cudaSuccess);
        QCOMPARE(action, expected);
        QCOMPARE(y, x);
    };
    visit(17, Graph::Action::Enqueue);
    visit(28, Graph::Action::Capture);
    visit(39, Graph::Action::Replay);
    QCOMPARE(calls, 2);
    graph.Reset();
    visit(40, Graph::Action::Enqueue);
    QCOMPARE(calls, 3);
    // Even a rejected enqueue must leave capture mode before reporting the
    // fault. Never issue a second enqueue on an uncertain stream.
    QVERIFY_EXCEPTION_THROWN(graph.Run(s, true, [&]() noexcept { ++calls; return false; }),
                             okuflow::uct::detail::TensorRtApiFailure);
    QCOMPARE(calls, 4);
    cudaStreamCaptureStatus status{};
    QCOMPARE(cudaStreamIsCapturing(s, &status), cudaSuccess);
    QCOMPARE(status, cudaStreamCaptureStatusNone);
    QVERIFY(rejected.load());
    Graph rebuilt(rejected);
    QCOMPARE(rebuilt.Run(s, true, copy), Graph::Action::Enqueue);
    QCOMPARE(rebuilt.Run(s, true, copy), Graph::Action::Enqueue);
    QCOMPARE(cudaStreamSynchronize(s), cudaSuccess);
    QVERIFY(!rebuilt.Ready());
}
#endif

} // namespace uct_packing_test
