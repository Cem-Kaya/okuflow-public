// Portable image effects: one compute shader for DirectCompute (cs_5_0) and
// Vulkan (glslc). effects.cpp builds the passes and holds the CPU equivalent;
// keep its Op, Flag and word constants in step with this file.
//
// A pixel is packed BGRA8. Inside a multi-pass effect the top byte carries an
// auxiliary value (local mean, local spread or text ink) instead of alpha, so
// no pass needs a second image. Arithmetic is exact integer (or float holding
// integers below 2^24) wherever the effect allows, so backends agree.
//
// Sharpening is adapted from the MIT-licensed references under third_party/:
// AMD FidelityFX FSR 1.0.2 RCAS and NVIDIA Image Scaling 1.0.3.

StructuredBuffer<uint> source : register(t0);
StructuredBuffer<uint> history : register(t1);
RWStructuredBuffer<uint> target : register(u2);
cbuffer Parameters : register(b3) { uint4 params[96]; };

// params as words: 0 width, 1 height, 2 operation, 3 flags, 4.. arguments,
// 64.. table (320 words).
static const uint kPoint = 0;
static const uint kBlur = 1;
static const uint kBoxHorizontal = 2;
static const uint kFlatten = 3;
static const uint kInkMask = 4;
static const uint kInkComposite = 5;
static const uint kBilateral = 6;
static const uint kTextSharpen = 7;
static const uint kClahe = 8;
static const uint kNis = 9;
static const uint kRcas = 10;

static const uint kTable = 64;
static const uint kToneLow = 320;

static const int kGroup = 16;
static const int kMaxBlurRadius = 50;
static const int kBlurLine = 116; // kGroup + 2 * kMaxBlurRadius

uint Word(uint index) { return params[index >> 2][index & 3]; }
float Real(uint index) { return asfloat(Word(index)); }
bool Flag(uint bit) { return (params[0].w & bit) != 0; }
int2 Size() { return int2(params[0].xy); }
int Radius() { return int(params[1].x); }

uint4 Unpack(uint pixel) { return uint4(pixel, pixel >> 8, pixel >> 16, pixel >> 24) & 255; }
uint Pack(uint3 bgr, uint top) { return bgr.x | (bgr.y << 8) | (bgr.z << 16) | (top << 24); }
uint3 Round(float3 value) { return uint3(clamp(value, 0.0, 255.0) + 0.5); }

uint Index(int2 position)
{
    position = clamp(position, int2(0, 0), Size() - 1);
    return uint(position.y) * params[0].x + uint(position.x);
}
uint Load(int2 position) { return source[Index(position)]; }

// Rec. 601 luma scaled by 1000, exact for byte channels.
uint Luma1000(uint3 bgr) { return 114 * bgr.x + 587 * bgr.y + 299 * bgr.z; }

// ---- Per-pixel stage: black/white, tone, display LUT, temporal, marker ----

uint Tone(uint value)
{
    return ((Word(kTable + value) >> 24) << 8) |
           ((Word(kToneLow + (value >> 2)) >> ((value & 3) * 8)) & 255);
}

uint PointStage(int2 id)
{
    const uint4 pixel = Unpack(Load(id));
    uint3 color = pixel.xyz;
    uint alpha = pixel.w;

    if (Flag(1)) {
        const uint value = Luma1000(color) >= Word(4) ? 255 : 0;
        color = uint3(value, value, value);
    }
    if (Flag(2)) {
        const uint3 tone = uint3(Tone(color.x), Tone(color.y), Tone(color.z));
        // Tones span 0..65535 = 255 * 257.
        color = Flag(4) ? Unpack(Word(kTable + Luma1000(tone) / 257000)).xyz : tone / 257;
    }
    if (Flag(8)) {
        const uint weight = Word(5);
        const uint3 previous = Unpack(history[Index(id)]).xyz;
        const uint3 blended = (weight * color + (65536 - weight) * previous + 32768) >> 16;
        // Byte history would stall short of the target; always advance a level.
        const int3 advance = sign(int3(color) - int3(previous)) * int3(blended == previous);
        color = weight > 0 ? uint3(int3(blended) + advance) : previous;
        alpha = 255;
    }
    if (Flag(16)) {
        const float2 offset = float2(id) - float2(Real(6), Real(7));
        const float distance = dot(offset, offset);
        if (distance <= Real(8)) {
            color = distance <= Real(9) ? uint3(255, 255, 255) : uint3(0, 0, 255);
            alpha = 255;
        }
    }
    return Pack(color, alpha);
}

