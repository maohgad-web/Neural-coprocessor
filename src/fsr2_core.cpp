// MGPU Bridge - FSR2 core (M1, 2026-12-05): the generic pass anchor and contract publisher.
//
// READ-ONLY. Every handler returns "continue"; nothing is copied, replaced or armed here.
//
// [M6c 2026-12-06] THE TWO LINES ABOVE WERE TRUE OF M1 AND ARE NOT TRUE OF THIS FILE ANY MORE. The
// anchor, the cbFSR2 read, the contract and the camera are still read-only. What stopped being
// read-only is ONE dispatch: when FfxBackend names a backend, the accumulate is handed to
// fsr2_dlss.cpp and, if that backend wrote the output, the dispatch is skipped. The rule that the
// M1 wording was protecting still holds and is the reason the backend sits behind a struct of raw
// handles: NOTHING VENDOR-SPECIFIC MAY COME THROUGH THIS FILE'S CONTRACT OR ACQUISITION PATH. Only a
// number (0/1/2) enters here; the vendor logic and every NVIDIA name live in fsr2_dlss.cpp.
//
// The pass anchor names a compute pass by the FNV-1a of its bytecode and looks the id up in the
// ACTIVE PROFILE's table. All title/version data (which id is which role, which t/u slot carries
// the texture, where cbFSR2's fields sit, the title's depth/vector conventions) lives in a profile;
// this file contains none of it. The acquisition order and the multi-view rule are transcribed from
// RE4DLSS (upscaler.cpp: ReadCb0 533-589, ReadBuffer 307-349, ComputeView 510-531, SecondaryView
// 1469-1496), which is the reference implementation that already works on this title.
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>

#include "fsr2_core.hpp"
#include "taa_profile.hpp"   // A2: the TAA-line data (pass id, slots, mv scale); PURE DATA
#include "camera_provider.hpp"
#include "calibrator.hpp"
#include "depth_src.hpp"
#include "fsr2_dlss.hpp"   // M6c: the backend behind the replacement point. Vendor code, not vendor logic here.
#include "gpu1_context.hpp"
#include "alt_ffx_hook.hpp"
#include "alt_fsr2_hook.hpp"
#include "diag.hpp"
#include "mgpu_ini_parser.hpp"
#include "probe.hpp"   // G1: the mvec census gives (w,h,fmt) for a handle the init_resource catalogue missed

#include <reshade.hpp>
#include "descriptor_tracking.hpp"

