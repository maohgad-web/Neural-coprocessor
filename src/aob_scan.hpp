// MGPU Bridge - AOB scanner (M3, 2026-12-05): a byte-pattern finder for a loaded module.
//
// WHY A SEPARATE FILE. The AOB rung is the only part of the FSR2 anchor that reads code that is
// not exported or named. It is also the part most likely to be wrong (a pattern that matches the
// wrong function is a crash waiting to happen), so it is small, testable off-device, and shared
// only by the module that needs it.
//
// NOTHING IS GUESSED HERE. The patterns live in the caller and are transcribed from a reference
// implementation (OptiScaler FSR2_Dx12.cpp); this file only parses hex+wildcards and scans the
// executable sections of an already-loaded image.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mgpu
{
namespace aob
{
// -1 = wildcard, 0..255 = an exact byte.
struct pattern
{
    std::vector<int> bytes;
};

// "40 55 53 ? 48" -> {0x40,0x55,0x53,-1,0x48}. False on a malformed token.
bool parse(const char *text, pattern &out);

// First match in [start, start+size); nullptr if none. `size` is bytes, not elements.
const unsigned char *find(const unsigned char *start, size_t size, const pattern &p);

// The executable sections of a loaded module (in-memory layout: VirtualAddress/VirtualSize).
// `start_hint` may be inside one section; that section is scanned from the hint, every other
// section from its start. nullptr if the module is not a PE or nothing matches.
const unsigned char *find_in_module(void *module_base, const pattern &p, const unsigned char *start_hint);

// Offset from the module base, for a log line. 0 when `addr` is not inside the module's image.
unsigned long long rva_of(void *module_base, const void *addr);
}   // namespace aob
}   // namespace mgpu