// ---- Separable Gaussian: each group shares one fetch per covered pixel ----

groupshared uint blurLines[1856]; // kBlurLine * kGroup

uint Blur(int2 id, int2 local)
{
    const bool vertical = Flag(1);
    const int2 axis = vertical ? int2(0, 1) : int2(1, 0);
    const int along = vertical ? local.y : local.x;
    const int row = (vertical ? local.x : local.y) * kBlurLine;
    const int radius = min(Radius(), kMaxBlurRadius);
    const int2 first = id - axis * (along + radius);

    for (int i = along; i < kGroup + 2 * radius; i += kGroup) {
        blurLines[row + i] = Load(first + axis * i);
    }
    GroupMemoryBarrierWithGroupSync();

    const int center = row + along + radius;
    float4 sum = float(Word(kTable)) * float4(Unpack(blurLines[center]));
    for (int k = 1; k <= radius; ++k) {
        sum += float(Word(kTable + uint(k))) *
               float4(Unpack(blurLines[center - k]) + Unpack(blurLines[center + k]));
    }
    const uint4 result = (uint4(sum) + 32768) >> 16;
    return Pack(result.xyz, result.w);
}

// ---- Truncated box sums, radius 8..128 ----
//
// The windows of one 16-pixel line share a core of 2r-14 samples. Threads split
// that core and the two 15-sample ends, so cost per pixel is about r/8 loads.

groupshared uint2 boxCore[256];
groupshared uint2 boxLeft[256];
groupshared uint2 boxRight[256];

// Value and square of rounded luma, or of the auxiliary byte.
uint2 BoxSample(int2 position, bool auxiliary)
{
    if (any(position < 0) || any(position >= Size())) return uint2(0, 0);
    const uint pixel = source[Index(position)];
    const uint value = auxiliary ? pixel >> 24 : (Luma1000(Unpack(pixel).xyz) + 500) / 1000;
    return uint2(value, value * value);
}

void BoxPrepare(int2 id, int2 local, bool vertical)
{
    const int2 axis = vertical ? int2(0, 1) : int2(1, 0);
    const int along = vertical ? local.y : local.x;
    const int slot = (vertical ? local.x : local.y) * kGroup + along;
    const int radius = Radius();
    int2 first = id - axis * along;
    // An odd width leaves the last even column without its odd partner; the
    // idle thread beside it supplies the nearest odd column.
    if (vertical && first.x >= Size().x) first.x = Size().x - 2;

    uint2 core = uint2(0, 0);
    for (int i = kGroup - 1 - radius + along; i <= radius; i += kGroup) {
        core += BoxSample(first + axis * i, vertical);
    }
    boxCore[slot] = core;
    boxLeft[slot] = BoxSample(first + axis * (along - radius), vertical);
    boxRight[slot] = BoxSample(first + axis * (along + radius + 1), vertical);
    GroupMemoryBarrierWithGroupSync();
}

uint2 BoxSum(int along, int across)
{
    uint2 sum = uint2(0, 0);
    for (int i = 0; i < kGroup; ++i) {
        const int slot = across * kGroup + i;
        sum += boxCore[slot];
        if (i < along) sum += boxRight[slot];
        else if (i < kGroup - 1) sum += boxLeft[slot];
    }
    return sum;
}

uint BoxCount(int position, int extent)
{
    return uint(min(position + Radius(), extent - 1) - max(position - Radius(), 0) + 1);
}

// Auxiliary = row mean. With flag 1, odd columns hold twice the row's standard
// deviation instead; both vary slowly, so neighbours can share them.
uint BoxHorizontal(int2 id, int2 local)
{
    BoxPrepare(id, local, false);
    const uint2 sum = BoxSum(local.x, local.y);
    const uint count = max(BoxCount(id.x, Size().x), 1);
    uint auxiliary = (sum.x + count / 2) / count;
    if (Flag(1) && (id.x & 1) != 0) {
        const uint scatter = count * sum.y - sum.x * sum.x;
        auxiliary = min(uint(2.0 * sqrt(float(scatter)) / float(count) + 0.5), 255);
    }
    return (Load(id) & 0xffffff) | (auxiliary << 24);
}

