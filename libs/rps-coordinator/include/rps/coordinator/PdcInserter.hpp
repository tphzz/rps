#pragma once

#include <rps/coordinator/Graph.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace rps::coordinator {

/// Summary returned by PdcInserter::insert().
struct PdcResult {
    uint32_t                 insertedCount = 0;     ///< Number of DelayNodes inserted
    uint32_t                 maxOutputLatency = 0;  ///< Longest cumulative path latency after PDC
    std::vector<std::string> insertedNodeIds;       ///< IDs of inserted DelayNodes
};

/// Plugin Delay Compensation (PDC) graph transformation pass (Phase 9).
///
/// Traverses a validated DAG in deterministic topological order. Whenever a node
/// with multiple incoming edges (e.g. a MixerNode) receives signals with different
/// cumulative latencies, PdcInserter splices a zero-allocation DelayNode onto each
/// shorter branch so all parallel paths arrive phase-aligned.
class PdcInserter {
public:
    /// Insert compensating DelayNodes into @p graph in place.
    /// Does nothing and returns zero count if the graph has a cycle or all
    /// converging paths already match.
    static PdcResult insert(Graph& graph);
};

} // namespace rps::coordinator
