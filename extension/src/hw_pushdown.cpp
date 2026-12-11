#include "hw_pushdown.hpp"

#include "column_reader.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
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

// The stored integer of a constant of `type`, the type in which the filter reads the column, or nullopt
// for another expression or type.
// `*cast_type` is the type that a cast pushed into the scan narrowed the column to
static std::optional<int64_t> StoredConstant(const Expression &constant, const LogicalType &type,
                                             optional_ptr<const LogicalType> cast_type) {
	if (constant.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return std::nullopt;
	}
	const auto &value = constant.Cast<BoundConstantExpression>().GetValue();
	if (value.type() != type) {
		return std::nullopt;
	}
	// A column narrowed to UTINYINT or USMALLINT holds only values of that type, and the decoder emits
	// them as 32 bit lanes for the FilterStage
	if (cast_type && type == *cast_type &&
	    (type.id() == LogicalTypeId::UTINYINT || type.id() == LogicalTypeId::USMALLINT)) {
		return StoredValue(value.DefaultCastAs(LogicalType::INTEGER));
	}
	return StoredValue(value);
}

// Whether the expression reads the column: the column itself, or its cast to `*cast_type`. The file
// statistics proved that every value fits that type, so the cast, also a TRY_CAST, yields the stored
// value.
static bool ReadsColumn(const Expression &expr, optional_ptr<const LogicalType> cast_type) {
	if (ExpressionFilter::IsSimpleFilterColumnRef(expr)) {
		return true;
	}
	return cast_type && BoundCastExpression::IsCast(expr) && expr.GetReturnType() == *cast_type &&
	       ExpressionFilter::IsSimpleFilterColumnRef(BoundCastExpression::Child(expr.Cast<BoundFunctionExpression>()));
}

// Whether the expression is `key IS NULL` with the column read through its cast.
static bool IsNullOfCastColumn(const Expression &expr, optional_ptr<const LogicalType> cast_type) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_OPERATOR ||
	    expr.GetExpressionType() != ExpressionType::OPERATOR_IS_NULL) {
		return false;
	}
	auto &children = expr.Cast<BoundOperatorExpression>().GetChildren();
	return children.size() == 1 && BoundCastExpression::IsCast(*children[0]) && ReadsColumn(*children[0], cast_type);
}