// ---- Text clarity ----

uint Flatten(int2 id, int2 local)
{
    BoxPrepare(id, local, true);
    const float count = float(max(BoxCount(id.y, Size().y), 1));
    const float background = float(BoxSum(local.y, local.x).x) / (255.0 * count);
    const uint3 color = Unpack(Load(id)).xyz;
    const float luma = float(Luma1000(color)) / 255000.0;

    float corrected = saturate(luma + Real(6) * (Real(5) - background));
    if (luma > 0.94 && background < 0.91) {
        const float glare = saturate((luma - 0.94) / 0.06) * Real(7);
        corrected += glare * (min(background + 0.08, 0.94) - corrected);
    }
    return Pack(Round(float3(color) + (corrected - luma) * 255.0), 255);
}

// Sauvola ink. Total variance = variance of row means + mean of row variances.
uint InkMask(int2 id, int2 local)
{
    BoxPrepare(id, local, true);
    const uint2 means = BoxSum(local.y, local.x & ~1);
    const uint2 spreads = BoxSum(local.y, local.x | 1);
    const uint count = max(BoxCount(id.y, Size().y), 1);
    const float samples = float(count);
    const float variance = float(count * means.y - means.x * means.x) / (samples * samples) +
                           float(spreads.y) / (4.0 * samples);
    const uint pixel = Load(id);
    float luma = float(Luma1000(Unpack(pixel).xyz)) / 255000.0;
    float mean = float(means.x) / (255.0 * samples);
    if (Flag(1)) { // Light text: treat the inverted image as dark ink.
        luma = 1.0 - luma;
        mean = 1.0 - mean;
    }
    const float threshold = mean * (1.0 + Real(5) * (sqrt(variance) / 127.5 - 1.0));
    const float edge = saturate((luma - threshold + Real(6)) / (2.0 * Real(6)));
    const float ink = 1.0 - edge * edge * (3.0 - 2.0 * edge);
    return (pixel & 0xffffff) | (uint(ink * 255.0 + 0.5) << 24);
}

uint InkComposite(int2 id)
{
    const int radius = min(Radius(), 3);
    const bool dilate = Flag(1);
    uint ink = Load(id) >> 24;
    for (int y = -radius; y <= radius; ++y) {
        for (int x = -radius; x <= radius; ++x) {
            const uint value = Load(id + int2(x, y)) >> 24;
            ink = dilate ? max(ink, value) : min(ink, value);
        }
    }
    if (Flag(2) && abs(float(ink) / 255.0 - 0.5) < Real(7)) {
        // The previous output lies on the line between the displayed text
        // colors, so projecting onto it recovers the previous ink.
        const float3 paper = float3(Unpack(Word(9)).xyz);
        const float3 span = float3(Unpack(Word(8)).xyz) - paper;
        const float3 previous = float3(Unpack(history[Index(id)]).xyz) - paper;
        ink = uint(saturate(dot(previous, span) / dot(span, span)) * 255.0 + 0.5);
    }
    const uint3 foreground = Unpack(Word(5)).xyz;
    const uint3 background = Unpack(Word(6)).xyz;
    return Pack((foreground * ink + background * (255 - ink) + 127) / 255, 255);
}

// Edge-preserving denoise ahead of TextSharpen; keeps the ink byte.
uint Bilateral(int2 id)
{
    const uint pixel = Load(id);
    const float3 center = float3(Unpack(pixel).xyz);
    float3 sum = center;
    float weights = 1.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            if (x == 0 && y == 0) continue;
            const float3 color = float3(Unpack(Load(id + int2(x, y))).xyz);
            const float3 difference = color - center;
            const float weight = (x == 0 || y == 0 ? 0.78 : 0.61) *
                                 exp(-dot(difference, difference) / 2352.0);
            sum += color * weight;
            weights += weight;
        }
    }
    return Pack(Round(sum / weights), pixel >> 24);
}

