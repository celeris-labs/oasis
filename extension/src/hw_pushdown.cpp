#include "hw_pushdown.hpp"

#include "column_reader.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "filter_pushdown.hpp"
#include "parquet_reader.hpp"

#include <algorithm>
#include <sstream>

namespace duckdb {

static constexpr int64_t INT64_LO = std::numeric_limits<int64_t>::min();
static constexpr int64_t INT64_HI = std::numeric_limits<int64_t>::max();

// No value passes lo <= x <= hi
static constexpr HwInterval EMPTY_INTERVAL {1, 0, false};

// The stored integer of a constant of the column's type, which is what the decoder emits and the
// hardware compares. Only the types whose stored value orders like the DuckDB value.
static std::optional<int64_t> StoredValue(const Value &value) {
	if (value.IsNull()) {
		return std::nullopt;
	}
	const auto &type = value.type();
	switch (type.id()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_NS:
		break;
	case LogicalTypeId::DECIMAL:
		if (type.InternalType() != PhysicalType::INT32 && type.InternalType() != PhysicalType::INT64) {
			return std::nullopt;
		}
		break;
	default:
		return std::nullopt;
	}
	return Hugeint::Cast<int64_t>(IntegralValue::Get(value));
}

// The interval of `column <comparison> constant`.
static std::optional<HwInterval> ComparisonInterval(ExpressionType comparison, int64_t constant) {
	switch (comparison) {
	case ExpressionType::COMPARE_EQUAL:
		return HwInterval {constant, constant, false};
	case ExpressionType::COMPARE_NOTEQUAL:
		return HwInterval {constant, constant, true};
	case ExpressionType::COMPARE_LESSTHAN:
		return constant == INT64_LO ? EMPTY_INTERVAL : HwInterval {INT64_LO, constant - 1, false};
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return HwInterval {INT64_LO, constant, false};
	case ExpressionType::COMPARE_GREATERTHAN:
		return constant == INT64_HI ? EMPTY_INTERVAL : HwInterval {constant + 1, INT64_HI, false};
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return HwInterval {constant, INT64_HI, false};
	default:
		return std::nullopt;
	}
}

// The intersection of two intervals without negate.
static HwInterval Intersect(const HwInterval &a, const HwInterval &b) {
	D_ASSERT(!a.negate && !b.negate);
	HwInterval result {std::max(a.lo, b.lo), std::min(a.hi, b.hi), false};
	return result.lo <= result.hi ? result : EMPTY_INTERVAL;
}

// The stored integer of a constant of the scan type, or nullopt for another expression or type.
static std::optional<int64_t> StoredConstant(const Expression &constant, const LogicalType &scan_type) {
	if (constant.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return std::nullopt;
	}
	const auto &value = constant.Cast<BoundConstantExpression>().GetValue();
	if (value.type() != scan_type) {
		return std::nullopt;
	}
	return StoredValue(value);
}

// The interval of a comparison of the column with a constant (also BETWEEN), or nullopt for any other
// expression.
static std::optional<HwInterval> ConstantInterval(const Expression &expr, const LogicalType &scan_type) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return std::nullopt;
	}
	auto &func = expr.Cast<BoundFunctionExpression>();
	// The optional, dynamic, bloom and prefix range filters of the joins and of a top-N
	if (TableFilterFunctions::IsTableFilterFunction(func.Function())) {
		return std::nullopt;
	}

	if (BoundComparisonExpression::IsComparison(expr)) {
		ExpressionType comparison;
		auto constant = ExpressionFilter::TryGetColumnConstantComparison(func, comparison);
		if (!constant) {
			return std::nullopt;
		}
		// The other side is the column, and the comparison is flipped for a constant on the left
		auto stored = StoredConstant(*constant, scan_type);
		if (!stored) {
			return std::nullopt;
		}
		return ComparisonInterval(comparison, *stored);
	}

	if (expr.GetExpressionType() == ExpressionType::COMPARE_BETWEEN && BoundBetweenExpression::HasValidBindData(func)) {
		if (!ExpressionFilter::IsSimpleFilterColumnRef(BoundBetweenExpression::Input(func))) {
			return std::nullopt;
		}
		auto lower = StoredConstant(BoundBetweenExpression::LowerBound(func), scan_type);
		auto upper = StoredConstant(BoundBetweenExpression::UpperBound(func), scan_type);
		if (!lower || !upper) {
			return std::nullopt;
		}
		auto lower_interval = ComparisonInterval(BoundBetweenExpression::LowerComparisonType(func), *lower);
		auto upper_interval = ComparisonInterval(BoundBetweenExpression::UpperComparisonType(func), *upper);
		if (!lower_interval || !upper_interval) {
			return std::nullopt;
		}
		return Intersect(*lower_interval, *upper_interval);
	}

	return std::nullopt;
}

