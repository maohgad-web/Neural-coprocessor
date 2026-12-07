// MGPU Bridge - camera provider (M2, 2026-12-05). See camera_provider.hpp for why this is a second
// SOURCE into the existing camera channel and not a second contract.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "camera_provider.hpp"
#include "calibrator.hpp"

namespace mgpu
{
namespace camera
{
namespace
{
bool finite16(const float *m)
{
    for (int i = 0; i < 16; ++i)
        if (!(m[i] == m[i]) || m[i] > 1.0e30f || m[i] < -1.0e30f) return false;
    return true;
}

// 4x4 inverse (row-major); false if singular. RE4DLSS upscaler.cpp:1022-1045, same pivoting.
bool inverse4(const float *m, float *out)
{
    float a[4][8];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 8; ++c) a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r ? 1.0f : 0.0f);
    for (int c = 0; c < 4; ++c)
    {
        int p = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[p][c])) p = r;
        if (std::fabs(a[p][c]) < 1e-12f) return false;
        if (p != c)
            for (int k = 0; k < 8; ++k) std::swap(a[p][k], a[c][k]);
        const float inv = 1.0f / a[c][c];
        for (int k = 0; k < 8; ++k) a[c][k] *= inv;
        for (int r = 0; r < 4; ++r)
        {
            if (r == c) continue;
            const float f = a[r][c];
            for (int k = 0; k < 8; ++k) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out[r * 4 + c] = a[r][c + 4];
    return true;
}

// A projection: no x/y crosstalk in row-vector form. RE4DLSS upscaler.cpp:1050-1054.
bool looks_like_projection(const float *p)
{
    const float s = std::fmax(std::fabs(p[0]), std::fabs(p[5]));
    return s > 0.05f && std::fabs(p[1]) < s * 1e-3f && std::fabs(p[2]) < s * 1e-3f &&
           std::fabs(p[4]) < s * 1e-3f && std::fabs(p[6]) < s * 1e-3f;
}

// RE4DLSS RtMatrices (upscaler.cpp:1056-1111): build world-to-view from transposeViewMat, then
// view-to-clip = inverse(world-to-view) * viewProjMat. `as_columns` = the reference's first
// reading (the name says the view matrix's columns are stored as rows).
bool build_matrices(const float *t, const float *vp, bool as_columns, float *w2v, float *v2c)
{
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
        {
            float v = (r == 3 && c == 3) ? 1.0f : 0.0f;
            if (c < 3 && r < 4) v = as_columns ? t[c * 4 + r] : (r < 3 ? t[r * 4 + c] : t[c * 4 + 3]);
            w2v[r * 4 + c] = v;
        }
    float inv[16];
    if (!inverse4(w2v, inv)) return false;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
        {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += inv[r * 4 + k] * vp[k * 4 + c];
            v2c[r * 4 + c] = sum;
        }
    return looks_like_projection(v2c);
}
}   // namespace

bool from_scene_info(const float *words, uint32_t word_count, const fsr2core::scene_info_layout &l,
                     uint32_t render_w, uint32_t render_h, frame &out, const char **why)
{
    *why = "";
    out = frame{};
    if (words == nullptr) return *why = "no constant buffer", false;
    if (word_count * 4u < l.bytes) return *why = "block shorter than the layout", false;

    // The reference's CheckSceneInfo gate: screenSize is the render size and is followed by its
    // reciprocal. Skipped only before the first cbFSR2 has told us the render size.
    if (render_w != 0u && render_h != 0u)
    {
        const float w = static_cast<float>(render_w), h = static_cast<float>(render_h);
        if (words[l.screen_size] != w || words[l.screen_size + 1u] != h)
            return *why = "screenSize is not this frame's render size", false;
        if (std::fabs(words[l.screen_size + 2u] * w - 1.0f) >= 1e-3f ||
            std::fabs(words[l.screen_size + 3u] * h - 1.0f) >= 1e-3f)
            return *why = "screenSize reciprocal is not 1/screenSize", false;
    }
    if (!(words[l.near_plane] > 0.0f)) return *why = "near plane is not positive", false;

    const float *t = words + l.view_transposed;
    const float *vp = words + l.view_proj;
    float w2v[16], v2c[16];
    // The reference remembers which reading worked and tries it first. We try the documented one
    // (columns as rows) first and fall back, and report which reading was used.
    if (build_matrices(t, vp, true, w2v, v2c)) out.layout = 1u;
    else if (build_matrices(t, vp, false, w2v, v2c)) out.layout = 2u;
    else return *why = "neither reading of transposeViewMat gives a projection", false;

    if (!finite16(v2c) || !finite16(w2v)) return *why = "matrix is not finite", false;

    // The rotation must be orthonormal.
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
        {
            float d = 0.0f;
            for (int k = 0; k < 3; ++k) d += w2v[i * 4 + k] * w2v[j * 4 + k];
            if (std::fabs(d - (i == j ? 1.0f : 0.0f)) > 5e-3f)
                return *why = "view rotation is not orthonormal", false;
        }

    // The mirrored second view (a scope) is drawn at the same size: its projection x scale is
    // negative. RE4DLSS CheckSceneInfo, upscaler.cpp:413-415.
    const float *tvi = words + l.view_inv_transposed;
    if (tvi[0] * vp[0] + tvi[4] * vp[4] + tvi[8] * vp[8] <= 0.05f)
        return *why = "mirrored second view (projection x scale not positive)", false;

    memcpy(out.world_to_view, w2v, sizeof out.world_to_view);
    memcpy(out.view_to_clip, v2c, sizeof out.view_to_clip);
    out.pos[0] = tvi[3];
    out.pos[1] = tvi[7];
    out.pos[2] = tvi[11];
    out.w2v_ok = true;
    out.v2c_ok = true;
    return true;
}

bool publish(const frame &f)
{
    if (!f.w2v_ok || !f.v2c_ok) return false;
    mgpu::calibrator::cam c{};
    memcpy(c.world_to_view, f.world_to_view, sizeof c.world_to_view);
    memcpy(c.view_to_clip, f.view_to_clip, sizeof c.view_to_clip);
    c.pos[0] = f.pos[0];
    c.pos[1] = f.pos[1];
    c.pos[2] = f.pos[2];
    c.w2v_ok = true;
    c.v2c_ok = true;
    c.lens_ok = false;
    c.basis_ok = false;
    c.src = 2u;   // 2 = a pass/SceneInfo camera (1 = the DLSS-G block)
    return mgpu::calibrator::publish_camera_external(c);
}
}   // namespace camera
}   // namespace mgpu