namespace mgpu
{
namespace fsr2core
{
namespace
{
std::atomic<bool> g_registered{false};
int g_key = 0;                    // 1 on, 2 off; read once in register_events
// G1 (2026-12-06): the read-only compute-pass inventory. Default 0; set by FfxDumpOnce=1.
// It is an INSTRUMENT, not a gate: it writes a file and changes no frame.
int g_dump_once = 0;
// A2 (2026-12-06): the TAA-line consumer declaration. Default off (TaaProfile absent). READ-ONLY:
// the pass's own slots are published as a PARTIAL contract (colour/depth/velocity + render/scale/flags);
// the draw is not changed, no source is replaced.
int g_taa_active = 0;
uint32_t g_taa_pass = 0;
uint32_t g_taa_depth_reg = 0, g_taa_mvec_reg = 0, g_taa_color_reg = 0, g_taa_color2_reg = 0, g_taa_mask_reg = 0;
float g_taa_scale_x = 0.5f, g_taa_scale_y = -0.5f;
unsigned g_taa_depth_inverted = 0, g_taa_src = 5;
unsigned g_taa_tdb = 0, g_taa_decode = 0;
unsigned long long g_taa_pub = 0;
bool g_taa_said_missing = false;
const profile *g_profile = nullptr;

int ini_int(const char *name, int dflt)
{
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm)) return dflt;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return dflt;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return dflt;
    slash[1] = L'\0';
    wchar_t path[MAX_PATH];
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu.ini", mod);
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return dflt;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return dflt;
    buf[got] = '\0';
    const char *v = mgpu::config::find(buf.data(), got, name);
    return v != nullptr ? atoi(v) : dflt;
}

bool enabled() { return g_key == 1; }

uint32_t fnv1a(const void *data, size_t n)
{
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

const pass_entry *find_pass(uint32_t id)
{
    if (g_profile == nullptr) return nullptr;
    for (uint32_t i = 0; i < g_profile->pass_count; ++i)
        if (g_profile->passes[i].id == id) return &g_profile->passes[i];
    return nullptr;
}

// (the per-role lookup is gone: the chain table now names the PASS that fills each role, so one pass can fill
//  more than one - see chain_slot in fsr2_core.hpp)

// ---- per-command-list compute stage state (RE4DLSS StageState 164-186) ----
// [G1 2026-12-06] root descriptors can be BUFFERS (range) or VIEWS (texture SRV/UAV). The first
// version only stored buffer ranges, so `compute_view` could not see a texture bound as a root SRV -
// which is exactly how many D3D12 engines bind depth/motion vectors. `view` is that missing half.
struct root_desc { reshade::api::shader_stage stages; reshade::api::descriptor_type type; reshade::api::buffer_range range; reshade::api::resource_view view{}; };
struct const_block { reshade::api::shader_stage stages; std::vector<uint32_t> values; };
struct stage_state
{
    reshade::api::pipeline_layout layout{};
    std::map<uint32_t, root_desc> roots;
    std::map<uint32_t, reshade::api::descriptor_table> tables;
    std::map<uint32_t, const_block> constants;
    // The chain the reference gathers from the recognised passes (upscaler.cpp:1609-1635).
    uint64_t reactive = 0, motion = 0, depth = 0, color = 0, output = 0;
    void use(reshade::api::pipeline_layout l)
    {
        if (l.handle == layout.handle) return;
        layout = l;
        roots.clear();
        tables.clear();
        constants.clear();
    }
};

// ---- per-command-list state (reference upscaler.cpp:193-235) ----
// The reference keeps stages, the bound pipeline, the chain and the depth state on the command
// list itself; no global map and no mutex is touched by bind/push/dispatch. State is only read and
// written on the render thread inside ReShade events.
struct __declspec(uuid("3b7e2c1a-9d4f-4a6b-8c2e-5f1d0a7b6c3e")) list_state
{
    uint32_t cs = 0;
    // G1 v4: the pixel shader of the last graphics pipeline bound to this list. The TAA resolve is a
    // PS draw in the reference implementations (GRB matches CreatePixelShader("TemporalAA_*")), so the
    // compute-only scan could never see it. Dump-only; 0 means no graphics pipeline bound.
    uint32_t ps = 0;
    stage_state st_ps;
    reshade::api::pipeline pipe{};
    reshade::api::pipeline_stage pipe_stages = reshade::api::pipeline_stage::all;
    stage_state st;
    uint32_t depth_state = 0;
    uint64_t depth_state_handle = 0;
    bool depth_state_valid = false;
};
list_state *state_of(reshade::api::command_list *cl)
{
    return (cl != nullptr) ? cl->get_private_data<list_state>() : nullptr;
}

std::mutex g_pipe_mutex;                            // pipeline table + one-time pass logs (init only)
std::unordered_map<uint64_t, uint32_t> g_pipes;     // pipeline handle -> compute shader id
std::unordered_map<uint64_t, uint32_t> g_pipes_ps;  // G1 v4: pipeline handle -> pixel shader id (dump only)
std::mutex g_copy_mutex;                            // g_copies (reference: g_copyMutex)
struct copy_source { uint64_t size = 0; reshade::api::resource src = { 0 }; uint64_t src_offset = 0; };
std::map<uint64_t, std::map<uint64_t, copy_source>> g_copies;   // dst buffer -> dst offset -> source
size_t g_copy_count = 0;
std::set<uint32_t> g_seen_known, g_seen_unknown;
std::mutex g_frame_mutex;                           // main-view decision / last frame (once a frame)
std::atomic<uint32_t> g_last_render_w{0}, g_last_render_h{0};
std::atomic<uint64_t> g_first_mask{0};              // one-time FIRST DISPATCH per pass slot
std::atomic<unsigned long long> g_n_dispatch{0}, g_n_known{0}, g_n_cb_seen{0}, g_n_published{0};
std::atomic<bool> g_said_cb{false}, g_said_no_cb{false}, g_said_layout{false}, g_said_root_fail{false};
std::atomic<bool> g_said_secondary{false}, g_said_missing{false};
// S1: the depth declaration is one-writer; these say (once) why this route stayed out.
std::atomic<bool> g_said_api_owner{false}, g_said_state_special{false}, g_said_state_missing{false};
// S1: [R381i] rate limit. The tuple is extents/flags/src, NOT resource handles: the output
// ping-pongs every frame, so including handles would defeat the limit.
struct log_tuple { uint32_t rw, rh, dw, dh, flags, src; };
std::mutex g_log_mutex;
bool g_have_log_tuple = false;
log_tuple g_last_log_tuple{};
// Multi-view rejection: the main view is the largest display area seen; a view at <= half of it is
// a second view (a scope), and the game's own FSR 2 keeps it (RE4DLSS SecondaryView 1469-1496).
uint32_t g_main_w = 0, g_main_h = 0;
uint64_t g_main_area = 0, g_last_frame = UINT64_MAX;
std::atomic<bool> g_said_cam_pass{false}, g_said_cam_first{false}, g_said_cam_bad{false}, g_said_cam_nocb{false};
std::atomic<unsigned long long> g_n_cam_ok{0}, g_n_cam_bad{0}, g_n_cam_nocb{0};

// ---- reading a buffer: direct when the CPU can map it, else through the copy that filled it ----
// RE4DLSS ReadBuffer (upscaler.cpp:307-349). A default-heap buffer cannot be mapped; it is read
// through the copy that filled it, never through a map attempt on the default heap.
bool read_buffer(reshade::api::device *dev, const reshade::api::buffer_range &r, void *out, uint32_t bytes, const char **how)
{
    const reshade::api::resource_desc d = dev->get_resource_desc(r.buffer);
    void *data = nullptr;
    if (d.heap != reshade::api::memory_heap::default_ &&
        dev->map_buffer_region(r.buffer, r.offset, bytes, reshade::api::map_access::read_only, &data) && data != nullptr)
    {
        memcpy(out, data, bytes);
        dev->unmap_buffer_region(r.buffer);
        *how = "direct";
        return true;
    }
    copy_source cs{};
    uint64_t dst_base = 0;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(g_copy_mutex);
        auto b = g_copies.find(r.buffer.handle);
        if (b != g_copies.end())
        {
            auto it = b->second.upper_bound(r.offset);
            if (it != b->second.begin())
            {
                --it;
                const uint64_t end = (it->second.size == UINT64_MAX) ? UINT64_MAX : it->first + it->second.size;
                if (r.offset + bytes <= end)
                {
                    cs = it->second;
                    dst_base = it->first;
                    found = true;
                }
            }
        }
    }
    if (found && cs.src.handle != 0)
    {
        data = nullptr;
        if (dev->map_buffer_region(cs.src, cs.src_offset + (r.offset - dst_base), bytes,
                                   reshade::api::map_access::read_only, &data) && data != nullptr)
        {
            memcpy(out, data, bytes);
            dev->unmap_buffer_region(cs.src);
            *how = "copy-source";
            return true;
        }
        *how = "copy-source unreadable";
        return false;
    }
    *how = (d.heap == reshade::api::memory_heap::default_) ? "default-heap, no copy source" : "map failed";
    return false;
}

// M5b: the chain depth's last barrier state, per command list. S2: this used to be a global
// map of every resource under g_mutex; the per-list state makes it one pointer and one compare.
void on_barrier(reshade::api::command_list *cl, uint32_t count, const reshade::api::resource *res,
                const reshade::api::resource_usage *, const reshade::api::resource_usage *after)
{
    if (!enabled() || cl == nullptr || res == nullptr || after == nullptr) return;
    list_state *s = state_of(cl);
    if (s == nullptr || s->st.depth == 0) return;
    for (uint32_t i = 0; i < count; ++i)
    {
        if (res[i].handle != s->st.depth) continue;
        s->depth_state = static_cast<uint32_t>(after[i]);
        s->depth_state_handle = s->st.depth;
        s->depth_state_valid = true;
    }
}

bool is_uav(reshade::api::descriptor_type t)
{
    return t == reshade::api::descriptor_type::unordered_access_view ||
           t == reshade::api::descriptor_type::texture_unordered_access_view ||
           t == reshade::api::descriptor_type::buffer_unordered_access_view;
}

// RE4DLSS ComputeView (upscaler.cpp:510-531): the texture at compute t<reg> (uav false) or u<reg>
// (uav true), space0, through the descriptor table and ReShade's descriptor tracking.
uint64_t compute_view(reshade::api::device *dev, const stage_state &st, uint32_t reg, bool uav)
{
    descriptor_tracking *dt = dev->get_private_data<descriptor_tracking>();
    if (dt == nullptr) return 0;
    for (const auto &[param, table] : st.tables)
    {
        if (table.handle == 0) continue;
        const reshade::api::pipeline_layout_param p = dt->get_pipeline_layout_param(st.layout, param);
        if (p.type != reshade::api::pipeline_layout_param_type::descriptor_table || p.descriptor_table.ranges == nullptr) continue;
        for (uint32_t r = 0; r < p.descriptor_table.count; ++r)
        {
            const reshade::api::descriptor_range &range = p.descriptor_table.ranges[r];
            if (range.type == reshade::api::descriptor_type::sampler ||
                range.type == reshade::api::descriptor_type::constant_buffer) continue;
            if (is_uav(range.type) != uav || range.dx_register_space != 0) continue;
            if (reg < range.dx_register_index || reg - range.dx_register_index >= range.count) continue;
            reshade::api::descriptor_heap heap = { 0 };
            uint32_t offset = 0;
            dev->get_descriptor_heap_offset(table, range.binding + (reg - range.dx_register_index), 0, &heap, &offset);
            const reshade::api::resource_view view = dt->get_resource_view(heap, offset);
            if (view.handle == 0) return 0;
            const reshade::api::resource res = dev->get_resource_from_view(view);
            return res.handle;
        }
    }
    // [G1 2026-12-06] ROOT SRV/UAV, the half the table walk cannot see. A D3D12 engine may bind the
    // depth or the motion-vector texture as a root descriptor (SetComputeRootShaderResourceView);
    // ReShade delivers that as push_descriptors with table.handle == 0, and it was previously dropped
    // for texture views (only buffer SRV/UAV and CBV were kept). Same register/space rule as tables.
    // G1 only: the production route keeps the shipped table-only lookup until a profile asks for root
    // descriptors deliberately (that change comes with its own regression arm).
    if (g_dump_once != 0)
    for (const auto &[param, rd] : st.roots)
    {
        if (rd.type != reshade::api::descriptor_type::shader_resource_view &&
            rd.type != reshade::api::descriptor_type::unordered_access_view) continue;
        if (rd.view.handle == 0) continue;
        if (is_uav(rd.type) != uav) continue;
        const reshade::api::pipeline_layout_param p = dt->get_pipeline_layout_param(st.layout, param);
        if (p.type != reshade::api::pipeline_layout_param_type::push_descriptors) continue;
        if (p.push_descriptors.dx_register_space != 0 || p.push_descriptors.dx_register_index != reg) continue;
        const reshade::api::resource res = dev->get_resource_from_view(rd.view);
        return res.handle;
    }
    return 0;
}

// WHICH UAV REGISTER OF THIS DISPATCH HOLDS `h`? UINT32_MAX when none does.
//
// The bound comes from the PIPELINE LAYOUT's own UAV ranges, not from a number written here. The slot probe
// dumps t0..t15/u0..u7 because that is what FSR2 uses; a scan bound copied from that dump would quietly stop
// working on a title whose output sits at u9 - and "quietly stops working" is the failure mode this project
// keeps paying for. The layout is the declaration of which registers exist.
uint32_t find_uav_holding(reshade::api::device *dev, const stage_state &st, uint64_t h)
{
    descriptor_tracking *dt = dev->get_private_data<descriptor_tracking>();
    if (dt == nullptr || h == 0) return UINT32_MAX;
    for (const auto &[param, table] : st.tables)
    {
        if (table.handle == 0) continue;
        const reshade::api::pipeline_layout_param p = dt->get_pipeline_layout_param(st.layout, param);
        if (p.type != reshade::api::pipeline_layout_param_type::descriptor_table || p.descriptor_table.ranges == nullptr)
            continue;
        for (uint32_t r = 0; r < p.descriptor_table.count; ++r)
        {
            const reshade::api::descriptor_range &range = p.descriptor_table.ranges[r];
            if (!is_uav(range.type) || range.dx_register_space != 0) continue;
            for (uint32_t i = 0; i < range.count; ++i)
            {
                const uint32_t reg = range.dx_register_index + i;
                if (compute_view(dev, st, reg, true) == h) return reg;
            }
        }
    }
    return UINT32_MAX;
}

// cbFSR2's fields, as 32-bit words, interpreted with the profile's layout. No validation: RE4DLSS's
// ReadCb0 returns the read, and its Cb checks only the sizes against the output texture. Every
// field gate we ever added here rejected a genuine buffer (see P1DIAG F3b audit), so there is none.
struct cb_view
{
    unsigned rw = 0, rh = 0, dw = 0, dh = 0, frame = 0;
    float jx = 0, jy = 0, pre = 0, fov = 0;
    // M6c: the reset edge this frame, as the contract computed it - handed back to the caller so the
    // backend resets its history on the SAME edge the contract announced. One decision, two readers.
    unsigned reset = 0;
};

void fill_cb(const unsigned char *b, const cb_layout &l, cb_view &o)
{
    memcpy(&o.rw, b + l.render_size * 4u, 4);
    memcpy(&o.rh, b + l.render_size * 4u + 4u, 4);
    memcpy(&o.dw, b + l.display_size * 4u, 4);
    memcpy(&o.dh, b + l.display_size * 4u + 4u, 4);
    memcpy(&o.frame, b + l.frame_index * 4u, 4);
    memcpy(&o.jx, b + l.jitter * 4u, 4);
    memcpy(&o.jy, b + l.jitter * 4u + 4u, 4);
    memcpy(&o.pre, b + l.pre_exposure * 4u, 4);
    memcpy(&o.fov, b + l.tan_half_fov * 4u, 4);
}

void log_cb(const char *from, uint32_t param, const char *how, const cb_view &f)
{
    const unsigned long long n = g_n_cb_seen.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    if (!g_said_cb.exchange(true))
    {
        char l[560];
        snprintf(l, sizeof l,
                 "[MGPU][R381h] FIRST cbFSR2 (%s, param %u, %s): render %ux%u display %ux%u | frame=%u | "
                 "jitter %.3f,%.3f | preExposure %.3f tanHalfFOV %.4f",
                 from, param, how, f.rw, f.rh, f.dw, f.dh, f.frame,
                 (double)f.jx, (double)f.jy, (double)f.pre, (double)f.fov);
        mgpu::diag::info(l);
    }
    else if ((n % 600ull) == 0ull)
    {
        char l[360];
        snprintf(l, sizeof l, "[MGPU][R381h] cbFSR2 f=%llu: render %ux%u display %ux%u frame=%u jitter %.3f,%.3f preExposure %.3f",
                 n, f.rw, f.rh, f.dw, f.dh, f.frame, (double)f.jx, (double)f.jy, (double)f.pre);
        mgpu::diag::info(l);
    }
}

// One-time whole-layout dump, so a field disagreement is settled against the data (words) rather
// than against a summary. Rows of 12 words, exactly as the 36-word buffer was printed before.
void log_words_once(const unsigned char *b, const cb_layout &l)
{
    static std::atomic<bool> said{false};
    if (said.exchange(true)) return;
    const uint32_t *w = reinterpret_cast<const uint32_t *>(b);
    const int count = static_cast<int>(l.bytes / 4u);
    for (int row = 0; row * 12 < count; ++row)
    {
        char l2[420];
        int at = snprintf(l2, sizeof l2, "[MGPU][R381h] cbFSR2 words %2d..%2d:", row * 12,
                          (row * 12 + 11 < count - 1) ? row * 12 + 11 : count - 1);
        const int end = (row * 12 + 12 < count) ? row * 12 + 12 : count;
        for (int k = row * 12; k < end; ++k) at += snprintf(l2 + at, sizeof l2 - at, " %08x", w[k]);
        mgpu::diag::info(l2);
    }
}

// M4a4 (2026-12-05): fixed-register probe, SAFE FOR THE RENDER THREAD.
//
// WHY THIS SHAPE. M4a2's full table walk called get_resource_desc for arbitrary slots (buffers,
// 1x1 textures, stale views) on the game's render thread; the title hung right after a dump.
// A diagnostic must not be able to block the render thread. This probe:
//   - uses compute_view(), the same descriptor lookup the PRODUCTION chain already calls;
//   - asks for a FIXED list of registers (t0..t15, u0..u5), no range walking;
//   - never calls get_resource_desc on an unknown slot beyond compute_view's view lookup;
//   - runs only with FfxSlotProbe=1 (default off), first 2 per role + every 1200th;
//   - prints one line with the handles and marks the ones equal to the chain.
std::atomic<bool> g_slot_probe{false};
// CamProbe (2026-12-06): a ONE-SHOT, bounded dump of each distinct compute pass's b0, in the shape the camera
// hunt needs. Why it exists: the reference chain gets its camera from a pass whose b0 is a SceneInfo block, and
// this title has no such block - its engine is a different one, so the camera is somewhere in a uniform buffer
// and that buffer has to be FOUND, not guessed. Reading 128 bytes of every distinct compute pass once costs 64
// device reads for a whole run and produces numbers that can be checked offline (a projection matrix is not
// mistakable for anything else). Default off; it is an identification instrument, not a route.
std::atomic<bool> g_cam_probe{false};
// M6c (2026-12-06): THE REPLACEMENT POINT'S BACKEND SELECTOR. Three modes, one variable:
//   kBackendNone  the game's FSR2 accumulate dispatch runs. The shipped behaviour, and the default.
//   kBackendDlss  FfxBackend=1 (or FfxReplace=2): the backend writes the display-size output and the
//                 original dispatch is skipped. Failure at any step falls back to this frame's FSR2.
//   kBackendEmpty FfxReplace=1: M6a's empty run - the dispatch is skipped and NOTHING writes. Kept
//                 because it is the regression bench that proves the point, the output resource and
//                 the restore path without a backend in the way.
enum { kBackendNone = 0, kBackendDlss = 1, kBackendEmpty = 2 };
std::atomic<int> g_backend{kBackendNone};
int g_dlss_preset = 0;   // FfxDlssPreset, read once: 0 = the snippet's own default (the reference's choice)
int g_dlss_hdr = -1;     // FfxDlssHdr, read once: -1 = the key is absent. Absent means "the title decides": on the
                         // declared route the create flags carry HDR (bit0), and forcing 0/1 over that is exactly
                         // the kind of second opinion this project keeps paying for. Present = an explicit override.
int g_dlss_mask = 1;     // FfxDlssMask, read once: documented in fsr2_dlss.hpp since M6c but never wired until now -
                         // a documented key that nothing reads is worse than no key, because it looks like a lever.
std::atomic<unsigned long long> g_n_replace{0};
std::atomic<bool> g_said_decl_point{false};

const char *chain_tag(uint64_t h, const stage_state &st)
{
    if (h == 0) return "";
    if (h == st.color) return " color";
    if (h == st.depth) return " depth";
    if (h == st.motion) return " mvec";
    if (h == st.output) return " output";
    if (h == st.reactive) return " reactive";
    return "";
}

void probe_pass_regs(reshade::api::command_list *cl, role r, const char *name)
{
    if (!g_slot_probe.load(std::memory_order_relaxed)) return;
    static std::atomic<unsigned long long> n[(int)role::unknown];
    const int idx = (int)r;
    if (idx < 0 || idx >= (int)role::unknown) return;
    const unsigned long long c = n[idx].fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    if (c > 2ull && (c % 1200ull) != 0ull) return;

    list_state *s = state_of(cl);
    if (s == nullptr) return;
    const stage_state &st = s->st;
    reshade::api::device *dev = cl->get_device();
    if (dev == nullptr) return;

    char l[1200];
    int at = snprintf(l, sizeof l, "[MGPU][R381m] PASS REGS role=%s #%llu: chain color=0x%llx depth=0x%llx mvec=0x%llx "
             "output=0x%llx reactive=0x%llx |", name, c,
             (unsigned long long)st.color, (unsigned long long)st.depth, (unsigned long long)st.motion,
             (unsigned long long)st.output, (unsigned long long)st.reactive);
    for (uint32_t reg = 0; reg <= 15u && at > 0 && at < (int)sizeof l - 64; ++reg)
    {
        const uint64_t h = compute_view(dev, st, reg, false);
        at += snprintf(l + at, sizeof l - at, " t%u=0x%llx%s", reg, (unsigned long long)h, chain_tag(h, st));
    }
    for (uint32_t reg = 0; reg <= 5u && at > 0 && at < (int)sizeof l - 64; ++reg)
    {
        const uint64_t h = compute_view(dev, st, reg, true);
        at += snprintf(l + at, sizeof l - at, " u%u=0x%llx%s", reg, (unsigned long long)h, chain_tag(h, st));
    }
    mgpu::diag::info(l);
}
// ---------------------------------------------------------------- identification pass (2026-12-06)
//
// WHY THIS EXISTS. Every other gate in this file needs a PROFILE (pass hash -> role, slot, cb layout). A
// title with no profile row - the S1 legacy-API title, whose FSR2 runs 48 compute passes that match nothing in
// profile=re4 - therefore cannot be replaced by the accumulate route, even though that route is the one that
// WORKS (it leaves the chain running, so the vector lane keeps its binds).
//
// So the missing object is not a mechanism, it is a ROW OF DATA: which of the hashes is the dispatch that
// writes the declared output, and which t/u register holds what. This probe prints exactly that, per pass hash,
// for one run. Then the row is written into a profile and the verified replacement runs unchanged. Same
// compute_view, same log shape as probe_pass_regs; FfxSlotProbe=1 only; first 3 dispatches of each hash; 64
// hashes at most.
// defined further down (the b0 reader); declared here because the identification dump needs it.
bool read_b0(reshade::api::device *dev, const stage_state &st, uint32_t bytes, void *out, const char **how,
             const char **from, uint32_t *param_out);

// ---------------------------------------------------------------- slot targets: (w,h,fmt) per bound resource
//
// WHAT THIS ANSWERS, AND WHY IT IS NOT get_resource_desc AT DISPATCH TIME. A profile row needs one datum the
// handles alone cannot give: which of a pass's targets is render-size, which is display-size, and in what
// format. That is what decides which dispatch is the replacement point and whether a backend may write that
// target directly. The obvious implementation - ask the device for each slot's description at dispatch time -
// is the one M4a2 shipped: it hung this title for 108 s at about frame 600 ("full table walk +
// get_resource_desc + root texture tracking", P1DIAG M4a2). The render thread may not call into the device on
// a diagnostic's behalf. So the numbers are taken where a resource's lifetime starts - init_resource - and the
// dump only reads the map. probe.cpp's depth/mvec catalogues carry the same rule ("the numbers the catalogue
// recorded WHEN THE RESOURCE WAS CREATED. Nothing here calls into D3D12").
//
// WHY (w,h,fmt) IS ENOUGH TO NAME A PASS. The reference implementation's resource table is fixed per version.
// FSR2 2.2.1 creates r_internal_upscaled_color as RGBA16F at DISPLAY size, lock_status as RG16F at display,
// luma_history as RGBA8 at display, dilated_depth as R32F at render, prepared_input_color as RGBA16F at
// render, and so on. So the tuple names a handle, and the handles name what each hash reads and writes. That
// comparison is made OFFLINE from this dump; nothing at run time ranks, scores or guesses.
struct res_info { uint32_t w, h, fmt, mips; };
std::mutex g_desc_mutex;
std::unordered_map<uint64_t, res_info> g_desc;
std::atomic<unsigned long long> g_desc_dropped{0};

void on_init_resource(reshade::api::device *, const reshade::api::resource_desc &d,
                      const reshade::api::subresource_data *, reshade::api::resource_usage, reshade::api::resource res)
{
    if (d.type != reshade::api::resource_type::texture_2d) return;   // this dump only ever asks about textures
    std::lock_guard<std::mutex> lock(g_desc_mutex);
    if (g_desc.size() >= 8192u) { g_desc_dropped.fetch_add(1ull, std::memory_order_relaxed); return; }
    g_desc[res.handle] = res_info{ d.texture.width, d.texture.height,
                                   static_cast<uint32_t>(d.texture.format), d.texture.levels };
}

void on_destroy_resource(reshade::api::device *, reshade::api::resource res)
{
    std::lock_guard<std::mutex> lock(g_desc_mutex);
    g_desc.erase(res.handle);   // a handle address is reused: a stale entry would describe the NEXT resource
}

bool desc_of(uint64_t handle, res_info &out)
{
    std::lock_guard<std::mutex> lock(g_desc_mutex);
    auto it = g_desc.find(handle);
    if (it == g_desc.end()) return false;
    out = it->second;
    return true;
}

// One line per dumped pass: every non-zero t/u slot with its (w,h,fmt). A slot whose resource was never seen
// at init_resource says "?" rather than a zero - "not catalogued" and "0x0" are different findings.
void probe_targets(reshade::api::device *dev, const stage_state &st, uint32_t cs, unsigned n)
{
    char l[1400];
    int at = snprintf(l, sizeof l, "[MGPU][R381q] PASS TARGETS cs%08x #%u:", cs, n);
    for (int pass = 0; pass < 2; ++pass)
    {
        const bool uav = (pass == 1);
        const uint32_t top = uav ? 7u : 15u;
        for (uint32_t reg = 0; reg <= top && at > 0 && at < (int)sizeof l - 64; ++reg)
        {
            const uint64_t h = compute_view(dev, st, reg, uav);
            if (h == 0) continue;
            res_info r{};
            if (desc_of(h, r))
                at += snprintf(l + at, sizeof l - at, " %c%u=0x%llx/%ux%u/f%u%s", uav ? 'u' : 't', reg,
                               (unsigned long long)h, r.w, r.h, r.fmt, (r.mips > 1u) ? "/m" : "");
            else
                at += snprintf(l + at, sizeof l - at, " %c%u=0x%llx/?", uav ? 'u' : 't', reg, (unsigned long long)h);
        }
    }
    at += snprintf(l + at, sizeof l - at, " || f = DXGI_FORMAT, m = mip levels");
    mgpu::diag::info(l);
}

// THE DECLARATION CROSS-CHECK. Register positions alone can lie here: FSR2's own DX12 backend writes descriptor
// tables straight into heap memory (ffx_fsr2_dx12.cpp: CreateShaderResourceView(..., cpuHandle)), which no
// ReShade event reports, so a slot past a pass's real UAV count can still resolve to a stale descriptor - the
// [R381m] dump showed passes "writing" their own input colour, which no FSR2 pass does. So this line does not
// interpret registers at all. It asks one question with an unambiguous answer: does this dispatch touch the
// four handles the title itself declared this frame?
//
// WHAT A MATCH DOES *NOT* PROVE, stated because the earlier wording of this comment overclaimed: the declared
// output rotated between TWO handles on the run that established this (A -> B -> A), so a stale mirror can equal
// the declared output on roughly every other frame. A match is therefore strong evidence about WHICH dispatch
// is the writer, and no evidence at all that a given u-slot is really bound. The replacement is safe under that
// uncertainty for a different reason: it writes to the DECLARED handle, never to the handle the scan matched.
void probe_declared(reshade::api::device *dev, const stage_state &st, uint32_t cs, unsigned n, uint32_t gx, uint32_t gy)
{
    mgpu::altfsr2::declared_frame df{};
    if (!mgpu::altfsr2::declared(df)) return;
    char l[1400];
    int at = snprintf(l, sizeof l, "[MGPU][R381r] PASS vs DECLARED cs%08x #%u:", cs, n);
    for (int pass = 0; pass < 2; ++pass)
    {
        const bool uav = (pass == 1);
        const uint32_t top = uav ? 7u : 15u;
        for (uint32_t reg = 0; reg <= top && at > 0 && at < (int)sizeof l - 380; ++reg)
        {
            const uint64_t h = compute_view(dev, st, reg, uav);
            if (h == 0) continue;
            const char *what = (h == df.output) ? "OUTPUT" : (h == df.color) ? "colour" : (h == df.mvec) ? "mvec"
                             : (h == df.depth) ? "depth" : nullptr;
            if (what == nullptr) continue;
            at += snprintf(l + at, sizeof l - at, " %s %c%u=0x%llx", uav ? "writes" : "reads", uav ? 'u' : 't', reg,
                           (unsigned long long)h);
        }
    }
    // The four declared resources with their (w,h,fmt), so the profile row gets them from the same line.
    const uint64_t d[4] = { df.color, df.depth, df.mvec, df.output };
    const char *names[4] = { "colour", "depth", "mvec", "output" };
    at += snprintf(l + at, sizeof l - at, " || declared:");
    for (int i = 0; i < 4; ++i)
    {
        res_info r{};
        if (desc_of(d[i], r))
            at += snprintf(l + at, sizeof l - at, " %s=0x%llx/%ux%u/f%u", names[i], (unsigned long long)d[i], r.w, r.h, r.fmt);
        else
            at += snprintf(l + at, sizeof l - at, " %s=0x%llx/?", names[i], (unsigned long long)d[i]);
    }
    at += snprintf(l + at, sizeof l - at, " (render %ux%u display %ux%u)", df.rw, df.rh, df.dw, df.dh);
    // The dispatch size, independent of every descriptor question: an 8x8 group covers 64 px, so a pass that
    // dispatches (display+7)/8 groups is running at DISPLAY size and one dispatching (render+7)/8 is at RENDER
    // size. This is what FSR2's own source does (dispatchSrc* = render, dispatchDst* = display).
    at += snprintf(l + at, sizeof l - at, " | groups %ux%u ~%ux%u px", gx, gy, gx * 8u, gy * 8u);
    mgpu::diag::info(l);
}

// One bounded dump per distinct compute pass: the first 32 words of its b0. See g_cam_probe for why.
void probe_cam(reshade::api::command_list *cl, uint32_t cs)
{
    static std::mutex m;
    static std::set<uint32_t> seen;
    {
        std::lock_guard<std::mutex> lock(m);
        if (seen.size() >= 64u || !seen.insert(cs).second) return;
    }
    list_state *s = state_of(cl);
    if (s == nullptr) return;
    reshade::api::device *dev = cl->get_device();
    if (dev == nullptr) return;
    unsigned char cb[128];
    memset(cb, 0, sizeof cb);
    const char *how = "", *from = "";
    uint32_t param = 0;
    if (!read_b0(dev, s->st, (uint32_t)sizeof cb, cb, &how, &from, &param))
    {
        char l[220];
        snprintf(l, sizeof l, "[MGPU][R381t] CAM PROBE cs%08x: b0 not readable (%s)", cs, how);
        mgpu::diag::info(l);
        return;
    }
    char l[1400];
    int at = snprintf(l, sizeof l, "[MGPU][R381t] CAM PROBE cs%08x from=%s param=%u:", cs, from, param);
    for (unsigned i = 0; i < 32u && at > 0 && at < (int)sizeof l - 12; ++i)
    {
        uint32_t v = 0;
        memcpy(&v, cb + i * 4u, 4);
        at += snprintf(l + at, sizeof l - at, " %08x", v);
    }
    at += snprintf(l + at, sizeof l - at, " || as f32:");
    for (unsigned i = 0; i < 32u && at > 0 && at < (int)sizeof l - 20; ++i)
    {
        float f = 0;
        memcpy(&f, cb + i * 4u, 4);
        // only the words that look like matrix/scale material: finite, |f| in [1e-6, 1e6]
        if (f == f && (f == 0.0f || (f > 1e-6f && f < 1e6f) || (f < -1e-6f && f > -1e6f)))
            at += snprintf(l + at, sizeof l - at, " %u:%.5g", i, (double)f);
    }
    mgpu::diag::info(l);
}

void probe_unknown_pass(reshade::api::command_list *cl, uint32_t cs, uint32_t gx, uint32_t gy)
{
    if (!g_slot_probe.load(std::memory_order_relaxed)) return;
    // THE FENCE: only dispatches recorded INSIDE the game's own FSR2 API call are candidates. Engine passes
    // are outside it, so they never enter the dump and can never be mistaken for the accumulate.
    if (!mgpu::altfsr2::inside_api()) return;
    // A REAL per-hash table. The first version keyed a 64-entry array by (cs & 63), and two different
    // hashes sharing a slot reset each other's counter, so the cap never held: measured 197,501 lines and
    // a 55 MB log in one run. Bound here by hash, by count per hash, and by a hard total.
    static std::mutex m;
    static std::map<uint32_t, unsigned> seen;
    static unsigned total = 0;
    unsigned c = 0;
    {
        std::lock_guard<std::mutex> lock(m);
        if (seen.find(cs) == seen.end())
        {
            if (seen.size() >= 64u) return;   // 64 distinct passes is already more than FSR2 has
            seen[cs] = 0;
        }
        c = ++seen[cs];
        if (c > 3u) return;
        if (++total > 600u) return;           // hard ceiling: this is a dump, not a trace
    }
    list_state *s = state_of(cl);
    if (s == nullptr) return;
    reshade::api::device *dev = cl->get_device();
    if (dev == nullptr) return;
    char l[1500];
    int at = snprintf(l, sizeof l, "[MGPU][R381m] UNKNOWN PASS REGS cs%08x #%u:", cs, c);
    for (uint32_t reg = 0; reg <= 15u && at > 0 && at < (int)sizeof l - 72; ++reg)
        at += snprintf(l + at, sizeof l - at, " t%u=0x%llx", reg, (unsigned long long)compute_view(dev, s->st, reg, false));
    for (uint32_t reg = 0; reg <= 7u && at > 0 && at < (int)sizeof l - 72; ++reg)
        at += snprintf(l + at, sizeof l - at, " u%u=0x%llx", reg, (unsigned long long)compute_view(dev, s->st, reg, true));
    mgpu::diag::info(l);
    probe_targets(dev, s->st, cs, c);
    probe_declared(dev, s->st, cs, c, gx, gy);

    // ---- cbFSR2 for THIS pass, RAW (2026-12-06) ----
    // The layout is exactly what we do not know yet, so nothing is decoded with RE4's layout: the first 32
    // words are printed as they are, and the only derived hint is "where do two consecutive u32 look like a
    // width x height pair" - a pattern, labelled as a candidate, not as a reading. This is how the RE4
    // layout was established (probe first), and it is the last datum a profile row needs.
    unsigned char cb[128];
    memset(cb, 0, sizeof cb);
    const char *how = "", *from = "";
    uint32_t param = 0;
    if (read_b0(dev, s->st, (uint32_t)sizeof cb, cb, &how, &from, &param))
    {
        char w[1400];
        int at2 = snprintf(w, sizeof w, "[MGPU][R381n] PASS CB cs%08x #%u from=%s param=%u:", cs, c, from, param);
        for (unsigned i = 0; i < 32u && at2 > 0 && at2 < (int)sizeof w - 12; ++i)
        {
            uint32_t v = 0;
            memcpy(&v, cb + i * 4u, 4);
            at2 += snprintf(w + at2, sizeof w - at2, " %08x", v);
        }
        // preExposure: the title DECLARES it (legacy FSR2 FfxFsr2DispatchDescription+1332), and the words above
        // are what the passes actually read. Bit equality is the only honest comparison - a rounded print would
        // hide the answer, and the whole point of this line is to settle a word offset without guessing it.
        const uint32_t pre_bits = mgpu::altfsr2::declared_pre_bits();
        if (pre_bits != 0u)
        {
            at2 += snprintf(w + at2, sizeof w - at2, " || pre(declared)=%08x at:", pre_bits);
            bool any = false;
            for (unsigned i = 0; i < 32u && at2 > 0 && at2 < (int)sizeof w - 16; ++i)
            {
                uint32_t v = 0;
                memcpy(&v, cb + i * 4u, 4);
                if (v == pre_bits) { at2 += snprintf(w + at2, sizeof w - at2, " w%u", i); any = true; }
            }
            if (!any) at2 += snprintf(w + at2, sizeof w - at2, " none");
        }
        // candidate extent pairs: 256..8192 wide by 144..4320 tall, both plausible render/display sizes
        at2 += snprintf(w + at2, sizeof w - at2, " || extent-pairs:");
        for (unsigned i = 0; i + 1u < 32u && at2 > 0 && at2 < (int)sizeof w - 24; ++i)
        {
            uint32_t a = 0, b = 0;
            memcpy(&a, cb + i * 4u, 4);
            memcpy(&b, cb + i * 4u + 4u, 4);
            if (a >= 256u && a <= 8192u && b >= 144u && b <= 4320u && (a % 8u) == 0u && (b % 8u) == 0u)
                at2 += snprintf(w + at2, sizeof w - at2, " w%u=%ux%u", i, a, b);
        }
        mgpu::diag::info(w);
    }
    else
    {
        char w[240];
        snprintf(w, sizeof w, "[MGPU][R381n] PASS CB cs%08x #%u: b0 NOT readable (%s)", cs, c, how);
        mgpu::diag::info(w);
    }
}

// The chain the reference gathers (upscaler.cpp:1609-1635), driven by the profile's slots.
//
// GATHER AT THE DISPATCH THAT OWNS THE SLOT. The table is (pass, role, reg, uav) and every entry whose pass is
// dispatching now is read. Two consequences, both deliberate:
//   - a pass can fill several roles (a chain with no convert passes reads its raw vectors and its depth in the
//     same dispatch);
//   - the FIRST entry of the table is the frame's first gather, and it clears all five fields. That keeps the
//     old safety property: a pass that does not run this frame leaves its field EMPTY, so the contract refuses
//     the frame ("chain incomplete") instead of publishing last frame's handle. Ordering the table by frame
//     order is therefore part of the data, and each profile says so where it matters.
void gather_chain(reshade::api::command_list *cl, uint32_t cs)
{
    if (g_profile == nullptr) return;
    list_state *s = state_of(cl);
    if (s == nullptr) return;
    stage_state &st = s->st;
    reshade::api::device *dev = cl->get_device();
    if (dev == nullptr) return;
    for (uint32_t i = 0; i < g_profile->chain_count; ++i)
    {
        const chain_slot &slot = g_profile->chain[i];
        if (slot.pass_id != cs) continue;
        if (i == 0u) st.reactive = st.motion = st.depth = st.color = st.output = 0;
        const uint64_t view = compute_view(dev, st, slot.reg, slot.uav);
        switch (slot.r)
        {
            case role::reactive: st.reactive = view; break;
            case role::velocity: st.motion = view; break;
            case role::depth: st.depth = view; break;
            case role::luma: st.color = view; break;
            case role::accumulate: st.output = view; break;
            default: break;   // a role with no chain field: named, not gathered
        }
    }
}

// The contract the bridge's calibrator reads, from cbFSR2 + the chain the reference gathers.
// Multi-view rejection and the reset edge are the reference's (upscaler.cpp:1469-1496, 1279-1281).
bool publish_contract(reshade::api::command_list *cl, cb_view &f)
{
    list_state *ls = state_of(cl);
    if (ls == nullptr) return false;
    const stage_state &st = ls->st;
    bool secondary = false;
    bool reset = false;
    {
        std::lock_guard<std::mutex> lock(g_frame_mutex);
        const uint64_t area = static_cast<uint64_t>(f.dw) * f.dh;
        if (g_main_area == 0)
        {
            g_main_w = f.dw; g_main_h = f.dh; g_main_area = area;
        }
        else
        {
            const uint64_t largest = (area > g_main_area) ? area : g_main_area;
            secondary = area < largest || (g_main_w != 0 && (static_cast<uint64_t>(f.dw) * 2u <= g_main_w ||
                                                             static_cast<uint64_t>(f.dh) * 2u <= g_main_h));
            if (!secondary)
            {
                if (f.dw > g_main_w) g_main_w = f.dw;
                if (f.dh > g_main_h) g_main_h = f.dh;
                if (area > g_main_area) g_main_area = area;
            }
        }
    }
    if (secondary)
    {
        if (!g_said_secondary.exchange(true))
        {
            char l[320];
            snprintf(l, sizeof l, "[MGPU][R381i] a second FSR2 view (%ux%u -> %ux%u, main %ux%u): the game's FSR 2 keeps it; "
                     "not published (the reference's SecondaryView rule).", f.rw, f.rh, f.dw, f.dh, g_main_w, g_main_h);
            mgpu::diag::info(l);
        }
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_frame_mutex);
        reset = (f.frame == 0u) || (g_last_frame != UINT64_MAX && f.frame < g_last_frame);
        g_last_frame = f.frame;
        g_last_render_w.store(f.rw, std::memory_order_relaxed);
        g_last_render_h.store(f.rh, std::memory_order_relaxed);
    }
    f.reset = reset ? 1u : 0u;   // M6c: one decision, also handed to the backend
    if (st.color == 0 || st.depth == 0 || st.motion == 0 || st.output == 0)
    {
        if (!g_said_missing.exchange(true))
        {
            char l[320];
            snprintf(l, sizeof l, "[MGPU][R381i] contract not published: chain color=0x%llx depth=0x%llx mvec=0x%llx output=0x%llx "
                     "(the pass order or the descriptor table lookup did not give all four).",
                     (unsigned long long)st.color, (unsigned long long)st.depth,
                     (unsigned long long)st.motion, (unsigned long long)st.output);
            mgpu::diag::warn(l);
        }
        return false;
    }

