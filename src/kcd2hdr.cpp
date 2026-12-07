// MGPU Bridge - KCD2 HDR10 quirk. See kcd2hdr.hpp for what and why.
#include "kcd2hdr.hpp"

#include <windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "diag.hpp"
#include "mgpu_ini_parser.hpp"

namespace mgpu::kcd2hdr
{
namespace
{
constexpr DWORD kTimestamp = 0x6A350E20;
constexpr DWORD kImageSize = 0x05B2D000;
constexpr DWORD kCallbackRva = 0x1DEC4C0;
constexpr size_t kSelectionOffset = 0x80;

// The complete callback as shipped by KCD2 1.5.6 (WHGame.dll, timestamp
// 0x6A350E20 / image 0x05B2D000). Source: OptiScaler tests/kcd2_hdr, which
// checks the same 175 bytes before changing the one selection byte.
constexpr unsigned char kCallback[] = {
    0x48, 0x89, 0x5c, 0x24, 0x18, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xf9, 0x48, 0x8d, 0x15,
    0x34, 0x87, 0xfe, 0x01, 0x48, 0x8b, 0x0d, 0xcd, 0x13, 0xb4, 0x02, 0x48, 0x8b, 0x01, 0xff, 0x90,
    0xb8, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xd8, 0x48, 0x85, 0xc0, 0x74, 0x78, 0x48, 0x8b, 0x17, 0x48,
    0x8b, 0xcf, 0x48, 0x89, 0x6c, 0x24, 0x30, 0x48, 0x89, 0x74, 0x24, 0x38, 0xff, 0x52, 0x10, 0x48,
    0x8d, 0x0d, 0x7a, 0xe3, 0x4c, 0x03, 0x40, 0x32, 0xf6, 0x8b, 0xe8, 0xe8, 0xa0, 0xc6, 0x6f, 0xfe,
    0x48, 0x85, 0xc0, 0x74, 0x1c, 0x48, 0x8b, 0xc8, 0xe8, 0xbf, 0x4d, 0xa7, 0xfe, 0x48, 0x85, 0xc0,
    0x74, 0x0f, 0x48, 0x8b, 0x08, 0x48, 0x8b, 0x51, 0x40, 0x48, 0x8b, 0xc8, 0xff, 0xd2, 0x0f, 0xb6,
    0xf0, 0x85, 0xed, 0x48, 0x8b, 0x6c, 0x24, 0x30, 0x74, 0x0c, 0x40, 0x84, 0xf6, 0x74, 0x07, 0xba,
    0x01, 0x00, 0x00, 0x00, 0xeb, 0x10, 0x48, 0x8b, 0x07, 0x33, 0xd2, 0x48, 0x8b, 0xcf, 0xff, 0x50,
    0x38, 0xba, 0xff, 0xff, 0xff, 0xff, 0x48, 0x8b, 0x03, 0x48, 0x8b, 0xcb, 0xff, 0x50, 0x38, 0x48,
    0x8b, 0x74, 0x24, 0x38, 0x48, 0x8b, 0x5c, 0x24, 0x40, 0x48, 0x83, 0xc4, 0x20, 0x5f, 0xc3
};
static_assert(sizeof(kCallback) == 175, "KCD2 callback signature must be 175 bytes");
static_assert(kCallback[kSelectionOffset - 1] == 0xBA && kCallback[kSelectionOffset] == 0x01,
              "KCD2 callback selection must be mov edx,1 at +0x80");

std::atomic<bool> g_done{false};
std::atomic<bool> g_said_wait{false};

bool ini_path(wchar_t *path, size_t n)
{
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&apply_if_requested), &hm))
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

// Kcd2Hdr10=1 -> true. Absent, 0, or any non-1 value -> false.
bool key_on()
{
    wchar_t path[MAX_PATH];
    if (!ini_path(path, MAX_PATH)) return false;
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return false;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return false;
    buf[got] = '\0';
    const char *v = mgpu::config::find(buf.data(), got, "Kcd2Hdr10");
    return v != nullptr && atoi(v) != 0;
}

void logf(const char *fmt, ...)
{
    char l[520];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(l, sizeof l, fmt, ap);
    va_end(ap);
    mgpu::diag::info(l);
}
} // namespace