// What the hardware takes of a scan filter on a hardware column: a comparison of the column with a
// constant, be it a filter of the query or the one-key equality of a hash join. Everything else stays
// on the CPU: the optional filters of the joins (min/max bounds, Bloom and prefix range filters), the
// dynamic (top-N) filters, IN, OR, LIKE, a type the hardware does not compare and a column a pushed
// cast narrowed. Independent of the row group.
static HwPushdownFilter ClassifyHwPushdownFilter(const OasisScanFilter &filter, const ProjectedColumn &col,
                                                 const LogicalType &scan_type, libstf::type_t transfer_type) {
	HwPushdownFilter hw;
	// A column a cast narrowed, or a filter rebound to the narrow type, keeps its filters on the CPU
	if (col.cast_type || filter.row_filter || !filter.prune_on_stats) {
		return hw;
	}
	if (!oasis::FilterSpec::can_compare(transfer_type)) {
		return hw;
	}
	if (filter.filter.filter_type != TableFilterType::EXPRESSION_FILTER) {
		return hw;
	}
	auto &expr_filter = filter.filter.Cast<ExpressionFilter>();
	if (!expr_filter.column_indexes.empty() || !expr_filter.expr) {
		return hw; // Multi-column filter
	}
	hw.interval = ConstantInterval(*expr_filter.expr, scan_type);
	return hw;
}

// Whether the stored values of the column are the values of its DuckDB type. A TIMESTAMP or TIME
// column stored in milliseconds has the DuckDB type of the microseconds, so a constant of the query
// is in another unit than the values the hardware compares.
static bool StoredInScanUnit(const OasisScanBindData &bind, const ProjectedColumn &col) {
	const auto &root = bind.metadata_reader->root_schema;
	return root && col.column_id < root->children.size() &&
	       root->children[col.column_id].type_info != ParquetExtraTypeInfo::UNIT_MS;
}

std::vector<HwPushdownFilter> ClassifyHwPushdownFilters(ClientContext &context, const OasisScanGlobalState &gstate,
                                                        const OasisScanBindData &bind) {
	std::vector<OasisScanFilter> scan_filters;
	BuildScanFilters(context, *gstate.filters, gstate, bind, scan_filters);
	std::vector<HwPushdownFilter> pushdown_filters(scan_filters.size());
	if (bind.metadata.groups.empty()) {
		return pushdown_filters;
	}
	for (size_t f = 0; f < scan_filters.size(); f++) {
		const auto &col = gstate.projected_columns[scan_filters[f].filter_idx];
		if (!StoredInScanUnit(bind, col)) {
			continue;
		}
		const auto &scan_type = bind.output_types[col.column_id];
		auto &hw = pushdown_filters[f];
		hw = ClassifyHwPushdownFilter(scan_filters[f], col, scan_type,
		                              bind.metadata.groups[0].chunks[col.column_id].logical_type());
		if (hw.interval) {
			DUCKDB_LOG_DEBUG(context, "Hardware pushdown on column '%s': %s[%lld, %lld]",
			                 bind.metadata.column_names[col.column_id].c_str(), hw.interval->negate ? "not " : "",
			                 (long long)hw.interval->lo, (long long)hw.interval->hi);
		}
	}
	return pushdown_filters;
}

