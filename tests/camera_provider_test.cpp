// MGPU Bridge - camera provider self-test (M2, 2026-12-05). CPU only, no D3D, no game.
//
// WHY THIS EXISTS: the camera path's failure modes are all silent (identity matrices, a mirrored
// second view, a wrong screen size). Before trusting a run, the checks must be SEEN to reject a
// synthetic block. This builds a known SceneInfo from a known camera + projection, asserts the
// provider recovers it, then injects each fault and asserts the named rejection.
#include <cmath>
#include <cstdio>
#include <cstring>

#include "camera_provider.hpp"

// The provider publishes into the calibrator; the test only exercises the math.
namespace mgpu
{
namespace calibrator
{
struct cam;
bool publish_camera_external(const cam &) { return true; }
}   // namespace calibrator
}   // namespace mgpu

namespace
{
int g_fail = 0;

void expect(bool ok, const char *what)
{
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_fail;
}

void mul(const float *a, const float *b, float *o)   // row-major
{
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            o[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c] + a[r * 4 + 1] * b[1 * 4 + c] +
                           a[r * 4 + 2] * b[2 * 4 + c] + a[r * 4 + 3] * b[3 * 4 + c];
}

void make_scene(float *f, const float *w2v, const float *vp, const float *pos, float sw, float sh)
{
    std::memset(f, 0, 528);
    std::memcpy(f + 0, vp, 64);
    // transposeViewMat: t[c*4+r] = w2v[r*4+c], c<3; the translation is in .w of each row.
    for (int c = 0; c < 3; ++c)
        for (int r = 0; r < 4; ++r) f[16 + c * 4 + r] = w2v[r * 4 + c];
    // transposeViewInvMat: only .w of each row is read (the camera position).
    f[28 + 0] = 1.0f; f[28 + 5] = 1.0f; f[28 + 10] = 1.0f;
    f[28 + 3] = pos[0]; f[28 + 7] = pos[1]; f[28 + 11] = pos[2];
    f[92] = sw; f[93] = sh; f[94] = 1.0f / sw; f[95] = 1.0f / sh;
    f[98] = 0.01f;
}

void make_camera(float *w2v, float *proj, float *pos)
{
    const float yaw = 0.3f, pitch = 0.1f;
    const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
    // LH basis: right, up, forward (+Z looking direction), row-major view matrix.
    const float right[3] = { cy, 0.0f, -sy };
    const float up[3] = { -sy * sp, cp, -cy * sp };
    const float fwd[3] = { sy * cp, sp, cy * cp };
    pos[0] = 3.0f; pos[1] = 1.7f; pos[2] = -5.0f;
    for (int c = 0; c < 3; ++c)
    {
        w2v[0 * 4 + c] = right[c];
        w2v[1 * 4 + c] = up[c];
        w2v[2 * 4 + c] = fwd[c];
    }
    w2v[3] = 0.0f; w2v[7] = 0.0f; w2v[11] = 0.0f; w2v[15] = 1.0f;
    w2v[12] = -(pos[0] * right[0] + pos[1] * right[1] + pos[2] * right[2]);
    w2v[13] = -(pos[0] * up[0] + pos[1] * up[1] + pos[2] * up[2]);
    w2v[14] = -(pos[0] * fwd[0] + pos[1] * fwd[1] + pos[2] * fwd[2]);
    const float fov = 1.0f, aspect = 16.0f / 9.0f, zn = 0.01f, zf = 1000.0f;
    const float h = 1.0f / std::tan(fov * 0.5f), w = h / aspect;
    std::memset(proj, 0, 64);
    proj[0] = w; proj[5] = h; proj[10] = zf / (zf - zn); proj[11] = 1.0f; proj[14] = -(zn * zf) / (zf - zn);
}

bool near16(const float *a, const float *b, float eps)
{
    for (int i = 0; i < 16; ++i)
        if (std::fabs(a[i] - b[i]) > eps) return false;
    return true;
}
}   // namespace

int main()
{
    using namespace mgpu;
    const fsr2core::scene_info_layout layout{ 528u, 0u, 16u, 28u, 92u, 98u };
    float w2v[16], proj[16], pos[3], vp[16];
    make_camera(w2v, proj, pos);
    mul(w2v, proj, vp);
    float scene[132];
    make_scene(scene, w2v, vp, pos, 1920.0f, 1080.0f);

    camera::frame out{};
    const char *why = "";
    bool ok = camera::from_scene_info(scene, 132u, layout, 1920u, 1080u, out, &why);
    expect(ok, "accepts a known camera block");
    expect(out.layout == 1u, "reports the documented (columns-as-rows) reading");
    expect(out.w2v_ok && out.v2c_ok, "sets both matrix validity flags");
    expect(near16(out.world_to_view, w2v, 1e-4f), "recovers world-to-view");
    expect(near16(out.view_to_clip, proj, 1e-4f), "recovers view-to-clip = inverse(view) * viewProj");
    expect(std::fabs(out.pos[0] - pos[0]) < 1e-5f && std::fabs(out.pos[2] - pos[2]) < 1e-5f, "reads the camera position");

    // Fault 1: screenSize is not this frame's render size.
    float bad[132];
    std::memcpy(bad, scene, sizeof bad);
    bad[92] = 1280.0f; bad[94] = 1.0f / 1280.0f;
    why = "";
    expect(!camera::from_scene_info(bad, 132u, layout, 1920u, 1080u, out, &why) &&
               std::strstr(why, "screenSize") != nullptr,
           "rejects screenSize != render size, naming it");

    // Fault 2: mirrored second view (negative x scale in the projection).
    std::memcpy(bad, scene, sizeof bad);
    bad[0] = -bad[0];
    why = "";
    expect(!camera::from_scene_info(bad, 132u, layout, 1920u, 1080u, out, &why) &&
               std::strstr(why, "mirrored") != nullptr,
           "rejects the mirrored second view, naming it");

    // Fault 3: non-orthonormal view rotation (rebuild the scene from a perturbed view).
    float badw2v[16], badvp[16];
    std::memcpy(badw2v, w2v, sizeof badw2v);
    badw2v[0] *= 1.2f;
    mul(badw2v, proj, badvp);
    make_scene(bad, badw2v, badvp, pos, 1920.0f, 1080.0f);
    why = "";
    expect(!camera::from_scene_info(bad, 132u, layout, 1920u, 1080u, out, &why) &&
               std::strstr(why, "orthonormal") != nullptr,
           "rejects a non-orthonormal view, naming it");

    // Fault 4: a view*projection that is not a projection (x/y crosstalk).
    std::memcpy(bad, scene, sizeof bad);
    bad[0 + 1] = 0.5f;
    why = "";
    expect(!camera::from_scene_info(bad, 132u, layout, 1920u, 1080u, out, &why) &&
               std::strstr(why, "projection") != nullptr,
           "rejects a non-projection viewToClip, naming it");

    // Fault 5: too short a block.
    why = "";
    expect(!camera::from_scene_info(scene, 4u, layout, 1920u, 1080u, out, &why) &&
               std::strstr(why, "shorter") != nullptr,
           "rejects a short block, naming it");

    // Fault 6: no render size known yet must still validate the matrices (first frames).
    why = "";
    expect(camera::from_scene_info(scene, 132u, layout, 0u, 0u, out, &why), "accepts before the first render size is known");

    std::printf("%s: %d failure(s)\n", g_fail ? "FAIL" : "PASS", g_fail);
    return g_fail ? 1 : 0;
}