    // M5b: declare the chain depth to the depth lane, with the state the game last left it in.
    // S1: one writer + state whitelist. [SYNTHESIS 2026-12-06] "ONE WRITER" MEANS ONE DECLARER, NOT "API FIRST".
    // The old guard stood out whenever an API route was live, on the assumption that the API route declares the
    // depth itself. That assumption stopped being true the moment the API route learned to leave the contract to
    // this route: measured 2026-12-06 12:41, every frame logged no [R376] at all, [R809c] kept=0 stale=2044 -
    // the exact M4a4 signature that produced jelly and artifacts on RE4, whose accepted run had kept=3598
    // stale=0. So the rule is now the real one: the route that publishes the contract declares the depth.
    // [A/B SPLIT 2026-12-06] A STAYS; IT ONLY STANDS OUT WHEN B REPLACES THE FRAME.
    // A is the FSR2-direct path (chain contract + chain depth declaration -> the consumer) and must keep working for
    // players who do NOT convert FSR2 to DLSS: with FfxBackend=0 the game's own FSR2 accumulate still runs and this
    // is the only feed. When B does replace it, the game now calls DLSS and C owns the contract, so A stands out -
    // one writer per fact, and the two paths never run together.
    const bool b_replaces = (g_backend.load(std::memory_order_relaxed) == kBackendDlss);
    if (!b_replaces && st.depth != 0 && f.rw != 0 && f.rh != 0)
    {
        const bool api_declares = (mgpu::altffx::live() || mgpu::altfsr2::live()) && !chain_will_publish();
        const uint32_t state = ls->depth_state;
        const bool have_state = ls->depth_state_valid && ls->depth_state_handle == st.depth;
        if (api_declares)
        {
            if (!g_said_api_owner.exchange(true))
                mgpu::diag::info("[MGPU][R381n] depth declaration stays out: the FfxHook/FfxFsr2Hook route is live; "
                                 "one writer, the API route declares the depth.");
        }
        else if (!have_state)
        {
            if (!g_said_state_missing.exchange(true))
                mgpu::diag::info("[MGPU][R381n] depth declaration skipped once: no barrier state seen for the chain depth; "
                                 "the tap/keep carries depth until a state is observed.");
        }
        else if ((state & 0x80000000u) != 0u)
        {
            if (!g_said_state_special.exchange(true))
            {
                char l[260];
                snprintf(l, sizeof l, "[MGPU][R381n] depth declaration skipped: last state 0x%x is a special/general state, "
                         "not a valid copy StateBefore; the tap/keep carries depth this frame.", state);
                mgpu::diag::info(l);
            }
        }
        else
        {
            mgpu::depthsrc::on_declared(reinterpret_cast<void *>(static_cast<uintptr_t>(cl->get_native())),
                                        st.depth, state, f.rw, f.rh);
        }
    }

