#include "okuflow/cuda/uct_kernels.hpp"
#include "../common/uct_recognizer_width.hpp"
#include <cmath>
#include <limits>
#include <stdexcept>
#include <cuda_runtime.h>

namespace okuflow::uct::gpu
{
namespace
{
__device__ float sample(const unsigned char *pixels, std::size_t pitch, int w, int h, float x,
                        float y, int ch)
{
    x = fminf(fmaxf(x, 0), w - 1.f);
    y = fminf(fmaxf(y, 0), h - 1.f);
    const int ix = static_cast<int>(x), iy = static_cast<int>(y), jx = min(ix + 1, w - 1),
              jy = min(iy + 1, h - 1);
    const float a = pixels[iy * pitch + ix * 4 + ch] * (1 - (x - ix)) +
                    pixels[iy * pitch + jx * 4 + ch] * (x - ix);
    const float b = pixels[jy * pitch + ix * 4 + ch] * (1 - (x - ix)) +
                    pixels[jy * pitch + jx * 4 + ch] * (x - ix);
    return a * (1 - (y - iy)) + b * (y - iy);
}
__global__ void normalize(const unsigned char *pixels, std::size_t pitch, int w, int h, float *out,
                          int ow, int oh)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= ow * oh)
        return;
    const float x = (i % ow + .5f) * w / ow - .5f, y = (i / ow + .5f) * h / oh - .5f;
    const float means[3]{.485f, .456f, .406f}, dev[3]{.229f, .224f, .225f};
    for (int c = 0; c < 3; ++c)
        out[c * ow * oh + i] = (sample(pixels, pitch, w, h, x, y, c) / 255 - means[c]) / dev[c];
}
__global__ void probe(const unsigned char *pixels, std::size_t pitch, int w, int h,
                      unsigned char *out, int d)
{
    const int ow = w / d, oh = h / d, i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= ow * oh)
        return;
    const int step = max(1, d / 2), per = (d + step - 1) / step, area = per * per;
    for (int ch = 0; ch < 4; ++ch)
    {
        int sum = 0;
        for (int y = 0; y < d; y += step)
            for (int x = 0; x < d; x += step)
                sum += pixels[((i / ow) * d + y) * pitch + ((i % ow) * d + x) * 4 + ch];
        out[i * 4 + ch] = static_cast<unsigned char>(sum / area);
    }
}
__device__ bool detectorInk(float value)
{
    return isfinite(value) && value > .2f;
}

