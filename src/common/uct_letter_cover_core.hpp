#pragma once

#include "okuflow/common/uct_letter_cover.hpp"
#include "uct_surface_geometry.hpp"
#include <cmath>
#include <cstddef>

#if defined(__CUDACC__)
#define OKUFLOW_COVER_HD __host__ __device__
#else
#define OKUFLOW_COVER_HD
#endif

namespace okuflow::uct::cover {
using surface_geometry::Max;
using surface_geometry::Min;
using surface_geometry::Rgb;

// A 2-pixel ring above and below the fitted ink estimates both ends of
// each strip. A neighbouring stroke must not become a paper colour.
OKUFLOW_COVER_HD inline int Distance(Rgb a, Rgb b)
{
    return Max(Max(Max(a.r-b.r,b.r-a.r),Max(a.g-b.g,b.g-a.g)),Max(a.b-b.b,b.b-a.b));
}

OKUFLOW_COVER_HD inline Rgb ToRgb(Color c) { return {c.r,c.g,c.b}; }

// One addressing rule for CPU and resident BGRA. Include the source
// fringe, outside the fitted box, before any scale/viewport projection.
struct Pixels {
    const unsigned char* bgra;
    std::size_t pitch;
    int width, height;
    Box fit;
    OKUFLOW_COVER_HD bool operator()(int x,int y,Rgb& rgb) const {
        const double px=fit.x+(x-Fringe), py=fit.y+(y-Fringe);
        if (!(px>=0 && py>=0 && px<width && py<height)) return false;
        const auto* p=bgra+int(py)*pitch+int(px)*4;
        rgb={p[2],p[1],p[0]};
        return true;
    }
};

OKUFLOW_COVER_HD inline bool Changed(Box fit, Box before)
{
    return fit.x!=before.x || fit.y!=before.y || fit.width!=before.width || fit.height!=before.height;
}

struct Scratch {
    Color paper[2 * Columns];
    unsigned char ink[Columns*Rows];
    unsigned char covered[Columns*Rows];
};

template<class Sampler>
OKUFLOW_COVER_HD bool Estimate(Sampler pixel, int strip, int nx, int w, int h, Rgb fg, Rgb bg, Color& out)
{
    const int x0 = (strip%nx)*w/nx, x1 = (strip%nx+1)*w/nx;
    const int y0 = strip < nx ? -2 : h;
    int n = 0;
    Rgb sum{}, low{255,255,255}, high{};
    for (int y = y0; y < y0+2; ++y) for (int x = x0; x < x1; ++x) {
        Rgb p;
        if (!pixel(x,y,p) || Distance(p,bg) > 88 || Distance(p,fg) <= 2*Distance(p,bg)) continue;
        low = {Min(low.r,p.r),Min(low.g,p.g),Min(low.b,p.b)};
        high = {Max(high.r,p.r),Max(high.g,p.g),Max(high.b,p.b)};
        sum.r += p.r; sum.g += p.g; sum.b += p.b;
        ++n;
    }
    if (n < Max(2,x1-x0) || Distance(low, high) > 40) return false;
    // Smooth small fluctuations without borrowing a neighbour's ink or
    // averaging two different backgrounds across a sharp transition.
    const Rgb centre{sum.r/n,sum.g/n,sum.b/n};
    for (int side=0; side<2; ++side) {
        const int x=side ? x1 : x0-1;
        if (x<0 || x>=w) continue;
        for (int y=y0; y<y0+2; ++y) {
            Rgb p;
            if (!pixel(x,y,p) || Distance(p,centre)>8) continue;
            sum.r+=p.r; sum.g+=p.g; sum.b+=p.b;
            ++n;
        }
    }
    if (n < 3) return false;
    out = {static_cast<unsigned char>((sum.r+n/2)/n), static_cast<unsigned char>((sum.g+n/2)/n),
           static_cast<unsigned char>((sum.b+n/2)/n)};
    return true;
}

enum class Sample { Paper, Ink, Unrelated };

OKUFLOW_COVER_HD inline Sample Classify(Rgb p, Rgb ink, Rgb paper)
{
    // A stroke, including its antialiasing, follows the ink/paper colour
    // axis. A saturated picture detail can have the same projected luma.
    const int r=ink.r-paper.r, g=ink.g-paper.g, b=ink.b-paper.b;
    const int scale=r*r+g*g+b*b;
    const int along=(p.r-paper.r)*r+(p.g-paper.g)*g+(p.b-paper.b)*b;
    if (5*along < scale) return Sample::Paper;
    const int t=Min(along,scale), limit=48*scale;
    const int dr=(p.r-paper.r)*scale-r*t, dg=(p.g-paper.g)*scale-g*t, db=(p.b-paper.b)*scale-b*t;
    if (dr>limit || dr< -limit || dg>limit || dg< -limit || db>limit || db< -limit)
        return Sample::Unrelated;
    return Sample::Ink;
}

OKUFLOW_COVER_HD inline bool Covered(const Scratch& scratch, int x, int y, int w, int h)
{
    // One-cell dilation covers antialiasing around the original strokes.
    for (int j=Max(0,y-1); j<=Min(h-1,y+1); ++j)
        for (int i=Max(0,x-1); i<=Min(w-1,x+1); ++i)
            if (scratch.ink[j*w+i]) return true;
    return false;
}

// Same fixed work and integer decisions on CPU and on the resident CUDA
// block. On any refusal, an empty mask requests the existing readable plate.
template<class Team>
OKUFLOW_COVER_HD void Analyze(const Team& team, Rgb fg, Rgb bg, Pixels pixel, Scratch& scratch, Evidence& out)
{
    if (!team.Rank()) out.count = 0;
    const double width=pixel.fit.width, height=pixel.fit.height;
    if (!(width >= 24 && height >= 8 && width <= Columns*3 && height <= Rows*3) ||
        Distance(fg,bg) < 96) return;
    const int w = int(ceil(width))+2*Fringe, h = int(ceil(height))+2*Fringe;
    const int nx = Min(w,Columns), ny = Min(h,Rows);
    int bad = 0;
    for (int i=team.Rank(); i<2*nx; i+=team.Size())
        bad |= !Estimate(pixel,i,nx,w,h,fg,bg,scratch.paper[i]);
    if (team.Combine(bad, [](int a,int b){return a|b;})) return;
    team.Sync();
    // Allow one vertical change of paper only when both margins show the
    // same transition. A crossing, neighbouring text or stripes fail closed.
    int variation=0, edges=0;
    for (int i=team.Rank(); i<nx; i+=team.Size()) {
        const auto first=ToRgb(scratch.paper[0]);
        const auto a=ToRgb(scratch.paper[i]), b=ToRgb(scratch.paper[i+nx]);
        variation=Max(variation,Max(Distance(a,first),Distance(b,first)));
        bad |= Distance(a,fg)<96 || Distance(b,fg)<96 || Distance(a,b)>80;
        if (!i) continue;
        const auto p=ToRgb(scratch.paper[i-1]), q=ToRgb(scratch.paper[i+nx-1]);
        const int step=Max(Distance(a,p),Distance(b,q));
        if (step>36) {
            const Rgb upper{a.r-p.r,a.g-p.g,a.b-p.b}, lower{b.r-q.r,b.g-q.g,b.b-q.b};
            bad |= step>72 || Distance(upper,lower)>8;
            ++edges;
        }
    }
    if (team.Combine(bad, [](int a,int b){return a|b;})) return;
    if (team.Combine(edges, [](int a,int b){return a+b;})>1) return;
    if (team.Combine(variation, [](int a,int b){return Max(a,b);})<=6) return;
    int marked = 0;
    for (int k=team.Rank(); k<nx*ny; k+=team.Size()) {
        const int u=k%nx, v=k/nx;
        const auto paper=ToRgb(Paper(scratch.paper,u,v,nx,ny));
        bool found=false;
        for (int y=v*h/ny; y<(v+1)*h/ny; ++y) for (int x=u*w/nx; x<(u+1)*w/nx; ++x) {
            Rgb p;
            if (!pixel(x,y,p)) { bad=1; continue; }
            const auto sample=Classify(p,fg,paper);
            bad |= sample==Sample::Unrelated;
            found |= sample==Sample::Ink;
        }
        scratch.ink[k]=found;
        marked += found;
    }
    if (team.Combine(bad, [](int a,int b){return a|b;})) return;
    marked=team.Combine(marked, [](int a,int b){return a+b;});
    if (marked < 8 || marked*4 > nx*ny*3) return;
    team.Sync();
    // The ink will be repainted, but untouched paper between strokes must
    // also meet the contrast floor. Refuse interior texture that the ring
    // did not predict, and report a conservative colour error to the UI.
    int residual=0;
    for (int k=team.Rank(); k<nx*ny; k+=team.Size()) {
        const int u=k%nx, v=k/nx;
        scratch.covered[k]=Covered(scratch,u,v,nx,ny);
        if (scratch.covered[k]) continue;
        const auto paper=ToRgb(Paper(scratch.paper,u,v,nx,ny));
        for (int y=v*h/ny; y<(v+1)*h/ny; ++y) for (int x=u*w/nx; x<(u+1)*w/nx; ++x) {
            Rgb p;
            residual=Max(residual,pixel(x,y,p) ? Distance(p,paper) : 255);
        }
    }
    residual=team.Combine(residual, [](int a,int b){return Max(a,b);});
    if (residual > 20) return;
    team.Sync();
    int count=0;
    for (int k=team.Rank(); k<ny*RowWords; k+=team.Size()) {
        const int y=k/RowWords, start=(k%RowWords)*32;
        unsigned bits=0;
        for (int x=start; x<Min(start+32,nx); ++x) {
            if (!scratch.covered[y*nx+x]) continue;
            bits |= 1u << (x-start);
            ++count;
        }
        out.bits[y][k%RowWords]=bits;
    }
    count=team.Combine(count, [](int a,int b){return a+b;});
    for (int i=team.Rank(); i<2*nx; i+=team.Size()) out.paper[i]=scratch.paper[i];
    if (!team.Rank()) {
        out.fit=pixel.fit;
        out.residual=residual;
        out.width=nx; out.height=ny; out.count=count;
    }
}

} // namespace okuflow::uct::cover

#undef OKUFLOW_COVER_HD
