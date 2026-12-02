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
/// Traverses a validated DAG in deterministic topological order:
/// 1. Whenever a node with multiple incoming edges (e.g. MixerNode) receives signals
///    with different cumulative latencies, splices a zero-allocation DelayNode onto
///    each shorter branch so all parallel paths arrive phase-aligned.
/// 2. When @p alignOutputs is true and the graph has multiple OutputNodes, splices
///    compensating DelayNodes onto shorter OutputNodes so all outputs stay phase-aligned.
class PdcInserter {
public:
    /// Insert compensating DelayNodes into @p graph in place.
    /// Does nothing and returns zero count if the graph has a cycle or all
    /// converging paths (and outputs, if @p alignOutputs) already match.
    static PdcResult insert(Graph& graph, bool alignOutputs = true);

    /// Remove any previously inserted "__pdc_*" DelayNodes and reconnect their
    /// upstream sources directly to their downstream destinations.
    /// Returns the number of PDC nodes removed.
    static uint32_t stripPdcNodes(Graph& graph);
};

} // namespace rps::coordinator
