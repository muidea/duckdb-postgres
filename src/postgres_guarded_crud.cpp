#include "duckdb.hpp"
#include <unordered_set>
#include "guarded_source_error.hpp"
#include "guarded_crud_deadline.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/attached_database.hpp"
#include "storage/postgres_catalog.hpp"
#include "postgres_family_metadata.hpp"

extern "C" {
PGresult *PQfqeBindPortal(PGconn *, int, const char *const *);
PGresult *PQfqeExecutePortal(PGconn *);
}

namespace duckdb {
namespace {
struct Data : TableFunctionData {
    PostgresCatalog &catalog;
    string schema, table, expected, version, sql, product;
    vector<Value> params;
    bool execute;
    bool diagnostics = false;
    bool returning = false;
    string returning_name;
    int64_t returning_oid=0;
    Data(PostgresCatalog &c, bool exec) : catalog(c), execute(exec) {}
};
struct State : GlobalTableFunctionState { bool done = false; };
static unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &) {
    return make_uniq<State>();
}
static unique_ptr<FunctionData> Bind(ClientContext &ctx, TableFunctionBindInput &in,
                                    vector<LogicalType> &types, vector<Identifier> &names) {
    for (auto &v : in.inputs) if (v.IsNull()) throw BinderException("guarded PostgreSQL input is incomplete");
    auto db = DatabaseManager::Get(ctx).GetDatabase(ctx, Identifier(in.inputs[0].GetValue<string>()));
    if (!db || db->GetCatalog().GetCatalogType() != POSTGRES_CRUD_PRODUCT) throw BinderException("guarded PostgreSQL catalog unavailable");
    auto data = make_uniq<Data>(db->GetCatalog().Cast<PostgresCatalog>(), in.inputs.size() == 6);
    const auto &function_name = in.table_function.GetName().GetIdentifierName();
    data->product = function_name.substr(0, function_name.find('_'));
    if (data->product != POSTGRES_CRUD_PRODUCT && data->product != GREENPLUM_CRUD_PRODUCT && data->product != KINGBASE_CRUD_PRODUCT)
        throw BinderException("guarded source contract unavailable");
    data->returning = StringUtil::EndsWith(function_name, "_guarded_insert_returning");
    if (data->returning) {
        auto name=in.named_parameters.find("returning_name"), oid=in.named_parameters.find("returning_oid");
        if (name==in.named_parameters.end() || oid==in.named_parameters.end() || name->second.IsNull() || oid->second.IsNull()) throw BinderException("returned column unavailable");
        data->returning_name=name->second.GetValue<string>(); data->returning_oid=oid->second.GetValue<int64_t>();
        if (data->returning_name.empty() || (data->returning_oid!=20 && data->returning_oid!=21 && data->returning_oid!=23 && data->returning_oid!=2950)) throw BinderException("returned type unsupported");
    }
    data->schema = in.inputs[1].GetValue<string>(); data->table = in.inputs[2].GetValue<string>();
    if (data->execute) {
        data->expected = in.inputs[3].GetValue<string>(); data->version = in.inputs[4].GetValue<string>();
        data->sql = in.inputs[5].GetValue<string>();
        auto it = in.named_parameters.find("params");
        if (it != in.named_parameters.end()) data->params = StructValue::GetChildren(it->second);
    }
    names = {"status", "affected_rows", "sqlstate", "stage", "version", "descriptor"};
    types = {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::VARCHAR,
             LogicalType::VARCHAR, LogicalType::VARCHAR};
    if(data->returning) { names.push_back("returned_rows");types.push_back(LogicalType::VARCHAR); }
    auto diagnostics = in.named_parameters.find("source_diagnostics");
    data->diagnostics = diagnostics != in.named_parameters.end() && !diagnostics->second.IsNull() && diagnostics->second.GetValue<bool>();
    if (data->diagnostics) { names.push_back("source_error"); types.push_back(LogicalType::VARCHAR); }
    return std::move(data);
}
using Result = unique_ptr<PGresult, decltype(&PQclear)>;
static Result Wrap(PGresult *r) { return Result(r, PQclear); }
static bool OK(PGresult *r) { return r && PQresultStatus(r) == PGRES_COMMAND_OK; }
static string ErrorState(PGresult *r) {
    auto state = r ? PQresultErrorField(r, PG_DIAG_SQLSTATE) : nullptr;
    return state && strlen(state) == 5 ? state : "08006";
}
static GuardedSourceError SourceError(PGresult *result, const string &product) {
    GuardedSourceError e;
    if (!result || !PQresultErrorField(result, PG_DIAG_SQLSTATE)) return e;
    auto field = [&](int code) { auto value=PQresultErrorField(result, code); return value ? string(value) : string(); };
    e.product=product.empty() ? string("postgres") : product; e.state=field(PG_DIAG_SQLSTATE); e.code=e.state;
    e.message=field(PG_DIAG_MESSAGE_PRIMARY); e.detail=field(PG_DIAG_MESSAGE_DETAIL); e.hint=field(PG_DIAG_MESSAGE_HINT);
    e.schema=field(PG_DIAG_SCHEMA_NAME); e.table=field(PG_DIAG_TABLE_NAME);
    e.column=field(PG_DIAG_COLUMN_NAME); e.constraint=field(PG_DIAG_CONSTRAINT_NAME);
    return e;
}
static bool CRUDFlag(PGresult *r, int row, int col) {
    if (!r || PQgetisnull(r, row, col)) return false;
    const char *v = PQgetvalue(r, row, col);
    return v && (*v == 't' || *v == '1' || strcmp(v, "true") == 0);
}
static string CRUDText(PGresult *r, int row, int col) {
    if (!r || PQgetisnull(r, row, col)) return "";
    const char *v = PQgetvalue(r, row, col);
    return v ? string(v) : "";
}
static string QuoteJSON(const string &s) {
    static const char *hex = "0123456789abcdef";
    string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                out += "\\u00";
                out += hex[(c >> 4) & 0xf];
                out += hex[c & 0xf];
            } else {
                out += static_cast<char>(c);
            }
        }
    }
    out += "\"";
    return out;
}
static vector<int64_t> ParseIntTokens(const string &raw) {
    vector<int64_t> out;
    auto is_sep = [](char c) { return c == ' ' || c == '\t' || c == ',' || c == '{' || c == '}'; };
    size_t i = 0;
    while (i < raw.size()) {
        while (i < raw.size() && is_sep(raw[i])) i++;
        if (i >= raw.size()) break;
        size_t j = i;
        while (j < raw.size() && !is_sep(raw[j])) j++;
        out.push_back(std::stoll(raw.substr(i, j - i)));
        i = j;
    }
    return out;
}
static string BuildLegacyGreenplumCRUDDescriptor(PGconn *raw, const string &schema, const string &table,
                                               GuardedSourceError &source, string &error) {
    auto wrap = [](PGresult *r) { return Result(r, PQclear); };
    const char *args[] = {schema.c_str(), table.c_str()};
    auto rel = wrap(PQexecParams(raw,
        "SELECT pg_catalog.current_database(),"
        "(SELECT d.oid::pg_catalog.text FROM pg_catalog.pg_database d WHERE d.datname=pg_catalog.current_database()),"
        "n.nspname::text,c.relname::text,c.oid::pg_catalog.text,n.oid::pg_catalog.text,c.reltype::pg_catalog.text,"
        "c.xmin::pg_catalog.text,c.relkind::text,"
        "CASE WHEN n.nspname LIKE 'pg_temp%' OR n.nspname LIKE 'pg_toast_temp%' THEN 't' ELSE 'p' END,"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_inherits i WHERE i.inhrelid=c.oid OR i.inhparent=c.oid)::text,"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_rewrite x WHERE x.ev_class=c.oid)::text,"
        "pg_catalog.current_setting('server_encoding'),coalesce(c.relstorage::text,''),"
        "coalesce(p.localoid::text,''),coalesce(p.attrnums::text,''),coalesce(p.xmin::pg_catalog.text,''),"
        "(SELECT count(*)::pg_catalog.int4 FROM pg_catalog.gp_segment_configuration WHERE content>=0 AND role='p')::text "
        "FROM pg_catalog.pg_class c JOIN pg_catalog.pg_namespace n ON n.oid=c.relnamespace "
        "LEFT JOIN pg_catalog.gp_distribution_policy p ON p.localoid=c.oid "
        "WHERE n.nspname=$1 AND c.relname=$2",
        2, nullptr, args, nullptr, nullptr, 0));
    if (!rel || PQresultStatus(rel.get()) != PGRES_TUPLES_OK) {
        source = SourceError(rel.get(), GREENPLUM_CRUD_PRODUCT);
        if (error.empty()) error = ErrorState(rel.get());
        throw IOException("guarded descriptor unavailable");
    }
    if (PQntuples(rel.get()) != 1) {
        if (error.empty()) error = "42P01";
        throw IOException("guarded target table unavailable");
    }
    const string rel_oid = CRUDText(rel.get(), 0, 4);
    const string dist_localoid = CRUDText(rel.get(), 0, 14);
    const string dist_attrnums = CRUDText(rel.get(), 0, 15);
    const string dist_xmin = CRUDText(rel.get(), 0, 16);
    const string num_segments = CRUDText(rel.get(), 0, 17);
    string product_facts = "{\"encoding\":" + QuoteJSON(CRUDText(rel.get(), 0, 12)) +
                           ",\"storage\":" + QuoteJSON(CRUDText(rel.get(), 0, 13)) +
                           ",\"legacy_catalog\":true";
    if (!dist_localoid.empty() && !dist_xmin.empty()) {
        string dist_row = "{\"localoid\":" + QuoteJSON(dist_localoid) +
                          ",\"policytype\":\"p\",\"numsegments\":" + num_segments +
                          ",\"attrnums\":" + QuoteJSON(dist_attrnums) + "}:" + dist_xmin;
        product_facts += ",\"distribution\":" + QuoteJSON(dist_row);
    }
    product_facts += "}";

    auto opclasses = wrap(PQexec(raw,
        "SELECT op.oid::pg_catalog.text FROM pg_catalog.pg_opclass op "
        "JOIN pg_catalog.pg_namespace ons ON ons.oid=op.opcnamespace "
        "WHERE ons.nspname='pg_catalog' AND op.opcdefault"));
    if (!opclasses || PQresultStatus(opclasses.get()) != PGRES_TUPLES_OK) {
        source = SourceError(opclasses.get(), GREENPLUM_CRUD_PRODUCT);
        if (error.empty()) error = ErrorState(opclasses.get());
        throw IOException("guarded descriptor unavailable");
    }
    std::unordered_set<int64_t> default_opclasses;
    for (int i = 0; i < PQntuples(opclasses.get()); i++) {
        default_opclasses.insert(std::stoll(CRUDText(opclasses.get(), i, 0)));
    }

    auto idx_probe = wrap(PQexec(raw,
        "SELECT "
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_index'::regclass AND attname='indisvalid' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_index'::regclass AND attname='indisready' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_constraint'::regclass AND attname='conislocal' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_constraint'::regclass AND attname='coninhcount' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_constraint'::regclass AND attname='convalidated' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_trigger'::regclass AND attname='tgisinternal' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_trigger'::regclass AND attname='tgisconstraint' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_trigger'::regclass AND attname='tgconstraint' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_trigger'::regclass AND attname='tgenabled' AND NOT attisdropped)"));
    if (!idx_probe || PQresultStatus(idx_probe.get()) != PGRES_TUPLES_OK || PQntuples(idx_probe.get()) != 1) {
        source = SourceError(idx_probe.get(), GREENPLUM_CRUD_PRODUCT);
        if (error.empty()) error = ErrorState(idx_probe.get());
        throw IOException("guarded descriptor unavailable");
    }
    const string indvalid_expr = CRUDFlag(idx_probe.get(), 0, 0) ? "x.indisvalid::text" : "'true'::text";
    const string indready_expr = CRUDFlag(idx_probe.get(), 0, 1) ? "x.indisready::text" : "'true'::text";
    const string conislocal_expr = CRUDFlag(idx_probe.get(), 0, 2) ? "x.conislocal::text" : "'true'::text";
    const string coninhcount_expr = CRUDFlag(idx_probe.get(), 0, 3) ? "x.coninhcount::text" : "'0'::text";
    const string convalidated_expr = CRUDFlag(idx_probe.get(), 0, 4) ? "x.convalidated::text" : "'true'::text";
    const bool has_tgisinternal = CRUDFlag(idx_probe.get(), 0, 5);
    const bool has_tgisconstraint = CRUDFlag(idx_probe.get(), 0, 6);
    const bool has_tgconstraint = CRUDFlag(idx_probe.get(), 0, 7);
    const bool has_tgenabled = CRUDFlag(idx_probe.get(), 0, 8);

    const char *oid_args[] = {rel_oid.c_str()};
    string trig_sql = "SELECT EXISTS(SELECT 1 FROM pg_catalog.pg_trigger x WHERE x.tgrelid=$1::oid";
    if (has_tgconstraint && has_tgenabled && (has_tgisinternal || has_tgisconstraint)) {
        const string internal_flag = has_tgisinternal ? "x.tgisinternal" : "x.tgisconstraint";
        trig_sql += " AND NOT (" + internal_flag + " AND x.tgconstraint<>0 AND x.tgenabled::text IN ('O','t','true') AND EXISTS(SELECT 1 FROM pg_catalog.pg_constraint kc WHERE kc.oid=x.tgconstraint AND kc.contype='f'))";
    }
    trig_sql += ")::text";
    auto trig_res = wrap(PQexecParams(raw, trig_sql.c_str(), 1, nullptr, oid_args, nullptr, nullptr, 0));
    if (!trig_res || PQresultStatus(trig_res.get()) != PGRES_TUPLES_OK || PQntuples(trig_res.get()) != 1) {
        source = SourceError(trig_res.get(), GREENPLUM_CRUD_PRODUCT);
        if (error.empty()) error = ErrorState(trig_res.get());
        throw IOException("guarded descriptor unavailable");
    }
    const bool has_triggers = CRUDFlag(trig_res.get(), 0, 0);
    const string idx_sql =
        "SELECT x.indexrelid::pg_catalog.text,ic.relname::text,"
        "ic.xmin::pg_catalog.text || ':' || x.xmin::pg_catalog.text,"
        "x.indisunique::text,x.indisprimary::text,ic.relkind::text,am.amname::text," +
        indvalid_expr + "," + indready_expr + ",(x.indexprs IS NULL)::text,(x.indpred IS NULL)::text,"
        "x.indnatts::text,coalesce(x.indkey::text,''),coalesce(x.indclass::text,'') "
        "FROM pg_catalog.pg_index x JOIN pg_catalog.pg_class ic ON ic.oid=x.indexrelid "
        "JOIN pg_catalog.pg_am am ON am.oid=ic.relam WHERE x.indrelid=$1::oid "
        "ORDER BY x.indexrelid LIMIT 257";
    auto idx_res = wrap(PQexecParams(raw, idx_sql.c_str(), 1, nullptr, oid_args, nullptr, nullptr, 0));
    if (!idx_res || PQresultStatus(idx_res.get()) != PGRES_TUPLES_OK) {
        source = SourceError(idx_res.get(), GREENPLUM_CRUD_PRODUCT);
        if (error.empty()) error = ErrorState(idx_res.get());
        throw IOException("guarded descriptor unavailable");
    }
    struct LegacyIndexInfo {
        string oid;
        bool unique;
        bool primary;
        vector<int64_t> keys;
    };
    vector<LegacyIndexInfo> legacy_indexes;
    string index_facts_json = "[";
    const int idx_rows = PQntuples(idx_res.get());
    for (int i = 0; i < idx_rows; i++) {
        if (i > 0) index_facts_json += ",";
        const string ioid = CRUDText(idx_res.get(), i, 0);
        const string iname = CRUDText(idx_res.get(), i, 1);
        const string iversion = CRUDText(idx_res.get(), i, 2);
        const bool iunique = CRUDFlag(idx_res.get(), i, 3);
        const bool iprimary = CRUDFlag(idx_res.get(), i, 4);
        const string relkind = CRUDText(idx_res.get(), i, 5);
        const string amname = CRUDText(idx_res.get(), i, 6);
        const bool ivalid = CRUDFlag(idx_res.get(), i, 7);
        const bool iready = CRUDFlag(idx_res.get(), i, 8);
        const bool no_exprs = CRUDFlag(idx_res.get(), i, 9);
        const bool no_pred = CRUDFlag(idx_res.get(), i, 10);
        const int64_t indnatts = std::stoll(CRUDText(idx_res.get(), i, 11));
        const string indkey_str = CRUDText(idx_res.get(), i, 12);
        const string indclass_str = CRUDText(idx_res.get(), i, 13);
        auto indkeys = ParseIntTokens(indkey_str);
        auto indclasses = ParseIntTokens(indclass_str);
        bool keys_ok = indnatts > 0 && indkeys.size() == static_cast<size_t>(indnatts);
        for (int64_t k : indkeys) {
            if (k <= 0) keys_ok = false;
        }
        bool ops_ok = indclasses.size() == static_cast<size_t>(indnatts);
        for (int64_t op_oid : indclasses) {
            if (default_opclasses.count(op_oid) == 0) ops_ok = false;
        }
        const bool ordinary = relkind == "i" && amname == "btree" && ivalid && iready && no_exprs && no_pred && keys_ok && ops_ok;
        const string catalog_row = "{\"indexrelid\":" + ioid + ",\"indrelid\":" + rel_oid +
                                   ",\"indnatts\":" + std::to_string(indnatts) +
                                   ",\"indisunique\":" + string(iunique ? "true" : "false") +
                                   ",\"indisprimary\":" + string(iprimary ? "true" : "false") +
                                   ",\"indisvalid\":" + string(ivalid ? "true" : "false") +
                                   ",\"indisready\":" + string(iready ? "true" : "false") +
                                   ",\"indkey\":" + QuoteJSON(indkey_str) +
                                   ",\"indclass\":" + QuoteJSON(indclass_str) + "}";
        index_facts_json += "{\"oid\":" + ioid + ",\"name\":" + QuoteJSON(iname) +
                            ",\"version\":" + QuoteJSON(iversion) +
                            ",\"unique\":" + string(iunique ? "true" : "false") +
                            ",\"primary\":" + string(iprimary ? "true" : "false") +
                            ",\"ordinary\":" + string(ordinary ? "true" : "false") +
                            ",\"catalog_row\":" + QuoteJSON(catalog_row) + "}";
        legacy_indexes.push_back(LegacyIndexInfo{ioid, iunique, iprimary, std::move(indkeys)});
    }
    index_facts_json += "]";

    const string con_sql =
        "SELECT x.oid::pg_catalog.text,x.xmin::pg_catalog.text,"
        "coalesce((SELECT d.objid::pg_catalog.text FROM pg_catalog.pg_depend d "
        "JOIN pg_catalog.pg_index i ON i.indexrelid=d.objid "
        "WHERE d.classid='pg_catalog.pg_class'::regclass AND d.refclassid='pg_catalog.pg_constraint'::regclass "
        "AND d.refobjid=x.oid AND d.deptype='i' ORDER BY d.objid LIMIT 1),'0'),"
        "x.contype::text,x.conrelid::pg_catalog.text,x.confrelid::pg_catalog.text,"
        "x.condeferrable::text,x.condeferred::text," + conislocal_expr + "," + coninhcount_expr + ","
        "x.conname::text,coalesce(x.conkey::text,''),coalesce(x.confkey::text,''),"
        "coalesce(x.confupdtype::text,''),coalesce(x.confdeltype::text,'')," + convalidated_expr + " "
        "FROM pg_catalog.pg_constraint x WHERE x.conrelid=$1::oid OR x.confrelid=$1::oid "
        "ORDER BY x.oid LIMIT 257";
    auto con_res = wrap(PQexecParams(raw, con_sql.c_str(), 1, nullptr, oid_args, nullptr, nullptr, 0));
    if (!con_res || PQresultStatus(con_res.get()) != PGRES_TUPLES_OK) {
        source = SourceError(con_res.get(), GREENPLUM_CRUD_PRODUCT);
        if (error.empty()) error = ErrorState(con_res.get());
        throw IOException("guarded descriptor unavailable");
    }
    string constraint_facts_json = "[";
    const int con_rows = PQntuples(con_res.get());
    for (int i = 0; i < con_rows; i++) {
        if (i > 0) constraint_facts_json += ",";
        const string coid = CRUDText(con_res.get(), i, 0);
        const string cver = CRUDText(con_res.get(), i, 1);
        string cindex_oid = CRUDText(con_res.get(), i, 2);
        const string ctype = CRUDText(con_res.get(), i, 3);
        const string conrelid = CRUDText(con_res.get(), i, 4);
        const string confrelid = CRUDText(con_res.get(), i, 5);
        const bool deferrable = CRUDFlag(con_res.get(), i, 6);
        const bool deferred = CRUDFlag(con_res.get(), i, 7);
        const bool is_local = CRUDFlag(con_res.get(), i, 8);
        const int64_t inhcount = std::stoll(CRUDText(con_res.get(), i, 9));
        const string cname = CRUDText(con_res.get(), i, 10);
        const string conkey_str = CRUDText(con_res.get(), i, 11);
        const string confkey_str = CRUDText(con_res.get(), i, 12);
        const string confupdtype = CRUDText(con_res.get(), i, 13);
        const string confdeltype = CRUDText(con_res.get(), i, 14);
        const bool convalidated = CRUDFlag(con_res.get(), i, 15);
        if (cindex_oid == "0" && (ctype == "p" || ctype == "u") && conrelid == rel_oid) {
            auto conkeys = ParseIntTokens(conkey_str);
            for (const auto &idx : legacy_indexes) {
                if (idx.unique && idx.primary == (ctype == "p") && idx.keys == conkeys) {
                    cindex_oid = idx.oid;
                    break;
                }
            }
        }
        const bool ordinary_key_or_check = (ctype == "p" || ctype == "u" || ctype == "c") && conrelid == rel_oid && confrelid == "0";
        const bool ordinary_fk = ctype == "f" && (conrelid == rel_oid || confrelid == rel_oid) &&
                                 (confupdtype == "a" || confupdtype == "r") &&
                                 (confdeltype == "a" || confdeltype == "r");
        const bool ordinary = (ordinary_key_or_check || ordinary_fk) &&
                              !deferrable && !deferred && convalidated && is_local && inhcount == 0;
        const string catalog_row = "{\"oid\":" + coid + ",\"conname\":" + QuoteJSON(cname) +
                                   ",\"contype\":" + QuoteJSON(ctype) +
                                   ",\"conrelid\":" + conrelid + ",\"confrelid\":" + confrelid +
                                   ",\"confupdtype\":" + QuoteJSON(confupdtype) +
                                   ",\"confdeltype\":" + QuoteJSON(confdeltype) +
                                   ",\"condeferrable\":" + string(deferrable ? "true" : "false") +
                                   ",\"condeferred\":" + string(deferred ? "true" : "false") +
                                   ",\"convalidated\":" + string(convalidated ? "true" : "false") +
                                   ",\"conislocal\":" + string(is_local ? "true" : "false") +
                                   ",\"coninhcount\":" + std::to_string(inhcount) +
                                   ",\"conkey\":" + QuoteJSON(conkey_str) +
                                   ",\"confkey\":" + QuoteJSON(confkey_str) + "}";
        constraint_facts_json += "{\"oid\":" + coid + ",\"version\":" + QuoteJSON(cver) +
                                 ",\"index_oid\":" + cindex_oid + ",\"type\":" + QuoteJSON(ctype) +
                                 ",\"ordinary\":" + string(ordinary ? "true" : "false") +
                                 ",\"catalog_row\":" + QuoteJSON(catalog_row) + "}";
    }
    constraint_facts_json += "]";

    auto col_res = wrap(PQexecParams(raw,
        "SELECT a.attnum::text,a.attname::text,a.atttypid::pg_catalog.text,"
        "COALESCE(tn.nspname,''),COALESCE(t.typname,''),a.atttypmod::text,"
        "a.attnotnull::text,a.attisdropped::text,"
        "(a.atthasdef OR EXISTS(SELECT 1 FROM pg_catalog.pg_attrdef d WHERE d.adrelid=a.attrelid AND d.adnum=a.attnum))::text,"
        "COALESCE(ad.oid::pg_catalog.text,'0'),COALESCE(ad.xmin::pg_catalog.text,''),"
        "COALESCE(ad.adbin::pg_catalog.text,''),"
        "COALESCE((SELECT seq.oid::pg_catalog.text || ':' || seq.xmin::pg_catalog.text "
        "FROM pg_catalog.pg_class seq "
        "WHERE seq.relkind='S' AND EXISTS(SELECT 1 FROM pg_catalog.pg_depend d "
        "WHERE d.classid='pg_catalog.pg_attrdef'::pg_catalog.regclass AND d.objid=ad.oid "
        "AND d.refclassid='pg_catalog.pg_class'::pg_catalog.regclass AND d.refobjid=seq.oid AND d.deptype='n') "
        "AND EXISTS(SELECT 1 FROM pg_catalog.pg_depend d "
        "WHERE d.classid='pg_catalog.pg_class'::pg_catalog.regclass AND d.objid=seq.oid "
        "AND d.refclassid='pg_catalog.pg_class'::pg_catalog.regclass AND d.refobjid=a.attrelid AND d.refobjsubid=a.attnum AND d.deptype='a') "
        "AND pg_catalog.pg_get_expr(ad.adbin,ad.adrelid)='nextval(' || pg_catalog.quote_literal(seq.oid::pg_catalog.regclass::pg_catalog.text) || '::regclass)' LIMIT 1),''),"
        "a.xmin::pg_catalog.text "
        "FROM pg_catalog.pg_attribute a "
        "LEFT JOIN pg_catalog.pg_type t ON t.oid=a.atttypid "
        "LEFT JOIN pg_catalog.pg_attrdef ad ON ad.adrelid=a.attrelid AND ad.adnum=a.attnum "
        "LEFT JOIN pg_catalog.pg_namespace tn ON tn.oid=t.typnamespace "
        "WHERE a.attrelid=$1::oid AND a.attnum>0 ORDER BY a.attnum LIMIT 4097",
        1, nullptr, oid_args, nullptr, nullptr, 0));
    if (!col_res || PQresultStatus(col_res.get()) != PGRES_TUPLES_OK) {
        source = SourceError(col_res.get(), GREENPLUM_CRUD_PRODUCT);
        if (error.empty()) error = ErrorState(col_res.get());
        throw IOException("guarded descriptor unavailable");
    }
    string cols_json = "[";
    const int col_rows = PQntuples(col_res.get());
    for (int i = 0; i < col_rows; i++) {
        if (i > 0) cols_json += ",";
        const string type_oid = CRUDText(col_res.get(), i, 2);
        const string adbin = CRUDText(col_res.get(), i, 11);
        const string const_prefix = "{CONST :consttype " + type_oid + " ";
        const bool ordinary_default = !adbin.empty() && adbin.compare(0, const_prefix.size(), const_prefix) == 0;
        const string seq_def = CRUDText(col_res.get(), i, 12);
        cols_json += "{\"number\":" + CRUDText(col_res.get(), i, 0) +
                     ",\"name\":" + QuoteJSON(CRUDText(col_res.get(), i, 1)) +
                     ",\"type_oid\":" + type_oid +
                     ",\"type_schema\":" + QuoteJSON(CRUDText(col_res.get(), i, 3)) +
                     ",\"type_name\":" + QuoteJSON(CRUDText(col_res.get(), i, 4)) +
                     ",\"type_modifier\":" + CRUDText(col_res.get(), i, 5) +
                     ",\"not_null\":" + string(CRUDFlag(col_res.get(), i, 6) ? "true" : "false") +
                     ",\"dropped\":" + string(CRUDFlag(col_res.get(), i, 7) ? "true" : "false") +
                     ",\"default\":" + string(CRUDFlag(col_res.get(), i, 8) ? "true" : "false") +
                     ",\"default_oid\":" + CRUDText(col_res.get(), i, 9) +
                     ",\"default_version\":" + QuoteJSON(CRUDText(col_res.get(), i, 10)) +
                     ",\"default_expression\":" + QuoteJSON(adbin) +
                     ",\"ordinary_default\":" + string(ordinary_default ? "true" : "false");
        if (!seq_def.empty()) {
            cols_json += ",\"sequence_default\":" + QuoteJSON(seq_def);
        }
        cols_json += ",\"identity\":\"\",\"generated\":\"\",\"version\":" + QuoteJSON(CRUDText(col_res.get(), i, 13)) +
                     ",\"collation_oid\":0,\"collation_schema\":\"\",\"collation_name\":\"\",\"collation_version\":\"\",\"collation_deterministic\":false}";
    }
    cols_json += "]";

    string out = "{";
    out += "\"product\":" + QuoteJSON(GREENPLUM_CRUD_PRODUCT);
    out += ",\"product_facts\":" + QuoteJSON(product_facts);
    out += ",\"database\":" + QuoteJSON(CRUDText(rel.get(), 0, 0));
    out += ",\"database_oid\":" + CRUDText(rel.get(), 0, 1);
    out += ",\"schema\":" + QuoteJSON(CRUDText(rel.get(), 0, 2));
    out += ",\"table\":" + QuoteJSON(CRUDText(rel.get(), 0, 3));
    out += ",\"relation_oid\":" + rel_oid;
    out += ",\"namespace_oid\":" + CRUDText(rel.get(), 0, 5);
    out += ",\"row_type_oid\":" + CRUDText(rel.get(), 0, 6);
    out += ",\"relation_version\":" + QuoteJSON(CRUDText(rel.get(), 0, 7));
    out += ",\"kind\":" + QuoteJSON(CRUDText(rel.get(), 0, 8));
    out += ",\"persistence\":" + QuoteJSON(CRUDText(rel.get(), 0, 9));
    out += ",\"partition\":false,\"row_security\":false,\"force_row_security\":false";
    out += ",\"inheritance\":" + string(CRUDFlag(rel.get(), 0, 10) ? "true" : "false");
    out += ",\"constraints\":" + string(con_rows > 0 ? "true" : "false");
    out += ",\"indexes\":" + string(idx_rows > 0 ? "true" : "false");
    out += ",\"constraint_facts\":" + constraint_facts_json;
    out += ",\"index_facts\":" + index_facts_json;
    out += ",\"triggers\":" + string(has_triggers ? "true" : "false");
    out += ",\"rules\":" + string(CRUDFlag(rel.get(), 0, 11) ? "true" : "false");
    out += ",\"columns\":" + cols_json + "}";
    if (out.size() > 1048576) {
        error = "54000";
        throw IOException("guarded descriptor exceeded size limit");
    }
    return out;
}
static void Scan(ClientContext &ctx, TableFunctionInput &in, DataChunk &out) {
    auto &state = in.global_state->Cast<State>(); if (state.done) return; state.done = true;
    auto &d = in.bind_data->Cast<Data>();
    string status = "CONFIRMED_NOT_EXECUTED", error, stage = "source_metadata", version, descriptor;
    GuardedSourceError source;
    int64_t affected = -1;
    string returned_rows="[";
    bool sent = false, finished = false;
    PostgresPoolConnection pooled;
    unique_ptr<GuardedCRUDDeadline> deadline;
    try {
        if (ctx.IsInterrupted()) throw InterruptException();
        pooled = d.catalog.GetConnectionPool().GetConnection();
        auto &con = pooled.GetConnection(); auto raw = con.GetConn();
        deadline = make_uniq<GuardedCRUDDeadline>(ctx, PQsocket(raw));
        // No state from a query transaction is borrowed or committed.
        if (PQtransactionStatus(raw) != PQTRANS_IDLE) throw IOException("guarded PostgreSQL connection is not idle");
        auto reset = Wrap(PQexec(raw, "DISCARD ALL")); if (!OK(reset.get())) { source = SourceError(reset.get(), d.product); error = ErrorState(reset.get()); throw IOException("guarded reset failed"); }
        auto identity = Wrap(PQexec(raw, "SELECT current_setting('server_version'),version(),current_setting('transaction_read_only'),current_setting('server_version_num')"));
        if (!identity || PQresultStatus(identity.get()) != PGRES_TUPLES_OK || PQntuples(identity.get()) != 1 ||
            string(PQgetvalue(identity.get(),0,2)) != "off") {
            source = SourceError(identity.get(), d.product);
            throw IOException("guarded identity unavailable");
        }
        int server_version_num = std::stoi(PQgetvalue(identity.get(), 0, 3));
        string identity_text = PQgetvalue(identity.get(),0,1);
        if ((d.product == POSTGRES_CRUD_PRODUCT && (identity_text.find("PostgreSQL ") != 0 || identity_text.find("Greenplum") != string::npos)) ||
            (d.product == GREENPLUM_CRUD_PRODUCT && (identity_text.find("PostgreSQL ") != 0 || identity_text.find("(Greenplum Database ") == string::npos)) ||
            (d.product == KINGBASE_CRUD_PRODUCT && identity_text.find("KingbaseES ") != 0))
            throw IOException("guarded source product mismatch");
        if (d.returning && d.product == GREENPLUM_CRUD_PRODUCT && server_version_num < 90400) {
            error = "0A000";
            throw IOException("INSERT RETURNING is unsupported on legacy Greenplum");
        }
        version = d.product == POSTGRES_CRUD_PRODUCT ? string(PQgetvalue(identity.get(),0,0)) : identity_text;
        if (d.execute && version != d.version) throw IOException("guarded backend changed");
        auto begin = Wrap(PQexec(raw, "BEGIN ISOLATION LEVEL READ COMMITTED")); if (!OK(begin.get())) { source = SourceError(begin.get(), d.product); error = ErrorState(begin.get()); throw IOException("guarded begin failed"); }
        string settings_sql = "SET LOCAL search_path=pg_catalog; SET LOCAL statement_timeout='25s'; " + string(server_version_num >= 90300 ? "SET LOCAL lock_timeout='5s'; " : "") + "SET LOCAL timezone='UTC'; SET LOCAL client_encoding='UTF8'; SET LOCAL datestyle='ISO,YMD'; SET LOCAL standard_conforming_strings=on";
        if (d.product != GREENPLUM_CRUD_PRODUCT) settings_sql += "; SET LOCAL row_security=on";
        auto settings = Wrap(PQexec(raw, settings_sql.c_str()));
        if (!OK(settings.get())) { source = SourceError(settings.get(), d.product); error = ErrorState(settings.get()); throw IOException("guarded settings failed"); }
        if (d.execute) {
            const string lock_prefix = server_version_num >= 80400 ? "LOCK TABLE ONLY " : "LOCK TABLE ";
            auto lock = Wrap(PQexec(raw, (lock_prefix + KeywordHelper::WriteQuoted(d.schema, '"') + "." + KeywordHelper::WriteQuoted(d.table, '"') + " IN SHARE UPDATE EXCLUSIVE MODE").c_str()));
            if (!OK(lock.get())) { source = SourceError(lock.get(), d.product); error = ErrorState(lock.get()); throw IOException("guarded lock failed"); }
            stage = "source_prepare";
            auto prepare = Wrap(PQprepare(raw, "fqe_guarded_statement", d.sql.c_str(), 0, nullptr));
            if (!OK(prepare.get())) { source = SourceError(prepare.get(), d.product); error = ErrorState(prepare.get()); throw IOException("guarded prepare failed"); }
            vector<string> text; text.reserve(d.params.size());
            for (auto &v : d.params) { text.push_back(v.IsNull() ? "" : v.ToString()); if (text.back().find('\0') != string::npos) throw IOException("unsupported text encoding"); }
            vector<const char *> params; for (idx_t i=0;i<d.params.size();i++) params.push_back(d.params[i].IsNull()?nullptr:text[i].c_str());
            auto bound = Wrap(PQfqeBindPortal(raw, params.size(), params.data()));
            if (!OK(bound.get()) || PQnfields(bound.get()) != (d.returning?1:0) ||
                (d.returning && (string(PQfname(bound.get(),0))!=d.returning_name || PQftype(bound.get(),0)!=d.returning_oid))) { source = SourceError(bound.get(), d.product); error = ErrorState(bound.get()); throw IOException("guarded portal unavailable"); }
        }
        if (d.product == GREENPLUM_CRUD_PRODUCT && server_version_num < 90400) {
            descriptor = BuildLegacyGreenplumCRUDDescriptor(raw, d.schema, d.table, source, error);
        } else {
            const char *args[] = {d.schema.c_str(),d.table.c_str()};
            auto metadata_sql = PostgresFamilyMetadataSQL(d.product);
            auto meta = Wrap(PQexecParams(raw,metadata_sql.c_str(),2,nullptr,args,nullptr,nullptr,0));
            if (!meta || PQresultStatus(meta.get()) != PGRES_TUPLES_OK || PQntuples(meta.get()) != 1 || PQgetisnull(meta.get(),0,0)) { source=SourceError(meta.get(), d.product); throw IOException("guarded descriptor unavailable"); }
            descriptor = PQgetvalue(meta.get(),0,0);
        }
        if (d.execute) {
            stage = "source_descriptor";
            if (descriptor != d.expected) { error = "0A000"; throw IOException("guarded descriptor changed"); }
            if (ctx.IsInterrupted()) { error = "57014"; throw InterruptException(); }
            stage = "source_execute"; sent = true;
            auto result = Wrap(PQfqeExecutePortal(raw));
            if (!result || PQresultStatus(result.get())!=(d.returning?PGRES_TUPLES_OK:PGRES_COMMAND_OK)) { source = SourceError(result.get(), d.product); error = ErrorState(result.get()); throw IOException("guarded execution failed"); }
            auto rows = PQcmdTuples(result.get()); if (!rows || !*rows) throw IOException("guarded count unavailable");
            affected = std::stoll(rows);
            if (d.returning) {
                if (PQnfields(result.get())!=1 || PQntuples(result.get())!=affected || affected<0 || affected>4096) { error="54000";throw IOException("returned rows exceed contract"); }
                for(int i=0;i<PQntuples(result.get());i++) {
                    if(i) returned_rows+=",";
                    returned_rows+="[";
                    if(PQgetisnull(result.get(),i,0)) returned_rows+="null";
                    else {
                        auto len=PQgetlength(result.get(),i,0);if(len<0 || len>64) { error="54000";throw IOException("returned identifier too large"); }
                        string value(PQgetvalue(result.get(),i,0),len);
                        if(value.find_first_not_of("0123456789abcdefABCDEF-")!=string::npos) { error="22021";throw IOException("returned identifier encoding unsupported"); }
                        returned_rows+="\""+value+"\"";
                    }
                    returned_rows+="]";
                }
                returned_rows+="]";
            }
            stage = "source_commit"; status = "COMMIT_STATUS_UNKNOWN"; finished = true;
            auto commit = Wrap(PQexec(raw,"COMMIT"));
            if (!OK(commit.get()) || string(PQcmdStatus(commit.get())) != "COMMIT") {
                source = SourceError(commit.get(), d.product); error = ErrorState(commit.get());
            } else { status = "COMMITTED"; stage.clear(); }
        }
        if (!d.execute) {
            auto rollback = Wrap(PQexec(raw,"ROLLBACK")); if (!OK(rollback.get())) throw IOException("guarded cleanup failed");
            finished = true; stage.clear();
        }
    } catch (...) {
        if (error.empty()) error = ctx.IsInterrupted() ? "57014" : "08006";
    }
    if (pooled.HasConnection()) {
        auto &con = pooled.GetConnection();
        if (!finished && con.IsOpen()) {
            auto rollback = Wrap(PQexec(con.GetConn(),"ROLLBACK"));
            if (OK(rollback.get()) && PQstatus(con.GetConn()) == CONNECTION_OK) {
                if (sent) status = "CONFIRMED_ROLLED_BACK";
            } else { if (sent) status = "COMMIT_STATUS_UNKNOWN"; }
        }
        // Dedicated guarded sessions are never returned with local GUC/portal state.
        deadline.reset(); // Keep cleanup bounded; stop/join before the socket can be reused.
        con.Close();
    }
    if (d.diagnostics) out.SetValue(6 + (d.returning ? 1 : 0), 0, Value(source.JSON()));
    out.SetValue(0,0,Value(status)); out.SetValue(1,0,Value::BIGINT(affected)); out.SetValue(2,0,Value(error));
    out.SetValue(3,0,Value(stage)); out.SetValue(4,0,Value(version)); out.SetValue(5,0,Value(descriptor));
    if(d.returning) out.SetValue(6,0,Value(status=="COMMITTED"?returned_rows:""));
    out.SetChildCardinality(1);
}
}
void RegisterPostgresGuardedCRUD(ExtensionLoader &loader) {
    for (auto &product : {POSTGRES_CRUD_PRODUCT, GREENPLUM_CRUD_PRODUCT, KINGBASE_CRUD_PRODUCT}) {
        TableFunction returning(Identifier(string(product) + "_guarded_insert_returning"),vector<LogicalType>(6,LogicalType::VARCHAR),Scan,Bind,Init);
        returning.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
            options.Add("params", LogicalType::ANY)
                   .Add("returning_name", LogicalType::VARCHAR)
                   .Add("returning_oid", LogicalType::BIGINT)
                   .Add("source_diagnostics", LogicalType::BOOLEAN);
        });
        loader.RegisterFunction(returning);
        TableFunction metadata(Identifier(string(product) + "_crud_metadata"),{LogicalType::VARCHAR,LogicalType::VARCHAR,LogicalType::VARCHAR},Scan,Bind,Init);
        metadata.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
            options.Add("source_diagnostics", LogicalType::BOOLEAN);
        });
        loader.RegisterFunction(metadata);
        TableFunction exec(Identifier(string(product) + "_guarded_mutation"),vector<LogicalType>(6,LogicalType::VARCHAR),Scan,Bind,Init);
        exec.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
            options.Add("source_diagnostics", LogicalType::BOOLEAN)
                   .Add("params", LogicalType::ANY);
        });
        loader.RegisterFunction(exec);
    }
}
}