// Join horizontal runs directly. Every lane participates in the ballot,
// including the tail. Clamp at the row boundary for widths not divisible by
// 32. A continuing run links across a warp boundary through the previous lane.
__global__ void init(const float* map, int* labels, Component* comps, int w, int h)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    const bool ink = i < w * h && detectorInk(map[i]);
    const unsigned mask = __ballot_sync(0xffffffffu, ink);
    if (i >= w * h) return;
    const int lane = threadIdx.x & 31;
    const int afterBlank = 32 - __clz((~mask) & ((1u << lane) - 1));
    int parent = -1;
    if (ink) {
        const int x = i % w;
        parent = i - min(x, lane - afterBlank);
        if (!lane && x && detectorInk(map[i - 1])) parent = i - 1;
    }
    labels[i] = parent;
    // A non-root can never become a root. Only the two predicates consumed
    // by the all-pixel passes are needed there.
    if (parent != i) {
        comps[i].n = 0;
        comps[i].score = 0;
        return;
    }
    Component c{};
    c.u0 = c.v0 = 1e20f;
    c.u1 = c.v1 = -1e20f;
    comps[i] = c;
}
__device__ int root(int* labels, int i)
{
    // All parent links decrease. Halve paths without ever undoing a shorter
    // path installed by another joining thread.
    for (;;) {
        const int parent = atomicAdd(labels + i, 0);
        if (parent == i || parent < 0) return parent;
        const int next = atomicAdd(labels + parent, 0);
        if (next == parent) return parent;
        atomicMin(labels + i, next);
        i = next;
    }
}
__device__ void join(int *labels, int a, int b)
{
    for (;;)
    {
        a = root(labels, a);
        b = root(labels, b);
        if (a == b)
            return;
        const int high = max(a, b), low = min(a, b);
        if (atomicCAS(labels + high, high, low) == high)
            return;
    }
}
// Each lower run links to every upper run that touches it, diagonals
// included. Its first pixel handles the left and centre neighbours. After
// that only the beginning of a new run at the upper right can add an edge.
// Read occupancy from the immutable map, never from concurrently edited links.
__global__ void connect(const float* map, int* labels, int w, int h)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < w || i >= w * h || !detectorInk(map[i])) return;
    const int x = i % w, above = i - w;
    const bool up = detectorInk(map[above]);
    if (!x || !detectorInk(map[i - 1])) {
        if (x && detectorInk(map[above - 1])) join(labels, i, above - 1);
        else if (up) join(labels, i, above);
    }
    if (!up && x + 1 < w && detectorInk(map[above + 1]))
        join(labels, i, above + 1);
}
__global__ void moments(int *labels, Component *comps, int w, int h)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    const int r = i < w * h ? root(labels, i) : -1;
    if (r >= 0) atomicMin(labels + i, r);
    // Consecutive pixels in the same row and component share y and have
    // consecutive x. Sum their integer moments analytically before issuing
    // one set of atomics per run. Inactive lanes still delimit the last run.
    const int lane = threadIdx.x & 31;
    const int previous = __shfl_up_sync(0xffffffffu, r, 1);
    const bool start = !lane || i % w == 0 || r != previous;
    const unsigned heads = __ballot_sync(0xffffffffu, start);
    if (!start || r < 0) return;
    const unsigned following = heads & ~(0xffffffffu >> (31 - lane));
    const int count = (following ? __ffs(following) - 1 : 32) - lane;
    const long long x = i % w - r % w, y = i / w - r / w;
    const int steps = count * (count - 1) / 2;
    const long long sx = count * x + steps;
    const long long sxx = count * x * x + 2 * x * steps + steps * (2 * count - 1) / 3;
    auto& c = comps[r];
    atomicAdd(&c.n, count);
    atomicAdd(reinterpret_cast<unsigned long long*>(&c.x), static_cast<unsigned long long>(sx));
    atomicAdd(reinterpret_cast<unsigned long long*>(&c.y), static_cast<unsigned long long>(count * y));
    atomicAdd(reinterpret_cast<unsigned long long*>(&c.xx), static_cast<unsigned long long>(sxx));
    atomicAdd(reinterpret_cast<unsigned long long*>(&c.yy), static_cast<unsigned long long>(count * y * y));
    atomicAdd(reinterpret_cast<unsigned long long*>(&c.xy), static_cast<unsigned long long>(sx * y));
}
__global__ void axes(Component *comps, int n)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n || comps[i].n < 9)
        return;
    auto &c = comps[i];
    const double count = c.n, x = c.x, y = c.y;
    const double a = .5 * atan2(2 * (c.xy - x * y / count), c.xx - x * x / count - c.yy + y * y / count);
    c.c = static_cast<float>(cos(a));
    c.s = static_cast<float>(sin(a));
}
__device__ void amin(float *p, float v)
{
    int *i = reinterpret_cast<int *>(p);
    int old = *i, assumed;
    do
    {
        assumed = old;
        if (__int_as_float(old) <= v)
            return;
        old = atomicCAS(i, assumed, __float_as_int(v));
    } while (old != assumed);
}
__device__ void amax(float *p, float v)
{
    int *i = reinterpret_cast<int *>(p);
    int old = *i, assumed;
    do
    {
        assumed = old;
        if (__int_as_float(old) >= v)
            return;
        old = atomicCAS(i, assumed, __float_as_int(v));
    } while (old != assumed);
}
__global__ void extents(const int *labels, Component *comps, int w, int h)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= w * h || labels[i] < 0)
        return;
    auto &c = comps[labels[i]];
    if (c.n < 9)
        return;
    const float x = i % w, y = i / w;
    const float u = x * c.c + y * c.s, v = -x * c.s + y * c.c;
    amin(&c.u0, u);
    amax(&c.u1, u);
    amin(&c.v0, v);
    amax(&c.v1, v);
}
__device__ Quad expandedBox(const Component& c, int w, int h, int sw, int sh)
{
    const float bw = c.u1 - c.u0 + 1, bh = c.v1 - c.v0 + 1;
    const float d = bw * bh * 1.4f / (2 * (bw + bh));
    Quad q{};
    for (int k = 0; k < 4; ++k)
    {
        const float u = (k == 0 || k == 3) ? c.u0 - d : c.u1 + d;
        const float v = k < 2 ? c.v0 - d : c.v1 + d;
        // Preserve the projection rounding used by the original emission
        // pass even when this helper is inlined into the scoring kernel.
        const float x = __fsub_rn(__fmul_rn(u, c.c), __fmul_rn(v, c.s));
        const float y = __fmaf_rn(v, c.c, __fmul_rn(u, c.s));
        q.xy[k * 2] = fminf(fmaxf(x * sw / w, 0), static_cast<float>(sw));
        q.xy[k * 2 + 1] = fminf(fmaxf(y * sh / h, 0), static_cast<float>(sh));
    }
    if (bh > bw * 1.5f)
    {
        const auto old = q;
        for (int k = 0; k < 4; ++k)
        {
            q.xy[k * 2] = old.xy[((k + 3) % 4) * 2];
            q.xy[k * 2 + 1] = old.xy[((k + 3) % 4) * 2 + 1];
        }
    }
    return q;
}