// The statistics of the column chunk in the group, or null without statistics.
static unique_ptr<BaseStatistics> ChunkStats(OasisScanLocalState &lstate, size_t group, size_t column_id) {
	const auto &pq_columns = lstate.parquet_reader->GetFileMetadata()->row_groups[group].columns;
	return lstate.scan_state->GetColumnReader(column_id).Stats(group, pq_columns);
}

// Whether the column chunk can hold no NULL: the column is REQUIRED or its statistics say so. The
// FilterStage compares the stored values without definition levels, so a NULL would compare as its
// stored value.
static bool ChunkHasNoNulls(OasisScanLocalState &lstate, size_t group, const parcore::metadata::ColumnChunk &cc,
                            size_t column_id) {
	if (cc.is_required) {
		return true;
	}
	auto stats = ChunkStats(lstate, group, column_id);
	return stats && !stats->CanHaveNull();
}

// The share of the chunk's rows that pass the interval if the values spread evenly over the
// [min, max] of the chunk statistics; 1 without statistics.
static double EstimatedPassFraction(OasisScanLocalState &lstate, size_t group, size_t column_id,
                                    const HwInterval &interval) {
	auto stats = ChunkStats(lstate, group, column_id);
	if (!stats || !NumericStats::HasMinMax(*stats)) {
		return 1;
	}
	auto min = StoredValue(NumericStats::Min(*stats));
	auto max = StoredValue(NumericStats::Max(*stats));
	if (!min || !max || *min > *max) {
		return 1;
	}
	const auto overlap = Intersect(HwInterval {interval.lo, interval.hi, false}, HwInterval {*min, *max, false});
	const long double inside = overlap.lo <= overlap.hi
	                               ? ((long double)overlap.hi - overlap.lo + 1) / ((long double)*max - *min + 1)
	                               : 0;
	return double(interval.negate ? 1 - inside : inside);
}

// The FilterSpec as text, for the debug log (formatted only when the log is on).
static std::string SpecText(const oasis::FilterSpec &spec) {
	std::ostringstream text;
	text << spec;
	return text.str();
}