    mgpu::calibrator::table t{};
    t.color = st.color; t.depth = st.depth; t.mvec = st.motion; t.output = st.output;
    t.reactive = st.reactive;
    t.mv_scale_x = static_cast<float>(f.rw); t.mv_scale_y = static_cast<float>(f.rh);   // FSR2's vectors are pixels
    t.jitter_x = f.jx; t.jitter_y = f.jy;
    t.reset = reset ? 1u : 0u;
    t.render_w = f.rw; t.render_h = f.rh; t.display_w = f.dw; t.display_h = f.dh;
    t.sub_w = f.rw; t.sub_h = f.rh;
    t.depth_inverted = g_profile->depth_inverted;
    t.mv_low_res = g_profile->mv_low_res;
    t.mv_jittered = g_profile->mv_jittered;
    t.have = mgpu::calibrator::KEY_MV_SCALE | mgpu::calibrator::KEY_JITTER | mgpu::calibrator::KEY_RESET |
             mgpu::calibrator::KEY_RENDER_EXT | mgpu::calibrator::KEY_DISPLAY_EXT | mgpu::calibrator::KEY_FLAGS |
             mgpu::calibrator::KEY_COLOR | mgpu::calibrator::KEY_DEPTH | mgpu::calibrator::KEY_MVEC |
             mgpu::calibrator::KEY_OUTPUT | (st.reactive != 0 ? (unsigned)mgpu::calibrator::KEY_REACTIVE : 0u);
    if (!b_replaces && !mgpu::calibrator::publish_external(t, g_profile->src)) return false;
    const unsigned long long n = g_n_published.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    // S1: one line per publish was 3264 lines / 2701 frames in the M5b run. Keep the first, every
    // extent/flags/source change, and every 600th; the resource handles still print when it does.
    const uint32_t s1_flags = (g_profile->depth_inverted ? 1u : 0u) |
                              (g_profile->mv_low_res ? 2u : 0u) |
                              (g_profile->mv_jittered ? 4u : 0u);
    const log_tuple tu{ f.rw, f.rh, f.dw, f.dh, s1_flags, g_profile->src };
    bool do_log = false;
    const char *why = "periodic";
    {
        std::lock_guard<std::mutex> lock(g_log_mutex);
        do_log = !g_have_log_tuple ||
                 tu.rw != g_last_log_tuple.rw || tu.rh != g_last_log_tuple.rh ||
                 tu.dw != g_last_log_tuple.dw || tu.dh != g_last_log_tuple.dh ||
                 tu.flags != g_last_log_tuple.flags || tu.src != g_last_log_tuple.src ||
                 (n % 600ull) == 0ull;
        if (!g_have_log_tuple) why = "first";
        else if (tu.rw != g_last_log_tuple.rw || tu.rh != g_last_log_tuple.rh ||
                 tu.dw != g_last_log_tuple.dw || tu.dh != g_last_log_tuple.dh ||
                 tu.flags != g_last_log_tuple.flags || tu.src != g_last_log_tuple.src) why = "changed";
        g_last_log_tuple = tu;
        g_have_log_tuple = true;
    }
    if (!do_log) return true;
    char l[700];
    snprintf(l, sizeof l,
             "[MGPU][R381i] CONTRACT from the pass chain (profile=%s): color=0x%llx depth=0x%llx mvec=0x%llx output=0x%llx "
             "reactive=0x%llx | render %ux%u display %ux%u | jitter %.3f,%.3f reset %u | mv scale %.3f,%.3f "
             "mv_low_res=%u mv_jittered=%u depth_inverted=%u | n=%llu reason=%s",
             g_profile->name,
             (unsigned long long)t.color, (unsigned long long)t.depth, (unsigned long long)t.mvec,
             (unsigned long long)t.output, (unsigned long long)t.reactive, t.render_w, t.render_h, t.display_w, t.display_h,
             (double)t.jitter_x, (double)t.jitter_y, t.reset, (double)t.mv_scale_x, (double)t.mv_scale_y,
             g_profile->mv_low_res, g_profile->mv_jittered, g_profile->depth_inverted,
             n, why);
    mgpu::diag::info(l);
    return true;
}

// The b0 acquisition order of RE4DLSS ReadCb0 (upscaler.cpp:537-589): root CBV, descriptor table,
// root constants; the first b0 found is the answer, success or failure - no fall-through.
bool read_b0(reshade::api::device *dev, const stage_state &st, uint32_t bytes, void *out, const char **how,
             const char **from, uint32_t *param_out)
{
    *from = "b0";
    *param_out = 0u;
    descriptor_tracking *dt = dev->get_private_data<descriptor_tracking>();
    if (dt == nullptr) { *how = "descriptor tracking unavailable"; return false; }

    for (const auto &[param, r] : st.roots)
    {
        if (r.type != reshade::api::descriptor_type::constant_buffer) continue;
        const reshade::api::pipeline_layout_param p = dt->get_pipeline_layout_param(st.layout, param);
        if (p.type != reshade::api::pipeline_layout_param_type::push_descriptors ||
            p.push_descriptors.dx_register_index != 0 || p.push_descriptors.dx_register_space != 0) continue;
        *from = "root CBV";
        *param_out = param;
        return read_buffer(dev, r.range, out, bytes, how);
    }

    for (const auto &[param, table] : st.tables)
    {
        if (table.handle == 0) continue;
        const reshade::api::pipeline_layout_param p = dt->get_pipeline_layout_param(st.layout, param);
        if (p.type != reshade::api::pipeline_layout_param_type::descriptor_table || p.descriptor_table.ranges == nullptr) continue;
        for (uint32_t k = 0; k < p.descriptor_table.count; ++k)
        {
            const reshade::api::descriptor_range &range = p.descriptor_table.ranges[k];
            if (range.type != reshade::api::descriptor_type::constant_buffer || range.dx_register_space != 0 ||
                range.dx_register_index != 0) continue;
            reshade::api::descriptor_heap heap = { 0 };
            uint32_t offset = 0;
            dev->get_descriptor_heap_offset(table, range.binding, 0, &heap, &offset);
            const reshade::api::buffer_range br = dt->get_buffer_range(heap, offset);
            if (br.buffer.handle == 0) { *how = "descriptor table CBV, buffer unknown"; return false; }
            *from = "descriptor table";
            *param_out = param;
            return read_buffer(dev, br, out, bytes, how);
        }
    }

    for (const auto &[param, c] : st.constants)
    {
        const reshade::api::pipeline_layout_param p = dt->get_pipeline_layout_param(st.layout, param);
        if (p.type != reshade::api::pipeline_layout_param_type::push_constants ||
            p.push_constants.dx_register_index != 0 || p.push_constants.dx_register_space != 0) continue;
        if (c.values.size() * 4u < bytes) continue;
        memcpy(out, c.values.data(), bytes);
        *how = "root constants";
        *from = "root constants";
        *param_out = param;
        return true;
    }
    *how = "no b0 constant buffer bound";
    return false;
}

// ---- G1 (2026-12-06): THE READ-ONLY COMPUTE-PASS INVENTORY ----
//
// WHAT. One line per distinct compute-shader hash, on its first two dispatches:
//   G1 cs=<fnv> n=<1|2> groups=<x>x<y>x<z> | t0=0x<handle>/<w>x<h>/f<fmt> ... | u0=... | b0=<16 words>(<source>)
//
// WHY. The TAA line needs one datum the census cannot give: WHICH pass reads the depth and a
// render-size two-channel texture. The pass's own descriptor table is that statement; this dump
// records it once, to a file, and nothing at run time ranks, scores or decides on it.
//
// HOW IT STAYS SAFE. Descriptors come from compute_view() (the same lookup the production chain
// uses) and sizes/formats from the g_desc catalogue filled at init_resource - NEVER from
// get_resource_desc at dispatch (the M4a2 hang: full table walk + GetDesc on the render thread,
// 108 s). b0 goes through read_b0() (root CBV / descriptor-table CBV / root constants), 64 bytes,
// at most twice per hash. Bounded: 128 hashes, 400 lines, first two dispatches each. Default off
// (FfxDumpOnce=1); the file is mgpu_g1_dump.txt beside the add-on. Nothing here is a gate.
std::mutex g_g1_mutex;
std::map<uint32_t, unsigned> g_g1_seen;
unsigned g_g1_total = 0;
FILE *g_g1_file = nullptr;
int g_dump_skip_ms = 3000;                 // FfxDumpSkipMs: let the game reach gameplay and the census fill
int g_dump_for_ms = 15000;                 // FfxDumpForMs: the capture window
unsigned long long g_g1_t0 = 0ull;
unsigned g_g1_cand_n = 0u;                 // mvec census snapshot taken at open (the fallback desc source)
mgpu::probe::mvec_candidate_info g_g1_cand[32] = {};