// A warp scores a candidate together. Load and project contiguous pixels
// in parallel but add float scores in the original raster order, including
// near the .4 rejection boundary. A tree reduction would change that order.
__device__ void scoreBox(const float* map, Component* comps, int i, int w, int h, int sw, int sh)
{
    const auto c = comps[i];
    const float bw = c.u1 - c.u0 + 1, bh = c.v1 - c.v0 + 1;
    if (bw < 3 || bh < 3)
        return;
    float minx = 1e20f, miny = 1e20f, maxx = -1e20f, maxy = -1e20f;
    for (int k = 0; k < 4; ++k)
    {
        const float u = (k == 0 || k == 3) ? c.u0 : c.u1, v = k < 2 ? c.v0 : c.v1;
        const float x = u * c.c - v * c.s, y = u * c.s + v * c.c;
        minx = fminf(minx, x);
        maxx = fmaxf(maxx, x);
        miny = fminf(miny, y);
        maxy = fmaxf(maxy, y);
    }
    const int left = max(0, int(floorf(minx))), top = max(0, int(floorf(miny)));
    const int width = min(w - 1, int(ceilf(maxx))) - left + 1;
    const int height = min(h - 1, int(ceilf(maxy))) - top + 1;
    if (width <= 0 || height <= 0) return;
    const int lane = threadIdx.x & 31;
    const int total = width * height;
    float score = 0;
    int samples = 0;
    for (int first = 0; first < total; first += 32) {
        const int offset = first + lane;
        const int x = left + offset % width, y = top + offset / width;
        // The shipping scalar scan rounds the leading width%4 samples
        // separately, then fuses the x term of its four-wide inner loop.
        // On rotated boxes a one-ulp edge change can admit a whole pixel.
        const bool prefix = x - left < width % 4;
        const float ys = __fmul_rn(float(y), c.s), yc = __fmul_rn(float(y), c.c);
        const float u = prefix ? __fadd_rn(__fmul_rn(float(x), c.c), ys) : __fmaf_rn(float(x), c.c, ys);
        const float v = prefix ? __fadd_rn(__fmul_rn(float(-x), c.s), yc) : __fmaf_rn(float(-x), c.s, yc);
        const bool take = offset < total && u >= c.u0 && u <= c.u1 && v >= c.v0 && v <= c.v1;
        const unsigned mask = __ballot_sync(0xffffffffu, take);
        if (!mask) continue;
        const float value = take ? map[y * w + x] : 0.f;
        samples += __popc(mask);
#pragma unroll
        for (int j = 0; j < 32; ++j) score += __shfl_sync(0xffffffffu, value, j);
    }
    if (lane) return;
    if (!samples || !isfinite(score) || score / samples < .4f)
        return;
    const auto q = expandedBox(c, w, h, sw, sh);
    const float qw = hypotf(q.xy[2] - q.xy[0], q.xy[3] - q.xy[1]),
                qh = hypotf(q.xy[6] - q.xy[0], q.xy[7] - q.xy[1]);
    if (qw < 2 || qh < 2)
        return;
    comps[i].score = score / samples;
}
__global__ void boxes(const float* map, const int* labels, Component* comps, int w, int h, int sw, int sh)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    unsigned roots = __ballot_sync(0xffffffffu, i < w * h && labels[i] == i && comps[i].n >= 9);
    while (roots) {
        const int index = (i & ~31) + __ffs(roots) - 1;
        scoreBox(map, comps, index, w, h, sw, sh);
        roots &= roots - 1;
    }
}
// Select the first 128 valid connected components in raster/root order, just
// like the CPU detector. Atomic arrival order must never choose a dense page's
// visible text. The label scratch becomes block offsets after boxes finishes.
__device__ int eligibleRank(bool eligible, int *warpCounts)
{
    const unsigned mask = __ballot_sync(0xffffffffu, eligible);
    const int lane = threadIdx.x & 31, warp = threadIdx.x / 32;
    if (!lane)
        warpCounts[warp] = __popc(mask);
    __syncthreads();
    int rank = __popc(mask & ((1u << lane) - 1u));
    for (int i = 0; i < warp; ++i)
        rank += warpCounts[i];
    return rank;
}
__global__ void countBoxes(const Component *comps, int n, int *counts)
{
    __shared__ int warpCounts[8];
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    const bool eligible = i < n && comps[i].score > 0;
    const int rank = eligibleRank(eligible, warpCounts);
    if (threadIdx.x == 255)
        counts[blockIdx.x] = rank + eligible;
}
__global__ void boxOffsets(int *counts, int blocks, int *count)
{
    // One warp, exclusive scan in raster order. Every count contributes,
    // including the components beyond the output truncation limit.
    const int lane = threadIdx.x;
    int total = 0;
    for (int base = 0; base < blocks; base += 32) {
        const int i = base + lane;
        const int n = i < blocks ? counts[i] : 0;
        int inclusive = n;
        for (int distance = 1; distance < 32; distance *= 2) {
            const int other = __shfl_up_sync(0xffffffffu, inclusive, distance);
            if (lane >= distance) inclusive += other;
        }
        if (i < blocks) counts[i] = total + inclusive - n;
        total += __shfl_sync(0xffffffffu, inclusive, 31);
    }
    if (!lane) *count = total;
}
__global__ void emitBoxes(const Component *comps, int w, int h, int sw, int sh, const int *offsets,
                          Quad *quads, int capacity)
{
    __shared__ int warpCounts[8];
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    const bool eligible = i < w * h && comps[i].score > 0;
    const int index = offsets[blockIdx.x] + eligibleRank(eligible, warpCounts);
    if (!eligible || index >= capacity)
        return;
    auto q = expandedBox(comps[i], w, h, sw, sh);
    q.score = comps[i].score;
    const float qw = hypotf(q.xy[2] - q.xy[0], q.xy[3] - q.xy[1]);
    const float qh = hypotf(q.xy[6] - q.xy[0], q.xy[7] - q.xy[1]);
    q.validWidth = max(1, static_cast<int>(ceilf(48 * qw / fmaxf(qh, 1))));
    q.componentRoot = i;
    quads[index] = q;
}
// Optional immutable-input experiment. One bounded scan per selected component;
// labels stay intact because this mode supplies separate prefix-offset scratch.
// Launch contract: one block of 256 threads per candidate. Fixed
// strided pixel ownership plus a fixed-order reduction keep counts/extrema
// exact and every sum defined; no atomics or extra transfers are introduced.
__global__ void fitRibbons(const int* labels, const Component* comps, int w, int h,
                          int sw, int sh, Quad* quads, const int* count)
{
    const int index=blockIdx.x;
    if(blockDim.x!=256||index>=*count) return;
    const int root=quads[index].componentRoot;
    if(root<0||root>=w*h) return;
    const auto c=comps[root];
    if(c.n>ribbon::kMaximumFitPixels||c.u1-c.u0<24||c.u1-c.u0<c.v1-c.v0) return;
    float minx=1e20f,miny=1e20f,maxx=-1e20f,maxy=-1e20f;
    for(int i=0;i<4;++i) {
        const float u=(i==0||i==3)?c.u0:c.u1, v=i<2?c.v0:c.v1;
        const float x=u*c.c-v*c.s,y=u*c.s+v*c.c;
        minx=fminf(minx,x);maxx=fmaxf(maxx,x);miny=fminf(miny,y);maxy=fmaxf(maxy,y);
    }
    const int x0=max(0,int(floorf(minx))),x1=min(w-1,int(ceilf(maxx)));
    const int y0=max(0,int(floorf(miny))),y1=min(h-1,int(ceilf(maxy)));
    const long long scanTotal=static_cast<long long>(x1-x0+1)*(y1-y0+1);
    if(scanTotal>ribbon::kMaximumFitPixels) return;
    const int scanWidth=x1-x0+1, scanPixels=static_cast<int>(scanTotal);
    ribbon::Bin mine[ribbon::kBins]{};
    for(int pixel=threadIdx.x;pixel<scanPixels;pixel+=blockDim.x) {
        const int x=x0+pixel%scanWidth,y=y0+pixel/scanWidth;
        if(labels[y*w+x]!=root) continue;
        const double u=x*double(c.c)+y*double(c.s),v=-x*double(c.s)+y*double(c.c);
        ribbon::Add(mine,(u-c.u0)/(c.u1-c.u0),v);
    }
    // Transpose one warp of partial bins at a time. Each of the first
    // kBins lanes reduces one bin in the original thread order, keeping the
    // fit bit-stable. Padding avoids bank conflicts on the transposed reads.
    static_assert(ribbon::kBins <= 32);
    __shared__ int counts[ribbon::kBins][33];
    __shared__ double lows[ribbon::kBins][33], highs[ribbon::kBins][33], sums[ribbon::kBins][33];
    __shared__ int mergedCounts[ribbon::kBins];
    __shared__ double mergedLows[ribbon::kBins], mergedHighs[ribbon::kBins], mergedSums[ribbon::kBins];
    const int lane = threadIdx.x & 31, bin = threadIdx.x;
    ribbon::Bin merged{};
    for (int warp = 0; warp < 8; ++warp) {
        if (threadIdx.x / 32 == warp) {
            for (int k = 0; k < ribbon::kBins; ++k) {
                counts[k][lane] = mine[k].count;
                lows[k][lane] = mine[k].low;
                highs[k][lane] = mine[k].high;
                sums[k][lane] = mine[k].sumU;
            }
        }
        __syncthreads();
        if (bin < ribbon::kBins) {
            for (int j = 0; j < 32; ++j) {
                merged.count += counts[bin][j];
                merged.sumU += sums[bin][j];
                if (lows[bin][j] < merged.low) merged.low = lows[bin][j];
                if (highs[bin][j] > merged.high) merged.high = highs[bin][j];
            }
        }
        __syncthreads();
    }
    if (bin < ribbon::kBins) {
        mergedCounts[bin] = merged.count;
        mergedLows[bin] = merged.low;
        mergedHighs[bin] = merged.high;
        mergedSums[bin] = merged.sumU;
    }
    __syncthreads();
    if(threadIdx.x) return;
    ribbon::Bin bins[ribbon::kBins]{};
    for(int bin=0;bin<ribbon::kBins;++bin) {
        bins[bin].count=mergedCounts[bin]; bins[bin].low=mergedLows[bin];
        bins[bin].high=mergedHighs[bin]; bins[bin].sumU=mergedSums[bin];
    }
    auto& q=quads[index];
    q.ribbon=ribbon::Fit(bins,c.u0,c.u1,c.c,c.s,double(sw)/w,double(sh)/h,sw,sh);
    if(q.ribbon.unsupported) {
        auto& r=q.ribbon;r.protectLeft=r.protectRight=q.xy[0];r.protectTop=r.protectBottom=q.xy[1];
        for(int i=1;i<4;++i){r.protectLeft=fmin(r.protectLeft,double(q.xy[2*i]));r.protectRight=fmax(r.protectRight,double(q.xy[2*i]));
            r.protectTop=fmin(r.protectTop,double(q.xy[2*i+1]));r.protectBottom=fmax(r.protectBottom,double(q.xy[2*i+1]));}
    }
    if(q.ribbon.valid) q.validWidth=max(1,int(ceil(48*q.ribbon.Width()/q.ribbon.Height())));
}
__global__ void recognitionWindows(const Quad* detected,int* count,Quad* windows,int* widths,int capacity,
                                    int* extraCount)
{
    int written=0;
    constexpr int standard=int(DetectionLimit::Standard);
    for(int index=0;index<min(*count,standard);++index) {
        const auto q=detected[index];
        windows[written++]=q;
        const float width=q.ribbon.valid?float(q.ribbon.Width()):hypotf(q.xy[2]-q.xy[0],q.xy[3]-q.xy[1]);
        const float height=q.ribbon.valid?float(q.ribbon.Height()):hypotf(q.xy[6]-q.xy[0],q.xy[7]-q.xy[1]);
        if(!isfinite(width) || !isfinite(height) || height<1 || width/height<=20)continue;
        const int n=min(8,max(2,int(ceilf((width/height-8)/12))));
        const float span=fmaxf(20,float((width/height+8*(n-1))/n));
        const float fraction=fminf(1,float(span*height/width));
        for(int i=0;i<n;++i) {
            const float start=i*(1-fraction)/(n-1),end=start+fraction;
            auto window=q;
            for(int axis=0;axis<2;++axis) {
                window.xy[axis]=q.xy[axis]*(1-start)+q.xy[2+axis]*start;
                window.xy[2+axis]=q.xy[axis]*(1-end)+q.xy[2+axis]*end;
                window.xy[4+axis]=q.xy[6+axis]*(1-end)+q.xy[4+axis]*end;
                window.xy[6+axis]=q.xy[6+axis]*(1-start)+q.xy[4+axis]*start;
            }
            const float ww=hypotf(window.xy[2]-window.xy[0],window.xy[3]-window.xy[1]);
            const float wh=hypotf(window.xy[6]-window.xy[0],window.xy[7]-window.xy[1]);
            window.validWidth=max(1,int(ceilf(48*ww/fmaxf(wh,1))));
            if(q.ribbon.valid) {
                window.ribbon.start=q.ribbon.start+(q.ribbon.end-q.ribbon.start)*start;
                window.ribbon.end=q.ribbon.start+(q.ribbon.end-q.ribbon.start)*end;
                window.validWidth=max(1,int(ceil(48*window.ribbon.Width()/window.ribbon.Height())));
            }
            window.internalEdges=(i>0?1:0)|(i+1<n?2:0);
            windows[written++]=window;
        }
    }
    // Preserve the full standard window sequence. No loss of seam crops or
    // ribbons to fit extra boxes; the 1152-window allocation never grows.
    const int original = written;
    if (capacity>standard && *count>standard && written==standard) {
        static_assert(int(DetectionLimit::Dense)<=recognizer_width::kMaximumCrops);
        const int last=min(*count,capacity);
        // A single wide or curved outlier should not suppress a table.
        // Allow at most one ordinary batch of outliers in the prefix.
        // The compact tail itself contains only short straight crops.
        constexpr int maxWidth = 160; // 20 CTC steps on the Medium canvas
        const auto shortLabel = [](const Quad& q) {
            return q.validWidth>=1 && q.validWidth<=maxWidth && !q.internalEdges &&
                   !q.ribbon.valid && !q.ribbon.unsupported;
        };
        recognizer_width::Spread prefix;
        for (int i=0; i<standard; ++i)
            if (shortLabel(detected[i])) prefix.Add(detected[i].validWidth);
        if (prefix.count >= standard-packing::kRows && prefix.Uniform())
            for (int i=standard; i<last; ++i)
                if (shortLabel(detected[i])) windows[written++]=detected[i];
    }
    if (widths) {
        for (int i = 0; i < packing::kMaxSlots; ++i)
            widths[i] = i < written && !windows[i].internalEdges && !windows[i].ribbon.valid &&
                        !windows[i].ribbon.unsupported ? windows[i].validWidth : 0;
    }
    if (extraCount) *extraCount = written - original;
    *count=written;
}
// Count vertically substantial glyph runs directly in a short source box.
// A thin separator, detached dot or clipped label is a reason to keep the
// original isolated read even when the recognizer is very confident.
__global__ void labelHints(const unsigned char* pixels, size_t pitch, int w, int h,
                           const Quad* quads, const int* count, int* hints)
{
    const int i=blockIdx.x, column=threadIdx.x;
    if (!column) hints[i]=0;
    if (*count<packing::kMinimumLabels || i>=*count) return;
    const auto& q=quads[i];
    if (q.validWidth<packing::kMinimumLabelWidth || q.validWidth>packing::kMaximumLabelWidth ||
        q.internalEdges || q.ribbon.valid || q.ribbon.unsupported) return;
    for (int k=0; k<8; ++k) if (!isfinite(q.xy[k]) || q.xy[k]<0 || q.xy[k]>(k%2?h:w)) return;
    const int x0=int(floorf(fminf(q.xy[0],q.xy[6]))), y0=int(floorf(fminf(q.xy[1],q.xy[3])));
    const int x1=int(ceilf(fmaxf(q.xy[2],q.xy[4]))), y1=int(ceilf(fmaxf(q.xy[5],q.xy[7])));
    const int width=x1-x0, height=y1-y0;
    if (width<5 || height<6 || width>128 || height>96) return;
    __shared__ int top[128], bottom[128];
    const int x=x0+column;
    int lo=height, hi=-1;
    if (column<width) {
        const auto intensity=[&](int y) {
            const auto* p=pixels+size_t(y0+y)*pitch+4*x;
            return (29*int(p[0])+150*int(p[1])+77*int(p[2]))>>8;
        };
        const int paper=(intensity(0)+intensity(height-1))/2;
        for (int y=1; y<height-1; ++y)
            if (abs(intensity(y)-paper)>=64) { lo=min(lo,y); hi=y; }
    }
    top[column]=lo;
    bottom[column]=hi;
    __syncthreads();
    if (column) return;
    int runs=0, shortest=height, tallest=0;
    for (int k=0; k<width;) {
        if (bottom[k]<0) { ++k; continue; }
        int low=height, high=-1;
        do {
            low=min(low,top[k]);
            high=max(high,bottom[k]);
            ++k;
        } while (k<width && bottom[k]>=0);
        ++runs;
        shortest=min(shortest,high-low+1);
        tallest=max(tallest,high-low+1);
    }
    if (runs<2 || runs>4 || shortest*3<tallest*2) return;
    // Near the 35% fit threshold, a small change in which overlapping
    // detector wins can switch between the complete detector and tight ink.
    hints[i]=height>=28 && tallest*5<=height*2 ? -runs : runs;
}

