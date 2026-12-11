#pragma once

#include "oasis_scan.hpp"

namespace duckdb {

// What the hardware takes of each filter of BuildScanFilters on gstate.filters, in its order: the
// comparisons of a column with a constant, from:
//   - a filter of the query
//   - the one-key equality of a hash join
//   - the min/max bounds of a hash join (oasis_hw_pushdown_join_bounds)
std::vector<HwPushdownFilter> ClassifyHwPushdownFilters(ClientContext &context, const OasisScanGlobalState &gstate,
                                                        const OasisScanBindData &bind);

// Decides whether `pending`'s row group is filtered in hardware and plans it:
//   - the FilterSpec of every hardware column chunk
//   - the order the chunks go to the decoder in
//   - which columns the hardware emits
//   - which conjuncts it takes
//
// Of the emitted filter columns the hardware compares the one the chunk statistics expect to pass the
// fewest rows. The others keep their conjuncts on the CPU.
//
// Returns false, leaving pending as it is, when the group takes the CPU path:
//   - no conjunct the hardware can take
//   - only join bounds that the statistics expect to drop no more than 10% of the rows
//   - more rows than the selection bitmap holds
bool PlanHwPushdown(ClientContext &context, const OasisScanGlobalState &gstate, OasisScanLocalState &lstate,
                    const OasisScanBindData &bind, OasisScanLocalState::PendingGroup &pending);

} // namespace duckdb
