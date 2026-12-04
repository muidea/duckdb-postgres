#pragma once
#include <cerrno>
#include <cstdlib>
#include "duckdb.hpp"
#include "duckdb/parser/keyword_helper.hpp"

// Typed v2/v3 execution contracts. No input contains native SQL. The source DDL
// is generated independently in each scanner after validating every represented
// field. This initial native surface intentionally excludes conditional DDL,
// ONLY/inheritance, implicit column attributes and non-equivalent conversions.
namespace duckdb {
struct DDLColumnSpec {
  string name, type, native, default_kind, default_value;
  int32_t length = 0, precision = 0, scale = 0;
  bool not_null = false, primary_key = false, unique = false, identity = false;
};

struct DDLCheckNode {
  string kind, column_name, op, value_kind;
  vector<string> values;
  vector<int32_t> children;
};

struct GuardedDDLIntent {
  int32_t contract_version = 2;
  bool conditional = false;
  bool has_foreign_key = false;
  string product = "postgres";
  string database, schema, operation, action, name, index, owner, new_name,
      column_name, query_sql, sql;
  vector<string> columns, constraints, keys;
  vector<DDLColumnSpec> column_specs;
  string default_kind, default_value, constraint_name, constraint_kind,
      check_column, check_operator, check_value, reference_schema,
      reference_table, identity_mode, fk_on_delete, fk_on_update;
  vector<string> constraint_keys, reference_keys, primary_key_keys, key_orders;
  vector<vector<string>> unique_key_sets;
  vector<DDLCheckNode> check_nodes;
  static GuardedDDLIntent BindV4(const vector<Value> &input, bool mysql,
                                 bool conditional = false,
                                 const string &product = "postgres");
  static bool SimpleIntLiteral(const string &s) {
    if (s.empty() || s.size() > 38)
      return false;
    idx_t i = s[0] == '-' ? 1 : 0;
    if (i == s.size())
      return false;
    for (; i < s.size(); i++) {
      if (s[i] < '0' || s[i] > '9')
        return false;
    }
    return true;
  }
  static bool StrictInt64Literal(const string &s) {
    if (s.empty() || s.size() > 20 || s.find('\0') != string::npos)
      return false;
    errno = 0;
    char *end = nullptr;
    auto n = std::strtoll(s.c_str(), &end, 10);
    return errno != ERANGE && end == s.c_str() + s.size() &&
           std::to_string(n) == s;
  }
  static bool SimpleDecimalLiteral(const string &s) {
    if (s.empty() || s.size() > 67 || s.find('\0') != string::npos)
      return false;
    idx_t i = 0;
    if (s[0] == '-') {
      i = 1;
      if (i >= s.size())
        return false;
    }
    idx_t dot = s.find('.', i);
    if (dot == string::npos || dot == i || dot + 1 >= s.size() ||
        s.find('.', dot + 1) != string::npos)
      return false;
    idx_t int_len = dot - i;
    idx_t frac_len = s.size() - dot - 1;
    if (int_len + frac_len > 65 || (int_len > 1 && s[i] == '0'))
      return false;
    for (idx_t k = i; k < dot; k++) {
      if (s[k] < '0' || s[k] > '9')
        return false;
    }
    for (idx_t k = dot + 1; k < s.size(); k++) {
      if (s[k] < '0' || s[k] > '9')
        return false;
    }
    return true;
  }
  static string DefaultLiteralSQL(const string &kind, const string &value,
                                  bool mysql) {
    if (kind == "null" && value.empty())
      return "NULL";
    if (kind == "integer" && SimpleIntLiteral(value))
      return value;
    if (kind == "decimal" && SimpleDecimalLiteral(value))
      return value;
    if (kind == "boolean" && (value == "true" || value == "false"))
      return mysql ? (value == "true" ? "1" : "0")
                   : (value == "true" ? "TRUE" : "FALSE");
    if (kind == "string" && value.size() <= 4096 &&
        value.find('\0') == string::npos)
      return "'" + StringUtil::Replace(value, "'", "''") + "'";
    throw BinderException("DDL default literal is invalid");
  }
  static string ColumnTypeV5(const string &type, int32_t length,
                             int32_t precision, int32_t scale, bool mysql,
                             const string &product = "postgres") {
    if (type == "numeric") {
      if (length || precision < 1 || precision > (mysql ? 65 : 38) ||
          scale < 0 || scale > precision || (mysql && scale > 30))
        throw BinderException("DDL numeric precision/scale is unsupported");
      return "DECIMAL(" + std::to_string(precision) + "," +
             std::to_string(scale) + ")";
    }
    if (type == "timestamp" || type == "time" || type == "timestamptz") {
      if (length || precision < 0 || precision > 6 || scale ||
          (mysql && type != "timestamp"))
        throw BinderException("DDL temporal precision is unsupported");
      if (!mysql && type == "timestamptz")
        return "TIMESTAMP(" + std::to_string(precision) + ") WITH TIME ZONE";
      return string(mysql            ? "DATETIME("
                    : type == "time" ? "TIME("
                                     : "TIMESTAMP(") +
             std::to_string(precision) + ")" +
             (mysql ? "" : " WITHOUT TIME ZONE");
    }
    if (precision || scale)
      throw BinderException("DDL unexpected type modifiers");
    if (type == "varchar" && length >= 1 &&
        length <= (mysql ? 16383 : 10485760))
      return "VARCHAR(" + std::to_string(length) + ")";
    if (!mysql && type == "char" && length >= 1 && length <= 10485760)
      return "CHAR(" + std::to_string(length) + ")";
    if (length)
      throw BinderException("DDL unexpected length");
    if (type == "date") {
      // KingbaseES oracle mode resolves unqualified DATE to sys.date (OID 8020).
      // Always target PG-standard pg_catalog.date (OID 1082).
      return (!mysql && product == "kingbasees") ? "pg_catalog.date" : "date";
    }
    if (type == "smallint" || type == "integer" || type == "bigint" ||
        type == "text")
      return type;
    if (type == "real")
      return mysql ? "FLOAT" : "REAL";
    if (type == "double")
      return mysql ? "DOUBLE" : "DOUBLE PRECISION";
    if (!mysql && (type == "boolean" || type == "uuid" || type == "bytea"))
      return type;
    throw BinderException("DDL column type is unsupported");
  }