__global__ void recognitionGroupWidths(const Quad* quads, const int* count, int groupSize, int* widths)
{
    const int group = blockIdx.x * blockDim.x + threadIdx.x;
    const int groups = (recognizer_width::kMaximumCrops + groupSize - 1) / groupSize;
    if (group >= groups) return;
    const int n = *count, first = group * groupSize;
    // Every copied descriptor is initialized, including unused trailing slots.
    widths[group] = n < 0 || n > recognizer_width::kMaximumCrops || first >= n ? 0
        : recognizer_width::OrderedGroup(quads + first, min(groupSize, n - first));
}
__global__ void rectify(const unsigned char *pixels, std::size_t pitch, int w, int h,
                        const Quad *quads, int index, float *out, int ow)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= ow * 48)
        return;
    const Quad& q = quads[index];
    const int x = i % ow, y = i / ow, valid = min(ow, q.validWidth);
    const float u = (x + .5f) / valid, v = (y + .5f) / 48;
    float sx, sy;
    if (q.ribbon.valid) {
        const auto p=q.ribbon.At(u,v); sx=float(p.x)-.5f; sy=float(p.y)-.5f;
    } else {
        sx = q.xy[0] * (1 - u) * (1 - v) + q.xy[2] * u * (1 - v) + q.xy[4] * u * v +
             q.xy[6] * (1 - u) * v - .5f;
        sy = q.xy[1] * (1 - u) * (1 - v) + q.xy[3] * u * (1 - v) + q.xy[5] * u * v +
             q.xy[7] * (1 - u) * v - .5f;
    }
    for (int c = 0; c < 3; ++c)
        out[c * ow * 48 + i] =
            x >= valid ? 0 : (sample(pixels, pitch, w, h, sx, sy, c) / 255 - .5f) * 2;
}
// Keep the scalar kernel above as a comparison oracle. Batch and packed
// rectification use the same local coordinates, ribbon and pixel arithmetic.
__device__ void rectifyPixel(const unsigned char *pixels, std::size_t pitch, int w, int h,
                             const Quad& q, int x, int y, int valid, float* out, int ow, int i)
{
    const float u = (x + .5f) / valid, v = (y + .5f) / 48;
    float sx, sy;
    if (q.ribbon.valid) {
        const auto p=q.ribbon.At(u,v); sx=float(p.x)-.5f; sy=float(p.y)-.5f;
    } else {
        sx = q.xy[0] * (1 - u) * (1 - v) + q.xy[2] * u * (1 - v) + q.xy[4] * u * v +
             q.xy[6] * (1 - u) * v - .5f;
        sy = q.xy[1] * (1 - u) * (1 - v) + q.xy[3] * u * (1 - v) + q.xy[5] * u * v +
             q.xy[7] * (1 - u) * v - .5f;
    }
    for (int c = 0; c < 3; ++c)
        out[c * ow * 48 + i] =
            (sample(pixels, pitch, w, h, sx, sy, c) / 255 - .5f) * 2;
}
__global__ void rectifyBatch(const unsigned char *pixels, std::size_t pitch, int w, int h,
                             const Quad *quads, int first, float *out, int ow)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= ow * 48) return;
    const Quad& q = quads[first + blockIdx.y];
    out += static_cast<std::size_t>(blockIdx.y) * ow * 48 * 3;
    const int x = i % ow, valid = min(ow, q.validWidth);
    if (x < valid)
        rectifyPixel(pixels, pitch, w, h, q, x, i / ow, valid, out, ow, i);
    else
        for (int c = 0; c < 3; ++c) out[c * ow * 48 + i] = 0;
}