// The interval of a comparison of the column with a constant.
static std::optional<HwInterval> ConstantInterval(const Expression &expr, optional_ptr<const LogicalType> cast_type) {
	// A join reads a key through a cast as `key IS NULL OR key <comparison> constant`. The hardware
	// compares only chunks without NULL, in which that is the comparison. Any other OR
	// stays on the CPU.
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION &&
	    expr.GetExpressionType() == ExpressionType::CONJUNCTION_OR) {
		auto &children = expr.Cast<BoundConjunctionExpression>().GetChildren();
		if (children.size() != 2) {
			return std::nullopt;
		}
		for (idx_t c = 0; c < 2; c++) {
			if (IsNullOfCastColumn(*children[c], cast_type)) {
				return ConstantInterval(*children[1 - c], cast_type);
			}
		}
		return std::nullopt;
	}
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return std::nullopt;
	}
	auto &func = expr.Cast<BoundFunctionExpression>();
	// The dynamic, bloom and prefix range filters of the joins and of a top-N
	if (TableFilterFunctions::IsTableFilterFunction(func.Function())) {
		return std::nullopt;
	}

	if (BoundComparisonExpression::IsComparison(expr)) {
		// The constant is on either side, and the comparison is flipped for a constant on the left
		auto comparison = expr.GetExpressionType();
		reference<const Expression> column = BoundComparisonExpression::Left(func);
		reference<const Expression> constant = BoundComparisonExpression::Right(func);
		if (column.get().GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			std::swap(column, constant);
			comparison = FlipComparisonExpression(comparison);
		}
		if (!ReadsColumn(column, cast_type)) {
			return std::nullopt;
		}
		auto stored = StoredConstant(constant, column.get().GetReturnType(), cast_type);
		if (!stored) {
			return std::nullopt;
		}
		return ComparisonInterval(comparison, *stored);
	}

	if (expr.GetExpressionType() == ExpressionType::COMPARE_BETWEEN && BoundBetweenExpression::HasValidBindData(func)) {
		auto &input = BoundBetweenExpression::Input(func);
		if (!ReadsColumn(input, cast_type)) {
			return std::nullopt;
		}
		auto lower = StoredConstant(BoundBetweenExpression::LowerBound(func), input.GetReturnType(), cast_type);
		auto upper = StoredConstant(BoundBetweenExpression::UpperBound(func), input.GetReturnType(), cast_type);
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

// DuckDB's threshold of the min/max bounds of a hash join: 0.9, so it evaluates them only while they
// drop more than 10% of the rows.
static float MinMaxThreshold() {
	float threshold;
	idx_t n_vectors_to_check;
	GetThresholdAndVectorsToCheck(SelectivityOptionalFilterType::MIN_MAX, threshold, n_vectors_to_check);
	return threshold;
}

// What the hardware takes of a scan filter on a hardware column. Independent of the row group.
//
// Hardware, a comparison of the column with a constant:
//   - a filter of the query
//   - the one-key equality of a hash join
//   - the min/max bounds of a hash join, with `join_bounds` (optional: the hardware may drop the
//     rows outside or keep them)
//
// CPU:
//   - the Bloom and prefix range filters of the joins
//   - the dynamic (top-N) filters
//   - IN, OR, LIKE
//   - a type the hardware does not compare
static HwPushdownFilter ClassifyHwPushdownFilter(const OasisScanFilter &filter, const ProjectedColumn &col,
                                                 const LogicalType &scan_type, libstf::type_t transfer_type,
                                                 bool join_bounds) {
	HwPushdownFilter hw;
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
	optional_ptr<const LogicalType> cast_type;
	if (col.cast_type) {
		cast_type = &scan_type;
	}
	const auto &expr = *expr_filter.expr;
	auto join_bound = ExpressionFilter::GetOptionalFilterChild(expr);
	if (!join_bound) {
		hw.interval = ConstantInterval(expr, cast_type);
		return hw;
	}
	if (!join_bounds) {
		return hw;
	}
	hw.interval = ConstantInterval(*join_bound, cast_type);
	hw.optional = hw.interval.has_value();
	// DuckDB checks the rows of a selectivity-optional filter only while it drops more than 10% of
	// them (its threshold, 0.9 for the min/max bounds), and the rows of an optional filter never
	auto &wrapper = expr.Cast<BoundFunctionExpression>();
	if (wrapper.Function().GetName() == SelectivityOptionalFilterScalarFun::NAME) {
		hw.threshold = wrapper.BindInfo()->Cast<SelectivityOptionalFilterFunctionData>().selectivity_threshold;
	} else {
		hw.threshold = MinMaxThreshold();
	}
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

// Whether the lanes of the column hold its stored values with their sign. A cast of a BIGINT column
// to UINTEGER keeps its low 32 bits, so a value from 2^31 on is a negative lane.
static bool LanesHoldStoredValues(const OasisScanBindData &bind, const ProjectedColumn &col) {
	return !col.cast_type || bind.output_types[col.column_id].id() != LogicalTypeId::UINTEGER;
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
		if (!StoredInScanUnit(bind, col) || !LanesHoldStoredValues(bind, col)) {
			continue;
		}
		const auto &scan_type = bind.output_types[col.column_id];
		const auto transfer_type = col.cast_type.value_or(bind.metadata.groups[0].chunks[col.column_id].logical_type());
		auto &hw = pushdown_filters[f];
		hw = ClassifyHwPushdownFilter(scan_filters[f], col, scan_type, transfer_type, gstate.hw_pushdown_join_bounds);
		if (hw.interval) {
			DUCKDB_LOG_DEBUG(context, "Hardware pushdown on column '%s': %s%s[%lld, %lld]",
			                 bind.metadata.column_names[col.column_id].c_str(), hw.optional ? "join " : "",
			                 hw.interval->negate ? "not " : "", (long long)hw.interval->lo, (long long)hw.interval->hi);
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

	// Per hardware column:
	//   - the interval of the conjuncts the hardware takes
	//   - those conjuncts
	//   - whether one of them is required by DuckDB, i.e. not an optional join bound. Only a required
	//     conjunct saves filter time on the CPU
	std::vector<std::optional<HwInterval>> intervals(num_hw);
	std::vector<std::vector<size_t>> taken(num_hw);
	std::vector<bool> takes_required(num_hw, false);
	// The largest threshold (HwPushdownFilter::threshold) of the conjuncts taken
	std::vector<float> threshold(num_hw, 0);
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
			const auto &hw = gstate.pushdown_filters[f];
			const auto &candidate = *hw.interval;
			if (candidate.negate && candidates.size() > 1) {
				continue;
			}
			interval = interval ? Intersect(*interval, candidate) : candidate;
			taken[k].push_back(f);
			takes_required[k] = takes_required[k] || !hw.optional;
			threshold[k] = std::max(threshold[k], hw.threshold);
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

	// Per filter column: the share of the group's rows that the statistics expect to pass its interval
	// (EstimatedPassFraction).
	std::vector<double> pass(num_hw, 1);
	for (size_t k = 0; k < num_hw; k++) {
		if (intervals[k]) {
			const auto &col = gstate.projected_columns[pending.hw_slot[k]];
			pass[k] = EstimatedPassFraction(lstate, pending.group, col.column_id, *intervals[k]);
		}
	}

	// Whether column k makes the group worth the hardware: it has a required conjunct, or the statistics
	// expect its join bounds to drop more than 10% of the rows.
	auto pays_off = [&](size_t k) {
		return takes_required[k] || pass[k] <= threshold[k];
	};

	// The hardware compares every filter column that is not emitted and one emitted column at most: its
	// values leave compacted by the final selection only if it is the last filter column.
	std::vector<size_t> emitted;
	bool worth = false;
	for (size_t k = 0; k < num_hw; k++) {
		if (!intervals[k]) {
			continue;
		}
		if (hw_emit[pending.hw_slot[k]]) {
			emitted.push_back(k);
		} else {
			worth = worth || pays_off(k);
		}
	}
	// The emitted filter column that is compared:
	//   - the one the statistics expect to pass the fewest rows
	//   - on a tie one with a required conjunct, else the first
	//   - never one that would leave the group not worth the hardware
	// The other emitted filter columns keep their conjuncts on the CPU, which then filters the compacted
	// vectors.
	std::optional<size_t> compare_emitted;
	for (size_t k : emitted) {
		if (!worth && !pays_off(k)) {
			continue;
		}
		if (!compare_emitted || pass[k] < pass[*compare_emitted] ||
		    (pass[k] == pass[*compare_emitted] && takes_required[k] && !takes_required[*compare_emitted])) {
			compare_emitted = k;
		}
	}
	if (!worth && !compare_emitted) {
		DUCKDB_LOG_DEBUG(context,
		                 "Row group %llu on the CPU filter: the join bounds keep an estimated %.3f of the rows",
		                 (unsigned long long)pending.group, *std::min_element(pass.begin(), pass.end()));
		return false;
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
