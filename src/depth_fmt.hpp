// MGPU Bridge - the depth FORMAT CLASS table (2026-12-06).
//
// WHY THIS FILE EXISTS. Depth arrives in several numeric encodings, and the lane that carries it
// across the adapter is a container: it must reproduce the bytes exactly, and the texture the
// consumer reads must have the SAME numeric meaning. Until now the lane's texture format was taken
// from the ReShade tap (always R32_FLOAT), so a title whose own declared depth is 24-bit UNORM
// (R24G8_TYPELESS, KCD2) could never be copied: the format family refused it every frame.
//
// The fix is not "accept more formats into R32_FLOAT". That would be a semantic lie: 24-bit UNORM
// bits read as a float are not depth, and 2026-11-22 already judged that direction wrong. The fix is
// to classify the SOURCE by its numeric semantics and give each class its own lane format, so a
// class is copied into a container of the same class and nothing changes meaning.
//
// THE CLASS IS A PROPERTY OF THE SOURCE FORMAT, NEVER OF A TITLE. There is no game name, no numeric
// size and no title-specific branch below; `of_source()` is the whole table.
//
// MEASURED ON THIS BOX (2026-12-06, RTX 5070 Ti, D3D12, 30_experiments\DEPTHFMT_20261206):
//   GetCopyableFootprints(2560x1416):
//     39 R32_TYPELESS            -> footprint fmt 39, pitch 10240
//     40 D32_FLOAT               -> footprint fmt 40, pitch 10240
//     41 R32_FLOAT               -> footprint fmt 41, pitch 10240
//     19/20/21 (8 B/px family)   -> footprint fmt 39, pitch 10240   (the DEPTH PLANE only)
//     44 R24G8_TYPELESS          -> footprint fmt 39, pitch 10240
//     45 D24_UNORM_S8_UINT       -> footprint fmt 39, pitch 10240
//     46 R24_UNORM_X8_TYPELESS   -> footprint fmt 39, pitch 10240
//     53/54/55/56 (16-bit)       -> footprint fmt themselves, pitch 5120
//   Functional round trip: clear a 44 depth to 0.5 -> its footprint (39) -> lane texture 46 ->
//   readback: 0x00800000, unorm24 = 0.500000. The same word through a 41 lane reads as a denormal
//   (~1e-38), i.e. the semantic error this table exists to prevent.
//   A texture of 46 is legal (D3D12_RESOURCE_FLAG_NONE) and its SRV (46) is legal; 44 is typeless
//   (no SRV) and 45 is a depth format (no SRV), which is why the LANE format is 46, not 44/45.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

namespace mgpu
{
namespace depthfmt
{
enum cls : unsigned
{
    none = 0,
    f32,      // 32-bit float depth (39/40/41), and the depth plane of the 8-byte family (19/20/21)
    u24,      // 24-bit UNORM depth + 8-bit stencil (44/45/46)
    u16,      // 16-bit UNORM depth (53/54/56)
    f16,      // 16-bit float depth (53/55)
};

inline const char *name(cls c)
{
    switch (c)
    {
    case f32: return "F32";
    case u24: return "UNORM24";
    case u16: return "UNORM16";
    case f16: return "F16";
    default:  return "NONE";
    }
}

// Source format -> class. 53 (R16_TYPELESS) carries no semantics of its own; depth is UNORM in every
// title this project has measured, so u16 is the documented assumption and the caller logs it.
inline cls of_source(unsigned f)
{
    switch (f)
    {
    case 39u: case 40u: case 41u:                       return f32;   // R32_TYPELESS / D32_FLOAT / R32_FLOAT
    case 19u: case 20u: case 21u:                       return f32;   // 8-byte family, depth plane is float
    case 44u: case 45u: case 46u:                       return u24;   // R24G8 / D24S8 / R24_UNORM_X8
    case 53u: case 54u: case 56u:                       return u16;   // R16_TYPELESS / D16_UNORM / R16_UNORM
    case 55u:                                           return f16;   // R16_FLOAT
    default:                                            return none;
    }
}

// Lane (consumer texture) format -> class. The lane format is what the GPU-1 texture is created with.
inline cls of_lane(unsigned lane_fmt)
{
    switch (lane_fmt)
    {
    case 41u: return f32;
    case 46u: return u24;
    case 56u: return u16;
    case 55u: return f16;
    default:  return none;
    }
}

// The lane texture's format for a class. 24-bit uses 46 (R24_UNORM_X8_TYPELESS) because it is the
// concrete, SRV-able member of the family: 44 is typeless (GetDesc() cannot feed an SRV) and 45 is a
// depth format (no SRV either). The bytes are the same in all three; only the view differs.
inline unsigned lane_format(cls c)
{
    switch (c)
    {
    case f32: return 41u;
    case u24: return 46u;
    case u16: return 56u;
    case f16: return 55u;
    default:  return 0u;
    }
}

inline unsigned bytes_per_px(cls c)
{
    switch (c)
    {
    case u16: case f16: return 2u;
    default:            return 4u;
    }
}

// THE COPY GUARD. True only when a source of `src_fmt` can be copied into a lane of class `c` WITHOUT
// any format conversion: the lane's numeric meaning equals the source's. 53 is accepted for f16 as
// well because it is typeless and the caller cannot know; it is logged as an assumption.
inline bool can_copy(cls c, unsigned src_fmt)
{
    if (c == none) return false;
    if (c == f16 && src_fmt == 53u) return true;
    return of_source(src_fmt) == c;
}

// The two 16-bit typeless sources are ambiguous; the caller says so once instead of pretending.
inline bool source_semantics_assumed(unsigned src_fmt)
{
    return src_fmt == 53u;
}

// A normalised sample from a raw lane byte range, decoded according to the class. Used by the two
// depth gauges ([R244] polarity, [R811b] content), which must read the same lane the consumer reads.
inline double half_to_double(unsigned short h)
{
    const unsigned sign = (h >> 15) & 1u;
    const unsigned exp  = (h >> 10) & 0x1Fu;
    const unsigned mant = h & 0x3FFu;
    double v = 0.0;
    if (exp == 0u) v = (double)mant * 5.9604644775390625e-8;          // 2^-24
    else if (exp == 31u) v = (mant != 0u) ? 0.0 : 1.0;                // inf/nan -> 0 for a depth gauge
    else v = (1.0 + (double)mant / 1024.0) * std::ldexp(1.0, (int)exp - 15);
    return (sign != 0u) ? -v : v;
}

inline double sample(cls c, const unsigned char *base, unsigned x, unsigned y, unsigned pitch)
{
    const unsigned char *p = base + (size_t)y * (size_t)pitch + (size_t)x * (size_t)bytes_per_px(c);
    switch (c)
    {
    case f32:
    {
        float v = 0.0f;
        std::memcpy(&v, p, sizeof v);
        return (double)v;
    }
    case u24:
    {
        unsigned v = 0u;
        std::memcpy(&v, p, sizeof v);
        return (double)(v & 0xFFFFFFu) / 16777215.0;
    }
    case u16:
    {
        unsigned short v = 0u;
        std::memcpy(&v, p, sizeof v);
        return (double)v / 65535.0;
    }
    case f16:
    {
        unsigned short v = 0u;
        std::memcpy(&v, p, sizeof v);
        return half_to_double(v);
    }
    default:
        return 0.0;
    }
}

// Whether a class has a decoder (the gauges may sample it). All four do; 16-bit is unmeasured on a
// title and every probe line carries the class so a reader can see which one was sampled.
inline bool probe_supported(cls c) { return c != none; }

}   // namespace depthfmt
}   // namespace mgpu