uint TextSharpen(int2 id)
{
    uint3 sum = uint3(0, 0, 0);
    uint low = 255;
    uint high = 0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            const uint4 value = Unpack(Load(id + int2(x, y)));
            sum += value.xyz;
            low = min(low, value.w);
            high = max(high, value.w);
        }
    }
    const float3 center = float3(Unpack(Load(id)).xyz);
    float amount = Real(5);
    if (Flag(1)) amount *= float(high - low) / 255.0;
    const float3 detail = (center - float3(sum) / 9.0) * amount;
    return Pack(Round(center + clamp(detail, -28.0, 28.0)), 255);
}

// ---- CLAHE: 8x8 tile curves, 16 linear segments, 10-bit interior knots ----

float ClaheKnot(uint tile, uint knot)
{
    if (knot == 0) return 0.0;
    if (knot == 16) return 1.0;
    const uint index = tile * 15 + knot - 1;
    return float((Word(kTable + index / 3) >> ((index % 3) * 10)) & 1023) / 1023.0;
}

float ClaheCurve(int2 tile, uint segment, float fraction)
{
    const uint index = uint(tile.y * 8 + tile.x);
    return lerp(ClaheKnot(index, segment), ClaheKnot(index, segment + 1), fraction);
}

uint Clahe(int2 id)
{
    const uint3 color = Unpack(Load(id)).xyz;
    const float luma = float(Luma1000(color)) / 1000.0;
    const float level = (luma + 1.0) / 16.0;
    const uint segment = min(uint(level), 15);
    const float fraction = level - float(segment);

    const float2 grid = (float2(id) + 0.5) * 8.0 / float2(Size()) - 0.5;
    const float2 blend = grid - floor(grid);
    const int2 low = clamp(int2(floor(grid)), 0, 7);
    const int2 high = clamp(int2(floor(grid)) + 1, 0, 7);
    const float mapped =
        lerp(lerp(ClaheCurve(low, segment, fraction),
                  ClaheCurve(int2(high.x, low.y), segment, fraction), blend.x),
             lerp(ClaheCurve(int2(low.x, high.y), segment, fraction),
                  ClaheCurve(high, segment, fraction), blend.x), blend.y);
    return Pack(Round(float3(color) + mapped * 255.0 - luma), 255);
}

// ---- Spatial sharpening at native scale ----

// Rec. 709 luma in units of 1/2550000: whole numbers, so gradients are exact
// and every backend resolves equal gradients to the same edge direction.
static const float kNisUnit = 2550000.0;

float NisLuma(int2 position)
{
    const uint3 color = Unpack(Load(position)).xyz;
    return float(722 * color.x + 7152 * color.y + 2126 * color.z);
}

// NVScaler's directional filter at phase 0: its scaler tap is the center
// sample, leaving only the adaptive unsharp term.
float NisUnsharp(float a, float b, float center, float d, float e)
{
    a /= kNisUnit;
    b /= kNisUnit;
    center /= kNisUnit;
    d /= kNisUnit;
    e /= kNisUnit;
    const float falloff = 1.0 - saturate((center - Real(11)) * Real(12));
    const float limit = (falloff * Real(16) + Real(15)) * center;
    const float unsharp = clamp((Real(17) * (b + d) + Real(18) * center) *
                                (falloff * Real(14) + Real(13)), -limit, limit);
    const float before = max(max(a, b), center) - min(min(a, b), center);
    const float after = max(max(d, e), center) - min(min(d, e), center);
    const float ratio = max(before, after) / (min(before, after) + Real(10));
    return unsharp * (1.0 - saturate((ratio - Real(7)) * Real(8))) * Real(9);
}

