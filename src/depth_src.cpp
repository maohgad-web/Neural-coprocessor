// MGPU Bridge - R376 (0.5.1 discovery): the game's own depth as a source for the depth lane.
// See depth_src.hpp. Off unless DepthSource is 1, 2 or 3.
#include <windows.h>
#include <d3d12.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <vector>

#include "depth_src.hpp"
#include "depth_sel.hpp"      // [S1b 2026-11-25] the four-layer net's glue, 0.5.1's DF-2, wired again
#include "depth_fmt.hpp"      // 2026-12-06: the format CLASS table (which source belongs in which lane)
#include "diag.hpp"
#include "gpu1_context.hpp"   // stream_depth_from_game, depth_lane_t
#include "mgpu_ini_parser.hpp"

namespace mgpu
{
namespace depthsrc
{
namespace
{
std::atomic<int> g_mode{0};
std::atomic<bool> g_present{false};
std::atomic<bool> g_contract{false};        // R382: DepthContract=1 (N01950's key)
std::atomic<unsigned> g_assumed_state{0xC0u};   // DepthSourceState, mode 1 only

std::atomic<unsigned long long> g_attempts{0}, g_copies{0}, g_sealed{0};
// [S1d 2026-11-25] WHICH DOOR REFUSED, ONE COUNTER PER DOOR. The old totals line reported the last three
// refusals as one number ("stream not live, lane busy or slot already filled"), which is exactly the kind of
// derived count this project forbids: 10% of a run's depth attempts landed there and none of them could be
// attributed. Codes match stream_depth_from_game's `why`.
std::atomic<unsigned long long> g_why[7] = {};
std::atomic<unsigned long long> g_ref_funnel{0};   // [S1b] the funnel said NONE / held a different handle
int g_refuse = 0;   // set by record(): 1 multisampled, 2 format, 3 size, 4 funnel-none, 5 funnel-hold
std::atomic<unsigned long long> g_ref_fmt{0}, g_ref_size{0}, g_ref_ms{0}, g_ref_state{0}, g_ref_life{0}, g_not_live{0};
std::atomic<unsigned long long> g_ref_class{0};   // [2026-12-06] format refusals where BOTH ends have a known class
std::atomic<bool> g_said_fmt{false}, g_said_size{false}, g_said_ms{false}, g_said_state{false}, g_said_life{false}, g_said_first{false};

// One source resource remembered, so GetDevice / GetCopyableFootprints run when it changes, not per frame.
// Written and read on the game's thread that makes the call; two routes never run in the same mode.
ID3D12Resource *g_last_res = nullptr;
unsigned g_last_w = 0u, g_last_h = 0u, g_last_fmt = 0u;
DXGI_FORMAT g_last_copy_fmt = DXGI_FORMAT_UNKNOWN;

bool read_ini(int &mode, unsigned &state, bool &have, bool &contract, int &funnel, int &follow)
{
    mode = 0; state = 0xC0u; have = false; contract = false; funnel = -1; follow = -1;
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm)) return false;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return false;
    slash[1] = L'\0';
    wchar_t path[MAX_PATH];
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu.ini", mod);
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return false;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return false;
    buf[got] = '\0';
    const char *v = mgpu::config::find(buf.data(), got, "DepthSource");
    if (v != nullptr) { have = true; mode = atoi(v); if (mode < 0 || mode > 4) mode = 0; }
    const char *dc = mgpu::config::find(buf.data(), got, "DepthContract");   // R382
    if (dc != nullptr && atoi(dc) == 1) { contract = true; have = true; }
    const char *sv = mgpu::config::find(buf.data(), got, "DepthSourceState");
    if (sv != nullptr) { const unsigned long x = strtoul(sv, nullptr, 16); if (x != 0ul && x <= 0xFFFFFul) state = (unsigned)x; }
    // [S1b 2026-11-25] 0.5.1's two funnel keys, back. Absent = -1 so the caller can apply the ONE default
    // that matters: the funnel is a GAUGE here and it must not be switchable off by a missing line (the
    // 0.5.1 tree defaulted DepthFunnel to 1 for the same reason). DepthFollowContract is the posture:
    // 1 = copy the handle the game declared this frame, never a held one.
    const char *fv = mgpu::config::find(buf.data(), got, "DepthFunnel");
    if (fv != nullptr) { const int x = atoi(fv); if (x >= 0 && x <= 1) funnel = x; }
    const char *fo = mgpu::config::find(buf.data(), got, "DepthFollowContract");
    if (fo != nullptr) { const int x = atoi(fo); if (x >= 0 && x <= 1) follow = x; }
    return true;
}

// [2026-12-06] THE COPY GUARD IS THE FORMAT CLASS TABLE, NOT A SYMBOL LIST PER LANE FORMAT.
//
// The old `same_family(lane_fmt, src_fmt)` listed the 32-bit float symbols (39/40/41) plus the 8-byte
// depth+stencil family (19/20/21, whose copied plane is 4-byte float). It had no way to express
// "24-bit UNORM belongs in a 24-bit lane", so KCD2's declared R24G8_TYPELESS (44) was refused against
// an R32_FLOAT lane on every frame. Adding 44 to that list would have been the wrong fix (2026-11-22
// already judged it): the bytes would be copied but read as floats.
//
// The guard is now "the source's numeric class equals the lane's numeric class" (depth_fmt.hpp).
// A source of another class is refused here and counted; the frame is sealed without depth.
bool lane_accepts(unsigned lane_fmt, unsigned src_fmt)
{
    return mgpu::depthfmt::can_copy(mgpu::depthfmt::of_lane(lane_fmt), src_fmt);
}

struct job
{
    ID3D12GraphicsCommandList *cl;
    ID3D12Resource *res;
    unsigned state;        // the state the resource is in on this list, declared (tag) or assumed (evaluate)
    unsigned box_w, box_h; // the size the caller knows the depth image has inside the resource (0 = not known)
    unsigned box_x, box_y;
    int route;
};

void say_once(std::atomic<bool> &flag, const char *text)
{
    if (!flag.exchange(true)) mgpu::diag::info(text);
}

// Runs under gpu1's guard, with the lane of the slot the next seal signs.
bool record(void *ctx, const mgpu::gpu1::depth_lane_t &ln)
{
    job &j = *static_cast<job *>(ctx);
    const D3D12_RESOURCE_DESC d = j.res->GetDesc();
    char l[420];
    // ---- [S1b 2026-11-25] THE FOUR-LAYER NET DECIDES WHICH DECLARED HANDLE IS COPIED ----
    //
    // 0.5.1's DF-2. The 0.6.0 port moved the depth entry into this file and left the sieve behind: the three
    // headers are byte-identical to 0.5.1's but nothing ever called them, so [R801] and the declared-change
    // count have been missing since the port. Behaviour here is ZERO CHANGE BY CONSTRUCTION:
    // DepthFollowContract defaults to 1, which makes every branch return the handle the game declared on
    // this call. What it adds is the one number this title needs: does the game alternate two depth handles
    // of the same shape (0.5.1 measured a flip 1900 times in 1913 frames)?
    //
    // If the funnel ever hands back a DIFFERENT handle (DepthFollowContract=0), this file REFUSES it and
    // counts the refusal. Substituting another frame's handle for this frame's declaration is forbidden by
    // the transport-only rule (2026-11-21), and the 19:13 dumps could not exclude a GetDesc on exactly such
    // a handle. A refused frame takes the tap, exactly as a funnel NONE does.
    {
        std::uint64_t use_h = (std::uint64_t)(uintptr_t)j.res;
        unsigned use_state = j.state;
        const char *route_name = (j.route == 1) ? "dlss-evaluate" : (j.route == 3 ? "fsr-dispatch" : "sl-tag");
        const unsigned aw = (j.box_w != 0u) ? j.box_w : (unsigned)d.Width;
        const unsigned ah = (j.box_h != 0u) ? j.box_h : (unsigned)d.Height;
        if (!mgpu::depthsel::decide(use_h, aw, ah, (unsigned)d.Format, j.state, route_name, use_h, use_state))
        {
            g_refuse = 4;
            return false;
        }
        if (use_h != (std::uint64_t)(uintptr_t)j.res)
        {
            g_refuse = 5;
            return false;
        }
        j.state = use_state;
    }
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1u)
    {
        g_ref_ms.fetch_add(1, std::memory_order_relaxed);
        g_refuse = 1;
        say_once(g_said_ms, "[MGPU][R376] DepthSource: the game's depth is multisampled or not a 2D texture - not copied, "
                            "a same-class tap carries depth for these frames. Said once; the count is on the periodic line.");
        return false;
    }
    if (!lane_accepts(ln.format, (unsigned)d.Format))
    {
        g_ref_fmt.fetch_add(1, std::memory_order_relaxed);
        if (mgpu::depthfmt::of_source((unsigned)d.Format) != mgpu::depthfmt::none)
            g_ref_class.fetch_add(1, std::memory_order_relaxed);
        g_refuse = 2;
        if (!g_said_fmt.exchange(true))
        {
            snprintf(l, sizeof l, "[MGPU][R376] DepthSource: the game's depth is format %u (%s) and the depth lane is format %u "
                     "(%s) - different numeric classes, so it is not copied (copying would reinterpret its bits). A frame the "
                     "declaration does not fill is sealed without depth unless a tap of the same class carries it. Said once.",
                     (unsigned)d.Format, mgpu::depthfmt::name(mgpu::depthfmt::of_source((unsigned)d.Format)),
                     ln.format, mgpu::depthfmt::name(mgpu::depthfmt::of_lane(ln.format)));
            mgpu::diag::info(l);
        }
        return false;
    }
    // Size: the same size as the lane, a larger resource whose depth image the caller knows to be lane-sized,
    // or a SMALLER image that fits inside the lane (P4 2026-12-02, unconditional since P5: dynamic resolution
    // changes the game's depth image at runtime; PBZ measured 2228x1256 -> 2228x1253).
    const bool exact = ((unsigned)d.Width == ln.width && d.Height == ln.height);
    const bool boxed = !exact && j.box_w == ln.width && j.box_h == ln.height &&
                       (unsigned long long)j.box_x + ln.width <= d.Width && j.box_y + ln.height <= d.Height;
    const bool fits  = !exact && !boxed &&
                       (unsigned long long)j.box_x + d.Width <= ln.width && j.box_y + d.Height <= ln.height;
    if (!exact && !boxed && !fits)
    {
        g_ref_size.fetch_add(1, std::memory_order_relaxed);
        g_refuse = 3;
        if (!g_said_size.exchange(true))
        {
            snprintf(l, sizeof l, "[MGPU][R376] DepthSource: the game's depth is %ux%u (image %ux%u) and the depth lane is %ux%u - "
                     "not copied, a same-class tap carries depth for these frames. DepthTransport=3 sizes the lane to the game's "
                     "render size. Said once.", (unsigned)d.Width, d.Height, j.box_w, j.box_h, ln.width, ln.height);
            mgpu::diag::info(l);
        }
        return false;
    }
    // The footprint format for THIS source is asked of the device, once per resource, not assumed.
    if (j.res != g_last_res || (unsigned)d.Width != g_last_w || d.Height != g_last_h || (unsigned)d.Format != g_last_fmt)
    {
        ID3D12Device *dev = nullptr;
        if (FAILED(j.res->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void **>(&dev))) || dev == nullptr) return false;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT f{};
        dev->GetCopyableFootprints(&d, 0, 1, 0, &f, nullptr, nullptr, nullptr);
        dev->Release();
        g_last_res = j.res; g_last_w = (unsigned)d.Width; g_last_h = d.Height; g_last_fmt = (unsigned)d.Format;
        g_last_copy_fmt = f.Footprint.Format;
    }
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = j.res;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    dst.pResource = ln.dst;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = ln.offset;
    dst.PlacedFootprint.Footprint.Format = (g_last_copy_fmt != DXGI_FORMAT_UNKNOWN) ? g_last_copy_fmt : (DXGI_FORMAT)ln.format;
    dst.PlacedFootprint.Footprint.Width = ln.width;
    dst.PlacedFootprint.Footprint.Height = ln.height;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = ln.row_pitch;
    // [P4 2026-12-02] THE COPY EXTENT IS THE IMAGE'S, NOT THE LANE'S. A smaller source copies its own rows
    // into the lane's placed footprint (rows still land at the lane pitch, so the consumer's read and the
    // seal's pitch stay one description). Unconditional since P5.
    const unsigned copy_w = fits ? (unsigned)d.Width : ln.width;
    const unsigned copy_h = fits ? d.Height : ln.height;
    D3D12_BOX box{};
    box.left = j.box_x; box.top = j.box_y; box.front = 0;
    box.right = j.box_x + copy_w; box.bottom = j.box_y + copy_h; box.back = 1;

    const bool barrier = (j.state != (unsigned)D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_RESOURCE_BARRIER b{};
    if (barrier)
    {
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = j.res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = (D3D12_RESOURCE_STATES)j.state;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        j.cl->ResourceBarrier(1, &b);
    }
    j.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, (boxed || fits) ? &box : nullptr);
    // [P4 2026-12-02] what this slot really carries, for the seal and the tag (route 2).
    mgpu::gpu1::stream_note_depth_frame_size(ln.slot, copy_w, copy_h);
    if (barrier)
    {   // back to exactly the state it had
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = (D3D12_RESOURCE_STATES)j.state;
        j.cl->ResourceBarrier(1, &b);
    }
    if (!g_said_first.exchange(true))
    {
        snprintf(l, sizeof l, "[MGPU][R376] DepthSource=%d ACTIVE: first copy of the game's own depth, %s, resource 0x%llx %ux%u "
                 "format %u (footprint format %u) state 0x%X (%s) into slot %u of the depth lane %ux%u fmt=%u (%s). Frames it lands on "
                 "are sealed with this depth; every other frame takes a same-class tap, or no depth.",
                 g_mode.load(std::memory_order_relaxed), j.route == 1 ? "at the game's DLSS evaluate" : (j.route == 3 ? "at the game's FSR upscale call" : "at the Streamline tag"),
                 (unsigned long long)(uintptr_t)j.res, (unsigned)d.Width, d.Height, (unsigned)d.Format,
                 (unsigned)dst.PlacedFootprint.Footprint.Format, j.state, j.route == 1 ? "ASSUMED, DepthSourceState" : "declared by the game",
                 ln.slot, ln.width, ln.height, ln.format, mgpu::depthfmt::name(mgpu::depthfmt::of_lane(ln.format)));
        mgpu::diag::info(l);
    }
    return true;
}