void apply_if_requested()
{
    if (g_done.load(std::memory_order_relaxed)) return;
    if (!key_on())
    {
        g_done.store(true, std::memory_order_relaxed);   // off: no log, no work
        return;
    }

    HMODULE module = GetModuleHandleW(L"WHGame.dll");
    if (module == nullptr)
    {
        if (!g_said_wait.exchange(true))
            logf("[MGPU][KCD2HDR] Kcd2Hdr10=1 but WHGame.dll is not loaded yet - will retry on the "
                 "next init event. If the game's HDR callback already ran, the quirk is too late for "
                 "this launch; restart is required.");
        return;   // do not set done: a later init event retries
    }

    auto *image = reinterpret_cast<unsigned char *>(module);
    auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(image);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < (LONG)sizeof(IMAGE_DOS_HEADER) ||
        dos->e_lfanew > 0x1000)
    {
        mgpu::diag::warn("[MGPU][KCD2HDR] quirk not applied: WHGame.dll DOS header unrecognised.");
        g_done.store(true, std::memory_order_relaxed);
        return;
    }
    auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(image + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->FileHeader.TimeDateStamp != kTimestamp || nt->OptionalHeader.SizeOfImage != kImageSize)
    {
        char l[320];
        snprintf(l, sizeof l,
                 "[MGPU][KCD2HDR] quirk not applied: WHGame.dll is not the expected build "
                 "(timestamp=0x%08X image=0x%08X, expected 0x%08X/0x%08X). The game is left alone.",
                 (unsigned)nt->FileHeader.TimeDateStamp, (unsigned)nt->OptionalHeader.SizeOfImage,
                 (unsigned)kTimestamp, (unsigned)kImageSize);
        mgpu::diag::warn(l);
        g_done.store(true, std::memory_order_relaxed);
        return;
    }

    auto *callback = image + kCallbackRva;
    if (std::memcmp(callback, kCallback, sizeof(kCallback)) != 0)
    {
        mgpu::diag::warn("[MGPU][KCD2HDR] quirk not applied: the 175-byte r_HDROutput callback does "
                         "not match this WHGame.dll (unknown build or another mod owns it). The game is "
                         "left alone.");
        g_done.store(true, std::memory_order_relaxed);
        return;
    }

    auto *selection = callback + kSelectionOffset;
    if (selection[-1] != 0xBA || selection[0] != 0x01)
    {
        char l[320];
        snprintf(l, sizeof l,
                 "[MGPU][KCD2HDR] quirk not applied: the selection byte is not the expected "
                 "mov edx,1 (found 0x%02X at +0x7F, 0x%02X at +0x80).",
                 (unsigned)selection[-1], (unsigned)selection[0]);
        mgpu::diag::warn(l);
        g_done.store(true, std::memory_order_relaxed);
        return;
    }

    DWORD previous = 0;
    if (!VirtualProtect(selection, 1, PAGE_EXECUTE_READWRITE, &previous))
    {
        char l[260];
        snprintf(l, sizeof l, "[MGPU][KCD2HDR] quirk not applied: VirtualProtect failed (error %lu).",
                 (unsigned long)GetLastError());
        mgpu::diag::warn(l);
        g_done.store(true, std::memory_order_relaxed);
        return;
    }
    *selection = 2;
    DWORD ignored = 0;
    if (!VirtualProtect(selection, 1, previous, &ignored))
        mgpu::diag::warn("[MGPU][KCD2HDR] quirk applied but could not restore the page protection - "
                         "harmless for this session, but restart the game before judging anything else.");
    FlushInstructionCache(GetCurrentProcess(), selection, 1);

    logf("[MGPU][KCD2HDR] HDR10 quirk APPLIED: WHGame.dll callback RVA 0x%08X + 0x%02X changed from "
         "mov edx,1 to mov edx,2 (one byte, in memory only). The game's r_HDROutput will select its "
         "HDR10 pipeline (r_HDRPipeline=2, fmt 24) this session; restart restores the original byte.",
         (unsigned)kCallbackRva, (unsigned)kSelectionOffset);
    g_done.store(true, std::memory_order_relaxed);
}
} // namespace mgpu::kcd2hdr
