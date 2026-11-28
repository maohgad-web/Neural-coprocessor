#pragma once
// [C1/C2, 2026-11-23] THE TWO PROBE ACCESSORS THE VECTOR SIEVE USES.
//
// WHY NOT INCLUDE probe.hpp. gpu1_context.cpp deliberately does not include it: probe.hpp carries
// the ReShade-side types and the census tables, and gpu1_context is the D3D12 side of the bridge.
// The sieve needs a description and a set of counters, so it gets those two in a light header.
//
// describe_mvec() returns the width/height/format the probe catalogued for a resource AT
// init_resource - the moment the resource was created and its lifetime was owned. Layer 1 asks "is
// this the render extent / the right format"; until C1 that question was answered with the LANE's
// own numbers, so it could never fail (audit V9). The only legal source of the real numbers is this
// snapshot: a GetDesc() on the game's render thread inside the copy path is what the 19:13 dumps
// could not exclude.
//
// mvec_stats() returns the catalogue's counters for one handle - layer 1's `in_census` and layer 2's
// ranking inputs. `rank` is the handle's position when the catalogue is ordered by its own rank
// counter; `rank_valid` is false when that counter is zero for every entry, which is what a blind
// bind path looks like (RTV BINDS SEEN IN TOTAL: 0). A blind rank says so instead of presenting
// insertion order as a measurement.
//
// BOTH ARE TRY-LOCK ONLY: the caller is the game's render thread. A busy catalogue answers false and
// the caller keeps the previous numbers - it never waits.

namespace mgpu
{
namespace probe
{
bool describe_mvec(unsigned long long handle, unsigned &w, unsigned &h, unsigned &fmt);

struct mvec_stats_t
{
    unsigned rank = 0u;
    bool rank_valid = false;
    unsigned long long barriers = 0ull;
    unsigned srvs = 0u;
};
bool mvec_stats(unsigned long long handle, mvec_stats_t &out);
}
}