void attempt(job &j)
{
    const unsigned long long n = g_attempts.fetch_add(1, std::memory_order_relaxed) + 1ull;
    int why = 0;
    g_refuse = 0;
    if (mgpu::gpu1::stream_depth_from_game(&record, &j, &why)) g_copies.fetch_add(1, std::memory_order_relaxed);
    else
    {
        if (why > 0 && why < 7) g_why[why].fetch_add(1, std::memory_order_relaxed);   // [S1d] per door
        if (why == 6 && (g_refuse == 4 || g_refuse == 5))
            g_ref_funnel.fetch_add(1, std::memory_order_relaxed);                     // [S1b] the sieve refused
    }
    if (n % 1200ull == 0ull)
    {
        char l[520];
        snprintf(l, sizeof l, "[MGPU][R376] DepthSource=%d, totals: attempts %llu | copied %llu | frames sealed with the game's depth %llu | "
                 "refused: format %llu (of which another class %llu), size %llu, multisampled %llu, state not declared %llu, lifecycle %llu | "
                 "stream not live, lane busy or slot already filled %llu. A frame without a copy takes a same-class tap, or no depth.",
                 g_mode.load(std::memory_order_relaxed), n, g_copies.load(std::memory_order_relaxed), g_sealed.load(std::memory_order_relaxed),
                 g_ref_fmt.load(std::memory_order_relaxed), g_ref_class.load(std::memory_order_relaxed),
                 g_ref_size.load(std::memory_order_relaxed), g_ref_ms.load(std::memory_order_relaxed),
                 g_ref_state.load(std::memory_order_relaxed), g_ref_life.load(std::memory_order_relaxed),
                 n - g_copies.load(std::memory_order_relaxed) - g_ref_fmt.load(std::memory_order_relaxed) -
                     g_ref_size.load(std::memory_order_relaxed) - g_ref_ms.load(std::memory_order_relaxed) -
                     g_ref_state.load(std::memory_order_relaxed) - g_ref_life.load(std::memory_order_relaxed));
        mgpu::diag::info(l);
        // [S1d 2026-11-25] the same 1200 attempts, split by the door that refused. New tag, old line untouched:
        // the old sentence still says "stream not live, lane busy or slot already filled", which is precisely
        // the lump this one resolves, and a reader of the old format still parses everything before it.
        char l2[560];
        snprintf(l2, sizeof l2,
                 "[MGPU][R376b] depth refusals by door (same %llu attempts): not-armed %llu | lock-busy %llu | "
                 "lane-down %llu | lane-empty %llu | slot-already-filled %llu | callback-refused %llu "
                 "(of which the sieve refused %llu; the rest are multisampled/format/size, counted above).",
                 n,
                 g_why[1].load(std::memory_order_relaxed), g_why[2].load(std::memory_order_relaxed),
                 g_why[3].load(std::memory_order_relaxed), g_why[4].load(std::memory_order_relaxed),
                 g_why[5].load(std::memory_order_relaxed), g_why[6].load(std::memory_order_relaxed),
                 g_ref_funnel.load(std::memory_order_relaxed));
        mgpu::diag::info(l2);
    }
}
}   // namespace

