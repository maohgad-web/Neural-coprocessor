// MGPU Bridge - R422 a pass's own tuning values. See pass_values.hpp for what it is for, the rule and
// the contract it keeps. No GPU object lives here: the module reads five keys per pass, remembers what
// the model's block held before anything wrote it, and writes the block where gpu1_context says.

#include "pass_values.hpp"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

#include "diag.hpp"
#include "mgpu_ini_parser.hpp"
#include "../ext/ngx/nvsdk_ngx.h"

namespace mgpu::passvalues
{
namespace
{
std::atomic<unsigned> g_keys{0u};   // the values that are written: every pass's own, and the sticky ones
own g_own[MAX_PASSES];
own g_base;                         // the block's own values, read at arm before any write (have = those that could be read)
unsigned g_sticky = 0u;             // written although no pass has its own (asked at arm, or a pass gave it up)

void refresh_keys()
{
    unsigned k = g_sticky;
    for (unsigned i = 0; i < MAX_PASSES; ++i) k |= g_own[i].have;
    g_keys.store(k, std::memory_order_relaxed);
}

void reset_all()
{
    g_keys.store(0u, std::memory_order_relaxed);
    for (unsigned i = 0; i < MAX_PASSES; ++i) g_own[i] = own{};
    g_base = own{};
    g_sticky = 0u;
}

// ---- the keys, from mgpu.ini beside the module (the residual.cpp reader, same rules) ----
bool ini_path(wchar_t *path, size_t n)
{
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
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

// A number, or false: the key is not there, or its value does not start with a number.
bool key_number(const char *buf, size_t n, const char *key, float &out)
{
    const char *v = mgpu::config::find(buf, n, key);
    if (v == nullptr) return false;
    char *end = nullptr;
    const double d = strtod(v, &end);
    if (end == v || !std::isfinite(d)) return false;
    out = (float)d;
    return true;
}

// ToneStrength<i>, StructureStrength<i>, SkinStrength<i>, Style<i>, AutoMask<i> for i = 1..4. A line
// whose value is not a number is not taken (AutoMask<i>: 1 is on, any other number is off).
void read_keys()
{
    wchar_t path[MAX_PATH];
    if (!ini_path(path, MAX_PATH)) return;
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return;   // whole-document rule
    buf[got] = '\0';
    static const struct { const char *stem; unsigned bit; } k5[5] = {
        { "ToneStrength", TONE }, { "StructureStrength", STRUCTURE }, { "SkinStrength", SKIN }, { "Style", STYLE },
        { "AutoMask", AUTOMASK } };
    for (unsigned i = 0; i < MAX_PASSES; ++i)
    {
        for (unsigned q = 0; q < 5u; ++q)
        {
            char key[40];
            snprintf(key, sizeof key, "%s%u", k5[q].stem, i + 1u);
            float v = 0.0f;
            if (!key_number(buf.data(), got, key, v)) continue;
            own &o = g_own[i];
            o.have |= k5[q].bit;
            switch (k5[q].bit)
            {
            case TONE:      o.tone = v; break;
            case STRUCTURE: o.structure = v; break;
            case SKIN:      o.skin = v; break;
            case STYLE:     o.style = v; break;
            default:        o.automask = (v == 1.0f); break;
            }
        }
    }
}
}   // namespace

void arm(NVSDK_NGX_Parameter *p, unsigned built, unsigned more, const group &g)
{
    reset_all();
    read_keys();
    g_sticky = more & (TONE | STRUCTURE | SKIN | STYLE | AUTOMASK);
    unsigned keys = g_sticky;
    for (unsigned i = 0; i < MAX_PASSES; ++i) keys |= g_own[i].have;
    if (keys == 0u || p == nullptr) { reset_all(); return; }   // nothing to write: no Get, no line

    // what the block holds for the values about to be written, before anything writes them
    float f = 0.0f; unsigned int u = 0u;
    if ((keys & TONE) && p->Get("DLSSNR.LocalToneStrength", &f) == NVSDK_NGX_Result_Success) { g_base.have |= TONE; g_base.tone = f; }
    if ((keys & STRUCTURE) && p->Get("DLSSNR.LocalStructureStrength", &f) == NVSDK_NGX_Result_Success) { g_base.have |= STRUCTURE; g_base.structure = f; }
    if ((keys & SKIN) && p->Get("DLSSNR.SkinStructureStrength", &f) == NVSDK_NGX_Result_Success) { g_base.have |= SKIN; g_base.skin = f; }
    if ((keys & STYLE) && p->Get("DLSSNR.Style", &f) == NVSDK_NGX_Result_Success) { g_base.have |= STYLE; g_base.style = f; }
    if ((keys & AUTOMASK) && p->Get("DLSSNR.UseAutoMask", &u) == NVSDK_NGX_Result_Success) { g_base.have |= AUTOMASK; g_base.automask = (u != 0u); }
    g_keys.store(keys, std::memory_order_release);

    char l[900];
    int w = snprintf(l, sizeof l, "[MGPU][R422] per-pass values: written for every pass before CreateFeature and before every evaluate "
                     "(mask 0x%X: 1 tone, 2 structure, 4 skin, 8 style, 16 automatic mask). A pass with none of its own takes %s.",
                     keys, g.on ? "the group's value (Tuning=1)"
                                : "the value the model's block held before this add-on wrote it (Tuning=0)");
    for (unsigned i = 0; i < built && i < MAX_PASSES && w > 0 && (size_t)w + 120u < sizeof l; ++i)
    {
        const own &o = g_own[i];
        if (o.have == 0u) continue;
        w += snprintf(l + w, sizeof l - (size_t)w, " Pass %u:", i + 1u);
        if (o.have & TONE)      w += snprintf(l + w, sizeof l - (size_t)w, " tone %.2f", (double)o.tone);
        if (o.have & STRUCTURE) w += snprintf(l + w, sizeof l - (size_t)w, " structure %.2f", (double)o.structure);
        if (o.have & SKIN)      w += snprintf(l + w, sizeof l - (size_t)w, " skin %.2f", (double)o.skin);
        if (o.have & STYLE)     w += snprintf(l + w, sizeof l - (size_t)w, " style %.2f", (double)o.style);
        if (o.have & AUTOMASK)  w += snprintf(l + w, sizeof l - (size_t)w, " automatic mask %u", o.automask ? 1u : 0u);
        w += snprintf(l + w, sizeof l - (size_t)w, ".");
    }
    mgpu::diag::info(l);
    if (!g.on)
    {
        const unsigned miss = keys & ~g_base.have;
        if (miss == 0u)
            snprintf(l, sizeof l, "[MGPU][R422] the block's own values, read before any write: tone %.2f structure %.2f skin %.2f style %.2f "
                     "automatic mask %u (only those in the mask above are used).",
                     (double)g_base.tone, (double)g_base.structure, (double)g_base.skin, (double)g_base.style, g_base.automask ? 1u : 0u);
        else
            snprintf(l, sizeof l, "[MGPU][R422] the block does not hold a value of its own for mask 0x%X (the model's default there is not "
                     "readable): a pass with no value of its own is handed the FILE's value for those (ToneStrength / StructureStrength "
                     "/ SkinStrength / Style / AutoMask), which may not be the model's default. Compare passes and settings with each "
                     "other, not with a launch that has no such line.", miss);
        mgpu::diag::info(l);
    }
}

bool any()
{
    return g_keys.load(std::memory_order_relaxed) != 0u;
}

void write(NVSDK_NGX_Parameter *p, unsigned pi, const group &g)
{
    const unsigned keys = g_keys.load(std::memory_order_relaxed);
    if (keys == 0u || pi >= MAX_PASSES || p == nullptr) return;
    const own o = pick(g_own[pi], keys, g, g_base);
    if (keys & TONE)      p->Set("DLSSNR.LocalToneStrength", o.tone);
    if (keys & STRUCTURE) p->Set("DLSSNR.LocalStructureStrength", o.structure);
    if (keys & SKIN)      p->Set("DLSSNR.SkinStructureStrength", o.skin);
    if (keys & STYLE)     p->Set("DLSSNR.Style", o.style);
    if (keys & AUTOMASK)  p->Set("DLSSNR.UseAutoMask", o.automask ? 1u : 0u);
}

own get(unsigned pi)
{
    return (pi < MAX_PASSES) ? g_own[pi] : own{};
}

void set(unsigned pi, const own &v)
{
    if (pi >= MAX_PASSES) return;
    g_sticky |= g_own[pi].have | v.have;   // written once: every pass keeps writing it, it cannot be un-written
    g_own[pi] = v;
    refresh_keys();
}

void release()
{
    reset_all();
}
}