// Native (DXGI) desc for a handle the init_resource catalogue missed. The handle is the game's own
// ID3D12Resource*: the project casts handles to that everywhere (depth_src, probe). A raw GetDesc is a
// struct read, not ReShade's get_resource_desc (the M4a2 hang was a full table walk). SEH lives in its
// own tiny function because MSVC refuses __try in a function with unwinding objects.
bool g1_native_desc_seh(uint64_t h, res_info &out)
{
    bool ok = false;
    __try
    {
        const D3D12_RESOURCE_DESC d = reinterpret_cast<ID3D12Resource *>((void *)(uintptr_t)h)->GetDesc();
        if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
        {
            out.w = (uint32_t)d.Width;
            out.h = d.Height;
            out.fmt = (uint32_t)d.Format;   // DXGI_FORMAT, the same unit the analysis uses
            out.mips = d.MipLevels;
            ok = true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
    return ok;
}

std::mutex g_g1_nd_mutex;
std::unordered_map<uint64_t, res_info> g_g1_nd;

bool g1_native_desc(uint64_t h, res_info &out)
{
    {
        std::lock_guard<std::mutex> lk(g_g1_nd_mutex);
        auto it = g_g1_nd.find(h);
        if (it != g_g1_nd.end())
        {
            if (it->second.w == 0u) return false;
            out = it->second;
            return true;
        }
    }
    res_info r{};
    const bool ok = g1_native_desc_seh(h, r);
    {
        std::lock_guard<std::mutex> lk(g_g1_nd_mutex);
        if (g_g1_nd.size() < 2048u) g_g1_nd[h] = ok ? r : res_info{};
    }
    if (!ok) return false;
    out = r;
    return true;
}

// Desc for a slot: the NATIVE DXGI desc first (authoritative, and the unit the analysis uses); the
// init_resource catalogue and the mvec census are fallbacks. Mark: '!' native, '*' census, ' ' init.
bool g1_desc(uint64_t h, res_info &out, char &mark)
{
    mark = ' ';
    if (g1_native_desc(h, out)) { mark = '!'; return true; }
    if (desc_of(h, out)) return true;
    for (unsigned i = 0; i < g_g1_cand_n; ++i)
    {
        if (g_g1_cand[i].handle != h) continue;
        out.w = g_g1_cand[i].w; out.h = g_g1_cand[i].h;
        out.fmt = g_g1_cand[i].fmt; out.mips = 1u;
        mark = '*';
        return true;
    }
    return false;
}

void g1_open_locked()
{
    if (g_g1_file != nullptr) return;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&g1_open_locked), &hm)) return;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return;
    slash[1] = L'\0';
    wchar_t path[MAX_PATH];
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu_g1_dump.txt", mod);
    if (_wfopen_s(&g_g1_file, path, L"wb") != 0) { g_g1_file = nullptr; return; }
    // G1 header: the scene extent the title's own census derives, and the vector candidates as the
    // probe sees them. A `/?` slot that matches one of these handles is resolved from here (`*`).
    g_g1_cand_n = mgpu::probe::mvec_census_snapshot(g_g1_cand, 32u);
    const unsigned sw = g_last_render_w.load(std::memory_order_relaxed);
    const unsigned sh = g_last_render_h.load(std::memory_order_relaxed);
    unsigned ew = 0u, eh = 0u;
    const int rule = mgpu::probe::scene_extent(ew, eh, sw, sh);
    fprintf(g_g1_file, "# G1 header scene_extent=%ux%u rule=%d ref=%ux%u mvec_candidates=%u\n",
            ew, eh, rule, sw, sh, g_g1_cand_n);
    for (unsigned i = 0; i < g_g1_cand_n; ++i)
        fprintf(g_g1_file, "# candidate 0x%llx/%ux%u/f%u srv=%llu bar=%llu\n",
                (unsigned long long)g_g1_cand[i].handle, g_g1_cand[i].w, g_g1_cand[i].h, g_g1_cand[i].fmt,
                (unsigned long long)g_g1_cand[i].srv_created, (unsigned long long)g_g1_cand[i].barrier_hits);
    fflush(g_g1_file);
    mgpu::diag::info("[MGPU][R381z] G1 DUMP: one line per compute pass (first two dispatches, max 128 hashes) "
                     "is being written to mgpu_g1_dump.txt beside the add-on. Read-only; no frame is changed.");
}

void g1_dump(reshade::api::command_list *cl, const stage_state &st, uint32_t cs, uint32_t gx, uint32_t gy, uint32_t gz)
{
    if (g_dump_once == 0) return;
    // Start gate: the census needs a few seconds of gameplay to carry candidates, and resources
    // created at startup are only settled by then. The window is bounded; this is a dump, not a trace.
    const unsigned long long now = GetTickCount64();
    if (g_g1_t0 == 0ull) g_g1_t0 = now;
    if (now - g_g1_t0 < (unsigned long long)g_dump_skip_ms) return;
    if (now - g_g1_t0 > (unsigned long long)(g_dump_skip_ms + g_dump_for_ms)) return;
    std::lock_guard<std::mutex> lk(g_g1_mutex);
    if (g_g1_file == nullptr) g1_open_locked();
    if (g_g1_file == nullptr) return;
    auto it = g_g1_seen.find(cs);
    if (it == g_g1_seen.end())
    {
        if (g_g1_seen.size() >= 128u) return;      // a dump, not a trace
        g_g1_seen[cs] = 0u;
    }
    const unsigned c = ++g_g1_seen[cs];
    if (c > 2u) return;                            // first two dispatches of each hash
    if (++g_g1_total > 400u) return;               // hard ceiling
    reshade::api::device *dev = cl->get_device();
    if (dev == nullptr) return;
    char l[2400];
    int at = snprintf(l, sizeof l, "G1 cs=%08x n=%u groups=%ux%ux%u |", cs, c, gx, gy, gz);
    for (uint32_t reg = 0; reg <= 7u && at > 0 && at < (int)sizeof l - 110; ++reg)
    {
        const uint64_t h = compute_view(dev, st, reg, false);
        if (h == 0ull) { at += snprintf(l + at, sizeof l - at, " t%u=0", reg); continue; }
        res_info r{};
        char mark = ' ';
        if (g1_desc(h, r, mark))
            at += snprintf(l + at, sizeof l - at, " t%u=0x%llx/%ux%u/f%u%c", reg,
                           (unsigned long long)h, r.w, r.h, r.fmt, mark);
        else
            at += snprintf(l + at, sizeof l - at, " t%u=0x%llx/?", reg, (unsigned long long)h);
    }
    for (uint32_t reg = 0; reg <= 3u && at > 0 && at < (int)sizeof l - 110; ++reg)
    {
        const uint64_t h = compute_view(dev, st, reg, true);
        if (h == 0ull) continue;
        res_info r{};
        char mark = ' ';
        if (g1_desc(h, r, mark))
            at += snprintf(l + at, sizeof l - at, " u%u=0x%llx/%ux%u/f%u%c", reg,
                           (unsigned long long)h, r.w, r.h, r.fmt, mark);
        else
            at += snprintf(l + at, sizeof l - at, " u%u=0x%llx/?", reg, (unsigned long long)h);
    }
    unsigned char cb[64];
    memset(cb, 0, sizeof cb);
    const char *how = "", *from = "";
    uint32_t param = 0u;
    if (read_b0(dev, st, (uint32_t)sizeof cb, cb, &how, &from, &param) &&
        at > 0 && at < (int)sizeof l - 200)
    {
        at += snprintf(l + at, sizeof l - at, " b0=");
        for (unsigned i = 0; i < 16u && at > 0 && at < (int)sizeof l - 12; ++i)
        {
            unsigned v = 0u;
            memcpy(&v, cb + i * 4u, 4u);
            at += snprintf(l + at, sizeof l - at, "%08x", v);
        }
        at += snprintf(l + at, sizeof l - at, "(%s)", from);
    }
    fprintf(g_g1_file, "%s\n", l);
    fflush(g_g1_file);
    if (g_g1_total == 1u || (g_g1_total % 32u) == 0u)
    {
        char gl[200];
        snprintf(gl, sizeof gl, "[MGPU][R381z] G1 DUMP: %llu hash(es), %u line(s) so far (mgpu_g1_dump.txt).",
                 (unsigned long long)g_g1_seen.size(), g_g1_total);
        mgpu::diag::info(gl);
    }
}

// G1 v4: the PS/draw half. Same file, same window, same caps; a pixel shader is keyed by its bytecode
// hash and dumped on its first two draws. The TAA resolve in the reference implementations is a PS
// draw (GRB CreatePixelShader("TemporalAA_*"), kResolvePS), so a compute-only scan cannot see it.
std::map<uint32_t, unsigned> g_g1p_seen;
unsigned g_g1p_total = 0;

void g1_dump_ps(reshade::api::command_list *cl, const stage_state &st, uint32_t ps,
                uint32_t vertex_count, uint32_t instance_count)
{
    if (g_dump_once == 0 || ps == 0) return;
    const unsigned long long now = GetTickCount64();
    if (g_g1_t0 == 0ull) g_g1_t0 = now;
    if (now - g_g1_t0 < (unsigned long long)g_dump_skip_ms) return;
    if (now - g_g1_t0 > (unsigned long long)(g_dump_skip_ms + g_dump_for_ms)) return;
    std::lock_guard<std::mutex> lk(g_g1_mutex);
    if (g_g1_file == nullptr) g1_open_locked();
    if (g_g1_file == nullptr) return;
    auto it = g_g1p_seen.find(ps);
    if (it == g_g1p_seen.end())
    {
        if (g_g1p_seen.size() >= 128u) return;
        g_g1p_seen[ps] = 0u;
    }
    const unsigned c = ++g_g1p_seen[ps];
    if (c > 2u) return;
    if (++g_g1p_total > 400u) return;
    reshade::api::device *dev = cl->get_device();
    if (dev == nullptr) return;
    char l[2400];
    int at = snprintf(l, sizeof l, "G1P ps=%08x n=%u verts=%u inst=%u |", ps, c, vertex_count, instance_count);
    for (uint32_t reg = 0; reg <= 7u && at > 0 && at < (int)sizeof l - 110; ++reg)
    {
        const uint64_t h = compute_view(dev, st, reg, false);
        if (h == 0ull) { at += snprintf(l + at, sizeof l - at, " t%u=0", reg); continue; }
        res_info r{};
        char mark = ' ';
        if (g1_desc(h, r, mark))
            at += snprintf(l + at, sizeof l - at, " t%u=0x%llx/%ux%u/f%u%c", reg,
                           (unsigned long long)h, r.w, r.h, r.fmt, mark);
        else
            at += snprintf(l + at, sizeof l - at, " t%u=0x%llx/?", reg, (unsigned long long)h);
    }
    for (uint32_t reg = 0; reg <= 3u && at > 0 && at < (int)sizeof l - 110; ++reg)
    {
        const uint64_t h = compute_view(dev, st, reg, true);
        if (h == 0ull) continue;
        res_info r{};
        char mark = ' ';
        if (g1_desc(h, r, mark))
            at += snprintf(l + at, sizeof l - at, " u%u=0x%llx/%ux%u/f%u%c", reg,
                           (unsigned long long)h, r.w, r.h, r.fmt, mark);
        else
            at += snprintf(l + at, sizeof l - at, " u%u=0x%llx/?", reg, (unsigned long long)h);
    }
    unsigned char cb[64];
    memset(cb, 0, sizeof cb);
    const char *how = "", *from = "";
    uint32_t param = 0u;
    if (read_b0(dev, st, (uint32_t)sizeof cb, cb, &how, &from, &param) &&
        at > 0 && at < (int)sizeof l - 200)
    {
        at += snprintf(l + at, sizeof l - at, " b0=");
        for (unsigned i = 0; i < 16u && at > 0 && at < (int)sizeof l - 12; ++i)
        {
            unsigned v = 0u;
            memcpy(&v, cb + i * 4u, 4u);
            at += snprintf(l + at, sizeof l - at, "%08x", v);
        }
        at += snprintf(l + at, sizeof l - at, "(%s)", from);
    }
    fprintf(g_g1_file, "%s\n", l);
    fflush(g_g1_file);
    if (g_g1p_total == 1u || (g_g1p_total % 32u) == 0u)
    {
        char gl[200];
        snprintf(gl, sizeof gl, "[MGPU][R381z] G1P DUMP: %llu pixel shader(s), %u line(s) so far (mgpu_g1_dump.txt).",
                 (unsigned long long)g_g1p_seen.size(), g_g1p_total);
        mgpu::diag::info(gl);
    }
}

