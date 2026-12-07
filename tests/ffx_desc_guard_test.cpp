// A3 self-check (2026-12-08): every check of the FidelityFX descriptor guard must be SEEN to fire, and a sane
// descriptor must pass all of them. This is the offline half of the method's rule 1 ("a probe that has never
// been seen to report is not a probe"); the run's half is FfxDescTest=1 refusing a live frame.
//
// Builds without the add-on, the game, D3D12 or ReShade: the guard is arithmetic over parsed fields.
//   cl /nologo /std:c++17 /EHsc /I ..\src ffx_desc_guard_test.cpp
#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>

#include "ffx_desc_guard.hpp"

using namespace mgpu::altffx;

namespace
{
int g_fail = 0;

void expect(bool ok, const char *what)
{
    if (!ok)
    {
        ++g_fail;
        std::printf("  FAIL  %s\n", what);
    }
}

// A descriptor shaped like the one KCD2 hands the FFX 3.1 upscaler (the numbers are this project's measured
// run: 2560x1440-style render -> display, R16G16_FLOAT vectors, subpixel jitter). Used as the "must pass"
// baseline, so every check below differs from it in exactly one field.
desc_fields sane()
{
    desc_fields f{};
    f.color = 0x1000; f.depth = 0x2000; f.mvec = 0x3000; f.output = 0x4000;
    f.render_w = 2560; f.render_h = 1440;
    f.upscale_w = 3840; f.upscale_h = 2160;
    f.declared_upscale_w = 3840; f.declared_upscale_h = 2160;
    f.output_w = 3840; f.output_h = 2160;
    f.mvec_format = 18;   // FFX_API_SURFACE_FORMAT_R16G16_FLOAT (AMD enum; KCD2 measured)
    f.jitter_x = 0.3125f; f.jitter_y = -0.4375f;
    return f;
}

void expect_check(desc_check_id want, const char *what)
{
    const desc_fields f = sane();
    desc_check_id got = descriptor_fault(f, false);
    if (got != want)
    {
        ++g_fail;
        std::printf("  FAIL  %s: expected %s, got %s\n", what, check_name(want), check_name(got));
        return;
    }
    std::printf("  ok    %-28s -> %s\n", what, check_name(got));
}

void expect_named(desc_check_id want, const char *what, const desc_fields &f)
{
    const desc_check_id got = descriptor_fault(f, false);
    if (got != want)
    {
        ++g_fail;
        std::printf("  FAIL  %s: expected %s, got %s\n", what, check_name(want), check_name(got));
        return;
    }
    if (got == dc_count) std::printf("  ok    %-28s -> accepted\n", what);
    else                 std::printf("  ok    %-28s -> %s\n", what, check_name(got));
}
}   // namespace