__global__ void rectifyPacked(const unsigned char *pixels, std::size_t pitch, int w, int h,
                              const Quad *quads, const packing::Layout layout, float *out)
{
    constexpr int width = packing::kCanvas;
    const int row = blockIdx.y, i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= width * 48) return;
    out += row * width * 48 * 3;
    const int x = i % width;
    for (int j = layout.begin[row]; j < layout.begin[row + 1]; ++j) {
        const auto crop = layout.crops[j];
        if (x < crop.column) break;
        if (x < crop.column + crop.width) {
            rectifyPixel(pixels, pitch, w, h, quads[layout.first + j], x - crop.column,
                         i / width, crop.width, out, width, i);
            return;
        }
    }
    for (int c = 0; c < 3; ++c) out[c * width * 48 + i] = 0;
}

__global__ void argmax(const float *probabilities, int steps, int classes, int *ids, float *scores)
{
    const int t = blockIdx.x;
    if (t >= steps)
        return;
    __shared__ float vals[256];
    __shared__ int indices[256];
    float best = -1;
    int id = 0;
    bool bad = false;
    for (int c = threadIdx.x; c < classes; c += blockDim.x)
    {
        const float v = probabilities[t * classes + c];
        if (!isfinite(v) || v < 0 || v > 1.0001f)
            bad = true;
        if (v > best)
        {
            best = v;
            id = c;
        }
    }
    vals[threadIdx.x] = bad ? NAN : best;
    indices[threadIdx.x] = id;
    __syncthreads();
    for (int delta = 128; delta; delta /= 2)
    {
        if (threadIdx.x < delta)
        {
            if (!isfinite(vals[threadIdx.x + delta]))
                vals[threadIdx.x] = NAN;
            else if (isfinite(vals[threadIdx.x]) &&
                     (vals[threadIdx.x + delta] > vals[threadIdx.x] ||
                      (vals[threadIdx.x + delta] == vals[threadIdx.x] &&
                       indices[threadIdx.x + delta] < indices[threadIdx.x])))
            {
                vals[threadIdx.x] = vals[threadIdx.x + delta];
                indices[threadIdx.x] = indices[threadIdx.x + delta];
            }
        }
        __syncthreads();
    }
    if (!threadIdx.x)
    {
        ids[t] = indices[0];
        scores[t] = vals[0];
    }
}
__global__ void compact(int *ids, float *scores, int steps, const Quad *quads, int index,
                        int cropWidth, Token *tokens, int *count)
{
    if (threadIdx.x || blockIdx.x)
        return;
    int n = 0, previous = -1;
    const int limit =
        min(steps, static_cast<int>(ceilf(steps * min(cropWidth, quads[index].validWidth) /
                                          static_cast<float>(cropWidth))));
    for (int t = 0; t < limit; ++t)
    {
        if (!isfinite(scores[t]))
        {
            *count = -1;
            return;
        }
        if (ids[t])
        {
            if (ids[t] == previous && n)
                tokens[n - 1].last = t;
            else
                tokens[n++] = {ids[t], t, t, scores[t]};
        }
        previous = ids[t];
    }
    *count = n;
}
__device__ int consumedSteps(int steps, int canvas, int width)
{
    const int pixels = min(canvas, max(width, 0));
    return min(steps, static_cast<int>(ceilf(steps * pixels / static_cast<float>(canvas))));
}

