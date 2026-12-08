// MGPU Bridge - R436 path-tracing vectors. See pt_vectors.hpp.

#include "pt_vectors.hpp"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <vector>

#include "calibrator.hpp"
#include "diag.hpp"
#include "mgpu_ini_parser.hpp"
#include "probe.hpp"

namespace mgpu::ptvec
{
namespace
{
std::atomic<bool> g_on{false};
std::atomic<bool> g_button{false};

std::atomic<int> g_state{0};   // for the panel, see status()
std::atomic<bool> g_hold{false};   // see hold()
enum { ST_OFF = 0, ST_READY, ST_IN_FORCE, ST_BUTTON, ST_LANE, ST_NONE };

// Game render thread only, from here down.
bool g_was_producing = false;
bool g_armed_without = false;        // the stream was armed while Ray Reconstruction was not running
unsigned long long g_said_handle = 0ull;
bool g_said_none = false, g_said_lane = false, g_said_button = false;
unsigned long long g_wanted_since = 0;

// Wanted and not found for this long: said once.
const unsigned long long NONE_MS = 10000ull;
const unsigned FMT_R16G16_FLOAT = 34u;
// Before the arm, Ray Reconstruction running, the texture not in the census yet: the arm is asked to wait this long.
const unsigned long long HOLD_MS = 7000ull;

bool ini_path(wchar_t *path, size_t n)
{
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm))
        return false;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return false;
    slash[1] = L'\0';
    _snwprintf_s(path, n, _TRUNCATE, L"%lsmgpu.ini", mod);
    return true;
}

bool read_key()
{
    wchar_t path[MAX_PATH];
    if (!ini_path(path, MAX_PATH)) return false;
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return false;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return false;   // whole-document rule
    buf[got] = '\0';
    const char *v = mgpu::config::find(buf.data(), got, "PTVectors");
    return v != nullptr && atoi(v) == 1;
}
} // namespace

void init()
{
    const bool on = read_key();
    g_on.store(on, std::memory_order_relaxed);
    if (on)
        mgpu::diag::info("[MGPU][R436] PTVectors=1: while the game's Ray Reconstruction feature (path tracing) is running, the "
                         "vectors handed to DLSS-NR are Ray Reconstruction's own two-channel copy of the game's vectors (the size of the "
                         "vectors the game declares), not the buffer the game declares for Ray Reconstruction. In force when "
                         "the stream is armed with path tracing on, or after the panel's Path Tracing button.");
}

void button()
{
    g_button.store(true, std::memory_order_relaxed);
}

bool hold()
{
    return g_hold.load(std::memory_order_relaxed);
}

const char *status()
{
    switch (g_state.load(std::memory_order_relaxed))
    {
    case ST_READY:    return "Path-tracing vectors: ready, taken at the start.";
    case ST_IN_FORCE: return "Path-tracing vectors: in use.";
    case ST_BUTTON:   return "Path tracing was turned on after the start: press Path Tracing (x2) to use its vectors.";
    case ST_LANE:     return "Path-tracing vectors: not in use until the next start (see the log).";
    case ST_NONE:     return "Path-tracing vectors: no two-channel vector texture found.";
    default:          return nullptr;
    }
}

unsigned long long source(bool producing, unsigned w, unsigned h, unsigned lane_w, unsigned lane_h, unsigned lane_fmt,
                          bool tail_route)
{
    if (!g_on.load(std::memory_order_relaxed)) return 0ull;   // g_hold is never set with the key off

    const unsigned long long now = GetTickCount64();
    const bool rr = mgpu::calibrator::rr_running();
    unsigned long long like = 0ull;
    if (rr && w != 0u && h != 0u)
    {
        mgpu::probe::mvec_like_want(w, h);
        like = mgpu::probe::mvec_like_handle();
        if (g_wanted_since == 0ull) g_wanted_since = now;
    }
    else g_wanted_since = 0ull;
    g_hold.store(!producing && rr && like == 0ull && g_wanted_since != 0ull && now - g_wanted_since < HOLD_MS,
                 std::memory_order_relaxed);

    if (producing != g_was_producing)
    {
        g_was_producing = producing;
        g_armed_without = producing && !rr;   // the first produced frame of an arm: was Ray Reconstruction running?
        if (!producing) g_button.store(false, std::memory_order_relaxed);   // the button counts for the arm it was pressed in
        g_said_lane = false; g_said_button = false;
    }

    if (!rr)   // not Ray Reconstruction now: the vectors the game declares, as before
    {
        g_state.store(ST_OFF, std::memory_order_relaxed);
        return 0ull;
    }
    if (producing)
    {
        if (g_armed_without && !g_button.load(std::memory_order_relaxed))
        {
            if (!g_said_button)
            {
                g_said_button = true;
                mgpu::diag::info("[MGPU][R436] path tracing was turned on after the arm: the vectors stay the game's until the "
                                 "panel's Path Tracing button is pressed.");
            }
            g_state.store(ST_BUTTON, std::memory_order_relaxed);
            return 0ull;
        }
        // The vector lane is laid out at the arm for one size and one format and refuses any other buffer (the frame
        // then goes without vectors). So the texture is the source only if this arm's lane is its shape.
        if (lane_w != w || lane_h != h || lane_fmt != FMT_R16G16_FLOAT || !tail_route)
        {
            if (!g_said_lane)
            {
                g_said_lane = true;
                char l[420];
                snprintf(l, sizeof l, "[MGPU][R436] this arm's vector lane is %ux%u fmt=%u, tail copy %s; the two-channel texture is "
                         "%ux%u fmt=%u and is carried by the tail copy (MVecBarrierSource=2, the default). The vectors stay the "
                         "game's until the next arm (with Ray Reconstruction running at the arm the lane is laid out for the "
                         "two-channel texture).", lane_w, lane_h, lane_fmt, tail_route ? "yes" : "NO", w, h, FMT_R16G16_FLOAT);
                mgpu::diag::warn(l);
            }
            g_state.store(ST_LANE, std::memory_order_relaxed);
            return 0ull;
        }
    }
    if (like == 0ull)
    {
        if (!g_said_none && g_wanted_since != 0ull && now - g_wanted_since >= NONE_MS)
        {
            g_said_none = true;
            char l[260];
            snprintf(l, sizeof l, "[MGPU][R436] Ray Reconstruction is running but the census has no two-channel float buffer of "
                     "%ux%u: the vectors stay the game's.", w, h);
            mgpu::diag::warn(l);
        }
        g_state.store(ST_NONE, std::memory_order_relaxed);
        return 0ull;
    }
    if (g_said_handle != like)
    {
        g_said_handle = like;
        char l[300];
        snprintf(l, sizeof l, "[MGPU][R436] PATH-TRACING VECTORS IN FORCE: Ray Reconstruction is running; the vector source is the "
                 "two-channel texture 0x%llx (%ux%u, R16G16_FLOAT; which one: the [R436] 'taken' line) in place of the buffer the game declares.", like, w, h);
        mgpu::diag::info(l);
    }
    g_state.store(producing ? ST_IN_FORCE : ST_READY, std::memory_order_relaxed);
    return like;
}
}
