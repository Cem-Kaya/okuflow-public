#pragma once

#include <bitset>
#include <cmath>

// Worker-only paper estimates and horizontal geometry. No source image,
// probability map or colour samples are retained in this descriptor.
namespace okuflow::uct::cover {
inline constexpr int Columns = 96, Rows = 40, RowWords = Columns / 32;
static_assert(Columns % 32 == 0);
struct Color { unsigned char r, g, b; };
struct Box { double x, y, width, height; };
inline constexpr int Fringe = 2;
struct Evidence {
    Box fit;
    int width, height, count, residual;
    Color paper[2 * Columns];
    unsigned bits[Rows][RowWords];
    bool Contains(int x, int y) const { return (bits[y][x/32] & (1u << (x%32))) != 0; }
};
static_assert(sizeof(Evidence) <= 1152);
inline bool ValidFit(Box fit)
{
    return std::isfinite(fit.x) && std::isfinite(fit.y) && fit.x >= 0 && fit.y >= 0 &&
           fit.width >= 24 && fit.width <= Columns*3 && fit.height >= 8 && fit.height <= Rows*3;
}

// Pixels reads the integer cell containing the fractional origin. Record
// that same half-open pixel extent when placing the reconstructed paper.
inline Box SampledBox(Box fit)
{
    return {std::floor(fit.x) - Fringe, std::floor(fit.y) - Fringe,
            std::ceil(fit.width) + 2*Fringe, std::ceil(fit.height) + 2*Fringe};
}

inline bool Valid(const Evidence& e)
{
    if (!ValidFit(e.fit) || e.residual < 0 || e.residual > 20 ||
        e.width < 1 || e.width > Columns || e.height < 1 || e.height > Rows ||
        e.count < 1 || e.count > e.width * e.height) return false;
    const auto box=SampledBox(e.fit);
    if (e.width != (box.width < Columns ? int(box.width) : Columns) ||
        e.height != (box.height < Rows ? int(box.height) : Rows)) return false;
    int covered=0;
    for (int y=0; y<e.height; ++y) for (int j=0; j<RowWords; ++j) {
        const int n=e.width-j*32;
        const unsigned bits=e.bits[y][j];
        if (n < 32 && (n <= 0 ? bits : bits >> n)) return false;
        covered += int(std::bitset<32>(bits).count());
    }
    return covered == e.count;
}

#ifdef __CUDACC__
#define OKUFLOW_PAPER_HD __host__ __device__
#else
#define OKUFLOW_PAPER_HD
#endif
OKUFLOW_PAPER_HD inline Color Mix(Color a, Color b, int t, int d)
{
    return {static_cast<unsigned char>((a.r*(d-t) + b.r*t + d/2)/d),
            static_cast<unsigned char>((a.g*(d-t) + b.g*t + d/2)/d),
            static_cast<unsigned char>((a.b*(d-t) + b.b*t + d/2)/d)};
}

// Interpolate between filtered upper and lower estimates per column.
// There is no horizontal averaging across a verified paper boundary.
OKUFLOW_PAPER_HD inline Color Paper(const Color* paper, int x, int y, int width, int height)
{
    return Mix(paper[x], paper[x+width], 2*y+1, 2*height);
}
#undef OKUFLOW_PAPER_HD
} // namespace okuflow::uct::cover
