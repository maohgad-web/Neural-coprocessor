// mvec_extract.cpp - R280. See mvec_extract.hpp and MVEC_D3D12_LEDGER.md.
//
// Thread notes. The barrier event fires on whatever thread the engine records
// on; the staging copy is taken with one compare-exchange (one thread wins
// per frame) and records only barriers and a copy on the engine's list.
// finish_effects runs on the game's render thread: our own list is recorded
// and executed there, once per frame, with our own objects. One mutex guards
// the candidate table; the report lines go through mgpu::diag (the queue).

#include "mvec_extract.hpp"
#include "diag.hpp"
#include "gpu1_context.hpp"   // ui_ini_read, ui_ini_write
#include "calibrator.hpp"     // game_ngx_init_seen: a contract title never enters
#include "probe.hpp"          // mvec_offer / mvec_defer (R280: two additive calls)

#include <reshade.hpp>
#include <windows.h>          // R308: GetAsyncKeyState, GetForegroundWindow (the sweep's keys)
#include <d3d12.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace mgpu::mvec_extract
{
namespace
{
    // ---- the candidate table (the R279 signature, four-channel only) ----
    struct entry
    {
        unsigned long long handle = 0;
        unsigned w = 0, h = 0, fmt = 0;
        unsigned long long born = 0, died = 0, to_rt = 0, to_uav = 0, to_srv = 0, last_state = 0;
        unsigned long long win_w = 0, win_s = 0, streak = 0;   // writes/reads at the last check, consecutive good windows
        unsigned long long rt_srv = 0, uav_srv = 0;            // R307: RT -> SRV and UAV -> SRV edges, apart
        unsigned levels = 1, layers = 1;                        // R308: mip levels / array layers at creation (the sweep copies mip 0)
    };
    // R308: the table has MAX_SWEEP slots; R280's own path uses the first MAX of them, as
    // before (g_cap = MAX). Only the sweep (MVecSweep=1) raises g_cap to MAX_SWEEP: it admits
    // every two- and four-channel format, so it needs the room. Fixed size, no growth.
    const unsigned MAX = 64, MAX_SWEEP = 256;
    entry g_t[MAX_SWEEP];
    unsigned g_cap = MAX;
    std::mutex g_cs;

    std::atomic<bool> g_on{false};        // registered
    std::atomic<bool> g_live{true};       // not inert (no contract seen, not depth-only)
    void *g_dev = nullptr;                // the game's native device (identity)
    ID3D12Device *g_d3d = nullptr;        // the same, as D3D12
    unsigned g_w = 0, g_h = 0;
    std::atomic<unsigned long long> g_frame{0};
    int g_want_fmt = 0;                   // MVecExtract=<fmt> (learned) or 0 (decide by signature)

    // ---- the chosen source and the per-frame hand-off ----
    std::atomic<unsigned long long> g_src{0};     // the G-buffer target we extract from
    unsigned g_src_fmt = 0;
    bool g_src_rt = true;                 // the source is written as RT (copy at RT->SRV) or only as UAV (UAV->SRV)
    bool g_deferring = false;             // the probe holds its pick for us (released at build, give-up or inert)
    unsigned g_active_windows = 0;        // R280b: windows in which SOME candidate was written - the give-up clock (not wall frames)
    bool g_last_written = false;          // R280j: the last decision window saw a candidate written
    reshade::api::device *g_api_dev = nullptr;   // ReShade's device, for destroy_resource at shutdown
    // R280p (0.3.1): a target that leaves the transport (inert, resize) is WITHDRAWN at
    // once and DESTROYED later. Its last copy into the slot (the R277 tap, on ReShade's
    // list) can still be on the game's queue in the frame that tears it down, and
    // release_objects() waits only for our own list. GRAVE_FRAMES rendered frames is
    // past any frame latency the swap chain allows. Game render thread only.
    const unsigned long long GRAVE_FRAMES = 8ull;
    struct grave { reshade::api::resource r; unsigned long long due; };
    grave g_grave[4] = {};
    std::atomic<unsigned long long> g_staged_frame{~0ull};   // frame whose staging copy was recorded
    std::atomic<unsigned long long> g_copy_taken{0};        // frame of the last copy (R280d: every edge, last wins)
    std::atomic<unsigned> g_edges_frame{0};                  // R280d: copy edges seen this frame
    std::atomic<int> g_edge_first{0};                        // R280e: the judge's choice - 1 = hold the FIRST write edge of the frame, 0 = the last
    unsigned long long g_hist[3] = {};                       // R280d: frames with 1 / 2 / 3+ edges (finish_effects thread only)

    // ---- our objects on the game device ----
    ID3D12Resource *g_staging = nullptr;      // same format as the source, scene size
    ID3D12Resource *g_target = nullptr;       // R16G16_FLOAT, scene size: the virtual velocity target
    reshade::api::resource g_target_api = { 0 };
    ID3D12RootSignature *g_rs = nullptr;
    ID3D12PipelineState *g_pso = nullptr;
    ID3D12DescriptorHeap *g_heap = nullptr;
    ID3D12CommandAllocator *g_alloc[2] = {};
    ID3D12GraphicsCommandList *g_list = nullptr;
    ID3D12Fence *g_fence = nullptr;
    HANDLE g_fence_ev = nullptr;
    unsigned long long g_fence_v = 0;
    unsigned g_parity = 0;
    bool g_objects_ok = false, g_objects_tried = false;
    D3D12_RESOURCE_STATES g_target_state = D3D12_RESOURCE_STATE_COMMON;
    unsigned long long g_extracted = 0;
    bool g_zeroed = false;                // R280g: the target holds zeros (no source write this frame)
    // R280h: a size change is a PENDING reset that runs only once the new size has
    // been in force for RESET_SETTLE frames; a return to the old size cancels it.
    // RESET_MAX resets in a session = a title that recreates its chain at changing
    // sizes: extraction goes dormant for the session (no cost from there).
    // R280i: the bound is a 5-minute WINDOW, not the session. 4 resets inside 5 minutes
    // -> dormant for 5 minutes (no lock, no copy, no compute, no decision), then back.
    // 4 dormancies in a session -> off for the session. A player trying a few
    // resolutions over an evening never hits it; a title that thrashes pays at most
    // 4 rebuilds per 5 minutes, then nothing.
    const unsigned RESET_SETTLE = 120u, RESET_MAX = 4u, DORMANT_MAX = 4u;
    const unsigned long long WINDOW_MS = 5ull * 60ull * 1000ull;
    unsigned g_pend_w = 0, g_pend_h = 0;
    unsigned long long g_pend_since = 0;
    unsigned long long g_reset_ms[4] = {};      // tick of each reset in the window (ring)
    unsigned g_reset_n = 0, g_reset_i = 0;      // resets recorded, ring index
    unsigned g_cur_w = 0, g_cur_h = 0;          // the chain's size as last seen by init (also while dormant)
    unsigned long long g_dormant_until = 0;     // tick the dormancy lifts (0 = not dormant)
    unsigned g_dormancies = 0;
    bool g_dormant = false;                     // off for the session (DORMANT_MAX reached)

    const char *kExtractHLSL =
        "Texture2D<float4> src : register(t0);\n"
        "RWTexture2D<float2> dst : register(u0);\n"
        "cbuffer C : register(b0) { uint W; uint H; uint pad0; uint pad1; };\n"
        "[numthreads(8,8,1)]\n"
        "void main(uint3 id : SV_DispatchThreadID)\n"
        "{\n"
        "    if (id.x >= W || id.y >= H) return;\n"
        "    float4 v = src.Load(int3(id.xy, 0));\n"   // SNORM/UNORM/FLOAT decoded by the view
        "    dst[id.xy] = (pad0 != 0u) ? float2(0.0, 0.0) : v.xy;\n"
        "}\n";

    bool is_game(reshade::api::device *d)
    {
        return d != nullptr && reinterpret_cast<void *>(static_cast<uintptr_t>(d->get_native())) == g_dev;
    }
    bool four_ch16(unsigned f) { return f == 10 || f == 11 || f == 13; }   // RGBA16 FLOAT / UNORM / SNORM

    // =====================================================================
    // R307: THE SWEEP. MVecSweep=1 - a TEST MODE for the private test repo,
    // off by default; with the key absent nothing below runs.
    //
    // Every buffer the engine writes and reads every frame at half to full
    // scene size - two-channel (R32G32 / R16G16 / R8G8, integer formats
    // included) and four-channel 16-bit (read as .xy and as .zw) - is fed in
    // turn through R280's machinery: copied at the engine's own write->read
    // edge into a staging copy of its own size and format, converted by one
    // compute pass into the fixed RG16F scene-size target the transport is
    // armed on. The transport never changes, so every buffer can be tried in
    // one launch. Each setting is held MVecSweepSeconds (default 15) and then
    // the next one runs; after the last, the list is taken again and the
    // sweep starts over. Units and signs are NOT swept: the R258 warp test on
    // GPU 1 tries all twelve (uv, ndc, px x four signs) on every probe and
    // gpu1_context logs a score per setting ([R307] SWEEP result) - the one
    // whose vectors explain the picture's motion scores lowest.
    // Settings per buffer: decode raw, and centred (UNORM x*2-1, UINT x-mid)
    // for UNORM / UINT formats; for a buffer smaller than the scene, also
    // scaled by scene/buffer size (vectors in the buffer's own pixels).
    //
    // R308. Far Cry 6: R307 fed 5 buffers while the census showed more written
    // and read every frame. R307 refused any texture with more than one mip
    // level, and every buffer it missed had the write pattern of a mip chain
    // (RT then compute, or two RT writes a frame) - inferred, the census does
    // not log mip counts; the pass lines now do. The sweep now: admits mip
    // chains and arrays and copies mip 0 of layer 0 only, with barriers on
    // subresource 0 only; admits every four-channel format (8, 10, 16 and 32
    // bit); holds up to 256 table entries (R280's own path keeps 64); runs a
    // pass two-channel first; logs, per pass, the band buffers written but not
    // in the list and the admissions refused. Risk, not measured: at an edge
    // the engine made on a mip other than 0, mip 0 may not be in the state
    // this edge names, and the subresource-0 barrier would then be wrong on
    // the game's list. Test mode only. The KEYS (game in front):
    // CTRL+ALT+PAGEDOWN next setting, CTRL+ALT+PAGEUP previous, CTRL+ALT+END
    // marks the setting in force in the log and holds it; END again resumes.
    // =====================================================================
    bool two_ch(unsigned f) { return (f >= 15u && f <= 18u) || (f >= 33u && f <= 38u) || (f >= 48u && f <= 52u); }
    // R308: every four-channel format, for the sweep only (R280's own path stays four_ch16):
    // R32G32B32A32 1-4, R16G16B16A16 9-14, R10G10B10A2 23-24, R8G8B8A8 27-28 and 30-32.
    bool four_ch_sweep(unsigned f) { return (f >= 1u && f <= 4u) || (f >= 9u && f <= 14u) || f == 23u || f == 24u || f == 27u || f == 28u || (f >= 30u && f <= 32u); }
    bool is_unorm(unsigned f) { return f == 35u || f == 49u || f == 11u || f == 24u || f == 28u; }
    bool is_uint(unsigned f)  { return f == 17u || f == 36u || f == 50u || f == 3u || f == 12u || f == 30u; }
    bool is_sint(unsigned f)  { return f == 18u || f == 38u || f == 52u || f == 4u || f == 14u || f == 32u; }
    // TYPELESS -> the FLOAT / UNORM of the family (R308: the four-channel families too)
    unsigned typed(unsigned f)
    {
        switch (f) { case 15u: return 16u; case 33u: return 34u; case 48u: return 49u;
                     case 1u: return 2u; case 9u: return 10u; case 23u: return 24u; case 27u: return 28u; default: return f; }
    }
    unsigned uint_mid(unsigned f) { return (f == 50u || f == 30u) ? 128u : ((f == 17u || f == 3u) ? 0x80000000u : 32768u); }
    // R308: the order a pass runs in - two-channel first, then 16-bit four-channel, then the rest.
    unsigned sw_class(unsigned f) { return two_ch(f) ? 0u : (four_ch16(f) ? 1u : 2u); }

    const char *kSweepHLSL[3] = {
        // 0: float / unorm / snorm (the view decodes)
        "Texture2D<float4> src : register(t0);\n"
        "RWTexture2D<float2> dst : register(u0);\n"
        "cbuffer C : register(b0) { uint W; uint H; uint SW; uint SH; uint Z; uint DEC; uint CH; uint MID; float KX; float KY; uint P0; uint P1; };\n"
        "[numthreads(8,8,1)]\n"
        "void main(uint3 id : SV_DispatchThreadID)\n"
        "{\n"
        "    if (id.x >= W || id.y >= H) return;\n"
        "    if (Z != 0u) { dst[id.xy] = float2(0.0, 0.0); return; }\n"
        "    uint2 s = uint2(min((id.x * SW) / W, SW - 1u), min((id.y * SH) / H, SH - 1u));\n"
        "    float4 v = src.Load(int3(s, 0));\n"
        "    float2 o = (CH != 0u) ? v.zw : v.xy;\n"
        "    if (DEC != 0u) o = o * 2.0 - 1.0;\n"
        "    dst[id.xy] = float2(o.x * KX, o.y * KY);\n"
        "}\n",
        // 1: uint
        "Texture2D<uint4> src : register(t0);\n"
        "RWTexture2D<float2> dst : register(u0);\n"
        "cbuffer C : register(b0) { uint W; uint H; uint SW; uint SH; uint Z; uint DEC; uint CH; uint MID; float KX; float KY; uint P0; uint P1; };\n"
        "[numthreads(8,8,1)]\n"
        "void main(uint3 id : SV_DispatchThreadID)\n"
        "{\n"
        "    if (id.x >= W || id.y >= H) return;\n"
        "    if (Z != 0u) { dst[id.xy] = float2(0.0, 0.0); return; }\n"
        "    uint2 s = uint2(min((id.x * SW) / W, SW - 1u), min((id.y * SH) / H, SH - 1u));\n"
        "    uint4 v = src.Load(int3(s, 0));\n"
        "    float2 o = float2((CH != 0u) ? v.zw : v.xy);\n"
        "    if (DEC != 0u) o = o - float(MID);\n"
        "    dst[id.xy] = float2(o.x * KX, o.y * KY);\n"
        "}\n",
        // 2: sint
        "Texture2D<int4> src : register(t0);\n"
        "RWTexture2D<float2> dst : register(u0);\n"
        "cbuffer C : register(b0) { uint W; uint H; uint SW; uint SH; uint Z; uint DEC; uint CH; uint MID; float KX; float KY; uint P0; uint P1; };\n"
        "[numthreads(8,8,1)]\n"
        "void main(uint3 id : SV_DispatchThreadID)\n"
        "{\n"
        "    if (id.x >= W || id.y >= H) return;\n"
        "    if (Z != 0u) { dst[id.xy] = float2(0.0, 0.0); return; }\n"
        "    uint2 s = uint2(min((id.x * SW) / W, SW - 1u), min((id.y * SH) / H, SH - 1u));\n"
        "    int4 v = src.Load(int3(s, 0));\n"
        "    float2 o = float2((CH != 0u) ? v.zw : v.xy);\n"
        "    dst[id.xy] = float2(o.x * KX, o.y * KY);\n"
        "}\n" };

    bool g_sweep = false;                       // MVecSweep=1, read once at init
    unsigned long long g_sweep_ms = 15000ull;   // MVecSweepSeconds
    // R311: MVecPin=<fmt>,<w>,<h>,<mips>,<dec>,<chan>,<pxk> - the setting CTRL+ALT+END marked in a sweep,
    // written back by that mark together with MVecSweep=0. With the key present (and no sweep) the sweep
    // machinery runs in PIN mode: the one setting that matches, held, no auto-advance, no hotkeys, no
    // R280 source pick of its own. The transport, the tap and the judge see exactly what the sweep fed.
    bool g_pin = false, g_pin_bound = false;
    unsigned g_pin_fmt = 0, g_pin_w = 0, g_pin_h = 0, g_pin_levels = 0, g_pin_dec = 0, g_pin_chan = 0, g_pin_pxk = 0;
    unsigned g_pin_lists = 0;                   // lists built without a match (gives up at PIN_LISTS)
    const unsigned PIN_LISTS = 20u;             // 20 lists x 30 frames
    struct sw_cand { unsigned long long h; unsigned w, hh, fmt; bool rt; unsigned levels, layers; unsigned long long wr, rd; };   // R308: levels, layers; [N2-e] wr/rd
    struct sw_combo { unsigned cand, dec, chan, pxk; };   // dec 0 raw 1 centred; chan 0 xy 1 zw; pxk 1 = scaled by scene/buffer size
    const unsigned SW_CAND_MAX = 48, SW_COMBO_MAX = 256;   // R308: 24 / 128 before - every format now
    // R308: admission refusals in the sweep, said once per pass (on_init_resource, any thread).
    std::atomic<unsigned> g_sw_rej_msaa{0}, g_sw_rej_full{0};
    // R308: the keys. CTRL+ALT+PAGEDOWN next setting, CTRL+ALT+PAGEUP previous, CTRL+ALT+END
    // marks the setting in force and holds it (no auto-advance) until a key moves on; END again
    // resumes. Polled on the game's render thread, press edges only, game in front.
    bool g_sw_hold = false;
    bool g_k_next = false, g_k_prev = false, g_k_mark = false;
    char g_sw_desc[320] = {};                   // the setting in force, for the MARK line
    sw_cand g_sc[SW_CAND_MAX]; unsigned g_sc_n = 0;
    sw_combo g_cb[SW_COMBO_MAX]; unsigned g_cb_n = 0, g_cb_i = 0;
    unsigned g_sw_id = 0;                       // setting number, handed to gpu1 (its [R307] result lines carry it)
    unsigned g_sw_pass = 0;
    unsigned long long g_sw_t0 = 0, g_sw_frames = 0, g_sw_staged = 0;
    unsigned g_sw_settle = 0;                   // frames forced to zero after a switch
    bool g_sw_built = false, g_sw_tried = false;
    ID3D12RootSignature *g_sw_rs = nullptr;
    ID3D12PipelineState *g_sw_pso[3] = {};
    unsigned g_sw_fam = 0;                      // pso in force
    unsigned g_sw_const[12] = {};
    // The (source, staging) pair the barrier handler copies with, published as ONE index so a
    // game thread never pairs a new source with an old staging (copy_resource needs the pair to
    // match). Four slots: a slot is reused four switches later, long after any copy recorded with it.
    struct sw_pair { unsigned long long src; ID3D12Resource *staging; bool rt; bool sub0; };   // R308: sub0 = mip 0 only (a mip chain or array)
    sw_pair g_pairs[4] = {};
    std::atomic<int> g_pair_cur{-1};
    std::atomic<unsigned long long> g_sw_staged_frame{~0ull};

    DXGI_FORMAT srv_format(unsigned f)
    {
        return f == 10 ? DXGI_FORMAT_R16G16B16A16_FLOAT : (f == 11 ? DXGI_FORMAT_R16G16B16A16_UNORM : DXGI_FORMAT_R16G16B16A16_SNORM);
    }

    entry *find(unsigned long long h)
    {
        for (unsigned i = 0; i < g_cap; ++i) if (g_t[i].handle == h && g_t[i].died == 0) return &g_t[i];
        return nullptr;
    }

    // ---- events ----
    void on_init_resource(reshade::api::device *device, const reshade::api::resource_desc &desc,
                          const reshade::api::subresource_data *, reshade::api::resource_usage,
                          reshade::api::resource res)
    {
        if (!g_live.load(std::memory_order_relaxed) || g_dormant_until != 0 || !is_game(device)) return;   // R280i
        if (desc.type != reshade::api::resource_type::texture_2d) return;
        const unsigned fmt = static_cast<unsigned>(desc.texture.format);
        // R280l: admitted within the scene band (half to full of the chain, any order of
        // creation vs. chain resize - RE4-X7); the DECISION requires the exact scene size.
        if (!(four_ch16(fmt) || (g_sweep && (two_ch(fmt) || four_ch_sweep(fmt)))) || g_w == 0 || g_h == 0) return;   // R307/R308: the sweep takes every two- and four-channel format
        // R308: mip chains and arrays are admitted in the sweep (it copies mip 0 of layer 0 only; R307
        // refused them, and every buffer it missed on Far Cry 6 had the write pattern of one).
        // Multisampled ones are not - there is no copy into a one-sample staging - and are counted.
        if (g_sweep && desc.texture.samples > 1) { g_sw_rej_msaa.fetch_add(1u, std::memory_order_relaxed); return; }
        if (desc.texture.width * 2u < g_w || desc.texture.width > g_w + g_w / 50u || desc.texture.height * 2u < g_h || desc.texture.height > g_h + g_h / 50u) return;
        std::lock_guard<std::mutex> lk(g_cs);
        entry *slot = nullptr;
        for (unsigned i = 0; i < g_cap && slot == nullptr; ++i) if (g_t[i].handle == 0 || g_t[i].died != 0) slot = &g_t[i];
        if (slot == nullptr) { if (g_sweep) g_sw_rej_full.fetch_add(1u, std::memory_order_relaxed); return; }
        *slot = entry{};
        slot->handle = res.handle; slot->w = desc.texture.width; slot->h = desc.texture.height; slot->fmt = fmt;
        slot->levels = desc.texture.levels; slot->layers = desc.texture.depth_or_layers;   // R308 (0 levels = a full chain)
        slot->born = g_frame.load(std::memory_order_relaxed);
    }

    void on_destroy_resource(reshade::api::device *device, reshade::api::resource res)
    {
        if (!is_game(device)) return;
        std::lock_guard<std::mutex> lk(g_cs);
        if (entry *e = find(res.handle)) e->died = g_frame.load(std::memory_order_relaxed) + 1;
        if (g_src.load(std::memory_order_relaxed) == res.handle) g_src.store(0, std::memory_order_relaxed);
    }

    void on_barrier(reshade::api::command_list *cl, uint32_t count, const reshade::api::resource *res,
                    const reshade::api::resource_usage *olds, const reshade::api::resource_usage *news)
    {
        if (!g_live.load(std::memory_order_relaxed) || g_dormant_until != 0) return;   // R280i: dormant = first-load return
        if (cl == nullptr || res == nullptr || olds == nullptr || news == nullptr || !is_game(cl->get_device())) return;
        using ru = reshade::api::resource_usage;
        const unsigned uav = static_cast<unsigned>(ru::unordered_access);
        const unsigned srv = static_cast<unsigned>(ru::shader_resource);
        const unsigned rt  = static_cast<unsigned>(ru::render_target);
        const unsigned long long f = g_frame.load(std::memory_order_relaxed);
        const unsigned long long src = g_src.load(std::memory_order_relaxed);

        // ---- the staging copy: at EVERY RT -> SRV (or UAV -> SRV) edge of the source ----
        // R280d. RE4-X1/X2: in some scenes the engine writes this target twice per
        // frame (TC1 report 3: 1.4 RT writes per frame) and the first edge is not the
        // velocity pass - GPU 1 got a fixed pattern (R257: identical statistics in two
        // runs) and the picture strobed in exactly those scenes. The copy is taken at
        // every edge, last one wins: at finish_effects the staging holds the frame's
        // last write. One scene-size copy per edge, GPU 0 only.
        if (src != 0 && g_staging != nullptr)
            for (uint32_t k = 0; k < count; ++k)
            {
                if (res[k].handle != src) continue;
                const unsigned o = static_cast<unsigned>(olds[k]), n = static_cast<unsigned>(news[k]);
                if ((n & srv) == 0) continue;
                if (g_src_rt ? (o & rt) == 0 : (o & uav) == 0) continue;
                g_edges_frame.fetch_add(1u, std::memory_order_relaxed);
                // R280e: with the judge asking for the FIRST edge, later edges of the same
                // frame are counted but not copied.
                if (g_edge_first.load(std::memory_order_relaxed) != 0 && g_copy_taken.load(std::memory_order_relaxed) == f) continue;
                const reshade::api::resource s_api = { src };
                cl->barrier(s_api, news[k], ru::copy_source);
                cl->copy_resource(s_api, reshade::api::resource{ reinterpret_cast<uint64_t>(g_staging) });
                cl->barrier(s_api, ru::copy_source, news[k]);
                g_copy_taken.store(f, std::memory_order_relaxed);
                g_staged_frame.store(f, std::memory_order_release);
            }

        // R307: the sweep's copy - the pair in force, at its write->read edge, last edge wins.
        if (g_sweep)
        {
            const int pi = g_pair_cur.load(std::memory_order_acquire);
            if (pi >= 0)
            {
                const sw_pair &p = g_pairs[pi];
                if (p.src != 0 && p.staging != nullptr)
                    for (uint32_t k = 0; k < count; ++k)
                    {
                        if (res[k].handle != p.src) continue;
                        const unsigned o = static_cast<unsigned>(olds[k]), n = static_cast<unsigned>(news[k]);
                        if ((n & srv) == 0) continue;
                        if (p.rt ? (o & rt) == 0 : (o & uav) == 0) continue;
                        if (p.sub0)
                        {
                            // R308: a mip chain or array - mip 0 of layer 0 only, and the barriers name
                            // subresource 0 only, so the engine's other mips keep the states it gave them.
                            // The state is the one this edge moves to: ReShade's usage bits ARE D3D12's
                            // state bits for shader resource (0x40 / 0x80), depth read (0x20) and copy
                            // source (0x800). Any other bit and this edge is left alone - no state is ever
                            // guessed on the game's list. Edge in a different mip than 0: see the R308 note.
                            if ((n & ~(0xC0u | 0x20u | 0x800u)) != 0u) continue;
                            ID3D12GraphicsCommandList *nl = reinterpret_cast<ID3D12GraphicsCommandList *>(static_cast<uintptr_t>(cl->get_native()));
                            ID3D12Resource *sr = reinterpret_cast<ID3D12Resource *>(static_cast<uintptr_t>(p.src));
                            if (nl == nullptr || sr == nullptr) continue;
                            D3D12_RESOURCE_BARRIER b{};
                            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = sr; b.Transition.Subresource = 0;
                            b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(n); b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                            if ((n & 0x800u) == 0u) nl->ResourceBarrier(1, &b);   // already a copy source: no transition
                            D3D12_TEXTURE_COPY_LOCATION dl{}, sl{};
                            dl.pResource = p.staging; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
                            sl.pResource = sr; sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = 0;
                            nl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
                            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = static_cast<D3D12_RESOURCE_STATES>(n);
                            if ((n & 0x800u) == 0u) nl->ResourceBarrier(1, &b);
                            g_sw_staged_frame.store(f, std::memory_order_release);
                            continue;
                        }
                        const reshade::api::resource s_api = { p.src };
                        cl->barrier(s_api, news[k], ru::copy_source);
                        cl->copy_resource(s_api, reshade::api::resource{ reinterpret_cast<uint64_t>(p.staging) });
                        cl->barrier(s_api, ru::copy_source, news[k]);
                        g_sw_staged_frame.store(f, std::memory_order_release);
                    }
            }
        }

        // ---- the census: usage counts for the signature ----
        // R280h: only while no source is decided. Decided, the counts serve nothing and
        // the mutex is the one lock this module took on the game's threads per barrier
        // call; it resumes by itself if the source is destroyed or a reset forgets it.
        // R307: the sweep keeps counting - each pass takes its list from these counts.
        if (!g_sweep && src != 0) return;
        std::lock_guard<std::mutex> lk(g_cs);
        for (uint32_t k = 0; k < count; ++k)
        {
            entry *e = find(res[k].handle);
            if (e == nullptr) continue;
            const unsigned o = static_cast<unsigned>(olds[k]), n = static_cast<unsigned>(news[k]);
            if ((n & rt) != 0 && (o & rt) == 0) ++e->to_rt;
            if ((n & uav) != 0 && (o & uav) == 0) ++e->to_uav;
            if ((n & srv) != 0 && ((o & rt) != 0 || (o & uav) != 0)) ++e->to_srv;
            if ((n & srv) != 0 && (o & rt) != 0) ++e->rt_srv;     // R307
            if ((n & srv) != 0 && (o & uav) != 0) ++e->uav_srv;   // R307
            e->last_state = n;
        }
    }

    // The signature, checked every 30 frames: four-channel 16-bit, scene size,
    // written (RT or UAV) at least 24 times in the window (>= 0.8 per frame)
    // and read back as SRV at least 40% as often, for 10 consecutive windows
    // (300 frames of gameplay - a menu or a load does not count, a long menu
    // before gameplay does not dilute it). With MVecExtract=<fmt> learned,
    // only that format and 2 windows. Most written wins among equals.
    bool decide_source(unsigned long long f)
    {
        (void)f;
        std::lock_guard<std::mutex> lk(g_cs);
        const entry *best = nullptr;
        const unsigned long long need = (g_want_fmt != 0) ? 2ull : 10ull;
        bool any_written = false;
        for (unsigned i = 0; i < g_cap; ++i)
        {
            entry &e = g_t[i];
            if (e.handle == 0 || e.died != 0) continue;
            if (e.w != g_w || e.h != g_h) continue;   // R280l: exact scene size decides
            const unsigned long long writes = e.to_rt + e.to_uav;
            const unsigned long long dw = writes - e.win_w, ds = e.to_srv - e.win_s;
            e.win_w = writes; e.win_s = e.to_srv;
            if (dw >= 24ull) any_written = true;
            if (dw >= 24ull && ds * 5ull >= dw * 2ull) ++e.streak; else e.streak = 0;
            if (g_want_fmt != 0 && (int)e.fmt != g_want_fmt) continue;
            if (e.streak < need) continue;
            if (best == nullptr || e.streak > best->streak || (e.streak == best->streak && writes > best->to_rt + best->to_uav)) best = &e;
        }
        if (any_written) ++g_active_windows;
        g_last_written = any_written;   // R280j
        if (best == nullptr) return false;
        g_src_fmt = best->fmt;
        g_src_rt = best->to_rt != 0ull;
        g_src.store(best->handle, std::memory_order_release);
        return true;
    }

    // ---- our objects, built once on the first decided source ----
    typedef HRESULT (WINAPI *pfn_d3dcompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
                                             LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

    bool build_objects(reshade::api::device *api_dev)
    {
        if (g_objects_tried) return g_objects_ok;
        g_objects_tried = true;
        char l[400];
        HRESULT hr;

        // staging: same format as the source, scene size, plain texture
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = g_w; td.Height = g_h;
        td.DepthOrArraySize = 1; td.MipLevels = 1; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        td.Format = srv_format(g_src_fmt);
        hr = g_d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_staging));
        if (FAILED(hr)) { snprintf(l, sizeof l, "[MGPU][R280] staging texture failed 0x%08X - extraction off.", (unsigned)hr); mgpu::diag::error(l); return false; }

        // the virtual velocity target: created THROUGH ReShade's device, so it is
        // a ReShade resource handle (what the probe's tap copies) and is destroyed
        // through the same device at shutdown. The census is told about it below.
        reshade::api::resource_desc vd(g_w, g_h, 1, 1, reshade::api::format::r16g16_float, 1,
                                       reshade::api::memory_heap::gpu_only,
                                       reshade::api::resource_usage::unordered_access | reshade::api::resource_usage::shader_resource | reshade::api::resource_usage::copy_source);
        if (!api_dev->create_resource(vd, nullptr, reshade::api::resource_usage::shader_resource, &g_target_api) || g_target_api.handle == 0)
        {
            mgpu::diag::error("[MGPU][R280] the virtual velocity target could not be created - extraction off.");
            return false;
        }
        g_target = reinterpret_cast<ID3D12Resource *>(static_cast<uintptr_t>(g_target_api.handle));
        g_target_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        g_api_dev = api_dev;

        // shader
        HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
        pfn_d3dcompile compile = dc ? (pfn_d3dcompile)GetProcAddress(dc, "D3DCompile") : nullptr;
        if (compile == nullptr) { mgpu::diag::error("[MGPU][R280] d3dcompiler_47 / D3DCompile not available - extraction off."); return false; }
        ID3DBlob *cs = nullptr, *err = nullptr;
        // R307: cs_5_0. LoadLibraryW finds the GAME's d3dcompiler_47 first when it ships one;
        // Far Cry 6's is 6.3.9600 (Windows 8.1) and has no cs_5_1 (X3506). The shader uses
        // nothing from 5.1.
        hr = compile(kExtractHLSL, strlen(kExtractHLSL), "mvec_extract", nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, &err);
        if (FAILED(hr) || cs == nullptr)
        {
            snprintf(l, sizeof l, "[MGPU][R280] extract shader failed to compile 0x%08X %s", (unsigned)hr, err ? (const char *)err->GetBufferPointer() : "");
            mgpu::diag::error(l); if (err) err->Release(); return false;
        }
        if (err) err->Release();

        // root signature: table [SRV t0, UAV u0] + 4 constants
        D3D12_DESCRIPTOR_RANGE rng[2] = {};
        rng[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rng[0].NumDescriptors = 1; rng[0].BaseShaderRegister = 0; rng[0].OffsetInDescriptorsFromTableStart = 0;
        rng[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rng[1].NumDescriptors = 1; rng[1].BaseShaderRegister = 0; rng[1].OffsetInDescriptorsFromTableStart = 1;
        D3D12_ROOT_PARAMETER rp[2] = {};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = 2; rp[0].DescriptorTable.pDescriptorRanges = rng;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[1].Constants.ShaderRegister = 0; rp[1].Constants.Num32BitValues = 4;
        D3D12_ROOT_SIGNATURE_DESC rsd{}; rsd.NumParameters = 2; rsd.pParameters = rp;
        ID3DBlob *sig = nullptr;
        hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
        if (FAILED(hr)) { mgpu::diag::error("[MGPU][R280] root signature serialise failed - extraction off."); if (err) err->Release(); cs->Release(); return false; }
        hr = g_d3d->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_rs));
        sig->Release();
        if (FAILED(hr)) { cs->Release(); mgpu::diag::error("[MGPU][R280] root signature failed - extraction off."); return false; }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature = g_rs; pd.CS.pShaderBytecode = cs->GetBufferPointer(); pd.CS.BytecodeLength = cs->GetBufferSize();
        hr = g_d3d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_pso));
        cs->Release();
        if (FAILED(hr)) { mgpu::diag::error("[MGPU][R280] compute PSO failed - extraction off."); return false; }

        // descriptors: SRV of staging, UAV of target
        D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_d3d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_heap)))) { mgpu::diag::error("[MGPU][R280] descriptor heap failed - extraction off."); return false; }
        const unsigned inc = g_d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{}; sv.Format = td.Format; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
        g_d3d->CreateShaderResourceView(g_staging, &sv, cpu);
        cpu.ptr += inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{}; uv.Format = DXGI_FORMAT_R16G16_FLOAT; uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_d3d->CreateUnorderedAccessView(g_target, nullptr, &uv, cpu);

        // our list, two allocators, a fence
        for (int i = 0; i < 2; ++i)
            if (FAILED(g_d3d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_alloc[i])))) { mgpu::diag::error("[MGPU][R280] command allocator failed - extraction off."); return false; }
        if (FAILED(g_d3d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0], nullptr, IID_PPV_ARGS(&g_list)))) { mgpu::diag::error("[MGPU][R280] command list failed - extraction off."); return false; }
        g_list->Close();
        if (FAILED(g_d3d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) { mgpu::diag::error("[MGPU][R280] fence failed - extraction off."); return false; }
        g_fence_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        snprintf(l, sizeof l, "[MGPU][R280] VIRTUAL VELOCITY TARGET built: source 0x%llx fmt=%u %ux%u -> our RG16F target 0x%llx (x,y in UV, as the engine wrote them). "
                              "The census sees it as a two-channel scene-sized candidate; the transport, GPU 1 and the warp test see Skyrim's shape.",
                 g_src.load(), g_src_fmt, g_w, g_h, (unsigned long long)g_target_api.handle);
        mgpu::diag::info(l);
        g_objects_ok = true;
        // ReShade fires no init_resource for a resource an add-on creates
        // (device_impl::create_resource only registers it), so the probe's census
        // is told directly: one two-channel scene-sized candidate, the largest.
        // Then the probe's pick is released: its next dump names our target and
        // the arm's 240-frame stability hold does the rest.
        mgpu::probe::mvec_offer((unsigned long long)g_target_api.handle, g_w, g_h, static_cast<unsigned>(reshade::api::format::r16g16_float));
        // R311: MVecSource=1 - our target must win the pick on a title whose own two-channel buffer has the
        // same size (a DLAA title at native size); the sweep already does this. Key absent: the largest wins, as before.
        if (mgpu::gpu1::mvec_source_in_force() == 1) mgpu::probe::mvec_force((unsigned long long)g_target_api.handle);
        mgpu::gpu1::set_mvec_extract_active(true);   // R280c: the arm derives uv, the judge writes nothing
        if (g_deferring) { g_deferring = false; mgpu::probe::mvec_defer(false); }
        return true;
    }

    void reap(bool all)   // R280p: destroy what is due (all = at shutdown)
    {
        const unsigned long long f = g_frame.load(std::memory_order_relaxed);
        for (grave &g : g_grave)
            if (g.r.handle != 0 && (all || f >= g.due))
            {
                if (g_api_dev != nullptr) g_api_dev->destroy_resource(g.r);
                g.r = { 0 }; g.due = 0;
            }
    }
    void bury(reshade::api::resource t)   // R280p: withdrawn already by the caller
    {
        if (t.handle == 0) return;
        const unsigned long long due = g_frame.load(std::memory_order_relaxed) + GRAVE_FRAMES;
        for (grave &g : g_grave) if (g.r.handle == 0) { g.r = t; g.due = due; return; }
        grave *old = &g_grave[0];   // full: the one that has waited longest goes now
        for (grave &g : g_grave) if (g.due < old->due) old = &g;
        if (g_api_dev != nullptr) g_api_dev->destroy_resource(old->r);
        old->r = t; old->due = due;
    }

    void release_objects()
    {
        if (g_fence != nullptr && g_fence_ev != nullptr && g_fence_v != 0 && g_fence->GetCompletedValue() < g_fence_v)
        { g_fence->SetEventOnCompletion(g_fence_v, g_fence_ev); WaitForSingleObject(g_fence_ev, 2000); }
        if (g_list) { g_list->Release(); g_list = nullptr; }
        for (int i = 0; i < 2; ++i) if (g_alloc[i]) { g_alloc[i]->Release(); g_alloc[i] = nullptr; }
        if (g_heap) { g_heap->Release(); g_heap = nullptr; }
        if (g_pso) { g_pso->Release(); g_pso = nullptr; }
        if (g_rs) { g_rs->Release(); g_rs = nullptr; }
        if (g_fence) { g_fence->Release(); g_fence = nullptr; }
        if (g_fence_ev) { CloseHandle(g_fence_ev); g_fence_ev = nullptr; }
        if (g_staging) { g_staging->Release(); g_staging = nullptr; }
        g_target = nullptr; g_target_api = { 0 };   // the caller destroys it: buried on inert / reset (R280p), at once at shutdown
        g_objects_ok = false;
    }
    // R280g/R280h: everything built at the old size goes; the decision runs again at the
    // new one. Called from on_finish_effects (the game's render thread, between frames).
    void reset_to(unsigned w, unsigned h)
    {
        const reshade::api::resource t = g_target_api;
        release_objects();
        if (t.handle != 0) { mgpu::probe::mvec_withdraw((unsigned long long)t.handle); bury(t); }   // R280p
        // R280i: x_active stays TRUE - the title is still on the R280 path; the judge must
        // not fall back to the R278 branch (which writes MVecLearned=99) while we rebuild.
        g_src.store(0); g_src_fmt = 0; g_objects_tried = false; g_objects_ok = false; g_zeroed = false;
        g_staged_frame.store(~0ull); g_copy_taken.store(0); g_edges_frame.store(0); g_active_windows = 0;
        // R280l: the table is KEPT - band entries are still live textures; the decision at
        // the new size finds the engine's new-size target among them (RE4-X7 lost it here).
        char l[260];
        snprintf(l, sizeof l, "[MGPU][R280] scene size %ux%u -> %ux%u (held %u frames): the virtual target is rebuilt - source forgotten, objects released, the census told; the decision runs again. Reset %u in the last 5 minutes (limit %u, then dormant 5 minutes).",
                 g_w, g_h, w, h, RESET_SETTLE, g_reset_n, RESET_MAX);
        mgpu::diag::info(l);
        g_w = w; g_h = h;
        if (g_live.load() && !g_deferring) { g_deferring = true; mgpu::probe::mvec_defer(true); }
    }

    // ---- R307: the sweep's pieces. All on the game's render thread (finish_effects),
    // except the pair the barrier handler reads (published with one atomic index). ----

    // The write/read signature per 30-frame window, for every buffer in the band (any
    // size half to full, any admitted format): written >= 24 times, read >= 40% as often.
    void sweep_windows()
    {
        std::lock_guard<std::mutex> lk(g_cs);
        for (unsigned i = 0; i < g_cap; ++i)
        {
            entry &e = g_t[i];
            if (e.handle == 0 || e.died != 0) continue;
            const unsigned long long writes = e.to_rt + e.to_uav;
            const unsigned long long dw = writes - e.win_w, ds = e.to_srv - e.win_s;
            e.win_w = writes; e.win_s = e.to_srv;
            if (dw >= 24ull && ds * 5ull >= dw * 2ull) ++e.streak; else e.streak = 0;
        }
    }

    // The list for one pass: every buffer with the signature for 10 windows running.
    // Largest first, two-channel before four-channel. Settings per buffer (see the R307
    // header above). False (and the old list kept) when nothing qualifies yet.
    bool sweep_list()
    {
        sw_cand c[SW_CAND_MAX]; unsigned n = 0;
        // R308: the band buffers written but NOT in the list, for the pass line.
        // [N2-d 2026-11-25] TOP 16 BY WRITES, NOT THE FIRST 16 IN TABLE ORDER. Measured 22:39: the line printed
        // the first twelve rows of a 176-entry table, so the buffers that are written every frame (the only ones
        // that can be the velocity field) were almost never in it - the one line whose job is "what did the
        // census see" systematically showed the least interesting rows. Keep the sixteen most-written instead.
        struct sw_out { unsigned long long h, wr, rd, streak; unsigned w, hh, fmt, levels; };
        sw_out o[16]; unsigned no = 0, no_all = 0;
        {
            std::lock_guard<std::mutex> lk(g_cs);
            for (unsigned i = 0; i < g_cap; ++i)
            {
                const entry &e = g_t[i];
                if (e.handle == 0 || e.died != 0) continue;
                if (e.streak >= 10ull && (e.rt_srv + e.uav_srv) != 0ull && n < SW_CAND_MAX)
                { c[n++] = sw_cand{ e.handle, e.w, e.h, e.fmt, e.rt_srv >= e.uav_srv, e.levels, e.layers,
                                    e.to_rt + e.to_uav, e.to_srv }; continue; }
                if (e.to_rt + e.to_uav == 0ull) continue;   // never written: not a candidate
                ++no_all;
                const sw_out cand{ e.handle, e.to_rt + e.to_uav, e.to_srv, e.streak, e.w, e.h, e.fmt, e.levels };
                if (no < 16u) { o[no++] = cand; continue; }
                unsigned mi = 0u;
                for (unsigned k = 1u; k < 16u; ++k) if (o[k].wr < o[mi].wr) mi = k;
                if (cand.wr > o[mi].wr) o[mi] = cand;
            }
        }
        // most-written first, so the line reads as a ranking
        for (unsigned a = 0; a < no; ++a)
            for (unsigned b = a + 1u; b < no; ++b)
                if (o[b].wr > o[a].wr) { const sw_out t = o[a]; o[a] = o[b]; o[b] = t; }
        if (n == 0) return false;
        // R308: two-channel first, then 16-bit four-channel, then the other four-channel formats;
        // largest first within each, then by format.
        for (unsigned a = 0; a < n; ++a)
            for (unsigned b = a + 1; b < n; ++b)
            {
                const unsigned ka = sw_class(c[a].fmt), kb = sw_class(c[b].fmt);
                const unsigned long long aa = (unsigned long long)c[a].w * c[a].hh, ab = (unsigned long long)c[b].w * c[b].hh;
                const bool swap = (kb < ka) || (kb == ka && ab > aa) || (kb == ka && ab == aa && c[b].fmt < c[a].fmt);
                if (swap) { const sw_cand t = c[a]; c[a] = c[b]; c[b] = t; }
            }
        g_sc_n = n;
        for (unsigned a = 0; a < n; ++a) g_sc[a] = c[a];
        g_cb_n = 0;
        for (unsigned a = 0; a < n && g_cb_n < SW_COMBO_MAX; ++a)
        {
            const unsigned f = g_sc[a].fmt;
            const unsigned chans = two_ch(f) ? 1u : 2u;
            const unsigned decs = (is_unorm(f) || is_uint(f)) ? 2u : 1u;
            const unsigned pxks = (g_sc[a].w * 10u < g_w * 9u || g_sc[a].hh * 10u < g_h * 9u) ? 2u : 1u;
            for (unsigned ch = 0; ch < chans; ++ch)
                for (unsigned d = 0; d < decs; ++d)
                    for (unsigned k = 0; k < pxks && g_cb_n < SW_COMBO_MAX; ++k)
                        g_cb[g_cb_n++] = sw_combo{ a, d, ch, k };
        }
        if (g_pin && g_pin_lists != 0u) return true;   // R311: pin mode re-lists every 30 frames while it waits; the lines are printed once
        char l[1400];
        snprintf(l, sizeof l, "[MGPU][R307] SWEEP pass %u: %u buffer(s), %u setting(s), %llu s each - the buffers are on the [R308] lines that follow.",
                 g_sw_pass + 1u, n, g_cb_n, g_sweep_ms / 1000ull);
        mgpu::diag::info(l);
        for (unsigned a0 = 0; a0 < n; a0 += 12u)
        {
            const unsigned a1 = (a0 + 12u < n) ? a0 + 12u : n;
            int at = snprintf(l, sizeof l, "[MGPU][R308] SWEEP pass %u buffers %u-%u:", g_sw_pass + 1u, a0, a1 - 1u);
            for (unsigned a = a0; a < a1 && at > 0 && at < (int)sizeof l - 80; ++a)
                at += snprintf(l + at, sizeof l - (size_t)at, " [%u] 0x%llx %ux%u fmt=%u %s mips=%u%s w/r=%llu/%llu", a, g_sc[a].h, g_sc[a].w, g_sc[a].hh, g_sc[a].fmt,
                               g_sc[a].rt ? "RT" : "UAV", g_sc[a].levels, g_sc[a].layers > 1u ? " array" : "",
                               g_sc[a].wr, g_sc[a].rd);
            mgpu::diag::info(l);
        }
        {
            int at = snprintf(l, sizeof l, "[MGPU][R308] SWEEP pass %u: %u band buffer(s) written but NOT in the list (not written and read every frame for 10 windows of 30 frames, or past the 48-buffer cap)%s",
                              g_sw_pass + 1u, no_all, no_all ? ", top 16 by writes (writes / reads since birth, good windows):" : ".");
            for (unsigned i = 0; i < no && at > 0 && at < (int)sizeof l - 100; ++i)
                at += snprintf(l + at, sizeof l - (size_t)at, " 0x%llx %ux%u fmt=%u mips=%u %llu/%llu %llu", o[i].h, o[i].w, o[i].hh, o[i].fmt, o[i].levels, o[i].wr, o[i].rd, o[i].streak);
            if (at > 0 && at < (int)sizeof l - 120)
                snprintf(l + at, sizeof l - (size_t)at, " | admissions refused since start: multisampled %u, table full %u (table %u).",
                         g_sw_rej_msaa.load(std::memory_order_relaxed), g_sw_rej_full.load(std::memory_order_relaxed), g_cap);
            mgpu::diag::info(l);
        }
        return true;
    }

    bool build_sweep_objects(reshade::api::device *api_dev)
    {
        char l[400];
        HRESULT hr;
        reshade::api::resource_desc vd(g_w, g_h, 1, 1, reshade::api::format::r16g16_float, 1,
                                       reshade::api::memory_heap::gpu_only,
                                       reshade::api::resource_usage::unordered_access | reshade::api::resource_usage::shader_resource | reshade::api::resource_usage::copy_source);
        if (!api_dev->create_resource(vd, nullptr, reshade::api::resource_usage::shader_resource, &g_target_api) || g_target_api.handle == 0)
        { mgpu::diag::error("[MGPU][R307] SWEEP: the target could not be created - sweep off."); return false; }
        g_target = reinterpret_cast<ID3D12Resource *>(static_cast<uintptr_t>(g_target_api.handle));
        g_target_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        g_api_dev = api_dev;

        HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
        pfn_d3dcompile compile = dc ? (pfn_d3dcompile)GetProcAddress(dc, "D3DCompile") : nullptr;
        if (compile == nullptr) { mgpu::diag::error("[MGPU][R307] SWEEP: d3dcompiler_47 / D3DCompile not available - sweep off."); return false; }
        ID3DBlob *cs[3] = {}, *err = nullptr;
        for (int i = 0; i < 3; ++i)
        {
            hr = compile(kSweepHLSL[i], strlen(kSweepHLSL[i]), "mvec_sweep", nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs[i], &err);
            if (FAILED(hr) || cs[i] == nullptr)
            {
                snprintf(l, sizeof l, "[MGPU][R307] SWEEP: shader %d failed to compile 0x%08X %s - sweep off.", i, (unsigned)hr, err ? (const char *)err->GetBufferPointer() : "");
                mgpu::diag::error(l); if (err) err->Release();
                for (int j = 0; j < 3; ++j) if (cs[j]) cs[j]->Release();
                return false;
            }
            if (err) { err->Release(); err = nullptr; }
        }
        D3D12_DESCRIPTOR_RANGE rng[2] = {};
        rng[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rng[0].NumDescriptors = 1; rng[0].BaseShaderRegister = 0; rng[0].OffsetInDescriptorsFromTableStart = 0;
        rng[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rng[1].NumDescriptors = 1; rng[1].BaseShaderRegister = 0; rng[1].OffsetInDescriptorsFromTableStart = 1;
        D3D12_ROOT_PARAMETER rp[2] = {};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[0].DescriptorTable.NumDescriptorRanges = 2; rp[0].DescriptorTable.pDescriptorRanges = rng;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[1].Constants.ShaderRegister = 0; rp[1].Constants.Num32BitValues = 12;
        D3D12_ROOT_SIGNATURE_DESC rsd{}; rsd.NumParameters = 2; rsd.pParameters = rp;
        ID3DBlob *sig = nullptr;
        hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
        if (SUCCEEDED(hr)) hr = g_d3d->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_sw_rs));
        if (sig) sig->Release();
        if (err) { err->Release(); err = nullptr; }
        for (int i = 0; i < 3 && SUCCEEDED(hr); ++i)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature = g_sw_rs; pd.CS.pShaderBytecode = cs[i]->GetBufferPointer(); pd.CS.BytecodeLength = cs[i]->GetBufferSize();
            hr = g_d3d->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_sw_pso[i]));
        }
        for (int i = 0; i < 3; ++i) if (cs[i]) cs[i]->Release();
        if (FAILED(hr)) { snprintf(l, sizeof l, "[MGPU][R307] SWEEP: root signature / PSO failed 0x%08X - sweep off.", (unsigned)hr); mgpu::diag::error(l); return false; }

        D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_d3d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_heap)))) { mgpu::diag::error("[MGPU][R307] SWEEP: descriptor heap failed - sweep off."); return false; }
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_heap->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += g_d3d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{}; uv.Format = DXGI_FORMAT_R16G16_FLOAT; uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_d3d->CreateUnorderedAccessView(g_target, nullptr, &uv, cpu);
        for (int i = 0; i < 2; ++i)
            if (FAILED(g_d3d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_alloc[i])))) { mgpu::diag::error("[MGPU][R307] SWEEP: allocator failed - sweep off."); return false; }
        if (FAILED(g_d3d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0], nullptr, IID_PPV_ARGS(&g_list)))) { mgpu::diag::error("[MGPU][R307] SWEEP: command list failed - sweep off."); return false; }
        g_list->Close();
        if (FAILED(g_d3d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) { mgpu::diag::error("[MGPU][R307] SWEEP: fence failed - sweep off."); return false; }
        g_fence_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_objects_ok = true;
        return true;
    }

    // Puts setting g_cb_i in force (skipping buffers the engine has destroyed). Waits for
    // our own last list first, so the SRV can be rewritten. False when no setting is usable.
    bool sweep_apply()
    {
        if (g_fence != nullptr && g_fence_v != 0 && g_fence->GetCompletedValue() < g_fence_v)
        { g_fence->SetEventOnCompletion(g_fence_v, g_fence_ev); WaitForSingleObject(g_fence_ev, 200); }
        char l[560];
        for (unsigned tries = 0; tries < g_cb_n; ++tries, g_cb_i = (g_cb_i + 1u) % g_cb_n)
        {
            const sw_combo cb = g_cb[g_cb_i];
            const sw_cand k = g_sc[cb.cand];
            bool alive = false;
            { std::lock_guard<std::mutex> lk(g_cs); alive = (find(k.h) != nullptr); }
            if (!alive) continue;
            const unsigned tf = typed(k.fmt);
            int cur = g_pair_cur.load(std::memory_order_relaxed);
            if (cur < 0 || g_pairs[cur].src != k.h)
            {
                const int nx = (cur + 1) & 3;
                if (g_pairs[nx].staging != nullptr) { g_pairs[nx].staging->Release(); g_pairs[nx].staging = nullptr; }
                D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC td{};
                td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = k.w; td.Height = k.hh;
                td.DepthOrArraySize = 1; td.MipLevels = 1; td.SampleDesc.Count = 1;
                td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; td.Format = (DXGI_FORMAT)tf;
                ID3D12Resource *st = nullptr;
                const HRESULT hr = g_d3d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&st));
                if (FAILED(hr) || st == nullptr)
                {
                    snprintf(l, sizeof l, "[MGPU][R307] SWEEP: staging for 0x%llx %ux%u fmt=%u failed 0x%08X - that buffer is skipped.", k.h, k.w, k.hh, k.fmt, (unsigned)hr);
                    mgpu::diag::warn(l);
                    continue;
                }
                g_pairs[nx].src = k.h; g_pairs[nx].staging = st; g_pairs[nx].rt = k.rt;
                g_pairs[nx].sub0 = (k.levels != 1u || k.layers != 1u);   // R308: mip 0 of layer 0 only
                g_pair_cur.store(nx, std::memory_order_release);
                cur = nx;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{}; sv.Format = (DXGI_FORMAT)tf; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
            g_d3d->CreateShaderResourceView(g_pairs[cur].staging, &sv, g_heap->GetCPUDescriptorHandleForHeapStart());
            g_sw_fam = is_uint(k.fmt) ? 1u : (is_sint(k.fmt) ? 2u : 0u);
            const float kx = cb.pxk ? (float)g_w / (float)k.w : 1.0f, ky = cb.pxk ? (float)g_h / (float)k.hh : 1.0f;
            g_sw_const[0] = g_w; g_sw_const[1] = g_h; g_sw_const[2] = k.w; g_sw_const[3] = k.hh; g_sw_const[4] = 0u;
            g_sw_const[5] = cb.dec; g_sw_const[6] = cb.chan; g_sw_const[7] = uint_mid(k.fmt);
            memcpy(&g_sw_const[8], &kx, 4); memcpy(&g_sw_const[9], &ky, 4); g_sw_const[10] = 0u; g_sw_const[11] = 0u;
            ++g_sw_id;
            mgpu::gpu1::set_mvec_sweep_combo(g_sw_id);
            g_sw_t0 = GetTickCount64(); g_sw_frames = 0; g_sw_staged = 0; g_sw_settle = 3u;
            g_sw_staged_frame.store(~0ull, std::memory_order_relaxed);
            // R308: the description is kept for the MARK line.
            snprintf(g_sw_desc, sizeof g_sw_desc, "buffer [%u] 0x%llx %ux%u fmt=%u mips=%u copied at %s->SRV | %s | decode %s | %s",
                     cb.cand, k.h, k.w, k.hh, k.fmt, k.levels, k.rt ? "RT" : "UAV",
                     two_ch(k.fmt) ? "xy" : (cb.chan ? "zw" : "xy"),
                     cb.dec ? (is_uint(k.fmt) ? "centred (x - mid)" : "centred (x*2-1)") : "raw",
                     cb.pxk ? "scaled by scene/buffer size" : "unscaled");
            snprintf(l, sizeof l, "[MGPU][R307] SWEEP setting #%u (pass %u, %u/%u): %s. "
                                  "The warp test scores all units and signs; its [R307] SWEEP result #%u line follows when the setting ends.",
                     g_sw_id, g_sw_pass + 1u, g_cb_i + 1u, g_cb_n, g_sw_desc, g_sw_id);
            mgpu::diag::info(l);
            return true;
        }
        return false;
    }

    void sweep_release()
    {
        g_pair_cur.store(-1, std::memory_order_release);
        for (sw_pair &p : g_pairs) { if (p.staging) p.staging->Release(); p = sw_pair{}; }
        for (int i = 0; i < 3; ++i) if (g_sw_pso[i]) { g_sw_pso[i]->Release(); g_sw_pso[i] = nullptr; }
        if (g_sw_rs) { g_sw_rs->Release(); g_sw_rs = nullptr; }
    }

    // R308: the sweep's keys, polled once a frame on the game's render thread (finish_effects),
    // press edges only, and only while a window of this process is in front - the shape of
    // R303's census hotkey. 0 none, 1 next (CTRL+ALT+PAGEDOWN), 2 previous (CTRL+ALT+PAGEUP),
    // 3 mark / release (CTRL+ALT+END). One key per frame; the others wait for the next frame.
    int sweep_keys()
    {
        const HWND fg = GetForegroundWindow();
        DWORD fpid = 0;
        if (fg != nullptr) (void)GetWindowThreadProcessId(fg, &fpid);
        const bool mods = fg != nullptr && fpid == GetCurrentProcessId() &&
                          (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 && (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
        const bool kn = mods && (GetAsyncKeyState(VK_NEXT) & 0x8000) != 0;
        const bool kp = mods && (GetAsyncKeyState(VK_PRIOR) & 0x8000) != 0;
        const bool km = mods && (GetAsyncKeyState(VK_END) & 0x8000) != 0;
        int r = 0;
        if (kn && !g_k_next) r = 1;
        else if (kp && !g_k_prev) r = 2;
        else if (km && !g_k_mark) r = 3;
        g_k_next = kn; g_k_prev = kp; g_k_mark = km;
        return r;
    }

    // R311: the setting in the current list that matches the pin, or -1. Format, size and mips name the
    // buffer; decode, channels and scaling name the setting. Two twins of one layout: the first in the
    // list (largest first, then by format - the same order the sweep showed them in).
    int pin_find()
    {
        for (unsigned i = 0; i < g_cb_n; ++i)
        {
            const sw_combo &cb = g_cb[i];
            const sw_cand &k = g_sc[cb.cand];
            if (k.fmt == g_pin_fmt && k.w == g_pin_w && k.hh == g_pin_h && k.levels == g_pin_levels &&
                cb.dec == g_pin_dec && cb.chan == g_pin_chan && cb.pxk == g_pin_pxk) return (int)i;
        }
        return -1;
    }

    // One frame of the sweep (finish_effects, the game's render thread).
    void sweep_frame(reshade::api::command_list *cl, reshade::api::command_queue *q, unsigned long long f)
    {
        if ((f % 30ull) == 0ull) sweep_windows();
        if (!g_sw_built)
        {
            if (g_sw_tried || (f % 30ull) != 0ull || !sweep_list()) return;
            g_cb_i = 0;
            if (g_pin)   // R311: the one setting, or wait for a later list, or give up
            {
                const int pi = pin_find();
                if (pi < 0)
                {
                    if (++g_pin_lists < PIN_LISTS) return;   // the list is rebuilt every 30 frames while nothing is built
                    char l[420];
                    snprintf(l, sizeof l, "[MGPU][R311] PIN not found: no buffer fmt=%u %ux%u mips=%u in %u lists (resolution or render scale changed, "
                                          "or the engine no longer makes it). R280 is off for this launch; the census and the tap proceed as before. "
                                          "Delete the MVecPin line, or sweep again (MVecSweep=1).",
                             g_pin_fmt, g_pin_w, g_pin_h, g_pin_levels, g_pin_lists);
                    mgpu::diag::warn(l);
                    g_live.store(false);
                    if (g_deferring) { g_deferring = false; mgpu::probe::mvec_defer(false); }
                    return;
                }
                g_cb_i = (unsigned)pi;
                g_sw_hold = true;   // held for the session: no timer, no keys
            }
            g_sw_tried = true;
            if (!build_sweep_objects(cl->get_device()) || !sweep_apply())
            {
                const reshade::api::resource t = g_target_api;
                release_objects(); sweep_release();
                if (t.handle != 0) bury(t);
                g_live.store(false);
                if (g_deferring) { g_deferring = false; mgpu::probe::mvec_defer(false); }
                mgpu::diag::warn("[MGPU][R307] SWEEP could not start - off for this session.");
                return;
            }
            g_sw_built = true;
            if (g_pin && !g_pin_bound)
            {
                g_pin_bound = true;
                char l[420];
                snprintf(l, sizeof l, "[MGPU][R311] PIN bound: %s. Held for the session.", g_sw_desc);
                mgpu::diag::warn(l);
            }
            mgpu::gpu1::set_mvec_sweep(true);
            mgpu::probe::mvec_offer((unsigned long long)g_target_api.handle, g_w, g_h, static_cast<unsigned>(reshade::api::format::r16g16_float));
            mgpu::probe::mvec_force((unsigned long long)g_target_api.handle);   // the game's own same-size buffers must not win the pick
            mgpu::gpu1::set_mvec_extract_active(true);
            if (g_deferring) { g_deferring = false; mgpu::probe::mvec_defer(false); }
            return;
        }

        // R308: the keys. END marks the setting in force and holds it; END again releases it.
        // R311: none in pin mode - the setting is held for the session.
        const int key = g_pin ? 0 : sweep_keys();
        if (key == 3)
        {
            char l[560];
            if (!g_sw_hold)
            {
                g_sw_hold = true;
                snprintf(l, sizeof l, "[MGPU][R308] SWEEP MARK (CTRL+ALT+END) on setting #%u, %llu frames into it, %llu with a copy: %s. "
                                      "HELD - no auto-advance until CTRL+ALT+PAGEDOWN / PAGEUP moves on, or END again releases it.",
                         g_sw_id, g_sw_frames, g_sw_staged, g_sw_desc);
                mgpu::diag::warn(l);
                // R311: the mark is written back as the PIN of this setting, and the sweep is turned off in
                // the file, so the next launch feeds this setting alone (pin mode). Only reachable with
                // MVecSweep=1 set by the user and this key pressed; marking again overwrites.
                if (g_cb_n != 0)
                {
                    const sw_combo cb = g_cb[g_cb_i];
                    const sw_cand k = g_sc[cb.cand];
                    char pv[96];
                    snprintf(pv, sizeof pv, "%u,%u,%u,%u,%u,%u,%u", k.fmt, k.w, k.hh, k.levels, cb.dec, cb.chan, cb.pxk);
                    const bool w1 = mgpu::gpu1::ui_ini_write_word("MVecPin", pv);
                    const bool w2 = mgpu::gpu1::ui_ini_write("MVecSweep", 0);
                    snprintf(l, sizeof l, "[MGPU][R311] PIN %s: mgpu.ini MVecPin=%s and MVecSweep=0. The next launch feeds this setting alone "
                                          "(format, size, mips, decode) - no sweep, no keys. Delete the MVecPin line for the path as before.",
                             (w1 && w2) ? "written" : "NOT written (writer failed)", pv);
                    mgpu::diag::warn(l);
                }
            }
            else
            {
                g_sw_hold = false; g_sw_t0 = GetTickCount64();
                snprintf(l, sizeof l, "[MGPU][R308] SWEEP setting #%u released (CTRL+ALT+END): auto-advance again, %llu s from now.", g_sw_id, g_sweep_ms / 1000ull);
                mgpu::diag::info(l);
            }
        }
        const bool timed = !g_sw_hold && GetTickCount64() - g_sw_t0 >= g_sweep_ms;
        if ((timed || key == 1 || key == 2) && g_cb_n != 0)
        {
            char l[360];
            snprintf(l, sizeof l, "[MGPU][R307] SWEEP setting #%u ended (%s): %llu frames, %llu with a copy of the buffer%s.",
                     g_sw_id, key == 1 ? "CTRL+ALT+PAGEDOWN" : (key == 2 ? "CTRL+ALT+PAGEUP" : "time"), g_sw_frames, g_sw_staged,
                     g_sw_staged == 0ull ? " - NONE: the engine never made the write->read edge this buffer was expected at, so this setting fed zeros" : "");
            mgpu::diag::info(l);
            g_sw_hold = false;
            if (key == 2) g_cb_i = (g_cb_i + g_cb_n - 1u) % g_cb_n;   // R308: back one, same pass
            else if (++g_cb_i >= g_cb_n) { g_cb_i = 0; ++g_sw_pass; (void)sweep_list(); }
            if (!sweep_apply() && sweep_list()) { g_cb_i = 0; (void)sweep_apply(); }
        }
        ++g_sw_frames;

        const int pi = g_pair_cur.load(std::memory_order_relaxed);
        if (pi < 0 || g_pairs[pi].staging == nullptr) return;
        ID3D12Resource *staging = g_pairs[pi].staging;
        const unsigned long long sf = g_sw_staged_frame.load(std::memory_order_acquire);
        bool staged = (sf == f - 1 || sf == f);
        if (g_sw_settle != 0u) { --g_sw_settle; staged = false; }
        if (staged) ++g_sw_staged;

        ID3D12CommandQueue *gq = reinterpret_cast<ID3D12CommandQueue *>(static_cast<uintptr_t>(q->get_native()));
        if (gq == nullptr) return;
        if (g_fence_v >= 2 && g_fence->GetCompletedValue() < g_fence_v - 1)
        { g_fence->SetEventOnCompletion(g_fence_v - 1, g_fence_ev); WaitForSingleObject(g_fence_ev, 20); }
        ID3D12CommandAllocator *al = g_alloc[g_parity]; g_parity ^= 1u;
        if (FAILED(al->Reset()) || FAILED(g_list->Reset(al, g_sw_pso[g_sw_fam]))) return;
        D3D12_RESOURCE_BARRIER b[2] = {};
        b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b[0].Transition.pResource = staging;
        b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b[1].Transition.pResource = g_target;
        b[1].Transition.StateBefore = g_target_state; b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        g_list->ResourceBarrier(2, b);
        g_list->SetComputeRootSignature(g_sw_rs);
        ID3D12DescriptorHeap *heaps[1] = { g_heap };
        g_list->SetDescriptorHeaps(1, heaps);
        g_list->SetComputeRootDescriptorTable(0, g_heap->GetGPUDescriptorHandleForHeapStart());
        g_sw_const[4] = staged ? 0u : 1u;
        g_list->SetComputeRoot32BitConstants(1, 12, g_sw_const, 0);
        g_list->Dispatch((g_w + 7u) / 8u, (g_h + 7u) / 8u, 1u);
        b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        g_list->ResourceBarrier(1, &b[0]);
        g_list->Close();
        ID3D12CommandList *lists[1] = { g_list };
        gq->ExecuteCommandLists(1, lists);
        gq->Signal(g_fence, ++g_fence_v);
        cl->barrier(g_target_api, reshade::api::resource_usage::unordered_access, reshade::api::resource_usage::shader_resource);
        g_target_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
}   // namespace

void init(void *game_device_native, unsigned screen_w, unsigned screen_h)
{
    // R280f: a second chain resizes only when it is on the same device (a resize of the
    // game's chain); another device's chain never moves the scene size.
    // R280g/R280h: a different size on the game's device is a RESET (the staging, the
    // target and the census candidate were built at the old size; copy_resource between
    // sizes is undefined) - PENDING until the new size has held RESET_SETTLE frames, so a
    // chain that flips size for a menu and returns costs nothing. Runs in on_finish_effects.
    if (g_on.load())
    {
        if (game_device_native != g_dev || screen_w == 0 || screen_h == 0) return;
        g_cur_w = screen_w; g_cur_h = screen_h;   // R280i: known even while dormant, for the lift
        if (g_dormant || g_dormant_until != 0) return;
        // R280l: nothing built yet (RE4-X7: the chain goes 1920x1080 -> 2560x1440 at every
        // launch, before gameplay) - nothing to tear down, so the new size is taken at once.
        if (!g_objects_ok && g_src.load(std::memory_order_relaxed) == 0)
        {
            if (screen_w != g_w || screen_h != g_h) { g_w = screen_w; g_h = screen_h; g_pend_w = g_pend_h = 0; }
            return;
        }
        if (screen_w == g_w && screen_h == g_h)
        {
            if (g_pend_w != 0)
            {
                char l[200];
                snprintf(l, sizeof l, "[MGPU][R280] scene size back to %ux%u before the %ux%u reset ran: cancelled, nothing rebuilt.", g_w, g_h, g_pend_w, g_pend_h);
                mgpu::diag::info(l);
                g_pend_w = g_pend_h = 0;
            }
            return;
        }
        if (screen_w != g_pend_w || screen_h != g_pend_h) { g_pend_w = screen_w; g_pend_h = screen_h; g_pend_since = g_frame.load(std::memory_order_relaxed); }
        return;
    }
    if (mgpu::gpu1::ui_ini_read("MVecExtractOff", 0) == 1) return;
    char l[700];
    const int learned = mgpu::gpu1::ui_ini_read("MVecLearned", -1);
    int fmt = mgpu::gpu1::ui_ini_read("MVecExtract", 0);
    // R307: the sweep, a test mode. Read once here; absent = off and nothing of it runs.
    g_sweep = (mgpu::gpu1::ui_ini_read("MVecSweep", 0) == 1);
    if (g_sweep)
    {
        int sec = mgpu::gpu1::ui_ini_read("MVecSweepSeconds", 15);
        if (sec < 3) sec = 3;
        if (sec > 600) sec = 600;
        g_sweep_ms = (unsigned long long)sec * 1000ull;
        fmt = 0;
        g_cap = MAX_SWEEP;   // R308
    }
    // R309: MVecStepAside=1 forces the zero field on a no-contract title - nothing to extract, R280 is not armed.
    // R311: the same through MVecSource (3 = zero field, 2 = the tap: R280 is not armed either). mvec_source_mode
    // reads the file and stores the value for the hot paths - this arm comes before the hold reads the keys.
    const int r311_src = mgpu::gpu1::mvec_source_mode();
    if (!g_sweep && (mgpu::gpu1::mvec_step_aside_mode() == 1 || r311_src == 2 || r311_src == 3)) return;
    // R311: MVecPin - the setting a sweep's mark wrote. Pin mode uses the sweep machinery (any format and size,
    // the sweep's decodes), so it is set up like the sweep but with one fixed setting. A sweep asked for at the
    // same time wins (the person is testing again).
    if (!g_sweep)
    {
        char pv[96];
        mgpu::gpu1::ui_ini_read_word("MVecPin", pv, sizeof pv);
        unsigned v[7] = {};
        if (pv[0] != 0 && sscanf(pv, "%u,%u,%u,%u,%u,%u,%u", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) == 7 && v[1] != 0u && v[2] != 0u)
        {
            g_pin = true; g_pin_fmt = v[0]; g_pin_w = v[1]; g_pin_h = v[2]; g_pin_levels = v[3]; g_pin_dec = v[4]; g_pin_chan = v[5]; g_pin_pxk = v[6];
            g_sweep = true; fmt = 0; g_cap = MAX_SWEEP;   // the sweep's admission and list, one setting of it
        }
        else if (pv[0] != 0)
        {
            snprintf(l, sizeof l, "[MGPU][R311] MVecPin=%s could not be read (7 numbers: fmt,w,h,mips,dec,chan,pxk expected): ignored, the path as before.", pv);
            mgpu::diag::warn(l);
        }
    }
    // Runs unless the title learned depth only (99). MVecExtract=<fmt>, written
    // at the first teardown after the source was decided, only shortens the
    // decision (2 windows of that format instead of 10 by signature).
    // R307: the sweep runs whatever MVecLearned says - it is asked for explicitly.
    if (learned == 99 && !g_sweep && r311_src != 1) return;   // R311: MVecSource=1 asks for R280 whatever was learned
    if (fmt != 0 && !four_ch16((unsigned)fmt)) fmt = 0;
    g_dev = game_device_native; g_d3d = reinterpret_cast<ID3D12Device *>(game_device_native);
    g_w = screen_w; g_h = screen_h; g_want_fmt = fmt;
    snprintf(l, sizeof l, "[MGPU][R280] MVEC EXTRACT armed on a D3D12 chain (%ux%u): %s. Inert the moment this title initialises NGX "
                          "(a contract title keeps its own vectors). MVecExtractOff=1 turns it off.",
             screen_w, screen_h, fmt != 0 ? "learned source format from mgpu.ini" : "first launch - the source is decided by usage signature");
    mgpu::diag::info(l);
    if (g_pin)
    {
        snprintf(l, sizeof l, "[MGPU][R311] PIN (MVecPin): the setting marked in a sweep - fmt=%u %ux%u mips=%u decode %s %s %s - is fed alone through the "
                              "sweep's feed once the census lists it. No auto-advance, no keys. The judge runs on it as on any bound vectors. "
                              "Delete the MVecPin line for the path as before.",
                 g_pin_fmt, g_pin_w, g_pin_h, g_pin_levels, g_pin_dec ? "centred" : "raw", g_pin_chan ? "zw" : "xy", g_pin_pxk ? "scaled" : "unscaled");
        mgpu::diag::warn(l);
    }
    else if (g_sweep)
    {
        snprintf(l, sizeof l, "[MGPU][R307] SWEEP ON (MVecSweep=1, a test mode): every buffer written and read every frame at half to full scene size, "
                              "two- and four-channel (R308: every format, mip chains as mip 0), is fed in turn for %llu s (MVecSweepSeconds); the warp test scores each "
                              "(it needs camera motion; your eye does not). R308 keys, game in front: CTRL+ALT+PAGEDOWN next setting, CTRL+ALT+PAGEUP previous, "
                              "CTRL+ALT+END marks the setting in force in this log and holds it (END again releases it).",
                 g_sweep_ms / 1000ull);
        mgpu::diag::warn(l);
    }
    reshade::register_event<reshade::addon_event::init_resource>(on_init_resource);
    reshade::register_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
    reshade::register_event<reshade::addon_event::barrier>(on_barrier);
    // The probe publishes no velocity source until our target exists (or 900
    // RENDERED frames pass without a fit, or a contract shows): otherwise its census would arm the
    // stream on a smaller two-channel buffer first (RE4-L1: 1280x720) and the
    // learning would spend this launch rejecting it.
    g_deferring = true; mgpu::probe::mvec_defer(true);
    g_on.store(true);
}

bool on() { return g_on.load() && g_live.load(); }

void on_finish_effects(void *reshade_command_list, void *reshade_command_queue)
{
    if (!g_on.load()) return;
    reshade::api::command_list *cl = static_cast<reshade::api::command_list *>(reshade_command_list);
    reshade::api::command_queue *q = static_cast<reshade::api::command_queue *>(reshade_command_queue);
    if (cl == nullptr || q == nullptr) return;
    const unsigned long long f = g_frame.fetch_add(1, std::memory_order_relaxed) + 1;
    reap(false);   // R280p: targets torn down GRAVE_FRAMES ago

    // A contract title: go inert, once, say it. R311d: the same path when the judge stepped aside from
    // our vectors (the extract of this title carries no motion - Far Cry 6): stand down for the session.
    const bool r311d_down = g_live.load(std::memory_order_relaxed) && (f % 30ull) == 0ull && !g_sweep && mgpu::gpu1::mvec_extract_stand_down();
    if ((g_live.load(std::memory_order_relaxed) && (f % 30ull) == 0ull && mgpu::gpu1::vectors_contract()) || r311d_down)   // R280k: Init seen OR the game's NGX table. R311: not with MVecSource set
    {
        g_live.store(false);
        // R280k: anything already built goes too, and the census forgets our target -
        // otherwise the probe could keep naming it (largest candidate) over the game's own.
        if (g_objects_ok || g_src.load(std::memory_order_relaxed) != 0)
        {
            const reshade::api::resource t = g_target_api;
            release_objects();
            if (t.handle != 0) { mgpu::probe::mvec_withdraw((unsigned long long)t.handle); bury(t); }   // R280p
            g_src.store(0); g_src_fmt = 0; g_objects_tried = false;
        }
        if (g_deferring) { g_deferring = false; mgpu::probe::mvec_defer(false); }
        mgpu::gpu1::set_mvec_extract_active(false);
        mgpu::gpu1::set_mvec_extract_deciding(false);   // R280j
        if (r311d_down)
            mgpu::diag::info("[MGPU][R311d] R280 stood down: the judge stepped aside from its vectors. Target withdrawn, objects released, "
                             "no extraction for the rest of this session. The census proceeds on the game's own targets.");
        else
            mgpu::diag::info("[MGPU][R280] this title initialised NGX (a contract): extraction inert from here - its own vectors are the route.");
        return;
    }
    if (!g_live.load(std::memory_order_relaxed) || g_dormant) return;
    // R307: the sweep has its own frame; no decision, no resets, no dormancy.
    if (g_sweep) { sweep_frame(cl, q, f); return; }

    // R280i: dormant for a window - lift it when the window has passed. The pick stays
    // deferred throughout (no other buffer gets published: RE4's 1280x720 would strobe).
    if (g_dormant_until != 0)
    {
        const unsigned long long now = GetTickCount64();
        if (now < g_dormant_until) return;
        g_dormant_until = 0; g_reset_n = 0; g_reset_i = 0;
        g_pend_w = g_pend_h = 0;
        mgpu::diag::info("[MGPU][R280] dormancy over (5 minutes): extraction back on; the decision runs again at the current scene size.");
        if (g_cur_w != 0 && (g_cur_w != g_w || g_cur_h != g_h)) { g_w = g_cur_w; g_h = g_cur_h; }
        return;
    }

    // R280h/R280i: the pending reset, once the new size has held long enough. Bounded
    // per 5-minute window: the 4th reset inside the window is the last - dormant for
    // 5 minutes (handlers return at their first load: no lock, no copy, no compute).
    if (g_pend_w != 0 && f - g_pend_since >= (unsigned long long)RESET_SETTLE)
    {
        const unsigned w = g_pend_w, h = g_pend_h; g_pend_w = g_pend_h = 0;
        const unsigned long long now = GetTickCount64();
        // drop resets older than the window
        unsigned in_window = 0;
        for (unsigned i = 0; i < g_reset_n && i < RESET_MAX; ++i) if (now - g_reset_ms[i] <= WINDOW_MS) ++in_window;
        if (in_window < RESET_MAX) { if (g_reset_n < RESET_MAX) ++g_reset_n; g_reset_ms[g_reset_i] = now; g_reset_i = (g_reset_i + 1u) % RESET_MAX; reset_to(w, h); return; }
        // the bound: release everything, dormant for one window
        reset_to(w, h);
        ++g_dormancies;
        if (g_dormancies >= DORMANT_MAX)
        {
            g_dormant = true; g_live.store(false); mgpu::gpu1::set_mvec_extract_deciding(false);   // R280j
            mgpu::diag::warn("[MGPU][R280] scene size changed 4 times in 5 minutes, for the 4th time this session: extraction OFF for the rest of the session. The next launch starts fresh.");
            return;
        }
        g_dormant_until = now + WINDOW_MS; mgpu::gpu1::set_mvec_extract_deciding(false);   // R280j
        char l[260];
        snprintf(l, sizeof l, "[MGPU][R280] scene size changed %u times in 5 minutes: extraction DORMANT for 5 minutes (no copies, no compute, no decision; vectors absent meanwhile). Dormancy %u of %u this session.",
                 RESET_MAX, g_dormancies, DORMANT_MAX);
        mgpu::diag::warn(l);
        return;
    }

    // R280j: tell the arm's hold whether a decision is coming with evidence.
    mgpu::gpu1::set_mvec_extract_deciding(g_src.load(std::memory_order_relaxed) == 0 && g_deferring && g_last_written);

    // Decide the source (once, or again if it was destroyed).
    if (g_src.load(std::memory_order_relaxed) == 0)
    {
        if ((f % 30ull) != 0ull) return;
        if (!decide_source(f))
        {
            // R280b: the give-up clock is 30 windows in which SOME candidate was written
            // (the engine is rendering and nothing fits), never wall frames: a menu that
            // renders no G-buffer runs no clock, so a long menu cannot release the
            // probe's pick onto a smaller buffer before gameplay has started.
            if (g_deferring && g_active_windows >= 30u)
            {
                g_deferring = false; mgpu::probe::mvec_defer(false);
                mgpu::diag::info("[MGPU][R280] no four-channel scene-sized target with a per-frame write/read signature in 900 rendered frames: "
                                 "the probe's census proceeds on its own. The signature keeps being checked; a late source is offered when it settles.");
            }
            return;
        }
        char l[300];
        snprintf(l, sizeof l, "[MGPU][R280] source decided at f=%llu: 0x%llx fmt=%u (four-channel, scene size, written and read every frame). Extracting x,y from here.",
                 f, g_src.load(), g_src_fmt);
        mgpu::diag::info(l);
        if (g_staging == nullptr && !build_objects(cl->get_device()) && g_deferring)
        { g_deferring = false; mgpu::probe::mvec_defer(false); }   // failed: the census proceeds as before
        return;
    }
    if (!g_objects_ok) return;
    // R280d: how many copy edges the last frame had (1 = one write, as TP3; 2+ = the
    // target is written more than once per frame and the last write is what we hold).
    {
        const unsigned e = g_edges_frame.exchange(0u, std::memory_order_relaxed);
        if (e != 0u) ++g_hist[e >= 3u ? 2 : e - 1u];
        mgpu::gpu1::set_mvec_extract_edges(e);                                       // R280e: the judge reads it
        g_edge_first.store(mgpu::gpu1::mvec_extract_edge_request(), std::memory_order_relaxed);   // R280e: the judge's choice for the next frame
    }
    // Only when this frame's staging copy was recorded by the barrier handler.
    // R280g: no copy this frame (the engine did not write the source: a pause, a menu
    // over a frozen scene, the window in the background - RE4-X6) -> the target is
    // ZEROED once, so GPU 1 does not keep applying the last real motion to a picture
    // that changes without it. The first real write after that extracts as usual.
    const bool staged = (g_staged_frame.load(std::memory_order_acquire) == f - 1 || g_staged_frame.load(std::memory_order_acquire) == f);
    // [N2-e 2026-11-25] WITH THE SWEEP ON, A FRAME WITHOUT A COPY KEEPS THE LAST FIELD.
    // Measured 22:52 (setting #19): 36 copies in 238 frames - 15%. The author's rule below zeroes the target on
    // the first frame without a copy, so the model saw real motion on one frame in six and zeros on the other
    // five; at slow camera movement that alternation is the flicker. The sweep's question is "does this field
    // explain the motion", and it cannot be answered while seven frames in eight are forced to no-motion. The
    // zero-once rule is untouched outside the sweep (and the sweep is a test mode by definition).
    if (!staged && (g_zeroed || g_sweep)) return;
    const bool zero_pass = !staged && !g_sweep;

    // ---- our list: staging -> target (x,y), on the game's queue ----
    ID3D12CommandQueue *gq = reinterpret_cast<ID3D12CommandQueue *>(static_cast<uintptr_t>(q->get_native()));
    if (gq == nullptr) return;
    // the allocator of this parity must be free: wait for the fence of two frames ago
    if (g_fence_v >= 2 && g_fence->GetCompletedValue() < g_fence_v - 1)
    { g_fence->SetEventOnCompletion(g_fence_v - 1, g_fence_ev); WaitForSingleObject(g_fence_ev, 20); }
    ID3D12CommandAllocator *al = g_alloc[g_parity]; g_parity ^= 1u;
    if (FAILED(al->Reset()) || FAILED(g_list->Reset(al, g_pso))) return;

    D3D12_RESOURCE_BARRIER b[2] = {};
    b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b[0].Transition.pResource = g_staging;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b[1].Transition.pResource = g_target;
    b[1].Transition.StateBefore = g_target_state; b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    g_list->ResourceBarrier(2, b);
    g_list->SetComputeRootSignature(g_rs);
    ID3D12DescriptorHeap *heaps[1] = { g_heap };
    g_list->SetDescriptorHeaps(1, heaps);
    g_list->SetComputeRootDescriptorTable(0, g_heap->GetGPUDescriptorHandleForHeapStart());
    const unsigned c[4] = { g_w, g_h, zero_pass ? 1u : 0u, 0 };
    g_list->SetComputeRoot32BitConstants(1, 4, c, 0);
    g_list->Dispatch((g_w + 7u) / 8u, (g_h + 7u) / 8u, 1u);
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    g_list->ResourceBarrier(1, &b[0]);   // staging back to COPY_DEST for the next mid-frame copy
    g_list->Close();
    ID3D12CommandList *lists[1] = { g_list };
    gq->ExecuteCommandLists(1, lists);
    gq->Signal(g_fence, ++g_fence_v);
    g_target_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    // ---- on ReShade's list (executed after ours on the same queue): the target's
    // UAV -> SRV barrier, so it sits in the state the R277 tap assumes
    // (shader_resource) when the tap copies it into the slot, before the seal. ----
    cl->barrier(g_target_api, reshade::api::resource_usage::unordered_access, reshade::api::resource_usage::shader_resource);
    g_target_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (zero_pass) { g_zeroed = true; return; }
    g_zeroed = false;
    ++g_extracted;
    if (g_extracted == 1 || g_extracted == 600 || (g_extracted % 6000ull) == 0ull)
    {
        char l[400];
        snprintf(l, sizeof l, "[MGPU][R280] extracted %llu frame(s) into the virtual velocity target 0x%llx (f=%llu). Source write edges per frame so far: "
                              "1 edge %llu frame(s), 2 edges %llu, 3+ edges %llu (edge extracted: %s).",
                 g_extracted, (unsigned long long)g_target_api.handle, f, g_hist[0], g_hist[1], g_hist[2], g_edge_first.load(std::memory_order_relaxed) ? "first of the frame" : "last of the frame");
        mgpu::diag::info(l);
    }
}

void shutdown()
{
    if (!g_on.load()) return;
    reshade::unregister_event<reshade::addon_event::init_resource>(on_init_resource);
    reshade::unregister_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
    reshade::unregister_event<reshade::addon_event::barrier>(on_barrier);
    // R280c: no MVecExtract write. ReShade raises no destroy_device on a clean exit
    // (V21, dllmain), so this ran on no clean exit; and the next launch decides in
    // 300 gameplay frames anyway. The key stays honoured when a user sets it.
    mgpu::gpu1::set_mvec_extract_active(false);
    mgpu::gpu1::set_mvec_extract_deciding(false);   // R280j
    g_src.store(0);
    if (g_deferring) { g_deferring = false; mgpu::probe::mvec_defer(false); }
    const reshade::api::resource t = g_target_api;
    release_objects();   // waits for our last list, then drops our objects
    sweep_release();     // R307: after the wait above
    if (g_sweep) { mgpu::gpu1::set_mvec_sweep(false); mgpu::probe::mvec_force(0ull); }
    else if (mgpu::gpu1::mvec_source_in_force() == 1) mgpu::probe::mvec_force(0ull);   // R311
    if (t.handle != 0 && g_api_dev != nullptr) g_api_dev->destroy_resource(t);   // the device is alive during destroy_device
    reap(true);   // R280p: and anything still waiting in the grave
    g_api_dev = nullptr;
    g_on.store(false);
}
}   // namespace mgpu::mvec_extract