void init()
{
    int m = 0; unsigned st = 0xC0u; bool have = false, contract = false; int fun = -1, fol = -1;
    (void)read_ini(m, st, have, contract, fun, fol);
    // [S1b] THE FOUR-LAYER NET, ARMED BEFORE ANY ROUTE CAN FIRE. DepthFunnel defaults to 1 and
    // DepthFollowContract to 1: with both at the default the decision returns the declared handle and the
    // bytes below are identical to a build without this block - so arming it by default changes no frame,
    // while leaving it off by default would make the one gauge it prints silently disappear (the exact
    // failure this project hit with [R486] and MVecFunnel).
    const bool funnel_on = (fun < 0) ? true : (fun != 0);
    const bool follow_on = (fol < 0) ? true : (fol != 0);
    mgpu::depthsel::init(funnel_on, follow_on);
    g_contract.store(contract, std::memory_order_release);
    g_present.store(have, std::memory_order_release);
    g_assumed_state.store(st, std::memory_order_release);
    g_mode.store(have ? m : 0, std::memory_order_release);
    if (!have) return;
    char l[520];
    snprintf(l, sizeof l, "[MGPU][R376] DepthSource=%d (0 the tap, 1 the depth the game hands DLSS - state ASSUMED 0x%X, DepthSourceState; "
             "2 the depth the game tags for Streamline, tags valid only now; 3 the same, every lifecycle - both need SLTags=1 or 2; "
             "4 the depth the game hands its FSR upscale call, declared state - needs FfxHook=1). "
             "Needs MVec=3 armed. A frame whose copy does not land takes the tap as before. FGLive=1 re-reads this key while running.",
             m, st);
    mgpu::diag::info(l);
    if (contract)
        mgpu::diag::info("[MGPU][R376] DepthContract=1 (N01950's key): the depth of whichever contract call arrives is copied - at a DLSS "
                         "evaluate as DepthSource=1 does, at an FSR upscale call as DepthSource=4 does.");
}