// Only whole, unconsumed timesteps can be skipped. Within a consumed step,
// even a non-winning invalid class must still veto the read. Packed rows
// always scan their separators and tail for stray or non-finite results.
__global__ void argmaxBatch(const float *probabilities, int steps, int classes, int *ids, float *scores,
                            const Quad* crops, int canvas)
{
    const int t = blockIdx.x;
    if (crops && t >= consumedSteps(steps, canvas, crops[blockIdx.y].validWidth)) return;
    probabilities += static_cast<std::size_t>(blockIdx.y) * steps * classes;
    ids += static_cast<std::size_t>(blockIdx.y) * steps;
    scores += static_cast<std::size_t>(blockIdx.y) * steps;
    __shared__ float vals[256];
    __shared__ int indices[256];
    float best = -1;
    int id = 0;
    bool bad = false;
    for (int c = threadIdx.x; c < classes; c += blockDim.x)
    {
        const float v = probabilities[t * classes + c];
        if (!isfinite(v) || v < 0 || v > 1.0001f)
            bad = true;
        if (v > best)
        {
            best = v;
            id = c;
        }
    }
    vals[threadIdx.x] = bad ? NAN : best;
    indices[threadIdx.x] = id;
    __syncthreads();
    for (int delta = 128; delta; delta /= 2)
    {
        if (threadIdx.x < delta)
        {
            if (!isfinite(vals[threadIdx.x + delta]))
                vals[threadIdx.x] = NAN;
            else if (isfinite(vals[threadIdx.x]) &&
                     (vals[threadIdx.x + delta] > vals[threadIdx.x] ||
                      (vals[threadIdx.x + delta] == vals[threadIdx.x] &&
                       indices[threadIdx.x + delta] < indices[threadIdx.x])))
            {
                vals[threadIdx.x] = vals[threadIdx.x + delta];
                indices[threadIdx.x] = indices[threadIdx.x + delta];
            }
        }
        __syncthreads();
    }
    if (!threadIdx.x)
    {
        ids[t] = indices[0];
        scores[t] = vals[0];
    }
}
__device__ int compactSpan(const int* ids, const float* scores, Token* tokens, int limit)
{
    int n = 0, previous = -1;
    for (int t = 0; t < limit; ++t)
    {
        if (!isfinite(scores[t]))
        {
            return -1;
        }
        if (ids[t])
        {
            if (ids[t] == previous && n)
                tokens[n - 1].last = t;
            else
                tokens[n++] = {ids[t], t, t, scores[t]};
        }
        previous = ids[t];
    }
    return n;
}
__global__ void compactBatch(int *ids, float *scores, int steps, const Quad *quads, int first,
                             int cropWidth, Token *tokens, int *counts)
{
    // Exactly one lane per sample, unchanged serial blank/repeat/confidence loop.
    const int sampleIndex = threadIdx.x;
    ids += static_cast<std::size_t>(sampleIndex) * steps;
    scores += static_cast<std::size_t>(sampleIndex) * steps;
    tokens += static_cast<std::size_t>(sampleIndex) * steps;
    int *count = counts + sampleIndex;
    const int limit = consumedSteps(steps, cropWidth, quads[first + sampleIndex].validWidth);
    *count = compactSpan(ids, scores, tokens, limit);
}

