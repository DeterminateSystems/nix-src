#pragma once

#include "nix/store/store-api.hh"

namespace nix {

/**
 * Export multiple paths in the format expected by `nix-store
 * --import`. The paths will be sorted topologically.
 */
void exportPaths(Store & store, const StorePathSet & paths, Sink & sink, unsigned int version);

/**
 * Import a sequence of NAR dumps created by `exportPaths()` into the
 * Nix store.
 *
 * Paths that are already valid are normally skipped. If `repair` is
 * set, then valid paths whose NAR hash differs from the one in the
 * nario are replaced, and signatures in the nario that are missing
 * from valid paths are added.
 */
StorePaths
importPaths(Store & store, Source & source, CheckSigsFlag checkSigs = CheckSigs, RepairFlag repair = NoRepair);

} // namespace nix
