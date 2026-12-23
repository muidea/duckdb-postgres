#include "postgres_filter_pushdown.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/planner/filter/in_filter.hpp"
#include "duckdb/planner/filter/optional_filter.hpp"
#include "duckdb/planner/filter/struct_filter.hpp"
#include "duckdb/common/enum_util.hpp"
#include "postgres_temporal_text.hpp"

namespace duckdb {

string PostgresFilterPushdown::CreateExpression(string &column_name, vector<unique_ptr<TableFilter>> &filters,
                                                string op, column_t column_id) {
	vector<string> filter_entries;
	for (auto &filter : filters) {
		auto filter_str = TransformFilter(column_name, *filter, column_id);
		if (filter_str.empty()) {
			if (op == "OR") {
				// Dropping one branch of an OR would falsely discard rows matching the omitted branch.
				return string();
			}
			continue;
		}
		filter_entries.push_back(std::move(filter_str));
	}
	if (filter_entries.empty()) {
		return string();
	}
	return "(" + StringUtil::Join(filter_entries, " " + op + " ") + ")";
}

string PostgresFilterPushdown::TransformComparison(ExpressionType type) {
	switch (type) {
	case ExpressionType::COMPARE_EQUAL:
		return "=";
	case ExpressionType::COMPARE_NOTEQUAL:
		return "<>";
	case ExpressionType::COMPARE_LESSTHAN:
		return "<";
	case ExpressionType::COMPARE_GREATERTHAN:
		return ">";
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return "<=";
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return ">=";
	default:
		throw NotImplementedException("Unsupported expression type");
	}
}

string TransformBlob(const string &val) {
	char const HEX_DIGITS[] = "0123456789ABCDEF";

	string result = "'\\x";
	for (idx_t i = 0; i < val.size(); i++) {
		uint8_t byte_val = static_cast<uint8_t>(val[i]);
		result += HEX_DIGITS[(byte_val >> 4) & 0xf];
		result += HEX_DIGITS[byte_val & 0xf];
	}
	result += "'::BYTEA";
	return result;
}

string TransformLiteral(const Value &val) {
	switch (val.type().id()) {
	case LogicalTypeId::BLOB:
		return TransformBlob(StringValue::Get(val));
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
		return KeywordHelper::WriteQuoted(NormalizeDuckDBBCToPostgres(val.ToString()));
	default:
		return KeywordHelper::WriteQuoted(val.ToString());
	}
}

string PostgresFilterPushdown::TransformCTIDLiteral(const Value &constant) {
	throw InternalException("FIXME: transform ctid literal");
}

string PostgresFilterPushdown::TransformConstantFilter(string &column_name, ConstantFilter &constant_filter,
                                                       column_t column_id) {
	string constant_string;
	if (IsVirtualColumn(column_id)) {
		return "FALSE";
	} else {
		constant_string = TransformLiteral(constant_filter.constant);
	}
	auto operator_string = TransformComparison(constant_filter.comparison_type);
	string comparison = StringUtil::Format("%s %s %s", column_name, operator_string, constant_string);
	if (constant_filter.constant.type().id() == LogicalTypeId::VARCHAR) {
		comparison += " COLLATE \"C\"";
	}
	return comparison;
}

string PostgresFilterPushdown::TransformFilter(string &column_name, TableFilter &filter, column_t column_id) {
	switch (filter.filter_type) {
	case TableFilterType::IS_NULL:
		return column_name + " IS NULL";
	case TableFilterType::IS_NOT_NULL:
		return column_name + " IS NOT NULL";
	case TableFilterType::CONJUNCTION_AND: {
		auto &conjunction_filter = filter.Cast<ConjunctionAndFilter>();
		return CreateExpression(column_name, conjunction_filter.child_filters, "AND", column_id);
	}
	case TableFilterType::CONJUNCTION_OR: {
		auto &conjunction_filter = filter.Cast<ConjunctionOrFilter>();
		return CreateExpression(column_name, conjunction_filter.child_filters, "OR", column_id);
	}
	case TableFilterType::CONSTANT_COMPARISON: {
		auto &constant_filter = filter.Cast<ConstantFilter>();
		return TransformConstantFilter(column_name, constant_filter, column_id);
	}
	case TableFilterType::STRUCT_EXTRACT: {
		auto &struct_filter = filter.Cast<StructFilter>();
		auto child_name = KeywordHelper::WriteQuoted(struct_filter.child_name, '\"');
		auto new_name = "(" + column_name + ")." + child_name;
		return TransformFilter(new_name, *struct_filter.child_filter, column_id);
	}
	case TableFilterType::OPTIONAL_FILTER: {
		auto &optional_filter = filter.Cast<OptionalFilter>();
		if (!optional_filter.child_filter) {
			return string();
		}
		return TransformFilter(column_name, *optional_filter.child_filter, column_id);
	}
	case TableFilterType::IN_FILTER: {
		auto &in_filter = filter.Cast<InFilter>();
		string in_list;
		for (auto &val : in_filter.values) {
			if (!in_list.empty()) {
				in_list += ", ";
			}
			in_list += TransformLiteral(val);
		}
		return column_name + " IN (" + in_list + ")";
	}
	case TableFilterType::DYNAMIC_FILTER:
		return string();
	default:
		throw InternalException("Unsupported table filter type");
	}
}

string PostgresFilterPushdown::TransformFilters(const vector<column_t> &column_ids,
                                                optional_ptr<TableFilterSet> filters, const vector<string> &names,
                                                const vector<string> &casts) {
	if (!filters || filters->filters.empty()) {
		// no filters
		return string();
	}
	string result;
	for (auto &entry : filters->filters) {
		string column_name;
		auto column_id = column_ids[entry.first];
		if (IsVirtualColumn(column_id)) {
			column_name = "ctid";
		} else {
			column_name = KeywordHelper::WriteQuoted(names[column_id], '"');
			column_name += casts[column_id];
		}
		auto &filter = *entry.second;
		auto filter_text = TransformFilter(column_name, filter, column_id);

		if (filter_text.empty()) {
			continue;
		}
		if (!result.empty()) {
			result += " AND ";
		}
		result += filter_text;
	}
	return result;
}

bool PostgresFilterPushdown::CanPushFilter(const TableFilter &filter, column_t column_id) {
	switch (filter.filter_type) {
	case TableFilterType::IS_NULL:
	case TableFilterType::IS_NOT_NULL:
		return true;
	case TableFilterType::CONSTANT_COMPARISON: {
		auto &constant_filter = filter.Cast<ConstantFilter>();
		switch (constant_filter.comparison_type) {
		case ExpressionType::COMPARE_EQUAL:
		case ExpressionType::COMPARE_NOTEQUAL:
		case ExpressionType::COMPARE_LESSTHAN:
		case ExpressionType::COMPARE_GREATERTHAN:
		case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
			return true;
		default:
			return false;
		}
	}
	case TableFilterType::IN_FILTER: {
		auto &in_filter = filter.Cast<InFilter>();
		return !in_filter.values.empty();
	}
	case TableFilterType::CONJUNCTION_AND: {
		auto &conjunction_filter = filter.Cast<ConjunctionAndFilter>();
		if (conjunction_filter.child_filters.empty()) {
			return false;
		}
		for (auto &child : conjunction_filter.child_filters) {
			if (!child || !CanPushFilter(*child, column_id)) {
				return false;
			}
		}
		return true;
	}
	case TableFilterType::CONJUNCTION_OR: {
		auto &conjunction_filter = filter.Cast<ConjunctionOrFilter>();
		if (conjunction_filter.child_filters.empty()) {
			return false;
		}
		for (auto &child : conjunction_filter.child_filters) {
			if (!child || !CanPushFilter(*child, column_id)) {
				return false;
			}
		}
		return true;
	}
	case TableFilterType::OPTIONAL_FILTER: {
		auto &optional_filter = filter.Cast<OptionalFilter>();
		return optional_filter.child_filter != nullptr && CanPushFilter(*optional_filter.child_filter, column_id);
	}
	case TableFilterType::STRUCT_EXTRACT: {
		auto &struct_filter = filter.Cast<StructFilter>();
		return struct_filter.child_filter != nullptr && CanPushFilter(*struct_filter.child_filter, column_id);
	}
	case TableFilterType::DYNAMIC_FILTER:
	default:
		return false;
	}
}

bool PostgresFilterPushdown::CanPushAllFilters(const vector<column_t> &column_ids, optional_ptr<TableFilterSet> filters,
                                               const vector<string> &names, const vector<string> &casts) {
	if (!filters || filters->filters.empty()) {
		return true;
	}
	for (auto &entry : filters->filters) {
		if (entry.first >= column_ids.size()) {
			return false;
		}
		auto column_id = column_ids[entry.first];
		if (!IsVirtualColumn(column_id) && column_id >= names.size()) {
			return false;
		}
		if (!entry.second || !CanPushFilter(*entry.second, column_id)) {
			return false;
		}
	}
	return true;
}

} // namespace duckdb
