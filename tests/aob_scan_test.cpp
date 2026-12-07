// MGPU Bridge - AOB scanner self-test (M3, 2026-12-05). CPU only.
//
// The AOB rung's failure mode is a pattern that matches too much or too little. Before it can hook
// anything, the scanner must be seen to (a) match a wildcard pattern, (b) return the right offset,
// (c) refuse a one-byte mismatch, and (d) handle a wildcard first byte. The real patterns are then
// run through the same parser.
#include <cstdio>
#include <cstring>
#include <vector>

#include "aob_scan.hpp"

namespace
{
int g_fail = 0;
void expect(bool ok, const char *what)
{
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_fail;
}

// Build a blob that contains `pat` at `at`; wildcards are filled with 0xA5.
std::vector<unsigned char> blob_with(const mgpu::aob::pattern &pat, size_t at, size_t total = 128)
{
    std::vector<unsigned char> b(total, 0x11);
    for (size_t i = 0; i < pat.bytes.size(); ++i)
        b[at + i] = pat.bytes[i] >= 0 ? static_cast<unsigned char>(pat.bytes[i]) : 0xA5;
    return b;
}
}   // namespace

int main()
{
    using namespace mgpu::aob;

    pattern p;
    expect(parse("40 55 53 ? 48", p), "parses hex + wildcards");
    expect(p.bytes.size() == 5 && p.bytes[0] == 0x40 && p.bytes[1] == 0x55 && p.bytes[2] == 0x53 &&
               p.bytes[3] == -1 && p.bytes[4] == 0x48,
           "the parsed bytes are exact and the wildcard is -1");
    expect(!parse("40 5", p), "rejects a truncated token");
    expect(!parse("40 ZZ", p), "rejects a non-hex token");

    pattern q;
    parse("DE AD BE EF", q);
    std::vector<unsigned char> b = blob_with(q, 37);
    const unsigned char *hit = find(b.data(), b.size(), q);
    expect(hit != nullptr && static_cast<size_t>(hit - b.data()) == 37, "finds the only match at its offset");
    expect(find(b.data(), 37 + 3, q) == nullptr, "does not match past the end of the buffer");
    b[37 + 2] = 0x00;
    expect(find(b.data(), b.size(), q) == nullptr, "one fixed byte wrong = no match");

    pattern w;
    parse("40 ? 53 ? 48", w);
    b = blob_with(w, 11);
    hit = find(b.data(), b.size(), w);
    expect(hit != nullptr && static_cast<size_t>(hit - b.data()) == 11, "wildcards match anything");

    pattern fw;
    parse("? 55 53", fw);
    b = blob_with(fw, 5);
    hit = find(b.data(), b.size(), fw);
    expect(hit != nullptr && static_cast<size_t>(hit - b.data()) == 5, "a wildcard first byte falls back to a full scan");

    // The real 2.x dispatch pattern from OptiScaler (FSR2_Dx12.cpp:1211): parse it, plant it, find it.
    const char *real =
        "40 55 53 57 48 8D AC 24 ? ? ? ? B8 ? ? ? ? E8 ? ? ? ? 48 2B E0 80 B9 ? ? ? ? 00 48 8B DA 48 8B 02 48 8B F9";
    pattern rp;
    expect(parse(real, rp), "parses the reference dispatch-2.x pattern");
    std::vector<unsigned char> rb = blob_with(rp, 64, 256);
    hit = find(rb.data(), rb.size(), rp);
    expect(hit != nullptr && static_cast<size_t>(hit - rb.data()) == 64, "finds the reference pattern at its offset");
    rb[64 + 23] ^= 0xFFu;   // a fixed byte (0x2B) after the wildcard run
    const unsigned char *loose = find(rb.data(), rb.size(), rp);
    if (loose != nullptr) std::printf("  (unexpected hit at %td; pattern[23]=%d)\n", loose - rb.data(), rp.bytes[23]);
    expect(loose == nullptr, "the reference pattern is not a loose signature");

    std::printf("%s: %d failure(s)\n", g_fail ? "FAIL" : "PASS", g_fail);
    return g_fail ? 1 : 0;
}