// A2: at the TAA resolve, publish what the pass ITSELF reads. Partial by design - colour/depth/velocity,
// render extent, mv scale and the title's flags. Output and jitter are not on this pass's slots yet (the
// next split owns the output RTV, the jitter source and the f13->RG16F copy). READ-ONLY: the draw continues.
void taa_publish(reshade::api::command_list *cl, const stage_state &st)
{
    if (g_taa_active == 0) return;
    reshade::api::device *dev = cl->get_device();
    if (dev == nullptr) return;
    const uint64_t depth = compute_view(dev, st, g_taa_depth_reg, false);
    const uint64_t mvec = compute_view(dev, st, g_taa_mvec_reg, false);
    const uint64_t color = compute_view(dev, st, g_taa_color_reg, false);
    const uint64_t color2 = compute_view(dev, st, g_taa_color2_reg, false);
    const uint64_t mask = compute_view(dev, st, g_taa_mask_reg, false);
    res_info dr{}, mr{}, cr{}, c2r{}, kr{};
    char dm = ' ', mm = ' ', cm = ' ', c2m = ' ', km = ' ';
    const bool have_depth = depth != 0ull && g1_desc(depth, dr, dm);
    const bool have_mvec = mvec != 0ull && g1_desc(mvec, mr, mm);
    const bool have_color = color != 0ull && g1_desc(color, cr, cm);
    const bool have_color2 = color2 != 0ull && g1_desc(color2, c2r, c2m);
    const bool have_mask = mask != 0ull && g1_desc(mask, kr, km);
    if (!have_depth || !have_mvec)
    {
        if (!g_taa_said_missing)
        {
            g_taa_said_missing = true;
            char l[300];
            snprintf(l, sizeof l, "[MGPU][RTA] pass=%08x: depth=t%u=0x%llx mvec=t%u=0x%llx - a slot did not "
                     "resolve; no contract this frame (the pixel table/root capture may be missing).",
                     g_taa_pass, g_taa_depth_reg, (unsigned long long)depth,
                     g_taa_mvec_reg, (unsigned long long)mvec);
            mgpu::diag::warn(l);
        }
        return;
    }

    mgpu::calibrator::table t{};
    t.color = color;
    t.depth = depth;
    t.mvec = mvec;
    t.mv_scale_x = static_cast<float>(dr.w) * g_taa_scale_x;
    t.mv_scale_y = static_cast<float>(dr.h) * g_taa_scale_y;
    t.render_w = dr.w; t.render_h = dr.h;
    t.display_w = (g_main_w != 0u) ? g_main_w : dr.w;
    t.display_h = (g_main_h != 0u) ? g_main_h : dr.h;
    t.sub_w = dr.w; t.sub_h = dr.h;
    t.depth_inverted = g_taa_depth_inverted;
    t.mv_low_res = 0u;
    t.mv_jittered = 0u;
    t.have = mgpu::calibrator::KEY_MV_SCALE | mgpu::calibrator::KEY_RENDER_EXT |
             mgpu::calibrator::KEY_DISPLAY_EXT | mgpu::calibrator::KEY_FLAGS |
             mgpu::calibrator::KEY_COLOR | mgpu::calibrator::KEY_DEPTH | mgpu::calibrator::KEY_MVEC;
    // A2 IS IDENTIFICATION ONLY. Publishing this 1476x830 partial table into the shared calibrator
    // table overwrote the NR/native contract (2953/3840) and the NR feature stopped being created
    // (2026-12-06: [C2-NR] absent, [R78] held, [XFG] genResult=3). The RE provider is the A3 headless
    // (src=5, 2953, full); the A2 pass is the TAA/SR render-size. Do not write the shared table here.
    const bool pub = false;
    const unsigned long long n = ++g_taa_pub;
    if (n == 1ull || (n % 600ull) == 0ull)
    {
        char l[1000];
        snprintf(l, sizeof l,
                 "[MGPU][RTA] pass=%08x depth=t%u=0x%llx/%ux%u/f%u%c mvec=t%u=0x%llx/%ux%u/f%u%c "
                 "color=t%u=0x%llx/%ux%u/f%u%c color2=t%u=0x%llx/%ux%u/f%u%c mask=t%u=0x%llx/%ux%u/f%u%c "
                 "render=%ux%u display=%ux%u scale=%g/%g publish=%d provider=%u "
                 "(tdb=%u decode=%s; jitter/output absent on this pass)",
                 g_taa_pass,
                 g_taa_depth_reg, (unsigned long long)depth, dr.w, dr.h, dr.fmt, dm,
                 g_taa_mvec_reg, (unsigned long long)mvec, mr.w, mr.h, mr.fmt, mm,
                 g_taa_color_reg, (unsigned long long)color, cr.w, cr.h, cr.fmt, cm,
                 g_taa_color2_reg, (unsigned long long)color2, c2r.w, c2r.h, c2r.fmt, c2m,
                 g_taa_mask_reg, (unsigned long long)mask, kr.w, kr.h, kr.fmt, km,
                 dr.w, dr.h, t.display_w, t.display_h, t.mv_scale_x, t.mv_scale_y, pub ? 1 : 0, g_taa_src,
                 g_taa_tdb, g_taa_decode ? "dmc5" : "raw");
        mgpu::diag::info(l);
    }
}

bool read_cb0(reshade::api::command_list *cl, cb_view &out)
{
    list_state *ls = state_of(cl);
    if (ls == nullptr) return false;
    const stage_state &st = ls->st;
    reshade::api::device *dev = cl->get_device();
    if (dev == nullptr) return false;
    descriptor_tracking *dt = dev->get_private_data<descriptor_tracking>();
    if (dt == nullptr)
    {
        if (!g_said_no_cb.exchange(true))
            mgpu::diag::warn("[MGPU][R381h] descriptor tracking unavailable: no b0 lookup. The pass anchor still works.");
        return false;
    }

    // One-time layout dump: this is what tells "b0 was not identified" apart from "b0 was
    // identified but its buffer could not be read". Without it the next run is another guess.
    if (!g_said_layout.exchange(true))
    {
        char l[300];
        snprintf(l, sizeof l, "[MGPU][R381h] b0 lookup: layout=0x%llx roots=%zu tables=%zu constants=%zu",
                 (unsigned long long)st.layout.handle, st.roots.size(), st.tables.size(), st.constants.size());
        mgpu::diag::info(l);
        for (const auto &[param, r] : st.roots)
        {
            const reshade::api::pipeline_layout_param p = dt->get_pipeline_layout_param(st.layout, param);
            if (p.type == reshade::api::pipeline_layout_param_type::push_descriptors)
                snprintf(l, sizeof l, "[MGPU][R381h] root param=%u type=%d push b%u space%u buf=0x%llx off=%llu size=%llu",
                         param, (int)r.type, p.push_descriptors.dx_register_index, p.push_descriptors.dx_register_space,
                         (unsigned long long)r.range.buffer.handle, (unsigned long long)r.range.offset,
                         (unsigned long long)r.range.size);
            else
                snprintf(l, sizeof l, "[MGPU][R381h] root param=%u type=%d layout-param-type=%d", param, (int)r.type, (int)p.type);
            mgpu::diag::info(l);
        }
        for (const auto &[param, table] : st.tables)
        {
            const reshade::api::pipeline_layout_param p = dt->get_pipeline_layout_param(st.layout, param);
            snprintf(l, sizeof l, "[MGPU][R381h] table param=%u table=0x%llx layout-param-type=%d ranges=%u",
                     param, (unsigned long long)table.handle, (int)p.type,
                     p.type == reshade::api::pipeline_layout_param_type::descriptor_table ? p.descriptor_table.count : 0u);
            mgpu::diag::info(l);
        }
        for (const auto &[param, c] : st.constants)
        {
            const reshade::api::pipeline_layout_param p = dt->get_pipeline_layout_param(st.layout, param);
            if (p.type == reshade::api::pipeline_layout_param_type::push_constants)
                snprintf(l, sizeof l, "[MGPU][R381h] constants param=%u push b%u space%u words=%zu",
                         param, p.push_constants.dx_register_index, p.push_constants.dx_register_space, c.values.size());
            else
                snprintf(l, sizeof l, "[MGPU][R381h] constants param=%u layout-param-type=%d words=%zu",
                         param, (int)p.type, c.values.size());
            mgpu::diag::info(l);
        }
    }

    unsigned char cb[256];
    const uint32_t bytes = g_profile->cb.bytes;
    if (bytes == 0u || bytes > sizeof cb)
    {
        // A PROFILE WITH NO CB LAYOUT ON THE CHAIN ROUTE CANNOT WORK, and the only thing worse than that is doing
        // nothing quietly: "this title's data is wrong" and "this title's data does not apply" read identically
        // (both = no contract, no replacement). Name the cause in the log, once, so a profile author is not left
        // guessing. A declared-route profile never reaches here at all.
        static std::atomic<bool> said_cb_missing{false};
        if (!said_cb_missing.exchange(true))
        {
            char l[320];
            snprintf(l, sizeof l, "[MGPU][R381h] profile has no usable cbFSR2 layout (bytes=%u): the chain route cannot "
                     "read a frame, so no contract is published and nothing is replaced. This is PROFILE DATA, not a "
                     "title problem. Said once.", bytes);
            mgpu::diag::warn(l);
        }
        return false;
    }
    const char *how = "";
    const char *from = "b0";
    uint32_t param = 0u;
    if (!read_b0(dev, st, bytes, cb, &how, &from, &param))
    {
        if (!g_said_root_fail.exchange(true))
        {
            char l[300];
            snprintf(l, sizeof l, "[MGPU][R381h] b0 %s param=%u could not be used: how=%s", from, param, how);
            mgpu::diag::info(l);
        }
        if (!g_said_no_cb.exchange(true))
        {
            char l[360];
            snprintf(l, sizeof l, "[MGPU][R381h] accumulate seen but b0 was not readable (roots=%zu tables=%zu constants=%zu); "
                     "this is the layout lookup, not a field gate.", st.roots.size(), st.tables.size(), st.constants.size());
            mgpu::diag::warn(l);
        }
        return false;
    }
    log_words_once(cb, g_profile->cb);
    cb_view f{};
    fill_cb(cb, g_profile->cb, f);
    log_cb(from, param, how, f);
    out = f;
    return publish_contract(cl, out);
}

// ---- M6c: put the game's bindings back (RE4DLSS Restore, upscaler.cpp:479-501) ----
//
// WHY THIS IS NOT OPTIONAL. NGX's CreateFeature/EvaluateFeature change the command list's descriptor
// heaps, root signature and pipeline state behind ReShade's back. The very next thing this stream
// does is the game's RCAS dispatch (and then a whole frame of engine passes); if the bindings were
// left as NGX left them, the game's next dispatch would run under NGX's root signature.
//
// A bind of ZERO tables first is the reference's trick: it makes ReShade set the game's descriptor
// heaps again, which is the part NGX changed that a table re-bind alone would not repair.
//
// WHAT IS RESTORED, AND WHY ONLY THE COMPUTE STAGE. The reference restores graphics and compute. This
// anchor tracks the compute stage only (on_bind_tables filters to compute), because this core never
// reads a graphics binding - so restoring compute is restoring what is known. The game re-binds its
// own graphics state for every draw in any case; it does not rely on a stale one.
void restore_list_state(reshade::api::command_list *cl, list_state &s)
{
    const reshade::api::pipeline_layout layout = s.st.layout;
    if (layout.handle == 0) return;
    cl->bind_descriptor_tables(reshade::api::shader_stage::all_compute, layout, 0, 0, nullptr);
    for (const auto &[param, table] : s.st.tables)
        if (table.handle != 0)
            cl->bind_descriptor_tables(reshade::api::shader_stage::all_compute, layout, param, 1, &table);
    for (const auto &[param, r] : s.st.roots)
    {
        reshade::api::descriptor_table_update u{};
        u.count = 1;
        u.type = r.type;
        // A texture root SRV/UAV is a resource_view, not a buffer_range; pushing the wrong union member
        // would hand the command list a garbage descriptor (G1 captured these for the first time).
        const bool is_view = (r.type == reshade::api::descriptor_type::shader_resource_view ||
                              r.type == reshade::api::descriptor_type::unordered_access_view);
        u.descriptors = is_view ? static_cast<const void *>(&r.view) : static_cast<const void *>(&r.range);
        cl->push_descriptors(r.stages, layout, param, u);
    }
    for (const auto &[param, c] : s.st.constants)
        if (!c.values.empty())
            cl->push_constants(c.stages, layout, param, 0, static_cast<uint32_t>(c.values.size()), c.values.data());
    if (s.pipe.handle != 0) cl->bind_pipeline(s.pipe_stages, s.pipe);
}

// The camera pass (a profile's camera_hook): read its b0 as SceneInfo, validate it with the
// reference's rules, and publish it into the calibrator's SECOND camera channel.
void read_scene_info(reshade::api::command_list *cl)
{
    const camera_hook &cam = g_profile->camera;
    // [M2c 2026-12-05] THE VALUES THE VALIDATION USES, captured once. The log used to read the
    // globals again after the call, so a contract publish in between could print a render size
    // that was never checked (seen at the menu: log said 2560x1440 while the contract said
    // 1920x1080). A measurement line must print the value that decided, not a later one.
    const uint32_t render_w = g_last_render_w.load(std::memory_order_relaxed);
    const uint32_t render_h = g_last_render_h.load(std::memory_order_relaxed);
    list_state *ls = state_of(cl);
    if (ls == nullptr) return;
    const stage_state &st = ls->st;
    reshade::api::device *dev = cl->get_device();
    if (dev == nullptr) return;
    unsigned char raw[1024];
    if (cam.layout.bytes == 0u || cam.layout.bytes > sizeof raw) return;
    const char *how = "";
    const char *from = "b0";
    uint32_t param = 0u;
    if (!read_b0(dev, st, cam.layout.bytes, raw, &how, &from, &param))
    {
        g_n_cam_nocb.fetch_add(1ull, std::memory_order_relaxed);
        if (!g_said_cam_nocb.exchange(true))
        {
            char l[300];
            snprintf(l, sizeof l, "[MGPU][R381j] camera pass 0x%08x: b0 not readable (%s); the camera stays absent.",
                     cam.pass_id, how);
            mgpu::diag::info(l);
        }
        return;
    }
    float words[256];
    memcpy(words, raw, cam.layout.bytes);
    camera::frame cf{};
    const char *why = "";
    if (!camera::from_scene_info(words, cam.layout.bytes / 4u, cam.layout, render_w, render_h, cf, &why))
    {
        g_n_cam_bad.fetch_add(1ull, std::memory_order_relaxed);
        if (!g_said_cam_bad.exchange(true))
        {
            char l[360];
            snprintf(l, sizeof l, "[MGPU][R381j] camera pass 0x%08x: SceneInfo rejected (%s); render size known %ux%u. "
                     "The checks are the reference's (CheckSceneInfo/RtMatrices), not new gates.",
                     cam.pass_id, why, render_w, render_h);
            mgpu::diag::info(l);
        }
        return;
    }
    if (!camera::publish(cf)) return;
    const unsigned long long n = g_n_cam_ok.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    if (!g_said_cam_first.exchange(true))
    {
        char l[520];
        snprintf(l, sizeof l, "[MGPU][R381j] CAMERA from SceneInfo (pass 0x%08x): layout=%u screen=%ux%u | "
                 "view row0 %.3f %.3f %.3f %.3f | proj[0][0] %.4f [1][1] %.4f [2][2] %.4f [3][2] %.4f | pos %.2f %.2f %.2f. "
                 "This is the camera the pass read, once a frame, from its own b0 - not a scan of every constant buffer.",
                 cam.pass_id, cf.layout, render_w, render_h,
                 (double)cf.world_to_view[0], (double)cf.world_to_view[1], (double)cf.world_to_view[2], (double)cf.world_to_view[3],
                 (double)cf.view_to_clip[0], (double)cf.view_to_clip[5], (double)cf.view_to_clip[10], (double)cf.view_to_clip[14],
                 (double)cf.pos[0], (double)cf.pos[1], (double)cf.pos[2]);
        mgpu::diag::info(l);
    }
    else if ((n % 600ull) == 0ull)
    {
        char l[360];
        snprintf(l, sizeof l, "[MGPU][R381j] camera f=%llu pass=0x%08x layout=%u screen=%ux%u pos %.2f %.2f %.2f | "
                 "view row3 %.2f %.2f %.2f",
                 n, cam.pass_id, cf.layout, render_w, render_h,
                 (double)cf.pos[0], (double)cf.pos[1], (double)cf.pos[2],
                 (double)cf.world_to_view[12], (double)cf.world_to_view[13], (double)cf.world_to_view[14]);
        mgpu::diag::info(l);
    }
}