uint Nis(int2 id)
{
    const float nw = NisLuma(id + int2(-1, -1));
    const float n = NisLuma(id + int2(0, -1));
    const float ne = NisLuma(id + int2(1, -1));
    const float w = NisLuma(id + int2(-1, 0));
    const float c = NisLuma(id);
    const float e = NisLuma(id + int2(1, 0));
    const float sw = NisLuma(id + int2(-1, 1));
    const float s = NisLuma(id + int2(0, 1));
    const float se = NisLuma(id + int2(1, 1));

    const float g0 = abs(nw + n + ne - sw - s - se);
    const float g45 = abs(w + nw + n - s - se - e);
    const float g90 = abs(nw + w + sw - ne - e - se);
    const float g135 = abs(w + sw + s - n - ne - e);
    const float straight = max(g0, g90);
    const float diagonal = max(g45, g135);
    const float threshold = Real(6) * kNisUnit;
    const bool useStraight = straight > min(g0, g90) * Real(5) && straight > threshold &&
                             straight > min(g45, g135);
    const bool useDiagonal = diagonal > min(g45, g135) * Real(5) && diagonal > threshold &&
                             diagonal > min(g0, g90);
    const float share = useStraight && useDiagonal ? straight / (straight + diagonal) : 1.0;

    float correction = 0.0;
    if (useStraight) {
        correction += share * (straight == g0
            ? NisUnsharp(NisLuma(id + int2(0, -2)), n, c, s, NisLuma(id + int2(0, 2)))
            : NisUnsharp(NisLuma(id + int2(-2, 0)), w, c, e, NisLuma(id + int2(2, 0))));
    }
    if (useDiagonal) {
        correction += (useStraight ? 1.0 - share : 1.0) * (diagonal == g45
            ? NisUnsharp(nw, (w + n) * 0.5, c, (s + e) * 0.5, se)
            : NisUnsharp(sw, (s + w) * 0.5, c, (e + n) * 0.5, ne));
    }
    return Pack(Round(float3(Unpack(Load(id)).xyz) + correction * 255.0), 255);
}

float SafeReciprocal(float value)
{
    return 1.0 / (abs(value) < 1.0e-8 ? (value < 0.0 ? -1.0e-8 : 1.0e-8) : value);
}

float RcasLobe(float low, float high, float center)
{
    return max(-min(low, center) * SafeReciprocal(4.0 * high),
               (1.0 - max(high, center)) * SafeReciprocal(4.0 * low - 4.0));
}

uint Rcas(int2 id)
{
    const float3 n = float3(Unpack(Load(id + int2(0, -1))).xyz) / 255.0;
    const float3 w = float3(Unpack(Load(id + int2(-1, 0))).xyz) / 255.0;
    const float3 c = float3(Unpack(Load(id)).xyz) / 255.0;
    const float3 e = float3(Unpack(Load(id + int2(1, 0))).xyz) / 255.0;
    const float3 s = float3(Unpack(Load(id + int2(0, 1))).xyz) / 255.0;
    const float3 low = min(min(n, w), min(e, s));
    const float3 high = max(max(n, w), max(e, s));
    float lobe = max(RcasLobe(low.x, high.x, c.x),
                     max(RcasLobe(low.y, high.y, c.y), RcasLobe(low.z, high.z, c.z)));
    lobe = clamp(lobe, -0.1875, 0.0) * Real(5);
    return Pack(Round((c + (n + w + e + s) * lobe) / (4.0 * lobe + 1.0) * 255.0), 255);
}

[numthreads(16, 16, 1)]
void main(uint3 dispatchId : SV_DispatchThreadID, uint3 groupThreadId : SV_GroupThreadID)
{
    const int2 id = int2(dispatchId.xy);
    const int2 local = int2(groupThreadId.xy);
    uint result = 0;
    // Threads outside the image still take part in the shared line fetches.
    switch (params[0].z) {
    case kPoint: result = PointStage(id); break;
    case kBlur: result = Blur(id, local); break;
    case kBoxHorizontal: result = BoxHorizontal(id, local); break;
    case kFlatten: result = Flatten(id, local); break;
    case kInkMask: result = InkMask(id, local); break;
    case kInkComposite: result = InkComposite(id); break;
    case kBilateral: result = Bilateral(id); break;
    case kTextSharpen: result = TextSharpen(id); break;
    case kClahe: result = Clahe(id); break;
    case kNis: result = Nis(id); break;
    case kRcas: result = Rcas(id); break;
    default: result = Load(id); break;
    }
    if (all(id < Size())) target[Index(id)] = result;
}
