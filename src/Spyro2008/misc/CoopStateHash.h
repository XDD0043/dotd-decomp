// CoopStateHash.h - read-only deterministic simulation state checksum for 2P P2P sync checkups.
#pragma once

#include "platform/net/coop_session.h"

namespace dotd::coop {

// Computes split FNV-1a hashes (RNG, Heroes, World) for the 30-frame P2P desync detector.
bool ComputeSyncState(dotd::platform::coop::SyncState* out);

}  // namespace dotd::coop