bool PlanHwPushdown(ClientContext &context, const OasisScanGlobalState &gstate, OasisScanLocalState &lstate,
                    const OasisScanBindData &bind, OasisScanLocalState::PendingGroup &pending) {
	if (!gstate.hw_pushdown || pending.hw_slot.empty() || pending.num_rows > gstate.ctx->filter_sel_rows()) {
		return false;
	}
	const size_t num_hw = pending.hw_slot.size();
	const size_t num_cols = gstate.projected_columns.size();

	// Per hardware column: the interval of the conjuncts the hardware takes and those conjuncts.
	std::vector<std::optional<HwInterval>> intervals(num_hw);
	std::vector<std::vector<size_t>> taken(num_hw);
	for (size_t k = 0; k < num_hw; k++) {
		const size_t i = pending.hw_slot[k];
		const auto &col = gstate.projected_columns[i];
		const auto &cc = *pending.hw_chunks[k];

		std::vector<size_t> candidates;
		for (size_t f = 0; f < lstate.scan_filters.size(); f++) {
			if (lstate.scan_filters[f].filter_idx == i && gstate.pushdown_filters[f].interval &&
			    pending.needs_row_filter[f]) {
				candidates.push_back(f);
			}
		}
		if (candidates.empty() || !ChunkHasNoNulls(lstate, pending.group, cc, col.column_id)) {
			continue;
		}
		// One negated interval goes as it is; next to other conjuncts it stays on the CPU, since the
		// hardware takes one interval per column.
		auto &interval = intervals[k];
		for (size_t f : candidates) {
			const auto &candidate = *gstate.pushdown_filters[f].interval;
			if (candidate.negate && candidates.size() > 1) {
				continue;
			}
			interval = interval ? Intersect(*interval, candidate) : candidate;
			taken[k].push_back(f);
		}
	}
	if (std::none_of(intervals.begin(), intervals.end(),
	                 [](const std::optional<HwInterval> &interval) { return interval.has_value(); })) {
		return false;
	}

	// A column is emitted when the plan consumes it or a conjunct on it stays on the CPU.
	auto has_cpu_conjunct = [&](size_t k) {
		const size_t i = pending.hw_slot[k];
		for (size_t f = 0; f < lstate.scan_filters.size(); f++) {
			if (lstate.scan_filters[f].filter_idx == i && pending.needs_row_filter[f] &&
			    std::find(taken[k].begin(), taken[k].end(), f) == taken[k].end()) {
				return true;
			}
		}
		return false;
	};
	std::vector<bool> hw_emit(num_cols, false);
	for (size_t k = 0; k < num_hw; k++) {
		const size_t i = pending.hw_slot[k];
		hw_emit[i] = gstate.column_emitted[i] || has_cpu_conjunct(k);
	}

	// The hardware compares every filter column that is not emitted and one emitted column at most: its
	// values leave compacted by the final selection only if it is the last filter column. Of the emitted
	// filter columns the one the chunk statistics expect to pass the fewest rows is compared, on a tie
	// the first. The others keep their conjuncts on the CPU, which then filters the compacted vectors.
	std::vector<size_t> emitted;
	for (size_t k = 0; k < num_hw; k++) {
		if (intervals[k] && hw_emit[pending.hw_slot[k]]) {
			emitted.push_back(k);
		}
	}
	std::optional<size_t> compare_emitted;
	if (emitted.size() == 1) {
		compare_emitted = emitted.front();
	} else if (!emitted.empty()) {
		std::vector<double> pass(num_hw, 1);
		for (size_t k : emitted) {
			const auto &col = gstate.projected_columns[pending.hw_slot[k]];
			pass[k] = EstimatedPassFraction(lstate, pending.group, col.column_id, *intervals[k]);
		}
		compare_emitted =
		    *std::min_element(emitted.begin(), emitted.end(), [&](size_t a, size_t b) { return pass[a] < pass[b]; });
	}
	for (size_t k : emitted) {
		if (compare_emitted != k) {
			intervals[k].reset();
			taken[k].clear();
		}
	}

	// Without any emitted column the last filter column emits to carry the row count
	if (std::none_of(hw_emit.begin(), hw_emit.end(), [](bool emit) { return emit; })) {
		for (size_t k = 0; k < num_hw; k++) {
			if (intervals[k]) {
				compare_emitted = k;
			}
		}
		hw_emit[pending.hw_slot[*compare_emitted]] = true;
	}

	// Order: the filter columns that are not emitted, then the emitted filter column, then the rest
	std::vector<size_t> order;
	order.reserve(num_hw);
	for (size_t k = 0; k < num_hw; k++) {
		if (intervals[k] && !hw_emit[pending.hw_slot[k]]) {
			order.push_back(k);
		}
	}
	if (compare_emitted) {
		order.push_back(*compare_emitted);
	}
	for (size_t k = 0; k < num_hw; k++) {
		if (!intervals[k]) {
			order.push_back(k);
		}
	}
	D_ASSERT(order.size() == num_hw);

	// Commit: the specs in dispatch order, the conjuncts the hardware takes
	std::vector<oasis::FilterSpec> specs(num_hw);
	for (size_t k : order) {
		const auto &col = gstate.projected_columns[pending.hw_slot[k]];
		auto &spec = specs[k];
		if (intervals[k]) {
			spec.compare = true;
			spec.negate = intervals[k]->negate;
			spec.lo = intervals[k]->lo;
			spec.hi = intervals[k]->hi;
			spec.store_sel = true;
		}
		spec.load_sel = k != order.front();
		spec.emit = hw_emit[pending.hw_slot[k]];
		for (size_t f : taken[k]) {
			pending.needs_row_filter[f] = false;
		}
		DUCKDB_LOG_DEBUG(context, "Row group %llu: column '%s' %s", (unsigned long long)pending.group,
		                 bind.metadata.column_names[col.column_id].c_str(), SpecText(spec).c_str());
	}

	pending.pushed_down = true;
	pending.specs = std::move(specs);
	pending.order = std::move(order);
	pending.hw_emit = std::move(hw_emit);
	return true;
}

} // namespace duckdb
