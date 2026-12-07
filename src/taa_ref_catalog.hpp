// MGPU Bridge - REFramework's per-game/TDB data, as a runtime table (2026-12-06).
//
// THE TREASURE IS NOT THE UI: it is (a) which TDB a title runs, (b) the TDB's runtime layout,
// (c) the Scene reflection names, and (d) the velocity-decode branch. This header is the data layer
// for the RE Engine contract provider (src=5; peers: 1 NGX, 2 FFX, 3 FSR2 pass-hash, 4 legacy FSR2).
//
// SOURCE: REFramework pd-upscaler 8c209b1f: shared/sdk/GameIdentity.cpp, shared/sdk/Renderer.hpp,
// src/mods/TemporalUpscaler.cpp. The long-form evidence is
// 50_author_study/TAA/REFramework_A3_data_catalog_ZH.md and reframework_a3_catalog.csv.
//
// `verified` is the only claim that matters: only RE2 (TDB70) has been measured here (A3 probe:
// Scene 2953x1633 f19 depth / f13 velocity; A2: TAA pass 1476x830). Every other row is the source's
// statement, not a measurement. Do not turn an unverified row into a silent assumption.
#pragma once

#include <cstdint>
#include <cstring>

namespace mgpu
{
namespace taa
{
namespace ref
{

// One title's engine-layer data. Property names are the reflection names the bridge would read;
// they are identical across the RE Engine titles REFramework supports, which is why this is a table
// of TDBs and decode branches rather than a per-title offset soup.
struct game
{
    const char *name;          // lower-case, GameIdentity::game_name()
    const char *target;        // upper-case target name
    unsigned tdb;              // GameIdentity tdb_ver()
    bool packed_at;            // is_reengine_packed()/is_reengine_at()
    const char *regenny;       // per-title type library (nullptr when this checkout has none)
    bool upscaler;             // TemporalUpscaler's support list
    const char *depth_prop;    // Scene reflection name
    const char *mv_prop;
    const char *color_prop;
    const char *scene_info;
    unsigned mv_decode;        // 0 = raw f13 (TDB > 67), 1 = DMC5 conversion (TDB <= 67)
    bool verified;             // measured here, not just stated by the source
};

inline const game kGames[] = {
    // name      target  tdb  packed regenny      upscaler depth_prop       mv_prop         color_prop      scene_info  dec verified
    { "re2",     "RE2",    70, false, "re2_tdb70", true,  "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, true  },
    { "re3",     "RE3",    70, false, "re3",       true,  "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "re7",     "RE7",    70, false, "re7",       true,  "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "re4",     "RE4",    71, true,  "re4",       true,  "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "re8",     "RE8",    69, true,  "re8",       true,  "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "dmc5",    "DMC5",   67, false, nullptr,    true,  "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 1u, false },
    { "sf6",     "SF6",    71, true,  "sf6",       true,  "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "re9",     "RE9",    83, true,  "re9",       false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "dd2",     "DD2",    83, true,  "dd2",       false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "mhrise",  "MHRISE", 71, true,  "mhrise",    false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "mhwilds", "MHWILDS",81, true,  nullptr,    false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "mhstories3","MHSTORIES3",82,true,nullptr,   false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "starforce","STARFORCE",78,true,nullptr,     false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "pragmata","PRAGMATA",83,true,  nullptr,    false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "onimusha_wots","ONIMUSHA_WOTS",82,true,nullptr,false,"DepthStencilTex","VelocityTarget","HDRTarget","SceneInfo", 0u, false },
    { "onimusha2","ONIMUSHA2",74,true,nullptr,     false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "drdr",    "DRDR",   73, true,  nullptr,    false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "ggr",     "GGR",    69, true,  nullptr,    false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "gs456",   "GS456",  73, true,  nullptr,    false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    { "kunitsu", "KUNITSU",73, true,  nullptr,    false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 0u, false },
    // Legacy variants (source: the old per-game builds). Not in the universal build's roster.
    { "re2_legacy","RE2",  66, false, nullptr,    false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 1u, false },
    { "re3_legacy","RE3",  67, false, nullptr,    false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 1u, false },
    { "re7_legacy","RE7",  49, false, nullptr,    false, "DepthStencilTex", "VelocityTarget", "HDRTarget", "SceneInfo", 1u, false },
};

inline const game *find(const char *name)
{
    if (name == nullptr) return nullptr;
    for (const game &g : kGames)
        if (_stricmp(g.name, name) == 0) return &g;
    return nullptr;
}

// Exact TDB (the first match; use find() for a title whose legacy/modern split matters).
inline const game *find_tdb(unsigned tdb)
{
    for (const game &g : kGames)
        if (g.tdb == tdb) return &g;
    return nullptr;
}

}   // namespace ref
}   // namespace taa
}   // namespace mgpu
