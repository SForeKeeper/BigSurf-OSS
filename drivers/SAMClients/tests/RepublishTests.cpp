#include "../SAMTelemetryRepublish.hpp"
#include <assert.h>
#include <stdio.h>
using BigSurfSAM::ReadyRepublish;
// The hub sends Quiesce then Ready around a SAM reset (SurfaceSerialHubDriver
// kBigSurfSAMMessageQuiesce/Ready); the workloop action runs once per
// invalidation with the transport available.
int main() {
    // A Ready during start, before the first registerService: that
    // registration is the publication, nothing extra.
    ReadyRepublish early;
    early.ready();
    assert(!early.take());
    early.noteRegistered();
    assert(!early.take());

    // A reset after start: exactly one republication.
    ReadyRepublish r;
    r.noteRegistered();
    assert(!r.take());
    r.ready();
    assert(r.take());
    assert(!r.take());

    // Two resets before the workloop runs collapse into one.
    r.ready(); r.ready();
    assert(r.take() && !r.take());

    // Ready then Quiesce before the workloop runs: the unavailable branch does
    // not take, so the mark survives to the next Ready's action.
    r.ready();
    r.ready();
    assert(r.take());
    puts("PASS: one republication per SAM reset after registration, none before it, coalesced Readies");
}