bool present() { return g_present.load(std::memory_order_relaxed); }
int mode() { return g_mode.load(std::memory_order_relaxed); }
bool wants_dlss() { return g_mode.load(std::memory_order_relaxed) == 1 || g_contract.load(std::memory_order_relaxed); }
bool wants_fsr() { return g_mode.load(std::memory_order_relaxed) == 4 || g_contract.load(std::memory_order_relaxed); }
unsigned long long attempts() { return g_attempts.load(std::memory_order_relaxed); }

void read_live()
{
    if (!g_present.load(std::memory_order_relaxed)) return;
    int m = 0; unsigned st = 0xC0u; bool have = false, contract = false; int fun = -1, fol = -1;
    if (!read_ini(m, st, have, contract, fun, fol) || !have) return;
    g_contract.store(contract, std::memory_order_release);
    g_assumed_state.store(st, std::memory_order_release);
    const int was = g_mode.exchange(m, std::memory_order_acq_rel);
    if (was != m)
    {
        char l[160];
        snprintf(l, sizeof l, "[MGPU][R376] live: DepthSource %d -> %d. Takes effect on the next frame.", was, m);
        mgpu::diag::info(l);
    }
}

void on_dlss_evaluate(void *cmd_list, unsigned long long depth, unsigned render_w, unsigned render_h,
                      unsigned depth_x, unsigned depth_y)
{
    if (!wants_dlss() || cmd_list == nullptr || depth == 0ull) return;
    job j{};
    j.cl = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd_list);
    j.res = reinterpret_cast<ID3D12Resource *>((void *)(uintptr_t)depth);
    j.state = g_assumed_state.load(std::memory_order_relaxed);
    j.box_w = render_w; j.box_h = render_h; j.box_x = depth_x; j.box_y = depth_y;
    j.route = 1;
    attempt(j);
}