__global__ void compactPacked(const int* ids, const float* scores, const packing::Layout layout,
                              Token* tokens, int* counts)
{
    using namespace packing;
    const int i = threadIdx.x;
    const auto crop = layout.crops[i];
    const int row = crop.row, base = row * kSteps;
    const int start = crop.column / kStride, length = (crop.width + kStride - 1) / kStride;
    const int after = i + 1 == layout.begin[row + 1] ? kSteps : layout.crops[i + 1].column / kStride;
    const auto previous = layout.crops[i == layout.begin[row] ? i : i - 1];
    const int before = i == layout.begin[row] ? 0 :
        (previous.column + previous.width + kStride - 1) / kStride;
    // A nonblank in a separator can belong to either neighbour. Neither
    // reading may be published until recognized again in isolation.
    for (int t = 0; t < kSteps; ++t) {
        if (!isfinite(scores[base + t]) ||
            (t >= before && t < after && (t < start || t >= start + length) && ids[base + t])) {
            counts[i] = -1;
            return;
        }
    }
    const int offset = base + start;
    counts[i] = compactSpan(ids + offset, scores + offset, tokens + offset, length);
}

} // namespace
void Normalize(const void *p, std::size_t pitch, int w, int h, float *out, int ow, int oh,
               cudaStream_t s)
{
    normalize<<<(ow * oh + 255) / 256, 256, 0, s>>>(static_cast<const unsigned char *>(p), pitch, w,
                                                    h, out, ow, oh);
}
void Probe(const void *p, std::size_t pitch, int w, int h, void *out, int d, cudaStream_t s)
{
    probe<<<((w / d) * (h / d) + 255) / 256, 256, 0, s>>>(
        static_cast<const unsigned char *>(p), pitch, w, h, static_cast<unsigned char *>(out), d);
}
void Detect(const float *map, int w, int h, int sw, int sh, int *labels, Component *comps,
            Quad *quads, int *count, cudaStream_t s, int* ribbonOffsets, DetectionLimit limit)
{
    const int capacity=limit==DetectionLimit::Dense ? int(DetectionLimit::Dense) : int(DetectionLimit::Standard);
    const int blocks = (w * h + 255) / 256;
    cudaMemsetAsync(count, 0, sizeof(int), s);
    init<<<blocks, 256, 0, s>>>(map, labels, comps, w, h);
    connect<<<blocks, 256, 0, s>>>(map, labels, w, h);
    moments<<<blocks, 256, 0, s>>>(labels, comps, w, h);
    axes<<<blocks, 256, 0, s>>>(comps, w * h);
    extents<<<blocks, 256, 0, s>>>(labels, comps, w, h);
    boxes<<<blocks, 256, 0, s>>>(map, labels, comps, w, h, sw, sh);
    auto* offsets=ribbonOffsets?ribbonOffsets:labels;
    countBoxes<<<blocks, 256, 0, s>>>(comps, w * h, offsets);
    boxOffsets<<<1, 32, 0, s>>>(offsets, blocks, count);
    emitBoxes<<<blocks, 256, 0, s>>>(comps, w, h, sw, sh, offsets, quads, capacity);
    if(ribbonOffsets) fitRibbons<<<capacity,256,0,s>>>(labels,comps,w,h,sw,sh,quads,count);
}
void RecognitionWindows(const Quad* detected,int* count,Quad* windows,cudaStream_t stream,int* widths,
                        DetectionLimit limit,int* extraCount)
{
    const int capacity=limit==DetectionLimit::Dense ? int(DetectionLimit::Dense) : int(DetectionLimit::Standard);
    recognitionWindows<<<1,1,0,stream>>>(detected,count,windows,widths,capacity,extraCount);
}
void LabelHints(const void* pixels,std::size_t pitch,int w,int h,const Quad* quads,
                const int* count,int* hints,cudaStream_t stream)
{
    labelHints<<<packing::kMaxSlots,128,0,stream>>>(static_cast<const unsigned char*>(pixels),pitch,w,h,
                                                    quads,count,hints);
}
void RecognitionGroupWidths(const Quad* quads, const int* count, int groupSize, int* widths,
                            cudaStream_t stream)
{
    // The worker supplies the existing bounded submission group, 8 or16.
    if (groupSize != 8 && groupSize != 16) throw std::invalid_argument("Unsupported recognition submission group.");
    const int groups = (recognizer_width::kMaximumCrops + groupSize - 1) / groupSize;
    recognitionGroupWidths<<<(groups + 127) / 128, 128, 0, stream>>>(quads,count,groupSize,widths);
}
void Rectify(const void *p, std::size_t pitch, int w, int h, const Quad *quads, int index,
             float *out, int ow, cudaStream_t s)
{
    rectify<<<(ow * 48 + 255) / 256, 256, 0, s>>>(static_cast<const unsigned char *>(p), pitch, w,
                                                  h, quads, index, out, ow);
}
void Decode(const float *p, int steps, int classes, const Quad *quads, int index, int cropWidth,
            int *ids, float *scores, Token *tokens, int *count, cudaStream_t s)
{
    argmax<<<steps, 256, 0, s>>>(p, steps, classes, ids, scores);
    compact<<<1, 1, 0, s>>>(ids, scores, steps, quads, index, cropWidth, tokens, count);
}
void RectifyBatch(const void *p, std::size_t pitch, int w, int h, const Quad *quads, int first,
                  int samples, float *out, int ow, cudaStream_t s)
{
    if (!p || !quads || !out || w < 1 || w > 8192 || h < 1 || h > 8192 ||
        pitch < static_cast<std::size_t>(w) * 4 || ow < 1 || ow > 1024 ||
        samples < 1 || samples > 16 || first < 0 || first > recognizer_width::kMaximumCrops - samples)
        throw std::invalid_argument("Unsupported batched rectification shape.");
    rectifyBatch<<<dim3((ow * 48 + 255) / 256, samples), 256, 0, s>>>(
        static_cast<const unsigned char *>(p), pitch, w, h, quads, first, out, ow);
}
void RectifyPacked(const void* p, std::size_t pitch, int w, int h, const Quad* quads,
                   const packing::Layout& layout, float* out, cudaStream_t stream)
{
    if (!p || !quads || !out || w < 1 || w > 8192 || h < 1 || h > 8192 ||
        pitch < static_cast<std::size_t>(w) * 4 ||
        !packing::Valid(layout, recognizer_width::kMaximumCrops))
        throw std::invalid_argument("Invalid packed rectification layout.");
    rectifyPacked<<<dim3(packing::kCanvas * 48 / 256, layout.rows), 256, 0, stream>>>(
        static_cast<const unsigned char*>(p), pitch, w, h, quads, layout, out);
}

