// MGPU Bridge - AOB scanner (M3, 2026-12-05). See aob_scan.hpp.
#include <windows.h>

#include <cstring>

#include "aob_scan.hpp"

namespace mgpu
{
namespace aob
{
namespace
{
int hex(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
}   // namespace

bool parse(const char *text, pattern &out)
{
    out.bytes.clear();
    if (text == nullptr) return false;
    const char *p = text;
    while (*p != '\0')
    {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
        if (*p == '\0') break;
        if (*p == '?')
        {
            out.bytes.push_back(-1);
            ++p;
            if (*p == '?') ++p;   // "??" is one wildcard byte
            continue;
        }
        const int hi = hex(p[0]);
        const int lo = (p[1] != '\0') ? hex(p[1]) : -1;
        if (hi < 0 || lo < 0) { out.bytes.clear(); return false; }
        out.bytes.push_back(hi * 16 + lo);
        p += 2;
    }
    return !out.bytes.empty();
}

const unsigned char *find(const unsigned char *start, size_t size, const pattern &p)
{
    const size_t m = p.bytes.size();
    if (start == nullptr || m == 0 || size < m) return nullptr;
    const unsigned char *end = start + size - m;   // last position where the pattern can start
    if (p.bytes[0] >= 0)
    {
        const unsigned char first = static_cast<unsigned char>(p.bytes[0]);
        const unsigned char *at = start;
        while (at <= end)
        {
            const size_t left = static_cast<size_t>(end - at) + 1u;
            at = static_cast<const unsigned char *>(memchr(at, first, left));
            if (at == nullptr) return nullptr;
            size_t k = 1;
            for (; k < m; ++k)
                if (p.bytes[k] >= 0 && at[k] != static_cast<unsigned char>(p.bytes[k])) break;
            if (k == m) return at;
            ++at;
        }
        return nullptr;
    }
    for (const unsigned char *at = start; at <= end; ++at)
    {
        size_t k = 1;
        for (; k < m; ++k)
            if (p.bytes[k] >= 0 && at[k] != static_cast<unsigned char>(p.bytes[k])) break;
        if (k == m) return at;
    }
    return nullptr;
}

const unsigned char *find_in_module(void *module_base, const pattern &p, const unsigned char *start_hint)
{
    if (module_base == nullptr) return nullptr;
    const unsigned char *base = static_cast<const unsigned char *>(module_base);
    const IMAGE_DOS_HEADER *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const IMAGE_NT_HEADERS *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    const uint32_t count = nt->FileHeader.NumberOfSections;
    if (count == 0 || count > 96) return nullptr;
    const IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    for (uint32_t i = 0; i < count; ++i)
    {
        if ((sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
        const unsigned char *start = base + sec[i].VirtualAddress;
        size_t size = sec[i].Misc.VirtualSize;
        if (size == 0) size = sec[i].SizeOfRawData;
        if (size == 0) continue;
        const unsigned char *from = start;
        if (start_hint != nullptr && start_hint >= start && start_hint < start + size) from = start_hint;
        if (const unsigned char *hit = find(from, static_cast<size_t>((start + size) - from), p)) return hit;
    }
    return nullptr;
}

unsigned long long rva_of(void *module_base, const void *addr)
{
    if (module_base == nullptr || addr == nullptr) return 0ull;
    const unsigned char *base = static_cast<const unsigned char *>(module_base);
    const unsigned char *at = static_cast<const unsigned char *>(addr);
    const IMAGE_DOS_HEADER *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0ull;
    const IMAGE_NT_HEADERS *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0ull;
    const unsigned char *end = base + nt->OptionalHeader.SizeOfImage;
    if (at < base || at >= end) return 0ull;
    return static_cast<unsigned long long>(at - base);
}
}   // namespace aob
}   // namespace mgpu