void on_sl_tag(void *cmd_buffer, unsigned long long resource, unsigned declared_state, int lifecycle)
{
    const int m = g_mode.load(std::memory_order_relaxed);
    if (m < 2 || cmd_buffer == nullptr || resource == 0ull) return;
    if (declared_state == 0xFFFFFFFFu)
    {
        g_attempts.fetch_add(1, std::memory_order_relaxed);
        g_ref_state.fetch_add(1, std::memory_order_relaxed);
        say_once(g_said_state, "[MGPU][R376] DepthSource: the game tagged its depth with sl::Resource.state unset, so there is no "
                               "state to transition from or restore - not copied, the tap carries depth. Said once.");
        return;
    }
    if (m == 2 && lifecycle != 0)
    {
        g_attempts.fetch_add(1, std::memory_order_relaxed);
        g_ref_life.fetch_add(1, std::memory_order_relaxed);
        if (!g_said_life.exchange(true))
        {
            char l[300];
            snprintf(l, sizeof l, "[MGPU][R376] DepthSource=2 takes depth tags that are valid only now and this one is lifecycle=%d - "
                     "not copied, the tap carries depth. DepthSource=3 takes every lifecycle. Said once.", lifecycle);
            mgpu::diag::info(l);
        }
        return;
    }
    job j{};
    j.cl = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd_buffer);
    j.res = reinterpret_cast<ID3D12Resource *>((void *)(uintptr_t)resource);
    j.state = declared_state;
    j.box_w = j.box_h = j.box_x = j.box_y = 0u;
    j.route = 2;
    attempt(j);
}