void DecodePacked(const float* p, int classes, const packing::Layout& layout,
                  int* ids, float* scores, Token* tokens, int* counts, cudaStream_t stream)
{
    constexpr int steps = packing::kSteps;
    if (!p || !ids || !scores || !tokens || !counts || classes < 1 ||
        !packing::Valid(layout, recognizer_width::kMaximumCrops) ||
        classes > (64 * 1024 * 1024) / steps / layout.rows)
        throw std::invalid_argument("Invalid packed CTC shape.");
    argmaxBatch<<<dim3(steps, layout.rows), 256, 0, stream>>>(p, steps, classes, ids, scores, nullptr, 0);
    const auto launched = cudaGetLastError();
    if (launched != cudaSuccess) throw std::runtime_error(cudaGetErrorString(launched));
    compactPacked<<<1, layout.count, 0, stream>>>(ids, scores, layout, tokens, counts);
}

void DecodeBatch(const float *p, int samples, int steps, int classes, const Quad *quads, int first,
                 int cropWidth, int *ids, float *scores, Token *tokens, int *counts, cudaStream_t s,
                 CtcExtent extent)
{
    // Same maximum tensor ceiling as the N16 worker. Check divisions before
    // multiplying; the scalar row index and consumed-width product stay int.
    constexpr std::size_t maximumFloats = 256ull * 1024 * 1024;
    if (!p || !quads || !ids || !scores || !tokens || !counts ||
        samples < 1 || samples > 16 || first < 0 || first > recognizer_width::kMaximumCrops - samples ||
        steps < 1 || classes < 1 || cropWidth < 1 || cropWidth > 1024 ||
        steps > std::numeric_limits<int>::max() / cropWidth ||
        static_cast<std::size_t>(steps) > maximumFloats / classes / samples)
        throw std::invalid_argument("Unsupported batched CTC shape.");
    const Quad* crops = extent == CtcExtent::Crop ? quads + first : nullptr;
    argmaxBatch<<<dim3(steps, samples), 256, 0, s>>>(p, steps, classes, ids, scores, crops, cropWidth);
    const auto launched = cudaGetLastError();
    if (launched != cudaSuccess)
        throw std::runtime_error(cudaGetErrorString(launched));
    compactBatch<<<1, samples, 0, s>>>(ids, scores, steps, quads, first, cropWidth, tokens, counts);
}
} // namespace okuflow::uct::gpu

#include "uct_validation_kernels.cuh"
#include "uct_ink_outline_kernels.cuh"
#include "uct_formula_kernels.cuh"
