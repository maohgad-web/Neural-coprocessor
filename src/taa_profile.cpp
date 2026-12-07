// MGPU Bridge - the TAA-line profile selector (2026-12-06). See taa_profile.hpp for the shape.
//
// THE ONE TITLE THIS BUILD CARRIES: re2. Its TAA resolve is ps=d91e76a9, a full-screen 3-vertex draw
// (G1 v5 + the A3 probe, 2026-12-06):
//   t1  depth   2953x1633  fmt=19  D32_FLOAT_S8X24_UINT
//   t4  velocity 2953x1633 fmt=13  R16G16B16A16_SNORM (modern RE Engine velocity; TDB70 = raw f13, DMC5 conversion only for TDB <= 67)
//   t2/t3 colour 2953x1633 fmt=26  R11G11B10_FLOAT (current + history; t2 is published, t3 logged)
//   t0  mask     2953x1633 fmt=61  BC4_UNORM (the TAA bias mask; logged only)
// The velocity is CLIP-SPACE: +render_w/2, -render_h/2 takes it to pixels (REFramework's
// update_motion_scale, :1506-1516). For TDB <= 67 it is DMC5-encoded; this title is TDB70, so it is raw f13 (no DMC5 decode).
#include "taa_profile.hpp"
#include "taa_ref_catalog.hpp"   // the REFramework per-game/TDB table; the RE2 row feeds this profile

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <vector>

#include "diag.hpp"
#include "mgpu_ini_parser.hpp"

namespace mgpu
{
namespace taa
{
namespace
{
bool equals_ci(const char *a, const char *b)
{
    for (; *a != 0 && *b != 0; ++a, ++b)
    {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        if (x != y) return false;
    }
    return *a == 0 && *b == 0;
}

// TaaProfile from mgpu.ini beside THIS module (the same idiom fsr2_profile.cpp uses).
void read_value(char *out, size_t cap)
{
    out[0] = '\0';
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm)) return;
    wchar_t mod[MAX_PATH] = {};
    if (GetModuleFileNameW(hm, mod, MAX_PATH) == 0) return;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return;
    slash[1] = 0;
    wchar_t path[MAX_PATH] = {};
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu.ini", mod);
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return;
    buf[got] = '\0';
    const char *v = mgpu::config::find(buf.data(), got, "TaaProfile");
    if (v == nullptr) return;
    while (*v == ' ' || *v == '\t') ++v;
    size_t n = 0;
    while (v[n] != 0 && v[n] != '\r' && v[n] != '\n' && v[n] != ' ' && v[n] != '\t' && v[n] != ';' && n + 1u < cap)
        ++n;
    memcpy(out, v, n);
    out[n] = '\0';
}

const data &re2()
{
    static const data d = [] {
        const ref::game *g = ref::find("re2");
        data x{};
        x.name = "re2";
        x.tdb = g != nullptr ? g->tdb : 70u;
        x.mv_decode = g != nullptr ? g->mv_decode : 0u;
        x.provider = 5u;   // the RE Engine provider, a peer of 1 NGX / 2 FFX / 3 FSR2 / 4 legacy FSR2
        x.pass_id = 0xd91e76a9u;   // the TAA resolve PS (G1 v5, 2026-12-06)
        x.depth_reg = 1u;
        x.mvec_reg = 4u;
        x.color_reg = 2u;
        x.color2_reg = 3u;
        x.mask_reg = 0u;
        x.mv_scale_x = 0.5f;
        x.mv_scale_y = -0.5f;
        x.depth_inverted = 0u;
        return x;
    }();
    return d;
}

const data kNone{};
}   // namespace

const data &pick()
{
    char value[32] = {};
    read_value(value, sizeof value);
    if (value[0] == '\0') return kNone;

    struct row { const char *key; const data &(*get)(); };
    static const row rows[] = { { "re2", &re2 } };
    for (const row &r : rows)
        if (equals_ci(value, r.key)) return r.get();

    char l[300];
    snprintf(l, sizeof l, "[MGPU][RTA] TaaProfile=\"%s\" is not a TAA profile this build carries (re2); "
             "the TAA route stays out. It does not fall back to another title's pass id.", value);
    mgpu::diag::warn(l);
    return kNone;
}

}   // namespace taa
}   // namespace mgpu


