// MGPU Bridge - the FfxProfile selector (2026-12-06). See fsr2_profile.hpp for why it exists at all.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "diag.hpp"
#include "fsr2_profile.hpp"
#include "di2_profile.hpp"
#include "mgpu_ini_parser.hpp"
#include "re4_profile.hpp"

namespace mgpu
{
namespace fsr2profile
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

// The value of FfxProfile from mgpu.ini, trimmed of surrounding blanks/CR and bounded. Empty = absent.
// The path is resolved from THIS module, the same idiom the rest of the add-on uses (the ini sits beside the
// add-on, and a process CWD cannot be trusted).
void read_profile_value(char *out, size_t cap)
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
    const char *v = mgpu::config::find(buf.data(), got, "FfxProfile");
    if (v == nullptr) return;
    while (*v == ' ' || *v == '\t') ++v;
    size_t n = 0;
    while (v[n] != 0 && v[n] != '\r' && v[n] != '\n' && v[n] != ' ' && v[n] != '\t' && v[n] != ';' && n + 1u < cap)
        ++n;
    memcpy(out, v, n);
    out[n] = '\0';
}
}   // namespace

const fsr2core::profile &pick()
{
    char value[32] = {};
    read_profile_value(value, sizeof value);
    if (value[0] == '\0') return re4::get();               // absent: the historical default, bit for bit

    // THE REGISTRY. Adding another title's data file is ONE ROW here and nothing else: no branching on an exe
    // name, no resolution sniffing, no "most likely" fallback. The key names the data, or the data is not used.
    struct row { const char *key; const fsr2core::profile &(*get)(); };
    static const row rows[] = {
        { "re4", &re4::get },
        { "di2", &di2::get },
    };
    for (const row &r : rows)
        if (equals_ci(value, r.key)) return r.get();

    char l[360];
    snprintf(l, sizeof l, "[MGPU][R381k] FfxProfile=\"%s\" is not a profile this build carries (re4 | di2); using "
             "re4. A typo must not disable the FSR2 route silently, and it must not apply another title's data.",
             value);
    mgpu::diag::warn(l);
    return re4::get();
}
}   // namespace fsr2profile
}   // namespace mgpu