// ---- events ----
// G1 v4: a graphics draw. Dump-only, no return value, nothing skipped or replaced.
// A2: when the TAA profile is active and this is its pass, publish the partial contract first; the
// draw continues unchanged (read-only).
bool on_draw(reshade::api::command_list *cl, uint32_t vertex_count, uint32_t instance_count,
             uint32_t, uint32_t)
{
    if (!enabled() || cl == nullptr) return false;
    list_state *s = state_of(cl);
    if (s == nullptr || s->ps == 0) return false;
    if (g_taa_active != 0 && s->ps == g_taa_pass) taa_publish(cl, s->st_ps);
    if (g_dump_once != 0) g1_dump_ps(cl, s->st_ps, s->ps, vertex_count, instance_count);
    return false;
}

bool on_draw_indexed(reshade::api::command_list *cl, uint32_t index_count, uint32_t instance_count,
                     uint32_t, int32_t, uint32_t)
{
    if (!enabled() || cl == nullptr) return false;
    list_state *s = state_of(cl);
    if (s == nullptr || s->ps == 0) return false;
    if (g_taa_active != 0 && s->ps == g_taa_pass) taa_publish(cl, s->st_ps);
    if (g_dump_once != 0) g1_dump_ps(cl, s->st_ps, s->ps, index_count, instance_count);
    return false;
}

void on_init_pipeline(reshade::api::device *, reshade::api::pipeline_layout, uint32_t count,
                      const reshade::api::pipeline_subobject *subobjects, reshade::api::pipeline pipe)
{
    if (!enabled()) return;
    uint32_t cs = 0;
    size_t cs_bytes = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        if (subobjects[i].type != reshade::api::pipeline_subobject_type::compute_shader) continue;
        const auto *d = static_cast<const reshade::api::shader_desc *>(subobjects[i].data);
        if (d == nullptr || d->code == nullptr || d->code_size == 0) continue;
        cs = fnv1a(d->code, d->code_size);
        cs_bytes = d->code_size;
        break;
    }
    // G1 v4: the pixel shader, for the graphics-draw half of the dump. Hashing a PS for every graphics
    // pipeline is only worth doing when the dump is on; with FfxDumpOnce=0 nothing changes here.
    uint32_t ps = 0;
    if (g_dump_once != 0 || g_taa_active != 0)
    {
        for (uint32_t i = 0; i < count; ++i)
        {
            if (subobjects[i].type != reshade::api::pipeline_subobject_type::pixel_shader) continue;
            const auto *d = static_cast<const reshade::api::shader_desc *>(subobjects[i].data);
            if (d == nullptr || d->code == nullptr || d->code_size == 0) continue;
            ps = fnv1a(d->code, d->code_size);
            break;
        }
    }
    if (cs == 0 && ps == 0) return;
    std::lock_guard<std::mutex> lock(g_pipe_mutex);
    if (cs != 0) g_pipes[pipe.handle] = cs;
    if (ps != 0) g_pipes_ps[pipe.handle] = ps;
    if (cs == 0) return;   // the pass logging below is compute-only
    const pass_entry *e = find_pass(cs);
    if (e != nullptr)
    {
        if (g_seen_known.insert(cs).second)
        {
            char l[240];
            snprintf(l, sizeof l, "[MGPU][R381g] FSR2 PASS SEEN: %s cs%08x (%zu B bytecode). The pass anchor is live; this step only names passes.",
                     e->name, cs, cs_bytes);
            mgpu::diag::info(l);
        }
    }
    // THE CAP IS ON LOG LINES, NOT ON WHICH HASHES EXIST. 48 was one title's measured pass count, and the set
    // fills in pipeline-creation order - so on a title with more compute pipelines the FSR2 hashes could sit
    // beyond the cap and never print, which is exactly the line a profile author reads. Raised to 256 (one-time,
    // ~30 KB worst case) so the listing covers a busy engine; the dispatch-time dump above is separately capped.
    else if (g_seen_unknown.size() < 256 && g_seen_unknown.insert(cs).second)
    {
        char l[200];
        snprintf(l, sizeof l, "[MGPU][R381g] compute pass cs%08x (%zu B) - not in the profile", cs, cs_bytes);
        mgpu::diag::info(l);
    }
}

void on_bind_pipeline(reshade::api::command_list *cl, reshade::api::pipeline_stage stage, reshade::api::pipeline pipe)
{
    if (!enabled() || cl == nullptr) return;
    list_state *s = state_of(cl);
    if (s == nullptr) return;
    uint32_t cs = 0;
    uint32_t ps = 0;
    {
        std::lock_guard<std::mutex> lock(g_pipe_mutex);
        auto it = g_pipes.find(pipe.handle);
        if (it != g_pipes.end()) cs = it->second;
        if (g_dump_once != 0 || g_taa_active != 0)
        {
            auto ip = g_pipes_ps.find(pipe.handle);
            if (ip != g_pipes_ps.end()) ps = ip->second;
        }
    }
    s->pipe = pipe;
    s->pipe_stages = stage;
    s->cs = cs;
    if (g_dump_once != 0 || g_taa_active != 0) s->ps = ps;
}

void on_bind_tables(reshade::api::command_list *cl, reshade::api::shader_stage stages, reshade::api::pipeline_layout layout,
                    uint32_t first, uint32_t count, const reshade::api::descriptor_table *tables, uint32_t, const uint32_t *)
{
    if (!enabled() || cl == nullptr) return;
    const bool comp = (stages & reshade::api::shader_stage::compute) != static_cast<reshade::api::shader_stage>(0);
    const bool pix = (g_dump_once != 0 || g_taa_active != 0) && (stages & reshade::api::shader_stage::pixel) != static_cast<reshade::api::shader_stage>(0);
    if (!comp && !pix) return;
    list_state *s = state_of(cl);
    if (s == nullptr) return;
    if (comp)
    {
        stage_state &st = s->st;
        st.use(layout);
        for (uint32_t i = 0; i < count; ++i) st.tables[first + i] = tables[i];
    }
    if (pix)
    {
        stage_state &st = s->st_ps;
        st.use(layout);
        for (uint32_t i = 0; i < count; ++i) st.tables[first + i] = tables[i];
    }
}

void on_push_descriptors(reshade::api::command_list *cl, reshade::api::shader_stage stages, reshade::api::pipeline_layout layout,
                         uint32_t param, const reshade::api::descriptor_table_update &u)
{
    if (!enabled() || cl == nullptr) return;
    const bool comp = (stages & reshade::api::shader_stage::compute) != static_cast<reshade::api::shader_stage>(0);
    const bool pix = (g_dump_once != 0 || g_taa_active != 0) && (stages & reshade::api::shader_stage::pixel) != static_cast<reshade::api::shader_stage>(0);
    if (!comp && !pix) return;
    if (u.count != 1u || u.table.handle != 0 || u.descriptors == nullptr) return;
    if (u.type != reshade::api::descriptor_type::constant_buffer &&
        u.type != reshade::api::descriptor_type::buffer_shader_resource_view &&
        u.type != reshade::api::descriptor_type::buffer_unordered_access_view &&
        u.type != reshade::api::descriptor_type::shader_resource_view &&
        u.type != reshade::api::descriptor_type::unordered_access_view) return;
    // A texture root SRV/UAV is captured for G1 only: the production route's compute_view() must stay
    // byte-identical to the shipped behaviour until a profile deliberately consumes root descriptors.
    const bool is_view = (u.type == reshade::api::descriptor_type::shader_resource_view ||
                          u.type == reshade::api::descriptor_type::unordered_access_view);
    if (is_view && g_dump_once == 0 && g_taa_active == 0) return;
    list_state *s = state_of(cl);
    if (s == nullptr) return;
    stage_state *stores[2] = { comp ? &s->st : nullptr, pix ? &s->st_ps : nullptr };
    for (stage_state *sp : stores)
    {
        if (sp == nullptr) continue;
        stage_state &st = *sp;
        st.use(layout);
        if (is_view)
        {
            const auto *rv = static_cast<const reshade::api::resource_view *>(u.descriptors);
            root_desc rd{ stages, u.type, reshade::api::buffer_range{}, rv[0] };
            st.roots[param] = rd;
        }
        else
        {
            const auto *r = static_cast<const reshade::api::buffer_range *>(u.descriptors);
            st.roots[param] = root_desc{ stages, u.type, r[0] };
        }
    }
}

void on_push_constants(reshade::api::command_list *cl, reshade::api::shader_stage stages, reshade::api::pipeline_layout layout,
                       uint32_t param, uint32_t first, uint32_t count, const void *values)
{
    if (!enabled() || cl == nullptr || values == nullptr) return;
    const bool comp = (stages & reshade::api::shader_stage::compute) != static_cast<reshade::api::shader_stage>(0);
    const bool pix = (g_dump_once != 0 || g_taa_active != 0) && (stages & reshade::api::shader_stage::pixel) != static_cast<reshade::api::shader_stage>(0);
    if (!comp && !pix) return;
    list_state *s = state_of(cl);
    if (s == nullptr) return;
    stage_state *stores[2] = { comp ? &s->st : nullptr, pix ? &s->st_ps : nullptr };
    for (stage_state *sp : stores)
    {
        if (sp == nullptr) continue;
        stage_state &st = *sp;
        st.use(layout);
        const_block &c = st.constants[param];
        c.stages = stages;
        if (c.values.size() < first + count) c.values.resize(first + count);
        memcpy(c.values.data() + first, values, count * 4u);
    }
}

void on_init_list(reshade::api::command_list *cl)
{
    if (!enabled() || cl == nullptr) return;
    cl->create_private_data<list_state>();
}

void on_reset_list(reshade::api::command_list *cl)
{
    if (!enabled() || cl == nullptr) return;
    if (list_state *s = state_of(cl)) *s = list_state{};
}

void on_destroy_list(reshade::api::command_list *cl)
{
    if (!enabled() || cl == nullptr) return;
    cl->destroy_private_data<list_state>();
}

bool on_copy_buffer(reshade::api::command_list *, reshade::api::resource src, uint64_t src_off, reshade::api::resource dst, uint64_t dst_off, uint64_t size)
{
    if (!enabled()) return false;
    std::lock_guard<std::mutex> lock(g_copy_mutex);
    if (g_copy_count > 65536u)
    {
        g_copies.clear();
        g_copy_count = 0;
    }
    auto &m = g_copies[dst.handle];
    if (m.find(dst_off) == m.end()) ++g_copy_count;
    m[dst_off] = copy_source{ size, src, src_off };
    return false;   // read-only: never skip the original copy
}