  static bool Name(const string &s) {
    return !s.empty() && s.size() <= 63 && s.find('\0') == string::npos;
  }
  static string Text(const Value &v) {
    if (v.IsNull() || v.type().id() != LogicalTypeId::VARCHAR)
      throw BinderException("DDL structured input is invalid");
    return v.GetValue<string>();
  }
  static string MapFKAction(const string &act) {
    if (act.empty() || act == "no_action")
      return "NO ACTION";
    if (act == "restrict")
      return "RESTRICT";
    if (act == "set_null")
      return "SET NULL";
    if (act == "cascade")
      return "CASCADE";
    throw BinderException("DDL foreign key action is invalid");
  }
  static vector<DDLCheckNode> ParseCheckNodes(const Value &list_val) {
    if (list_val.type().id() != LogicalTypeId::LIST)
      throw BinderException("DDL check nodes list is invalid");
    const auto &cn_items = ListValue::GetChildren(list_val);
    if (cn_items.size() > 32)
      throw BinderException("DDL check nodes limit exceeded");
    vector<DDLCheckNode> out;
    out.reserve(cn_items.size());
    const vector<string> node_fields = {"kind",       "column_name", "op",
                                        "value_kind", "values",      "children"};
    for (const auto &item : cn_items) {
      if (item.IsNull() || item.type().id() != LogicalTypeId::STRUCT)
        throw BinderException("DDL check node entry is invalid");
      const auto &nt = StructType::GetChildTypes(item.type());
      const auto &nv = StructValue::GetChildren(item);
      if (nt.size() != node_fields.size())
        throw BinderException("DDL check node fields are invalid");
      for (idx_t j = 0; j < node_fields.size(); j++) {
        if (nt[j].first != node_fields[j] || nv[j].IsNull())
          throw BinderException("DDL check node fields are invalid");
      }
      DDLCheckNode nd;
      nd.kind = Text(nv[0]);
      nd.column_name = Text(nv[1]);
      nd.op = Text(nv[2]);
      nd.value_kind = Text(nv[3]);
      if (nv[4].type().id() != LogicalTypeId::LIST ||
          nv[5].type().id() != LogicalTypeId::LIST)
        throw BinderException("DDL check node arrays are invalid");
      const auto &vitems = ListValue::GetChildren(nv[4]);
      if (vitems.size() > 32)
        throw BinderException("DDL check node values limit exceeded");
      for (const auto &vi : vitems) {
        auto vs = Text(vi);
        if (vs.size() > 4096)
          throw BinderException("DDL check literal length exceeded");
        nd.values.push_back(std::move(vs));
      }
      const auto &citems = ListValue::GetChildren(nv[5]);
      if (citems.size() > 16)
        throw BinderException("DDL check node children limit exceeded");
      for (const auto &ci : citems) {
        if (ci.IsNull() || ci.type().id() != LogicalTypeId::INTEGER)
          throw BinderException("DDL check child index is invalid");
        nd.children.push_back(ci.GetValue<int32_t>());
      }
      out.push_back(std::move(nd));
    }
    return out;
  }
  static string CheckValueSQL(const string &vk, const string &val) {
    if (vk == "integer") {
      if (!StrictInt64Literal(val))
        throw BinderException("DDL CHECK integer literal is invalid");
      return val;
    }
    if (vk == "decimal") {
      if (!SimpleDecimalLiteral(val))
        throw BinderException("DDL CHECK decimal literal is invalid");
      return val;
    }
    if (vk == "boolean") {
      if (val != "true" && val != "false")
        throw BinderException("DDL CHECK boolean literal is invalid");
      return val == "true" ? "TRUE" : "FALSE";
    }
    if (vk == "string") {
      if (val.size() > 4096 || val.find('\0') != string::npos)
        throw BinderException("DDL CHECK string literal is invalid");
      return "'" + StringUtil::Replace(val, "'", "''") + "'";
    }
    throw BinderException("DDL CHECK value kind is invalid");
  }
  static string BuildCheckNodeExpr(const vector<DDLCheckNode> &nodes, idx_t idx,
                                   int depth, idx_t &leaves,
                                   vector<int> &parents, char quote_char) {
    const idx_t total = nodes.size();
    if (depth > 4 || idx >= total)
      throw BinderException("DDL CHECK node depth or index exceeded");
    auto quote = [&](const string &s) {
      return KeywordHelper::WriteQuoted(s, quote_char);
    };
    const auto &nd = nodes[idx];
    if (nd.kind == "comparison") {
      leaves++;
      if (leaves > 16 || !Name(nd.column_name) || !nd.children.empty() ||
          nd.values.size() != 1)
        throw BinderException("DDL CHECK comparison node is invalid");
      if (nd.value_kind == "integer" || nd.value_kind == "decimal") {
        if (nd.op != "=" && nd.op != "<>" && nd.op != "<" && nd.op != ">" &&
            nd.op != "<=" && nd.op != ">=")
          throw BinderException("DDL CHECK numeric operator is invalid");
      } else if (nd.value_kind == "string" || nd.value_kind == "boolean") {
        if (nd.op != "=" && nd.op != "<>")
          throw BinderException("DDL CHECK literal operator is invalid");
      } else {
        throw BinderException("DDL CHECK value kind is invalid");
      }
      return quote(nd.column_name) + " " + nd.op + " " +
             CheckValueSQL(nd.value_kind, nd.values[0]);
    }
    if (nd.kind == "in") {
      leaves++;
      if (leaves > 16 || !Name(nd.column_name) || !nd.op.empty() ||
          !nd.children.empty() ||
          (nd.value_kind != "integer" && nd.value_kind != "decimal" &&
           nd.value_kind != "string") ||
          nd.values.empty() || nd.values.size() > 32)
        throw BinderException("DDL CHECK IN node is invalid");
      vector<string> vals;
      vals.reserve(nd.values.size());
      for (const auto &v : nd.values)
        vals.push_back(CheckValueSQL(nd.value_kind, v));
      return quote(nd.column_name) + " IN (" + StringUtil::Join(vals, ",") + ")";
    }
    if (nd.kind == "between") {
      leaves++;
      if (leaves > 16 || !Name(nd.column_name) || !nd.op.empty() ||
          !nd.children.empty() ||
          (nd.value_kind != "integer" && nd.value_kind != "decimal") ||
          nd.values.size() != 2)
        throw BinderException("DDL CHECK BETWEEN node is invalid");
      return quote(nd.column_name) + " BETWEEN " +
             CheckValueSQL(nd.value_kind, nd.values[0]) + " AND " +
             CheckValueSQL(nd.value_kind, nd.values[1]);
    }
    if (nd.kind == "and" || nd.kind == "or") {
      if (!nd.column_name.empty() || !nd.op.empty() || !nd.value_kind.empty() ||
          !nd.values.empty() || nd.children.size() < 2 ||
          nd.children.size() > 16)
        throw BinderException("DDL CHECK boolean node is invalid");
      vector<string> parts;
      parts.reserve(nd.children.size());
      string joiner = nd.kind == "and" ? " AND " : " OR ";
      for (int32_t ch : nd.children) {
        if (ch <= static_cast<int32_t>(idx) || static_cast<idx_t>(ch) >= total)
          throw BinderException("DDL CHECK child index out of order");
        if (parents[ch] != 0)
          throw BinderException("DDL CHECK DAG/cycle is invalid");
        parents[ch] = 1;
        parts.push_back("(" +
                        BuildCheckNodeExpr(nodes, static_cast<idx_t>(ch),
                                           depth + 1, leaves, parents,
                                           quote_char) +
                        ")");
      }
      return StringUtil::Join(parts, joiner);
    }
    throw BinderException("DDL CHECK node kind is invalid");
  }
  static string BuildCheckNodesSQL(const vector<DDLCheckNode> &nodes,
                                   bool mysql) {
    const idx_t total = nodes.size();
    vector<int> parents(total, 0);
    idx_t leaves = 0;
    string expr = BuildCheckNodeExpr(nodes, 0, 1, leaves, parents,
                                     mysql ? '`' : '"');
    if (leaves == 0 || parents[0] != 0)
      throw BinderException("DDL CHECK tree invalid");
    for (idx_t k = 1; k < total; k++) {
      if (parents[k] != 1)
        throw BinderException("DDL CHECK orphan node");
    }
    return "CHECK (" + expr + ")";
  }
  static string BuildCreateTableSQL(const GuardedDDLIntent &d,
                                    bool has_attidentity) {
    const bool mysql = (d.product == "mysql");
    auto quote = [&](const string &s) {
      return KeywordHelper::WriteQuoted(s, mysql ? '`' : '"');
    };
    vector<string> defs;
    defs.reserve(d.column_specs.size() + d.constraints.size());
    for (const auto &spec : d.column_specs) {
      string col_def;
      if (spec.identity) {
        if (has_attidentity) {
          col_def = quote(spec.name) + " " + spec.native +
                    " GENERATED BY DEFAULT AS IDENTITY";
        } else {
          string serial_type = spec.type == "smallint"
                                   ? "SMALLSERIAL"
                                   : (spec.type == "bigint" ? "BIGSERIAL"
                                                            : "SERIAL");
          col_def = quote(spec.name) + " " + serial_type;
        }
        if (spec.primary_key)
          col_def += " PRIMARY KEY";
        if (spec.unique)
          col_def += " UNIQUE";
      } else {
        col_def = quote(spec.name) + " " + spec.native;
        if (spec.not_null)
          col_def += " NOT NULL";
        if (!spec.default_kind.empty())
          col_def += " DEFAULT " +
                     DefaultLiteralSQL(spec.default_kind, spec.default_value,
                                       mysql);
        if (spec.primary_key)
          col_def += " PRIMARY KEY";
        if (spec.unique)
          col_def += " UNIQUE";
      }
      defs.push_back(std::move(col_def));
    }
    defs.insert(defs.end(), d.constraints.begin(), d.constraints.end());
    const auto target = quote(d.schema) + "." + quote(d.name);
    string sql = "CREATE TABLE " + string(d.conditional ? "IF NOT EXISTS " : "") +
                 target + " (" + StringUtil::Join(defs, ",") + ")";
    if (mysql) {
      sql += " ENGINE=InnoDB";
    } else if (d.product == "greenplum") {
      vector<string> dist_cols = d.primary_key_keys;
      if (dist_cols.empty() && !d.unique_key_sets.empty())
        dist_cols = d.unique_key_sets[0];
      if (!dist_cols.empty()) {
        for (const auto &uq : d.unique_key_sets) {
          vector<string> next;
          for (const auto &c : dist_cols) {
            if (std::find(uq.begin(), uq.end(), c) != uq.end())
              next.push_back(c);
          }
          dist_cols = std::move(next);
        }
        if (dist_cols.empty())
          throw BinderException(
              "Greenplum unique/primary key constraints share no distribution key");
      } else {
        dist_cols.push_back(d.column_specs[0].name);
      }
      vector<string> dist_sql;
      dist_sql.reserve(dist_cols.size());
      for (const auto &col : dist_cols)
        dist_sql.push_back(quote(col));
      sql += " DISTRIBUTED BY (" + StringUtil::Join(dist_sql, ",") + ")";
    }
    return sql;
  }
  static GuardedDDLIntent Bind(const vector<Value> &input, bool mysql,
                               int32_t contract = 2,
                               bool conditional = false,
                               const string &product = "postgres") {
    if (contract == 4)
      return BindV4(input, mysql, conditional, product);
    if (input.size() != 5)
      throw BinderException("DDL structured input is invalid");
    GuardedDDLIntent d;
    d.contract_version = contract;
    d.conditional = conditional;
    d.product = mysql ? "mysql" : product;
    d.database = Text(input[1]);
    d.schema = Text(input[2]);
    d.operation = Text(input[3]);
    if (!Name(d.database) || !Name(d.schema) || d.operation.size() != 36)
      throw BinderException("DDL source scope is invalid");
    for (idx_t i = 0; i < d.operation.size(); i++) {
      auto c = d.operation[i];
      if ((i == 8 || i == 13 || i == 18 || i == 23)
              ? c != '-'
              : !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
        throw BinderException("DDL operation identity is invalid");
    }
    const auto &v = input[4];
    if (v.IsNull() || v.type().id() != LogicalTypeId::STRUCT)
      throw BinderException("DDL structured input is invalid");
    const auto &types = StructType::GetChildTypes(v.type());
    const auto &fields = StructValue::GetChildren(v);
    vector<string> names = {"contract_version", "target_contract",
                            "action",           "name",
                            "index_name",       "owner"};
    if (contract == 3 || contract == 5 || contract == 6) {
      names.push_back("new_name");
      names.push_back("column_name");
    }
    if (contract == 6) {
      names.push_back("query_sql");
      names.push_back("constraints");
    }
    names.push_back("columns");
    names.push_back("keys");
    const bool has_key_orders =
        (contract == 6 && types.size() == names.size() + 1);
    if (types.size() != names.size() && !has_key_orders)
      throw BinderException("DDL fields are invalid");
    for (idx_t i = 0; i < names.size(); i++)
      if (types[i].first != names[i] || fields[i].IsNull())
        throw BinderException("DDL fields are invalid");
    if (has_key_orders &&
        (types[names.size()].first != "key_orders" ||
         fields[names.size()].IsNull()))
      throw BinderException("DDL fields are invalid");
    if (fields[0].type().id() != LogicalTypeId::INTEGER ||
        fields[0].GetValue<int32_t>() != contract ||
        Text(fields[1]) != "EXECUTION_NAME")
      throw BinderException("DDL contract is unavailable");
    d.action = Text(fields[2]);
    if (mysql && d.database != d.schema && d.action != "create_schema" && d.action != "drop_schema")
      throw BinderException("DDL source scope is invalid");
    d.name = Text(fields[3]);
    d.index = Text(fields[4]);
    d.owner = Text(fields[5]);
    if (!Name(d.name) || (!d.index.empty() && !Name(d.index)) ||
        (!d.owner.empty() && !Name(d.owner)))
      throw BinderException("DDL target name is invalid");
    if (contract == 3 || contract == 5 || contract == 6) {
      d.new_name = Text(fields[6]);
      d.column_name = Text(fields[7]);
      if ((!d.new_name.empty() && !Name(d.new_name)) ||
          (!d.column_name.empty() && !Name(d.column_name)))
        throw BinderException("DDL altered name is invalid");
    }
    idx_t offset = (contract == 3 || contract == 5) ? 2 : (contract == 6 ? 4 : 0);
    if (contract == 6) {
      d.query_sql = Text(fields[8]);
      if (d.query_sql.size() > 65536 || d.query_sql.find('\0') != string::npos)
        throw BinderException("DDL query payload is invalid");
    }
    const bool extended_action =
        d.action == "rename_table" || d.action == "add_column" ||
        d.action == "rename_column" || d.action == "rename_index";
    const bool v5_action = d.action == "create_table" || d.action == "add_column" ||
                           d.action == "drop_column" || d.action == "alter_column_type" ||
                           d.action == "create_schema" || d.action == "drop_schema";
    const bool v6_action = d.action == "create_table" || d.action == "add_column" ||
                           d.action == "create_index" ||
                           d.action == "create_unique_index" ||
                           d.action == "add_constraint" ||
                           d.action == "set_default";
    if (contract == 6      ? !v6_action
        : contract == 5    ? !v5_action
                           : extended_action != (contract == 3))
      throw BinderException("DDL action requires a different contract");
    if (d.conditional && d.action != "create_table" && d.action != "drop_table" &&
        d.action != "add_column" && d.action != "drop_column" &&
        d.action != "create_index" && d.action != "create_unique_index" &&
        d.action != "drop_index" && d.action != "create_schema" &&
        d.action != "drop_schema")
      throw BinderException("DDL IF [NOT] EXISTS is unsupported for this action");
    if (fields[6 + offset].type().id() != LogicalTypeId::LIST ||
        fields[7 + offset].type().id() != LogicalTypeId::LIST)
      throw BinderException("DDL payload is invalid");
    const auto &cols = ListValue::GetChildren(fields[6 + offset]);
    const auto &keys = ListValue::GetChildren(fields[7 + offset]);
    if (cols.size() > 256 || keys.size() > 32)
      throw BinderException("DDL payload bound exceeded");
    if (has_key_orders) {
      if (fields[12].type().id() != LogicalTypeId::LIST)
        throw BinderException("DDL key orders list is invalid");
      const auto &order_items = ListValue::GetChildren(fields[12]);
      if (order_items.size() > 32)
        throw BinderException("DDL key order limit exceeded");
      for (const auto &item : order_items) {
        auto ord = Text(item);
        if (ord != "asc" && ord != "desc")
          throw BinderException("DDL index key order is invalid");
        d.key_orders.push_back(std::move(ord));
      }
    }
    auto quote = [&](const string &s) {
      return KeywordHelper::WriteQuoted(s, mysql ? '`' : '"');
    };
    vector<string> seen;
    vector<string> inline_pk_cols;
    vector<string> table_pk_cols;
    idx_t identity_count = 0;
    for (auto &col : cols) {
      if (col.IsNull() || col.type().id() != LogicalTypeId::STRUCT)
        throw BinderException("DDL column definition is invalid");
      const auto &ct = StructType::GetChildTypes(col.type());
      const auto &cv = StructValue::GetChildren(col);
      if (contract == 6 ? (ct.size() != 10 && ct.size() != 11)
                        : ct.size() != (contract == 5 ? 5 : 3))
        throw BinderException("DDL column fields are invalid");
      if (ct[0].first != "name" || ct[1].first != "type" ||
          ct[2].first != "length" || cv[2].IsNull() ||
          cv[2].type().id() != LogicalTypeId::INTEGER)
        throw BinderException("DDL column fields are invalid");
      string n = Text(cv[0]), type = Text(cv[1]);
      if (!Name(n) || std::find(seen.begin(), seen.end(), n) != seen.end())
        throw BinderException("DDL duplicate column is invalid");
      seen.push_back(n);
      auto length = cv[2].GetValue<int32_t>();
      DDLColumnSpec spec;
      spec.name = n;
      spec.type = type;
      spec.length = length;
      string native, extra_col;
      if (contract == 5 || contract == 6) {
        if (ct[3].first != "precision" || ct[4].first != "scale" ||
            cv[3].IsNull() || cv[4].IsNull() ||
            cv[3].type().id() != LogicalTypeId::INTEGER ||
            cv[4].type().id() != LogicalTypeId::INTEGER)
          throw BinderException("DDL numeric/time modifiers are invalid");
        spec.precision = cv[3].GetValue<int32_t>();
        spec.scale = cv[4].GetValue<int32_t>();
        if (contract == 6 && d.action == "set_default" && type.empty()) {
          if (length || spec.precision || spec.scale)
            throw BinderException("DDL unexpected type modifiers");
        } else {
          native = ColumnTypeV5(type, length, spec.precision, spec.scale, mysql,
                                d.product);
        }
      } else if (type == "smallint" || type == "integer" || type == "bigint") {
        if (length)
          throw BinderException("DDL column length is invalid");
        native = type;
      } else if (type == "varchar" && length >= 1 &&
                 length <= (mysql ? 16383 : 10485760)) {
        native = "VARCHAR(" + std::to_string(length) + ")";
      } else if (type == "text" && !mysql && !length) {
        native = "TEXT";
      } else {
        throw BinderException("DDL column type is unsupported");
      }
      spec.native = native;
      if (contract == 6) {
        if (ct[5].first != "not_null" || ct[6].first != "default_kind" ||
            ct[7].first != "default_value" || ct[8].first != "primary_key" ||
            ct[9].first != "unique" || cv[5].IsNull() || cv[8].IsNull() ||
            cv[9].IsNull() || cv[5].type().id() != LogicalTypeId::BOOLEAN ||
            cv[8].type().id() != LogicalTypeId::BOOLEAN ||
            cv[9].type().id() != LogicalTypeId::BOOLEAN)
          throw BinderException("DDL v6 column modifiers are invalid");
        if (ct.size() == 11) {
          if (ct[10].first != "identity" || cv[10].IsNull() ||
              cv[10].type().id() != LogicalTypeId::BOOLEAN)
            throw BinderException("DDL v6 column modifiers are invalid");
          spec.identity = cv[10].GetValue<bool>();
        }
        spec.not_null = cv[5].GetValue<bool>();
        spec.default_kind = Text(cv[6]);
        spec.default_value = Text(cv[7]);
        spec.primary_key = cv[8].GetValue<bool>();
        spec.unique = cv[9].GetValue<bool>();
        if (spec.identity) {
          if (mysql || d.action != "create_table" ||
              !spec.default_kind.empty() ||
              (spec.type != "smallint" && spec.type != "integer" &&
               spec.type != "bigint"))
            throw BinderException("DDL identity column specification is invalid");
          identity_count++;
        }
        if (spec.default_kind.empty() && !spec.default_value.empty())
          throw BinderException("DDL column default kind is missing");
        if (d.action == "set_default") {
          if (spec.not_null || spec.primary_key || spec.unique ||
              spec.identity || spec.default_kind.empty())
            throw BinderException("DDL set default column options are invalid");
          DefaultLiteralSQL(spec.default_kind, spec.default_value, mysql);
        } else if (d.action != "create_table" && d.action != "add_column") {
          if (spec.not_null || !spec.default_kind.empty() || spec.primary_key ||
              spec.unique || spec.identity)
            throw BinderException(
                "DDL column attributes are unsupported for this action");
        } else {
          if (spec.not_null)
            extra_col += " NOT NULL";
          if (!spec.default_kind.empty())
            extra_col += " DEFAULT " + DefaultLiteralSQL(spec.default_kind,
                                                         spec.default_value,
                                                         mysql);
          if (spec.primary_key) {
            extra_col += " PRIMARY KEY";
            inline_pk_cols.push_back(n);
          }
          if (spec.unique) {
            extra_col += " UNIQUE";
            d.unique_key_sets.push_back({n});
          }
        }
      }
      d.columns.push_back(quote(n) + " " + native + extra_col);
      d.column_specs.push_back(std::move(spec));
    }
    if (identity_count > 1)
      throw BinderException("DDL multiple identity columns are invalid");
    string add_constraint_def;
    if (contract == 6) {
      if (fields[9].type().id() != LogicalTypeId::LIST)
        throw BinderException("DDL constraint list is invalid");
      const auto &cons = ListValue::GetChildren(fields[9]);
      if (cons.size() > 64)
        throw BinderException("DDL constraint bound exceeded");
      if (d.action != "create_table" && d.action != "add_constraint" &&
          !cons.empty())
        throw BinderException("DDL constraint fields are invalid");
      if (d.action == "add_constraint" && cons.size() != 1)
        throw BinderException("DDL constraint definition is invalid");
      vector<string> seen_constraint_names;
      for (auto &c : cons) {
        if (c.IsNull() || c.type().id() != LogicalTypeId::STRUCT)
          throw BinderException("DDL constraint definition is invalid");
        const auto &ct = StructType::GetChildTypes(c.type());
        const auto &cv = StructValue::GetChildren(c);
        const vector<string> cnames = {
            "name",         "kind",          "columns",
            "reference_schema", "reference_table", "reference_columns",
            "check_column", "check_operator", "check_value"};
        const vector<string> ext_cnames = {"on_delete", "on_update",
                                           "check_nodes"};
        if (ct.size() != cnames.size() &&
            ct.size() != cnames.size() + ext_cnames.size())
          throw BinderException("DDL constraint fields are invalid");
        for (idx_t j = 0; j < cnames.size(); j++)
          if (ct[j].first != cnames[j] || cv[j].IsNull())
            throw BinderException("DDL constraint fields are invalid");
        string on_delete, on_update;
        vector<DDLCheckNode> cnodes;
        if (ct.size() == cnames.size() + ext_cnames.size()) {
          for (idx_t j = 0; j < ext_cnames.size(); j++) {
            const idx_t pos = cnames.size() + j;
            if (ct[pos].first != ext_cnames[j] || cv[pos].IsNull())
              throw BinderException("DDL constraint fields are invalid");
          }
          on_delete = Text(cv[9]);
          on_update = Text(cv[10]);
          cnodes = ParseCheckNodes(cv[11]);
        }
        string cname = Text(cv[0]), kind = Text(cv[1]);
        if (!cname.empty() && !Name(cname))
          throw BinderException("DDL constraint name is invalid");
        if (d.action == "add_constraint" && cname.empty())
          throw BinderException("DDL constraint name is invalid");
        if (!cname.empty() && d.action == "create_table") {
          if (std::find(seen_constraint_names.begin(),
                        seen_constraint_names.end(),
                        cname) != seen_constraint_names.end())
            throw BinderException("DDL duplicate constraint name is invalid");
          seen_constraint_names.push_back(cname);
        }
        if (kind != "foreign_key" && (!on_delete.empty() || !on_update.empty()))
          throw BinderException("DDL foreign key action fields are invalid");
        if (kind != "check" && !cnodes.empty())
          throw BinderException(
              "DDL check nodes are invalid for this constraint kind");
        auto keys_sql = [&](const Value &lv, vector<string> *raw_out = nullptr) {
          if (lv.type().id() != LogicalTypeId::LIST)
            throw BinderException("DDL constraint keys are invalid");
          auto &items = ListValue::GetChildren(lv);
          if (items.empty() || items.size() > 32)
            throw BinderException("DDL constraint keys bound exceeded");
          vector<string> out;
          for (auto &item : items) {
            auto kn = Text(item);
            if (!Name(kn))
              throw BinderException("DDL constraint key name is invalid");
            if (raw_out)
              raw_out->push_back(kn);
            out.push_back(quote(kn));
          }
          return "(" + StringUtil::Join(out, ",") + ")";
        };
        string def;
        if (kind == "primary_key") {
          vector<string> pk_cols;
          def = "PRIMARY KEY " + keys_sql(cv[2], &pk_cols);
          if (table_pk_cols.empty())
            table_pk_cols = pk_cols;
          if (d.action == "add_constraint")
            d.constraint_keys = std::move(pk_cols);
        } else if (kind == "unique") {
          vector<string> uq_cols;
          def = "UNIQUE " + keys_sql(cv[2], &uq_cols);
          d.unique_key_sets.push_back(uq_cols);
          if (d.action == "add_constraint")
            d.constraint_keys = std::move(uq_cols);
        } else if (kind == "foreign_key") {
          d.has_foreign_key = true;
          string rs = Text(cv[3]), rt = Text(cv[4]);
          if (rs != d.schema || !Name(rt))
            throw BinderException("DDL foreign key target is invalid");
          vector<string> fk_cols, ref_cols;
          auto ck = keys_sql(cv[2], &fk_cols);
          auto rk = keys_sql(cv[5], &ref_cols);
          if (fk_cols.size() != ref_cols.size())
            throw BinderException("DDL foreign key arity mismatch");
          string upd_sql = MapFKAction(on_update);
          string del_sql = MapFKAction(on_delete);
          def = "FOREIGN KEY " + ck + " REFERENCES " + quote(rs) + "." +
                quote(rt) + " " + rk + " ON UPDATE " + upd_sql +
                " ON DELETE " + del_sql;
          if (d.action == "add_constraint") {
            d.constraint_keys = std::move(fk_cols);
            d.reference_schema = std::move(rs);
            d.reference_table = std::move(rt);
            d.reference_keys = std::move(ref_cols);
            d.fk_on_delete = std::move(on_delete);
            d.fk_on_update = std::move(on_update);
          }
        } else if (kind == "check") {
          if (cv[2].type().id() != LogicalTypeId::LIST ||
              cv[5].type().id() != LogicalTypeId::LIST ||
              !ListValue::GetChildren(cv[2]).empty() ||
              !Text(cv[3]).empty() || !Text(cv[4]).empty() ||
              !ListValue::GetChildren(cv[5]).empty())
            throw BinderException("DDL CHECK fields are invalid");
          string col = Text(cv[6]), op = Text(cv[7]), val = Text(cv[8]);
          if (cnodes.empty()) {
            if (!Name(col) || !SimpleIntLiteral(val) ||
                (op != "=" && op != "<>" && op != "<" && op != ">" &&
                 op != "<=" && op != ">="))
              throw BinderException("DDL CHECK constraint is invalid");
            def = "CHECK (" + quote(col) + " " + op + " " + val + ")";
          } else {
            if (!col.empty() || !op.empty() || !val.empty())
              throw BinderException(
                  "DDL CHECK legacy and extended fields cannot both be set");
            def = BuildCheckNodesSQL(cnodes, mysql);
            if (d.action == "add_constraint")
              d.check_nodes = std::move(cnodes);
          }
        } else {
          throw BinderException("DDL constraint kind is unsupported");
        }
        if (d.action == "add_constraint") {
          d.constraint_name = cname;
          d.constraint_kind = kind;
          add_constraint_def = def;
        }
        if (!cname.empty() && !(mysql && kind == "primary_key"))
          d.constraints.push_back("CONSTRAINT " + quote(cname) + " " + def);
        else
          d.constraints.push_back(def);
      }
    }
    d.primary_key_keys =
        !table_pk_cols.empty() ? std::move(table_pk_cols) : std::move(inline_pk_cols);
    for (auto &key : keys) {
      string n = Text(key);
      if (!Name(n) ||
          std::find(d.keys.begin(), d.keys.end(), n) != d.keys.end())
        throw BinderException("DDL index key is invalid");
      d.keys.push_back(n);
    }
    if (d.action != "create_index" && d.action != "create_unique_index") {
      if (!d.key_orders.empty())
        throw BinderException("DDL key orders are invalid for this action");
    } else if (!d.key_orders.empty() && d.key_orders.size() != d.keys.size()) {
      throw BinderException("DDL key orders length mismatch");
    }
    const auto target = quote(d.schema) + "." + quote(d.name);
    if (d.action == "create_table") {
      if (d.columns.empty() || !d.keys.empty() || !d.index.empty() ||
          !d.owner.empty() || !d.new_name.empty() || !d.column_name.empty())
        throw BinderException("DDL create table options are invalid");
      for (const auto &uq_cols : d.unique_key_sets) {
        for (const auto &k : uq_cols) {
          auto it = std::find_if(
              d.column_specs.begin(), d.column_specs.end(),
              [&](const DDLColumnSpec &s) { return s.name == k; });
          if (it == d.column_specs.end())
            throw BinderException(
                "DDL unique constraint references invalid column");
        }
      }
      d.sql = BuildCreateTableSQL(d, true);
    } else if (d.action == "drop_table") {
      if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() ||
          !d.owner.empty())
        throw BinderException("DDL drop table options are invalid");
      d.sql = "DROP TABLE " + string(conditional ? "IF EXISTS " : "") +
              target + (mysql ? "" : " RESTRICT");
    } else if (d.action == "create_index" ||
               d.action == "create_unique_index") {
      if (!d.columns.empty() || d.keys.empty() || d.index.empty() ||
          !d.owner.empty() || !d.constraints.empty() || !d.new_name.empty() ||
          !d.column_name.empty() || !d.query_sql.empty() ||
          (conditional && mysql))
        throw BinderException("DDL create index options are invalid");
      vector<string> keySQL;
      for (idx_t idx = 0; idx < d.keys.size(); idx++) {
        string part = quote(d.keys[idx]);
        if (idx < d.key_orders.size() && d.key_orders[idx] == "desc")
          part += " DESC";
        keySQL.push_back(std::move(part));
      }
      d.sql = string(d.action == "create_unique_index" ? "CREATE UNIQUE INDEX "
                                                       : "CREATE INDEX ") +
              string(conditional && !mysql ? "IF NOT EXISTS " : "") +
              quote(d.index) + (mysql ? " USING BTREE ON " : " ON ") + target +
              (mysql ? " (" : " USING btree (") +
              StringUtil::Join(keySQL, ",") + ")";
    } else if (d.action == "add_constraint") {
      if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() ||
          !d.owner.empty() || !d.new_name.empty() || !d.column_name.empty() ||
          !d.query_sql.empty() || !d.key_orders.empty() ||
          add_constraint_def.empty())
        throw BinderException("DDL add constraint options are invalid");
      if (mysql && d.constraint_kind == "primary_key" &&
          d.constraint_name != "PRIMARY")
        throw BinderException("DDL primary key name cannot be preserved");
      const auto alter = "ALTER TABLE " + string(mysql ? "" : "ONLY ") + target;
      d.sql = mysql && d.constraint_kind == "primary_key"
                  ? alter + " ADD " + add_constraint_def
                  : alter + " ADD CONSTRAINT " + quote(d.constraint_name) +
                        " " + add_constraint_def;
    } else if (d.action == "set_default") {
      if (!d.keys.empty() || !d.index.empty() || !d.owner.empty() ||
          !d.new_name.empty() || !d.query_sql.empty() ||
          !d.constraints.empty() || !d.key_orders.empty() ||
          d.column_specs.size() != 1)
        throw BinderException("DDL set default options are invalid");
      const auto &spec = d.column_specs[0];
      if (!d.column_name.empty() && spec.name != d.column_name)
        throw BinderException("DDL set default options are invalid");
      d.column_name = spec.name;
      d.default_kind = spec.default_kind;
      d.default_value = spec.default_value;
      const auto alter = "ALTER TABLE " + string(mysql ? "" : "ONLY ") + target;
      d.sql = alter + " ALTER COLUMN " + quote(d.column_name) + " SET DEFAULT " +
              DefaultLiteralSQL(d.default_kind, d.default_value, mysql);
    } else if (d.action == "drop_index") {
      if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() ||
          (mysql ? d.owner.empty() : !d.owner.empty()))
        throw BinderException("DDL drop index options are invalid");
      d.sql =
          "DROP INDEX " +
          (mysql ? quote(d.name) + " ON " + quote(d.schema) + "." +
                       quote(d.owner)
                 : string(conditional ? "IF EXISTS " : "") + target +
                       " RESTRICT");
    } else if (d.action == "rename_table") {
      if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() ||
          !d.owner.empty() || !d.column_name.empty() || d.new_name.empty() ||
          d.new_name == d.name)
        throw BinderException("DDL rename table options are invalid");
      d.sql = mysql
                  ? "RENAME TABLE " + target + " TO " + quote(d.schema) + "." +
                        quote(d.new_name)
                  : "ALTER TABLE " + target + " RENAME TO " + quote(d.new_name);
    } else if (d.action == "add_column") {
      if (d.columns.size() != 1 || !d.keys.empty() || !d.index.empty() ||
          !d.owner.empty() || !d.column_name.empty() || !d.new_name.empty() ||
          !d.constraints.empty())
        throw BinderException("DDL add column options are invalid");
      // ONLY prevents implicit propagation into PG inheritance children.
      d.sql = "ALTER TABLE " + string(mysql ? "" : "ONLY ") + target +
              " ADD COLUMN " +
              string(conditional && !mysql ? "IF NOT EXISTS " : "") +
              d.columns[0];
    } else if (d.action == "rename_column") {
      if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() ||
          !d.owner.empty() || d.column_name.empty() || d.new_name.empty() ||
          d.new_name == d.column_name)
        throw BinderException("DDL rename column options are invalid");
      d.sql = "ALTER TABLE " + string(mysql ? "" : "ONLY ") + target +
              " RENAME COLUMN " + quote(d.column_name) + " TO " +
              quote(d.new_name);
    } else if (d.action == "rename_index") {
      if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() ||
          !d.column_name.empty() || d.new_name.empty() ||
          d.new_name == d.name || (mysql ? d.owner.empty() : !d.owner.empty()))
        throw BinderException("DDL rename index options are invalid");
      d.sql = mysql
                  ? "ALTER TABLE " + quote(d.schema) + "." + quote(d.owner) +
                        " RENAME INDEX " + quote(d.name) + " TO " +
                        quote(d.new_name)
                  : "ALTER INDEX " + target + " RENAME TO " + quote(d.new_name);
    } else if (d.action == "drop_column") {
      if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() ||
          !d.owner.empty() || !d.new_name.empty() || d.column_name.empty())
        throw BinderException("DDL drop column options are invalid");
      d.sql = "ALTER TABLE " + string(mysql ? "" : "ONLY ") + target +
              " DROP COLUMN " +
              string(conditional && !mysql ? "IF EXISTS " : "") +
              quote(d.column_name) + (mysql ? "" : " RESTRICT");
    } else if (d.action == "alter_column_type") {
      if (d.columns.size() != 1 || d.column_specs.size() != 1 ||
          !d.keys.empty() || !d.index.empty() || !d.owner.empty() ||
          !d.new_name.empty() || d.column_name.empty() ||
          d.column_specs[0].name != d.column_name)
        throw BinderException("DDL alter column type options are invalid");
      d.sql = mysql
                  ? "ALTER TABLE " + target + " MODIFY COLUMN " + d.columns[0]
                  : "ALTER TABLE ONLY " + target + " ALTER COLUMN " +
                        quote(d.column_name) + " TYPE " + d.column_specs[0].native;
    } else if (d.action == "create_schema") {
      if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() ||
          !d.owner.empty() || !d.new_name.empty() || !d.column_name.empty() ||
          d.name != d.schema)
        throw BinderException("DDL create schema options are invalid");
      d.sql = "CREATE SCHEMA " + string(conditional ? "IF NOT EXISTS " : "") +
              quote(d.name);
    } else if (d.action == "drop_schema") {
      if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() ||
          !d.owner.empty() || !d.new_name.empty() || !d.column_name.empty() ||
          d.name != d.schema)
        throw BinderException("DDL drop schema options are invalid");
      d.sql = "DROP SCHEMA " + string(conditional ? "IF EXISTS " : "") +
              quote(d.name) + (mysql ? "" : " RESTRICT");
    } else {
      throw BinderException("DDL action is unsupported");
    }
    if (d.sql.size() > 65536)
      throw BinderException("DDL generated statement bound exceeded");
    return d;
  }
};
} // namespace duckdb

#include "guarded_ddl_v4.hpp"