void on_declared(void *cmd_list, unsigned long long resource, unsigned state, unsigned render_w, unsigned render_h)
{
    if (!wants_fsr() || cmd_list == nullptr || resource == 0ull) return;
    job j{};
    j.cl = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd_list);
    j.res = reinterpret_cast<ID3D12Resource *>((void *)(uintptr_t)resource);
    j.state = state;
    j.box_w = render_w; j.box_h = render_h; j.box_x = j.box_y = 0u;
    j.route = 3;
    attempt(j);
}

// 2026-12-06: the RE Engine provider (src=5) is NOT the FSR chain. Its declared depth must be
// accepted regardless of DepthSource/FfxHook, so it cannot go through on_declared's wants_fsr()
// gate (which is only true for DepthSource=4). Same job, same route/state, same lane checks.
void on_declared_external(void *cmd_list, unsigned long long resource, unsigned state, unsigned render_w, unsigned render_h)
{
    if (cmd_list == nullptr || resource == 0ull) return;
    job j{};
    j.cl = reinterpret_cast<ID3D12GraphicsCommandList *>(cmd_list);
    j.res = reinterpret_cast<ID3D12Resource *>((void *)(uintptr_t)resource);
    j.state = state;
    j.box_w = render_w; j.box_h = render_h; j.box_x = j.box_y = 0u;
    j.route = 3;
    attempt(j);
}

void note_sealed() { g_sealed.fetch_add(1, std::memory_order_relaxed); }
}   // namespace depthsrc
}   // namespace mgpu