bool on_dispatch(reshade::api::command_list *cl, uint32_t x, uint32_t y, uint32_t z)
{
    if (!enabled() || cl == nullptr) return false;
    g_n_dispatch.fetch_add(1ull, std::memory_order_relaxed);
    list_state *s = state_of(cl);
    if (s == nullptr || s->cs == 0) return false;
    const uint32_t cs = s->cs;
    g1_dump(cl, s->st, cs, x, y, z);   // G1: read-only inventory; no-op unless FfxDumpOnce=1
    // The camera pass is an engine pass, not an FSR2 pass: it has its own id and its own b0 layout.
    if (g_profile->camera.pass_id != 0u && cs == g_profile->camera.pass_id)
    {
        if (!g_said_cam_pass.exchange(true))
        {
            char l[240];
            snprintf(l, sizeof l, "[MGPU][R381k] camera pass 0x%08x dispatched (profile=%s); reading its b0 as SceneInfo once a frame.",
                     cs, g_profile->name);
            mgpu::diag::info(l);
        }
        read_scene_info(cl);
        return false;
    }
    // THE CHAIN IS GATHERED BEFORE THE PASS TABLE IS CONSULTED. A chain entry names its own pass, and that pass
    // need not have a pass row: on this title the colour, the vectors and the depth are all produced by passes
    // whose role the replacement point does not need. Gathering after find_pass() made those three unfillable -
    // the contract then published with only the output and said so ("chain color=0x0 depth=0x0 mvec=0x0"),
    // which reads like a descriptor problem and is really an ordering one.
    gather_chain(cl, cs);
    const pass_entry *e = find_pass(cs);
    if (e == nullptr)
    {
        // A title with no profile row: print this pass's t/u handles so a row can be written from the log.
        probe_unknown_pass(cl, cs, x, y);
        return false;
    }
    g_n_known.fetch_add(1ull, std::memory_order_relaxed);
    // M6a: one line that proves the pass AFTER the replacement still runs.
    if (e->r == role::rcas && g_backend.load(std::memory_order_relaxed) != kBackendNone &&
        g_n_replace.load(std::memory_order_relaxed) != 0ull)
    {
        static std::atomic<bool> said_rcas{false};
        if (!said_rcas.exchange(true))
        {
            char l[400];
            snprintf(l, sizeof l,
                     "[MGPU][R381o] RCAS dispatched after the accumulate replacement: output=0x%llx. The replacement "
                     "point is upstream of RCAS, so the game's sharpening runs on whatever wrote the output.",
                     (unsigned long long)s->st.output);
            mgpu::diag::info(l);
        }
    }
    // M4a4: fixed-register handles only; gated by FfxSlotProbe (default off). No get_resource_desc.
    probe_pass_regs(cl, e->r, e->name);
    const uintptr_t pass_idx = static_cast<uintptr_t>(e - g_profile->passes);
    const uint64_t pass_bit = (pass_idx < 64u) ? (1ull << pass_idx) : 0ull;
    const bool first = pass_bit != 0ull &&
                       (g_first_mask.fetch_or(pass_bit, std::memory_order_relaxed) & pass_bit) == 0ull;
    if (first)
    {
        char l[240];
        snprintf(l, sizeof l, "[MGPU][R381g] FIRST DISPATCH %s cs%08x groups=%ux%ux%u", e->name, cs, x, y, z);
        mgpu::diag::info(l);
    }
    if (e->r == role::accumulate)
    {
        // THE CONTRACT IS PUBLISHED FIRST, whatever happens next (M6a's order, and the reference's:
        // OnAccumulate reads cbFSR2 and fails out to FSR 2 rather than skipping anything early).
        cb_view f{};
        const bool published = read_cb0(cl, f);
        const int backend = g_backend.load(std::memory_order_relaxed);

        // ONE IMPLEMENTATION. The four resources and the parameters come from the chain (RE4's route); the
        // legacy API call, when the title has one, contributes only the fields the chain has no slot for -
        // see the block below. A second, declaration-fed route was built and removed on 2026-12-06.

        // ---- M6c: the backend writes the display-size output ----
        if (backend == kBackendDlss && published && s->st.output != 0)
        {
            reshade::api::device *dev = cl->get_device();
            mgpu::dlss::frame df{};
            df.device = (dev != nullptr) ? reinterpret_cast<void *>(dev->get_native()) : nullptr;
            df.list = reinterpret_cast<void *>(cl->get_native());
            df.color = s->st.color;
            df.depth = s->st.depth;
            df.mvec = s->st.motion;
            df.reactive = s->st.reactive;
            df.output = s->st.output;
            // THE DECLARATION ADDS ONLY WHAT THE CHAIN CANNOT STATE. The four resources above stay the chain's -
            // this is RE4's route, one implementation. A title that also ships the legacy FSR2 call states three
            // things the chain has no slot for: its reactive guide, its own sharpness, and an exposure texture.
            // They are taken from that call and nothing else is. (OptiScaler's whole input set was tried as a
            // route of its own on 2026-12-06; it replaced the chain's render-size resources with the title's
            // display-size ones and is not needed for the four.)
            {
                mgpu::altfsr2::declared_frame dfr{};
                if (mgpu::altfsr2::declared(dfr))
                {
                    if (s->st.reactive == 0ull && dfr.reactive != 0ull) df.reactive = dfr.reactive;
                    if (dfr.sharpness > 0.0f) df.sharpness = dfr.sharpness;
                    if (dfr.exposure != 0ull) df.exposure = dfr.exposure;
                }
            }
            df.render_w = f.rw; df.render_h = f.rh;
            df.display_w = f.dw; df.display_h = f.dh;
            df.jitter_x = f.jx; df.jitter_y = f.jy;      // render pixels, as cbFSR2 states them
            df.pre_exposure = f.pre;
            df.frame_index = f.frame;
            df.reset = (f.reset != 0);
            df.depth_inverted = g_profile->depth_inverted;
            df.mv_low_res = g_profile->mv_low_res;
            df.mv_jittered = g_profile->mv_jittered;
            // The pass-chain route has no declaration to read HDR from, so the key is its only source: absent
            // (now -1) keeps the historical 0, present forces either way. The declared route reads bit0 instead.
            df.is_hdr = (g_dlss_hdr > 0) ? 1u : 0u;
            df.preset = g_dlss_preset;
            df.mask_enable = (unsigned)g_dlss_mask;
            if (mgpu::dlss::evaluate(df))
            {
                // The reference's tail (upscaler.cpp:1412-1413): the output is left as a UAV - it was
                // one before DLSS wrote it and the game's next pass expects it that way - and then the
                // game's bindings go back.
                reshade::api::resource out{};
                out.handle = s->st.output;
                cl->barrier(out, reshade::api::resource_usage::unordered_access,
                            reshade::api::resource_usage::unordered_access);
                restore_list_state(cl, *s);
                const unsigned long long rn = g_n_replace.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if (rn == 1ull || (rn % 600ull) == 0ull)
                {
                    char l[460];
                    snprintf(l, sizeof l,
                             "[MGPU][R381o] REPLACE accumulate (DLSS) #%llu: original dispatch skipped, DLSS wrote the "
                             "output; profile=%s inputs=CHAIN(mask/sharpness from the title's own call when it has "
                             "one) output=0x%llx color=0x%llx | render %ux%u display %ux%u | the game's "
                             "bindings were restored and RCAS reads this output next. FfxBackend=1.",
                             rn, g_profile->name, (unsigned long long)s->st.output, (unsigned long long)s->st.color,
                             f.rw, f.rh, f.dw, f.dh);
                    mgpu::diag::info(l);
                }
                return true;
            }
            // A failed replacement never skips the dispatch: the game's FSR2 draws this frame and the
            // backend has already said why. Falling through is the whole fallback contract.
        }
        // ---- M6a: the empty run, kept as the backend-free regression arm ----
        else if (backend == kBackendEmpty && published && s->st.output != 0)
        {
            const unsigned long long rn = g_n_replace.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if (rn == 1ull || (rn % 600ull) == 0ull)
            {
                char l[420];
                snprintf(l, sizeof l,
                         "[MGPU][R381o] REPLACE accumulate (empty run) #%llu: original dispatch skipped; profile=%s "
                         "output=0x%llx color=0x%llx | the output is intentionally not written; RCAS reads the previous "
                         "content. FfxReplace=1.", rn, g_profile->name,
                         (unsigned long long)s->st.output, (unsigned long long)s->st.color);
                mgpu::diag::info(l);
            }
            return true;
        }
    }
    return false;   // read-only: never skip the original dispatch
}
}   // namespace

void note_render_size(uint32_t w, uint32_t h)
{
    g_last_render_w.store(w, std::memory_order_relaxed);
    g_last_render_h.store(h, std::memory_order_relaxed);
}

bool chain_will_publish()
{
    return g_key == 1 && g_profile != nullptr && g_profile->chain_count != 0u;
}

void register_events(const profile &p)
{
    if (g_registered.exchange(true, std::memory_order_acq_rel)) return;
    g_profile = &p;
    // (the key is resolved below, together with the backend: either one arms the route)
    // M4a4: its own switch, default off. A diagnostic slot probe must be removable at run time
    // without touching the production contract/camera route (FfxPassProbe).
    g_slot_probe.store(ini_int("FfxSlotProbe", 0) == 1, std::memory_order_relaxed);
    // G1 (2026-12-06): the read-only compute-pass inventory, its own key, default off. It needs the
    // dispatch/bind events and the g_desc catalogue, so it is OR-ed into the route below.
    g_dump_once = (ini_int("FfxDumpOnce", 0) == 1) ? 1 : 0;
    // A2 (2026-12-06): the TAA-line data, its own key, default off. taa::pick() reads TaaProfile from
    // mgpu.ini; absent -> pass_id 0 and this route stays out (no event, no overhead, no behaviour change).
    {
        const mgpu::taa::data &td = mgpu::taa::pick();
        if (td.pass_id != 0u)
        {
            g_taa_active = 1;
            g_taa_pass = td.pass_id;
            g_taa_depth_reg = td.depth_reg;
            g_taa_mvec_reg = td.mvec_reg;
            g_taa_color_reg = td.color_reg;
            g_taa_color2_reg = td.color2_reg;
            g_taa_mask_reg = td.mask_reg;
            g_taa_scale_x = td.mv_scale_x;
            g_taa_scale_y = td.mv_scale_y;
            g_taa_tdb = td.tdb;
            g_taa_decode = td.mv_decode;
            g_taa_depth_inverted = td.depth_inverted;
            g_taa_src = td.provider;
            char l[520];
            snprintf(l, sizeof l,
                     "[MGPU][RTA] ACTIVE profile=%s pass=%08x tdb=%u decode=%s provider=%u depth=t%u mvec=t%u "
                     "color=t%u/%u mask=t%u scale=%g/%g. READ-ONLY partial contract (colour/depth/velocity + "
                     "render/scale/flags); no output/jitter on this pass yet, the draw is not changed. The provider "
                     "is a peer of NGX(1)/FFX(2)/FSR2(3)/legacy FSR2(4); the contract table is the existing one.",
                     td.name, td.pass_id, td.tdb, td.mv_decode ? "dmc5" : "raw", td.provider,
                     td.depth_reg, td.mvec_reg, td.color_reg, td.color2_reg,
                     td.mask_reg, td.mv_scale_x, td.mv_scale_y);
            mgpu::diag::info(l);
        }
    }
    if (g_dump_once != 0)
    {
        g_dump_skip_ms = ini_int("FfxDumpSkipMs", 3000);
        g_dump_for_ms  = ini_int("FfxDumpForMs", 15000);
        if (g_dump_skip_ms < 0) g_dump_skip_ms = 0;
        if (g_dump_skip_ms > 60000) g_dump_skip_ms = 60000;
        if (g_dump_for_ms < 1000) g_dump_for_ms = 1000;
        if (g_dump_for_ms > 120000) g_dump_for_ms = 120000;
    }
    // M6c: the replacement point's backend. FfxBackend=1 names DLSS; FfxReplace=2 is the same thing
    // spelled in M6a's key (its 1 keeps the empty run). Default 0 = the game's FSR2, untouched.
    // Nothing here names a vendor: the backend is selected by number and resolved in fsr2_dlss.cpp.
    int backend = kBackendNone;
    if (ini_int("FfxBackend", 0) == 1) backend = kBackendDlss;
    if (backend == kBackendNone)
    {
        const int rep = ini_int("FfxReplace", 0);
        if (rep == 2) backend = kBackendDlss;
        else if (rep == 1) backend = kBackendEmpty;
    }
    g_backend.store(backend, std::memory_order_relaxed);
    g_dlss_preset = ini_int("FfxDlssPreset", 0);
    g_dlss_hdr = ini_int("FfxDlssHdr", -1);   // -1 = absent: the declared route then reads the title's own HDR bit
    g_dlss_mask = ini_int("FfxDlssMask", 1);  // documented since M6c; wired here so the key is a lever, not a label
    // THE ROUTE IS ARMED BY EITHER KEY THAT NEEDS IT. FfxPassProbe started life as "arm the pass anchor" and the
    // replacement rode on it; that made a session with FfxBackend=1 and no FfxPassProbe do NOTHING and SAY
    // NOTHING - not even the ANCHOR line. Naming a backend is a request for the route, so it arms it too. The
    // probe-only dumps keep their own key (FfxSlotProbe), so this adds no diagnostic work.
    g_key = ((ini_int("FfxPassProbe", 0) == 1) || backend != kBackendNone || g_dump_once != 0 || g_taa_active != 0) ? 1 : 2;
    if (g_key != 1) return;   // off: no event registered at all, no overhead

    reshade::register_event<reshade::addon_event::init_command_list>(on_init_list);
    reshade::register_event<reshade::addon_event::reset_command_list>(on_reset_list);
    reshade::register_event<reshade::addon_event::destroy_command_list>(on_destroy_list);
    reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
    reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
    reshade::register_event<reshade::addon_event::bind_descriptor_tables>(on_bind_tables);
    reshade::register_event<reshade::addon_event::push_descriptors>(on_push_descriptors);
    reshade::register_event<reshade::addon_event::push_constants>(on_push_constants);
    reshade::register_event<reshade::addon_event::copy_buffer_region>(on_copy_buffer);
    reshade::register_event<reshade::addon_event::barrier>(on_barrier);   // M5b: depth state for on_declared
    reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);
    if (g_dump_once != 0 || g_taa_active != 0)
    {
        reshade::register_event<reshade::addon_event::draw>(on_draw);                   // G1 v4 / A2: PS half
        reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
    }
    if (g_slot_probe.load(std::memory_order_relaxed) || g_dump_once != 0)
    {
        // The (w,h,fmt) catalogue behind [R381q]. Only with the slot probe (or the G1 dump), and only
        // at a resource's lifetime boundary, so the render thread never asks the device a question
        // (the M4a2 hang).
        reshade::register_event<reshade::addon_event::init_resource>(on_init_resource);
        reshade::register_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
    }
    descriptor_tracking::register_events();   // the b0 lookup needs it
    char l[1100];
    snprintf(l, sizeof l, "[MGPU][R381k] ANCHOR profile=%s src=%u passes=%u chain=%u contract=%s camera_pass=0x%08x "
             "camera_bytes=%u slot_probe=%d replace=%d backend=%d dlss_preset=%d dlss_hdr=%d dlss_mask=%d | "
             "FfxPassProbe=1: FSR2 pass anchor. contract=declared means the title's own API states the frame and "
             "this file only locates the dispatch that writes the declared output; contract=chain means cbFSR2 is "
             "read and the contract published here. backend=1 replaces that dispatch with DLSS SR (fsr2_dlss.cpp) "
             "and falls back to the game's FSR2 on any failure; backend=2 is M6a's empty run; 0 is the shipped "
             "read-only route.",
             p.name, (unsigned)p.src, p.pass_count, p.chain_count,
             (p.chain_count != 0u) ? "chain" : "chain (empty table)",
             p.camera.pass_id, p.camera.layout.bytes,
             (int)g_slot_probe.load(std::memory_order_relaxed),
             (backend == kBackendEmpty) ? 1 : 0, backend, g_dlss_preset, g_dlss_hdr, g_dlss_mask);
    mgpu::diag::info(l);
    if (g_dump_once != 0)
        mgpu::diag::info("[MGPU][R381z] G1 DUMP ENABLED (FfxDumpOnce=1): compute dispatches AND pixel-shader draws "
                         "each get one line (first two of each hash, max 128 hashes / 400 lines per stage) in "
                         "mgpu_g1_dump.txt beside the add-on: pass FNV, groups or vertex count, t0..t7 and u0..u3 "
                         "with (w,h,fmt) from the init_resource catalogue (a `*` means the mvec census supplied it), "
                         "and 16 words of b0. Window: skip N ms then capture M ms (FfxDumpSkipMs=3000, FfxDumpForMs=15000). "
                         "Read-only: no frame is changed, no source is published.");
}

void shutdown()
{
    if (!g_registered.exchange(false, std::memory_order_acq_rel)) return;
    mgpu::dlss::shutdown();   // M6c: releases the render card's feature; the NGX session itself stays up
    if (g_key != 1) return;
    descriptor_tracking::unregister_events();
    reshade::unregister_event<reshade::addon_event::init_command_list>(on_init_list);
    reshade::unregister_event<reshade::addon_event::reset_command_list>(on_reset_list);
    reshade::unregister_event<reshade::addon_event::destroy_command_list>(on_destroy_list);
    reshade::unregister_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
    reshade::unregister_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
    reshade::unregister_event<reshade::addon_event::bind_descriptor_tables>(on_bind_tables);
    reshade::unregister_event<reshade::addon_event::push_descriptors>(on_push_descriptors);
    reshade::unregister_event<reshade::addon_event::push_constants>(on_push_constants);
    reshade::unregister_event<reshade::addon_event::copy_buffer_region>(on_copy_buffer);
    reshade::unregister_event<reshade::addon_event::barrier>(on_barrier);
    reshade::unregister_event<reshade::addon_event::dispatch>(on_dispatch);
    if (g_dump_once != 0 || g_taa_active != 0)
    {
        reshade::unregister_event<reshade::addon_event::draw>(on_draw);
        reshade::unregister_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
    }
    if (g_slot_probe.load(std::memory_order_relaxed) || g_dump_once != 0)
    {
        reshade::unregister_event<reshade::addon_event::init_resource>(on_init_resource);
        reshade::unregister_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
    }
}
}   // namespace fsr2core
}   // namespace mgpu