int main()
{
    std::printf("A3 descriptor guard self-check\n");

    // ---- 1. the baseline passes ----------------------------------------------------------------
    {
        const desc_fields f = sane();
        const desc_check_id got = descriptor_fault(f, false);
        expect(got == dc_count, "a sane descriptor is accepted");
        std::printf("  %s  sane baseline              -> %s\n", got == dc_count ? "ok   " : "FAIL ", got == dc_count ? "accepted" : check_name(got));
    }

    // ---- 2. every real check fires, one field at a time ----------------------------------------
    { desc_fields f = sane(); f.color = 0;  expect_named(dc_color_null,  "colour resource missing", f); }
    { desc_fields f = sane(); f.depth = 0;  expect_named(dc_depth_null,  "depth resource missing", f); }
    { desc_fields f = sane(); f.mvec = 0;   expect_named(dc_mvec_null,   "vector resource missing", f); }
    { desc_fields f = sane(); f.output = 0; expect_named(dc_output_null, "output resource missing", f); }
    { desc_fields f = sane(); f.render_w = 0; expect_named(dc_render_zero, "render width zero", f); }
    { desc_fields f = sane(); f.render_h = 0; expect_named(dc_render_zero, "render height zero", f); }
    {
        desc_fields f = sane();
        f.upscale_w = 1920; f.upscale_h = 1080;                    // a downscale
        f.declared_upscale_w = 1920; f.declared_upscale_h = 1080;
        f.output_w = 1920; f.output_h = 1080;
        expect_named(dc_upscale_below_render, "upscale below render", f);
    }
    {
        desc_fields f = sane();
        f.output_w = 3839;                                          // one pixel narrower than declared
        expect_named(dc_output_extent_mismatch, "output extent mismatch", f);
    }
    {
        // [F2 2026-12-08] THE CREATE DESC'S CEILING IS ENFORCED, NOT JUST PRINTED. The dispatch renders
        // 2560x1440 / upscales to 3840x2160; a create that promised less is a title asking for a buffer it
        // never got.
        desc_fields f = sane();
        f.create_max_w = 1920; f.create_max_h = 1080;
        f.create_max_uw = 3840; f.create_max_uh = 2160;
        expect_named(dc_render_exceeds_create, "render above create max", f);
    }
    {
        desc_fields f = sane();
        f.create_max_w = 2560; f.create_max_h = 1440;
        f.create_max_uw = 1920; f.create_max_uh = 1080;
        expect_named(dc_upscale_exceeds_create, "upscale above create max", f);
    }
    { desc_fields f = sane(); f.jitter_x = 1.5f;  expect_named(dc_jitter_out_of_range, "jitter x > 1", f); }
    { desc_fields f = sane(); f.jitter_y = -1.5f; expect_named(dc_jitter_out_of_range, "jitter y < -1", f); }
    {
        desc_fields f = sane();
        f.jitter_x = std::nanf("");
        expect_named(dc_jitter_out_of_range, "jitter NaN", f);
    }
    {
        // AMD's enum value 10 is R8G8B8A8_UNORM: a colour format in the vector slot is exactly what the
        // DXGI-numbered whitelist would have accepted (it thought 10 was R16G16B16A16_FLOAT).
        desc_fields f = sane();
        f.mvec_format = 10;
        expect_named(dc_mvec_format_unknown, "vector format 10 (RGBA8)", f);
    }
    {
        // ... and the numbers the OLD DXGI-numbered whitelist accepted must now be refused, including the one
        // DXGI calls R16G16_FLOAT (34) - which is not 18 in AMD's numbering, i.e. the exact bug that fired.
        const unsigned was_accepted[] = {16u, 34u, 35u, 37u};
        const char *why[] = {"R11G11B10_FLOAT", "not an FFX format", "not an FFX format", "not an FFX format"};
        for (int i = 0; i < 4; ++i)
        {
            desc_fields f = sane();
            f.mvec_format = was_accepted[i];
            const desc_check_id got = descriptor_fault(f, false);
            if (got != dc_mvec_format_unknown)
            {
                ++g_fail;
                std::printf("  FAIL  old DXGI-numbered value %u must be refused, got %s\n", was_accepted[i], check_name(got));
            }
            else std::printf("  ok    %-28s -> mvec-format-unknown (%s)\n",
                             (std::string("DXGI-era value ") + std::to_string(was_accepted[i])).c_str(), why[i]);
        }
    }

    // ---- 3. the shapes that must NOT be refused ------------------------------------------------
    {
        desc_fields f = sane();
        f.declared_upscale_w = 0; f.declared_upscale_h = 0;          // "assumed maxUpscaleSize otherwise"
        f.upscale_w = f.output_w; f.upscale_h = f.output_h;
        f.mvec_format = 6;                                           // R32G32_FLOAT
        f.jitter_x = -1.0f; f.jitter_y = 1.0f;                       // the inclusive ends of the range
        expect_named(dc_count, "unstated upscale + edges", f);
    }
    {
        desc_fields f = sane();
        f.render_w = 1920; f.render_h = 1080;                        // dynamic resolution below max
        f.mvec_format = 4;                                           // R16G16B16A16_FLOAT
        expect_named(dc_count, "render below display", f);
    }
    {
        desc_fields f = sane();
        f.mvec_format = 18;                                          // R16G16_FLOAT (the measured one)
        expect_named(dc_count, "vector format 18", f);
    }
    {
        // [F2 2026-12-08] the ceiling only rejects ABOVE it: a title running under its own create max
        // (dynamic resolution) must pass, and an absent create (0/0) must leave both checks silent -
        // refusing on an absence would be a gate invented from a missing measurement.
        desc_fields f = sane();
        f.create_max_w = 3840; f.create_max_h = 2160;
        f.create_max_uw = 3840; f.create_max_uh = 2160;
        expect_named(dc_count, "under the create maxes", f);
    }
    {
        desc_fields f = sane();
        f.render_w = 1920; f.render_h = 1080;                        // below everything
        f.create_max_w = 2560; f.create_max_h = 1440;                // exactly the sane baseline's render
        f.create_max_uw = 3840; f.create_max_uh = 2160;
        expect_named(dc_count, "create max stated, under it", f);
    }

    // ---- 4. the injection is its own id and never bends a real check ---------------------------
    {
        const desc_fields f = sane();
        const desc_check_id got = descriptor_fault(f, true);
        expect(got == dc_injected, "FfxDescTest injects its own id");
        std::printf("  %s  injection                   -> %s\n", got == dc_injected ? "ok   " : "FAIL ",
                    got == dc_injected ? "injected (not a real check)" : check_name(got));
    }
    {
        // ... and a real fault is still reported as that fault when the injection is off.
        desc_fields f = sane();
        f.depth = 0;
        expect(descriptor_fault(f, false) == dc_depth_null, "injection off: real faults still name themselves");
        expect(descriptor_fault(f, true) == dc_injected, "injection on: the injected id wins");
    }

    // ---- 5. every id has a distinct name ------------------------------------------------------
    {
        for (int i = 0; i < (int)dc_count; ++i)
        {
            const char *n = check_name((desc_check_id)i);
            expect(n != nullptr && n[0] != '\0', "every check id has a name");
            for (int j = i + 1; j < (int)dc_count; ++j)
                expect(std::strcmp(n, check_name((desc_check_id)j)) != 0, "check names are distinct");
        }
        std::printf("  ok    %d check ids, all named, all distinct\n", (int)dc_count);
    }

    // ---- 6. the AMD surface-format names the log lines print ---------------------------------
    // These are the three the KCD2 dispatch declared, plus the one the refusal named. If AMD renumbers its
    // enum, the log would start printing a name that no longer matches the number's meaning - this pins it.
    {
        struct { unsigned v; const char *want; } cases[] = {
            {4u,  "R16G16B16A16_FLOAT"},
            {8u,  "R32_UINT"},
            {18u, "R16G16_FLOAT"},
            {6u,  "R32G32_FLOAT"},
        };
        for (const auto &c : cases)
        {
            const char *got = surface_format_name(c.v);
            if (std::strcmp(got, c.want) != 0)
            {
                ++g_fail;
                std::printf("  FAIL  surface_format_name(%u) = %s, expected %s\n", c.v, got, c.want);
            }
            else std::printf("  ok    FFX surface format %-3u       -> %s\n", c.v, got);
        }
    }

    std::printf(g_fail == 0 ? "RESULT: PASS (%d failures)\n" : "RESULT: FAIL (%d failures)\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
