#include "duckdb.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "guarded_crud_deadline.hpp"
#include "postgres_family_metadata.hpp"
#include "storage/postgres_catalog.hpp"

namespace duckdb {
namespace {
struct DDLMetadataData : TableFunctionData {
  PostgresCatalog &catalog;
  string product, schema, name, kind;
  bool describe;
  DDLMetadataData(PostgresCatalog &c, string p, bool d)
      : catalog(c), product(std::move(p)), describe(d) {}
};
struct DDLMetadataState : GlobalTableFunctionState {
  bool done = false;
};
static unique_ptr<GlobalTableFunctionState> Init(ClientContext &,
                                                 TableFunctionInitInput &) {
  return make_uniq<DDLMetadataState>();
}
static unique_ptr<FunctionData> Bind(ClientContext &ctx,
                                     TableFunctionBindInput &in,
                                     vector<LogicalType> &types,
                                     vector<Identifier> &names) {
  for (auto &v : in.inputs)
    if (v.IsNull())
      throw BinderException("DDL metadata input is incomplete");
  auto db = DatabaseManager::Get(ctx).GetDatabase(
      ctx, Identifier(in.inputs[0].GetValue<string>()));
  if (!db || db->GetCatalog().GetCatalogType() != "postgres")
    throw BinderException("DDL metadata catalog is unavailable");
  const auto &function_name = in.table_function.GetName().GetIdentifierName();
  auto product = function_name.substr(0, function_name.find('_'));
  if (product != POSTGRES_CRUD_PRODUCT && product != GREENPLUM_CRUD_PRODUCT &&
      product != KINGBASE_CRUD_PRODUCT)
    throw BinderException("DDL metadata product is unavailable");
  auto data = make_uniq<DDLMetadataData>(
      db->GetCatalog().Cast<PostgresCatalog>(), std::move(product),
      in.inputs.size() == 4);
  data->schema = in.inputs[1].GetValue<string>();
  if (data->describe) {
    data->kind = in.inputs[2].GetValue<string>();
    data->name = in.inputs[3].GetValue<string>();
  }
  for (auto &v : {data->schema, data->name})
    if (v.size() > 256 || v.find('\0') != string::npos)
      throw BinderException("DDL metadata identifier is invalid");
  if (data->schema.empty() ||
      (data->describe && (data->name.empty() ||
                          (data->kind != "table" && data->kind != "index"))))
    throw BinderException("DDL metadata target is invalid");
  names = {"sqlstate", "stage", "document"};
  types = vector<LogicalType>(3, LogicalType::VARCHAR);
  return std::move(data);
}
static const char *CapabilitiesSQL = R"SQL(
SELECT pg_catalog.json_build_object(
 'contract_version',1,'product','postgres','source_version',pg_catalog.current_setting('server_version'),
 'database',pg_catalog.current_database(),'database_identity',d.oid::text,'schema', $1::text,
 'namespace_identity',coalesce(n.oid::text,''),'namespace_present',n.oid IS NOT NULL,
 'source_read_only',pg_catalog.current_setting('transaction_read_only')='on',
 'session_identity',pg_catalog.json_build_object('user',current_user,'encoding',pg_catalog.current_setting('server_encoding'),
   'collation',d.datcollate,'ctype',d.datctype,'standard_strings',pg_catalog.current_setting('standard_conforming_strings')),
 'namespace_usage',CASE WHEN n.oid IS NULL THEN false ELSE pg_catalog.has_schema_privilege(n.oid,'USAGE') END,
 'namespace_create',CASE WHEN n.oid IS NULL THEN false ELSE pg_catalog.has_schema_privilege(n.oid,'CREATE') END,
 'visibility','CATALOG_READ','executor_available',false,'identity_protection','UNVERIFIED')::text
FROM pg_catalog.pg_database d LEFT JOIN pg_catalog.pg_namespace n ON n.nspname=$1 WHERE d.datname=pg_catalog.current_database()
)SQL";
// A bounded observation, deliberately NOT an execution identity/DDL lock proof.
// Presence is exact, but this first snapshot does not certify all dependencies.
static const char *DescribeSQL = R"SQL(
SELECT pg_catalog.json_build_object(
 'contract_version',1,'product','postgres','source_version',pg_catalog.current_setting('server_version'),
 'database',pg_catalog.current_database(),'database_identity',d.oid::text,'schema',$1::text,'name',$2::text,'kind',$3::text,
 'namespace_identity',coalesce(n.oid::text,''),'namespace_present',n.oid IS NOT NULL,
 'presence',CASE WHEN c.oid IS NULL THEN 'ABSENT' ELSE 'PRESENT' END,
 'object_identity',coalesce(c.oid::text,''),'observed_kind',coalesce(c.relkind::text,''),
 'owning_table',coalesce(t.relname,''),'table_identity',coalesce(t.oid::text,''),
 'metadata_complete',false,'identity_protection','UNVERIFIED',
 'columns',coalesce((SELECT pg_catalog.json_agg(x ORDER BY x.attnum) FROM (
   SELECT a.attnum,a.attname,a.atttypid::text,a.atttypmod,a.attnotnull,a.attisdropped,a.attidentity,a.attgenerated,a.attcollation::text
   FROM pg_catalog.pg_attribute a WHERE a.attrelid=coalesce(t.oid,c.oid) AND a.attnum>0 ORDER BY a.attnum LIMIT 257
 )x),'[]'::json),
 'indexes',coalesce((SELECT pg_catalog.json_agg(x ORDER BY x.indexrelid) FROM (
   SELECT i.indexrelid::text,i.indrelid::text,i.indisunique,i.indisprimary,i.indisvalid,i.indisready,i.indkey::text,
          i.indcollation::text,i.indclass::text,i.indoption::text
   FROM pg_catalog.pg_index i WHERE i.indrelid=coalesce(t.oid,c.oid) ORDER BY i.indexrelid LIMIT 257
 )x),'[]'::json),
 'constraints',coalesce((SELECT pg_catalog.json_agg(x ORDER BY x.oid) FROM (
   SELECT k.oid::text,k.conname,k.contype::text,k.conrelid::text,k.confrelid::text,k.conindid::text,k.conkey,k.confkey
   FROM pg_catalog.pg_constraint k WHERE k.conrelid=coalesce(t.oid,c.oid) OR k.confrelid=coalesce(t.oid,c.oid)
   ORDER BY k.oid LIMIT 257
 )x),'[]'::json))::text
FROM pg_catalog.pg_database d
LEFT JOIN pg_catalog.pg_namespace n ON n.nspname=$1
LEFT JOIN pg_catalog.pg_class c ON c.relnamespace=n.oid AND c.relname=$2
LEFT JOIN pg_catalog.pg_index ix ON ix.indexrelid=c.oid AND $3='index'
LEFT JOIN pg_catalog.pg_class t ON t.oid=ix.indrelid
WHERE d.datname=pg_catalog.current_database()
)SQL";
static string BuildUnifiedCapabilitiesSQL(const string &product) {
  const string mode_expr =
      product == KINGBASE_CRUD_PRODUCT
          ? ",'mode',pg_catalog.current_setting('database_mode')"
          : "";
  return "SELECT pg_catalog.json_build_object("
         "'contract_version',1,'product',$2::text,'source_version',pg_catalog.current_setting('server_version'),"
         "'database',pg_catalog.current_database(),'database_identity',d.oid::text,'server_identity',$3::text,'schema',$1::text,"
         "'namespace_identity',coalesce(n.oid::text,''),'namespace_present',n.oid IS NOT NULL,"
         "'source_read_only',pg_catalog.current_setting('transaction_read_only')='on',"
         "'session_identity',pg_catalog.json_build_object('user',current_user,'encoding',pg_catalog.current_setting('server_encoding'),"
         "'collation',d.datcollate,'ctype',d.datctype,'standard_strings',pg_catalog.current_setting('standard_conforming_strings')" +
         mode_expr +
         "),"
         "'namespace_usage',CASE WHEN n.oid IS NULL THEN false ELSE pg_catalog.has_schema_privilege(n.oid,'USAGE') END,"
         "'namespace_create',CASE WHEN n.oid IS NULL THEN false ELSE pg_catalog.has_schema_privilege(n.oid,'CREATE') END,"
         "'visibility','CATALOG_READ','executor_available',false,'identity_protection','UNVERIFIED')::text "
         "FROM pg_catalog.pg_database d LEFT JOIN pg_catalog.pg_namespace n ON n.nspname=$1 WHERE d.datname=pg_catalog.current_database()";
}
static string BuildUnifiedDescribeSQL(bool has_attidentity, bool has_attgenerated) {
  const string id_expr = has_attidentity ? "a.attidentity::text AS attidentity" : "''::text AS attidentity";
  const string gen_expr = has_attgenerated ? "a.attgenerated::text AS attgenerated" : "''::text AS attgenerated";
  return "SELECT pg_catalog.json_build_object("
         "'contract_version',1,'product',$4::text,'source_version',pg_catalog.current_setting('server_version'),"
         "'database',pg_catalog.current_database(),'database_identity',d.oid::text,'server_identity',$5::text,'schema',$1::text,'name',$2::text,'kind',$3::text,"
         "'namespace_identity',coalesce(n.oid::text,''),'namespace_present',n.oid IS NOT NULL,"
         "'presence',CASE WHEN c.oid IS NULL THEN 'ABSENT' ELSE 'PRESENT' END,"
         "'object_identity',coalesce(c.oid::text,''),'observed_kind',coalesce(c.relkind::text,''),"
         "'owning_table',coalesce(t.relname,''),'table_identity',coalesce(t.oid::text,''),"
         "'metadata_complete',false,'identity_protection','UNVERIFIED',"
         "'columns',coalesce((SELECT pg_catalog.json_agg(x ORDER BY x.attnum) FROM ("
         "  SELECT a.attnum,a.attname,a.atttypid::text,a.atttypmod,a.attnotnull,a.attisdropped," + id_expr + "," + gen_expr + ",a.attcollation::text"
         "  FROM pg_catalog.pg_attribute a WHERE a.attrelid=coalesce(t.oid,c.oid) AND a.attnum>0 ORDER BY a.attnum LIMIT 257"
         ")x),'[]'::json),"
         "'indexes',coalesce((SELECT pg_catalog.json_agg(x ORDER BY x.indexrelid) FROM ("
         "  SELECT i.indexrelid::text,i.indrelid::text,i.indisunique,i.indisprimary,i.indisvalid,i.indisready,i.indkey::text,"
         "         i.indcollation::text,i.indclass::text,i.indoption::text"
         "  FROM pg_catalog.pg_index i WHERE i.indrelid=coalesce(t.oid,c.oid) ORDER BY i.indexrelid LIMIT 257"
         ")x),'[]'::json),"
         "'constraints',coalesce((SELECT pg_catalog.json_agg(x ORDER BY x.oid) FROM ("
         "  SELECT k.oid::text,k.conname,k.contype::text,k.conrelid::text,k.confrelid::text,k.conindid::text,k.conkey,k.confkey"
         "  FROM pg_catalog.pg_constraint k WHERE k.conrelid=coalesce(t.oid,c.oid) OR k.confrelid=coalesce(t.oid,c.oid)"
         "  ORDER BY k.oid LIMIT 257"
         ")x),'[]'::json))::text "
         "FROM pg_catalog.pg_database d "
         "LEFT JOIN pg_catalog.pg_namespace n ON n.nspname=$1 "
         "LEFT JOIN pg_catalog.pg_class c ON c.relnamespace=n.oid AND c.relname=$2 "
         "LEFT JOIN pg_catalog.pg_index ix ON ix.indexrelid=c.oid AND $3='index' "
         "LEFT JOIN pg_catalog.pg_class t ON t.oid=ix.indrelid "
         "WHERE d.datname=pg_catalog.current_database()";
}
static bool MetadataFlag(PGresult *r, int row, int col) {
  if (!r || PQgetisnull(r, row, col))
    return false;
  const char *v = PQgetvalue(r, row, col);
  return v && (*v == 't' || *v == '1' || strcmp(v, "true") == 0);
}
static string MetadataText(PGresult *r, int row, int col) {
  if (!r || PQgetisnull(r, row, col))
    return "";
  const char *v = PQgetvalue(r, row, col);
  return v ? string(v) : "";
}
static string QuoteJSON(const string &s) {
  static const char *hex = "0123456789abcdef";
  string out = "\"";
  for (unsigned char c : s) {
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\b':
      out += "\\b";
      break;
    case '\f':
      out += "\\f";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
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
static string FormatPGInt2ArrayJSON(const string &raw) {
  if (raw.empty())
    return "null";
  if (raw.size() < 2 || raw.front() != '{' || raw.back() != '}')
    return "null";
  string out = "[";
  bool first = true;
  size_t i = 1;
  const size_t end = raw.size() - 1;
  while (i < end) {
    while (i < end && (raw[i] == ',' || raw[i] == ' '))
      i++;
    if (i >= end)
      break;
    size_t j = i;
    while (j < end && raw[j] != ',')
      j++;
    string token = raw.substr(i, j - i);
    while (!token.empty() && token.back() == ' ')
      token.pop_back();
    size_t pos = (!token.empty() && token[0] == '-') ? 1 : 0;
    if (pos >= token.size() || token.find_first_not_of("0123456789", pos) != string::npos)
      return "null";
    if (!first)
      out += ",";
    first = false;
    out += token;
    i = j + 1;
  }
  out += "]";
  return out;
}
static void Scan(ClientContext &ctx, TableFunctionInput &in, DataChunk &out) {
  auto &state = in.global_state->Cast<DDLMetadataState>();
  if (state.done)
    return;
  state.done = true;
  auto &d = in.bind_data->Cast<DDLMetadataData>();
  string error, stage = "source_identity", document;
  PostgresPoolConnection pooled;
  unique_ptr<GuardedCRUDDeadline> deadline;
  using Result = unique_ptr<PGresult, decltype(&PQclear)>;
  auto wrap = [](PGresult *r) { return Result(r, PQclear); };
  try {
    if (ctx.IsInterrupted())
      throw InterruptException();
    pooled = d.catalog.GetConnectionPool().GetConnection();
    auto &con = pooled.GetConnection();
    auto raw = con.GetConn();
    deadline = make_uniq<GuardedCRUDDeadline>(ctx, PQsocket(raw), 5);
    if (PQtransactionStatus(raw) != PQTRANS_IDLE)
      throw IOException("DDL metadata session is not idle");
    auto identity = wrap(PQexec(raw, "SELECT pg_catalog.version()"));
    if (!identity || PQresultStatus(identity.get()) != PGRES_TUPLES_OK ||
        PQntuples(identity.get()) != 1)
      throw IOException("DDL metadata identity unavailable");
    string ver = PQgetvalue(identity.get(), 0, 0);
    bool is_greenplum = ver.find("Greenplum") != string::npos;
    bool is_kingbase = ver.find("Kingbase") != string::npos;
    if (!is_kingbase) {
      auto mode_probe =
          wrap(PQexec(raw, "SELECT 1 FROM pg_catalog.pg_settings WHERE name='database_mode'"));
      if (mode_probe && PQresultStatus(mode_probe.get()) == PGRES_TUPLES_OK &&
          PQntuples(mode_probe.get()) == 1)
        is_kingbase = true;
    }
    const bool identity_ok =
        d.product == GREENPLUM_CRUD_PRODUCT
            ? (ver.find("PostgreSQL ") == 0 && is_greenplum)
            : (d.product == KINGBASE_CRUD_PRODUCT
                   ? is_kingbase
                   : (ver.find("PostgreSQL ") == 0 && !is_greenplum && !is_kingbase));
    if (!identity_ok) {
      error = "0A000";
      throw IOException("DDL metadata adapter unavailable");
    }
    // Read-only, fixed metadata SQL. No user DDL, no resets/commits of a
    // borrowed transaction.
    stage = "source_metadata";
    auto probe = wrap(PQexec(raw,
        "SELECT "
        "EXISTS(SELECT 1 FROM pg_catalog.pg_proc p JOIN pg_catalog.pg_namespace n ON n.oid=p.pronamespace WHERE n.nspname='pg_catalog' AND p.proname='pg_control_system'),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_attribute'::regclass AND attname='attidentity' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_attribute'::regclass AND attname='attgenerated' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_proc p JOIN pg_catalog.pg_namespace n ON n.oid=p.pronamespace WHERE n.nspname='pg_catalog' AND p.proname='json_build_object'),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_proc p JOIN pg_catalog.pg_namespace n ON n.oid=p.pronamespace WHERE n.nspname='pg_catalog' AND p.proname='json_agg'),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_database'::regclass AND attname='datcollate' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_attribute'::regclass AND attname='attcollation' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_constraint'::regclass AND attname='conindid' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_class c JOIN pg_catalog.pg_namespace n ON n.oid=c.relnamespace JOIN pg_catalog.pg_attribute a ON a.attrelid=c.oid WHERE n.nspname='pg_catalog' AND c.relname='gp_segment_configuration' AND a.attname='datadir' AND NOT a.attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_class c JOIN pg_catalog.pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname='pg_catalog' AND c.relname='gp_segment_configuration'),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_index'::regclass AND attname='indcollation' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_index'::regclass AND attname='indoption' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_index'::regclass AND attname='indisvalid' AND NOT attisdropped),"
        "EXISTS(SELECT 1 FROM pg_catalog.pg_attribute WHERE attrelid='pg_catalog.pg_index'::regclass AND attname='indisready' AND NOT attisdropped)"));
    if (!probe || PQresultStatus(probe.get()) != PGRES_TUPLES_OK || PQntuples(probe.get()) != 1)
      throw IOException("DDL metadata capability probe unavailable");
    const bool has_control_system = MetadataFlag(probe.get(), 0, 0);
    const bool has_attidentity = MetadataFlag(probe.get(), 0, 1);
    const bool has_attgenerated = MetadataFlag(probe.get(), 0, 2);
    const bool has_json_build_object = MetadataFlag(probe.get(), 0, 3);
    const bool has_json_agg = MetadataFlag(probe.get(), 0, 4);
    const bool has_datcollate = MetadataFlag(probe.get(), 0, 5);
    const bool has_attcollation = MetadataFlag(probe.get(), 0, 6);
    const bool has_conindid = MetadataFlag(probe.get(), 0, 7);
    const bool has_gp_seg_datadir = MetadataFlag(probe.get(), 0, 8);
    const bool has_gp_seg_config = MetadataFlag(probe.get(), 0, 9);
    const bool has_indcollation = MetadataFlag(probe.get(), 0, 10);
    const bool has_indoption = MetadataFlag(probe.get(), 0, 11);
    const bool has_indisvalid = MetadataFlag(probe.get(), 0, 12);
    const bool has_indisready = MetadataFlag(probe.get(), 0, 13);
    const bool modern_catalog =
        has_json_build_object && has_json_agg && has_datcollate && has_attcollation && has_conindid &&
        (d.product != GREENPLUM_CRUD_PRODUCT || has_control_system || has_gp_seg_datadir);
    const bool legacy_greenplum_catalog =
        d.product == GREENPLUM_CRUD_PRODUCT && !modern_catalog &&
        (has_control_system || has_gp_seg_datadir || has_gp_seg_config);
    if (!modern_catalog && !legacy_greenplum_catalog) {
      stage = "source_capability";
      error = "0A000";
      throw IOException("DDL source catalog capabilities are unsupported");
    }

    Result result(nullptr, PQclear);
    if (d.product == POSTGRES_CRUD_PRODUCT) {
      string query_sql = d.describe ? DescribeSQL : CapabilitiesSQL;
      if (d.describe) {
        if (!has_attidentity) {
          query_sql = StringUtil::Replace(query_sql, "a.attidentity", "''::pg_catalog.text AS attidentity");
        }
        if (!has_attgenerated) {
          query_sql = StringUtil::Replace(query_sql, "a.attgenerated", "''::pg_catalog.text AS attgenerated");
        }
      }
      const char *args[] = {d.schema.c_str(), d.name.c_str(), d.kind.c_str()};
      result = wrap(
          PQexecParams(raw, query_sql.c_str(),
                       d.describe ? 3 : 1, nullptr, args, nullptr, nullptr, 0));
    } else {
      string server_identity;
      if (has_control_system) {
        auto srv = wrap(PQexec(raw, "SELECT system_identifier::text FROM pg_catalog.pg_control_system()"));
        if (!srv || PQresultStatus(srv.get()) != PGRES_TUPLES_OK || PQntuples(srv.get()) != 1 || PQgetisnull(srv.get(), 0, 0))
          throw IOException("DDL server identity unavailable");
        server_identity = PQgetvalue(srv.get(), 0, 0);
      } else if (has_gp_seg_datadir) {
        auto srv = wrap(PQexec(raw, "SELECT dbid::text || ':' || hostname || ':' || port::text || ':' || datadir FROM pg_catalog.gp_segment_configuration WHERE content=-1 AND role='p'"));
        if (!srv || PQresultStatus(srv.get()) != PGRES_TUPLES_OK || PQntuples(srv.get()) != 1 || PQgetisnull(srv.get(), 0, 0))
          throw IOException("DDL server identity unavailable");
        server_identity = PQgetvalue(srv.get(), 0, 0);
      } else if (has_gp_seg_config) {
        auto srv = wrap(PQexec(raw, "SELECT dbid::text || ':' || hostname || ':' || port::text FROM pg_catalog.gp_segment_configuration WHERE content=-1 AND role='p'"));
        if (!srv || PQresultStatus(srv.get()) != PGRES_TUPLES_OK || PQntuples(srv.get()) != 1 || PQgetisnull(srv.get(), 0, 0))
          throw IOException("DDL server identity unavailable");
        server_identity = PQgetvalue(srv.get(), 0, 0);
      }
      if (server_identity.empty())
        throw IOException("DDL server identity unavailable");
      if (modern_catalog) {
        if (d.describe) {
          const string sql = BuildUnifiedDescribeSQL(has_attidentity, has_attgenerated);
          const char *args[] = {d.schema.c_str(), d.name.c_str(), d.kind.c_str(), d.product.c_str(), server_identity.c_str()};
          result = wrap(PQexecParams(raw, sql.c_str(), 5, nullptr, args, nullptr, nullptr, 0));
        } else {
          const string sql = BuildUnifiedCapabilitiesSQL(d.product);
          const char *args[] = {d.schema.c_str(), d.product.c_str(), server_identity.c_str()};
          result = wrap(PQexecParams(raw, sql.c_str(), 3, nullptr, args, nullptr, nullptr, 0));
        }
      } else if (!d.describe) {
        const string collate_expr =
            has_datcollate ? "d.datcollate::text" : "pg_catalog.current_setting('lc_collate')";
        const string ctype_expr =
            has_datcollate ? "d.datctype::text" : "pg_catalog.current_setting('lc_ctype')";
        const string cap_sql =
            "SELECT pg_catalog.current_setting('server_version'),"
            "pg_catalog.current_database(),"
            "d.oid::text,"
            "coalesce(n.oid::text,''),"
            "(n.oid IS NOT NULL)::text,"
            "(pg_catalog.current_setting('transaction_read_only')='on')::text,"
            "current_user::text,"
            "pg_catalog.current_setting('server_encoding')," +
            collate_expr + "," + ctype_expr + ","
            "pg_catalog.current_setting('standard_conforming_strings'),"
            "(CASE WHEN n.oid IS NULL THEN false ELSE pg_catalog.has_schema_privilege(n.oid,'USAGE') END)::text,"
            "(CASE WHEN n.oid IS NULL THEN false ELSE pg_catalog.has_schema_privilege(n.oid,'CREATE') END)::text "
            "FROM pg_catalog.pg_database d "
            "LEFT JOIN pg_catalog.pg_namespace n ON n.nspname=$1 "
            "WHERE d.datname=pg_catalog.current_database()";
        const char *args[] = {d.schema.c_str()};
        auto cap_res = wrap(PQexecParams(raw, cap_sql.c_str(), 1, nullptr, args, nullptr, nullptr, 0));
        if (!cap_res || PQresultStatus(cap_res.get()) != PGRES_TUPLES_OK) {
          const char *s = cap_res ? PQresultErrorField(cap_res.get(), PG_DIAG_SQLSTATE) : nullptr;
          error = s && strlen(s) == 5 ? s : "08006";
          throw IOException("DDL metadata unavailable");
        }
        if (PQntuples(cap_res.get()) != 1) {
          error = "54000";
          throw IOException("DDL metadata bound exceeded");
        }
        document = "{";
        document += "\"contract_version\":1";
        document += ",\"product\":" + QuoteJSON(d.product);
        document += ",\"source_version\":" + QuoteJSON(MetadataText(cap_res.get(), 0, 0));
        document += ",\"database\":" + QuoteJSON(MetadataText(cap_res.get(), 0, 1));
        document += ",\"database_identity\":" + QuoteJSON(MetadataText(cap_res.get(), 0, 2));
        document += ",\"server_identity\":" + QuoteJSON(server_identity);
        document += ",\"schema\":" + QuoteJSON(d.schema);
        document += ",\"namespace_identity\":" + QuoteJSON(MetadataText(cap_res.get(), 0, 3));
        document += string(",\"namespace_present\":") + (MetadataFlag(cap_res.get(), 0, 4) ? "true" : "false");
        document += string(",\"source_read_only\":") + (MetadataFlag(cap_res.get(), 0, 5) ? "true" : "false");
        document += ",\"session_identity\":{\"user\":" + QuoteJSON(MetadataText(cap_res.get(), 0, 6)) +
                    ",\"encoding\":" + QuoteJSON(MetadataText(cap_res.get(), 0, 7)) +
                    ",\"collation\":" + QuoteJSON(MetadataText(cap_res.get(), 0, 8)) +
                    ",\"ctype\":" + QuoteJSON(MetadataText(cap_res.get(), 0, 9)) +
                    ",\"standard_strings\":" + QuoteJSON(MetadataText(cap_res.get(), 0, 10)) + "}";
        document += string(",\"namespace_usage\":") + (MetadataFlag(cap_res.get(), 0, 11) ? "true" : "false");
        document += string(",\"namespace_create\":") + (MetadataFlag(cap_res.get(), 0, 12) ? "true" : "false");
        document += ",\"visibility\":\"CATALOG_READ\",\"executor_available\":false,\"identity_protection\":\"UNVERIFIED\"}";
        if (document.size() > 1024 * 1024) {
          error = "54000";
          throw IOException("DDL metadata bound exceeded");
        }
        stage.clear();
      } else {
        const char *hdr_sql =
            "SELECT pg_catalog.current_setting('server_version'),"
            "pg_catalog.current_database(),"
            "d.oid::text,"
            "coalesce(n.oid::text,''),"
            "(n.oid IS NOT NULL)::text,"
            "CASE WHEN c.oid IS NULL THEN 'ABSENT' ELSE 'PRESENT' END,"
            "coalesce(c.oid::text,''),"
            "coalesce(c.relkind::text,''),"
            "coalesce(t.relname::text,''),"
            "coalesce(t.oid::text,''),"
            "coalesce(coalesce(t.oid,c.oid)::text,'') "
            "FROM pg_catalog.pg_database d "
            "LEFT JOIN pg_catalog.pg_namespace n ON n.nspname=$1 "
            "LEFT JOIN pg_catalog.pg_class c ON c.relnamespace=n.oid AND c.relname=$2 "
            "LEFT JOIN pg_catalog.pg_index ix ON ix.indexrelid=c.oid AND $3='index' "
            "LEFT JOIN pg_catalog.pg_class t ON t.oid=ix.indrelid "
            "WHERE d.datname=pg_catalog.current_database()";
        const char *hdr_args[] = {d.schema.c_str(), d.name.c_str(), d.kind.c_str()};
        auto hdr_res = wrap(PQexecParams(raw, hdr_sql, 3, nullptr, hdr_args, nullptr, nullptr, 0));
        if (!hdr_res || PQresultStatus(hdr_res.get()) != PGRES_TUPLES_OK) {
          const char *s = hdr_res ? PQresultErrorField(hdr_res.get(), PG_DIAG_SQLSTATE) : nullptr;
          error = s && strlen(s) == 5 ? s : "08006";
          throw IOException("DDL metadata unavailable");
        }
        if (PQntuples(hdr_res.get()) != 1) {
          error = "54000";
          throw IOException("DDL metadata bound exceeded");
        }
        const string rel_oid = MetadataText(hdr_res.get(), 0, 10);
        string cols_json = "[";
        string idxs_json = "[";
        string cons_json = "[";
        if (!rel_oid.empty()) {
          const string id_expr = has_attidentity ? "a.attidentity::text" : "''::text";
          const string gen_expr = has_attgenerated ? "a.attgenerated::text" : "''::text";
          const string coll_expr = has_attcollation ? "a.attcollation::text" : "'0'::text";
          const string col_sql =
              "SELECT a.attnum::text,a.attname::text,a.atttypid::text,a.atttypmod::text,"
              "a.attnotnull::text,a.attisdropped::text," + id_expr + "," + gen_expr + "," + coll_expr +
              " FROM pg_catalog.pg_attribute a WHERE a.attrelid=$1::oid AND a.attnum>0 ORDER BY a.attnum LIMIT 257";
          const char *rel_args[] = {rel_oid.c_str()};
          auto col_res = wrap(PQexecParams(raw, col_sql.c_str(), 1, nullptr, rel_args, nullptr, nullptr, 0));
          if (!col_res || PQresultStatus(col_res.get()) != PGRES_TUPLES_OK) {
            const char *s = col_res ? PQresultErrorField(col_res.get(), PG_DIAG_SQLSTATE) : nullptr;
            error = s && strlen(s) == 5 ? s : "08006";
            throw IOException("DDL metadata unavailable");
          }
          for (int i = 0; i < PQntuples(col_res.get()); i++) {
            if (i > 0)
              cols_json += ",";
            cols_json += "{\"attnum\":" + MetadataText(col_res.get(), i, 0) +
                         ",\"attname\":" + QuoteJSON(MetadataText(col_res.get(), i, 1)) +
                         ",\"atttypid\":" + QuoteJSON(MetadataText(col_res.get(), i, 2)) +
                         ",\"atttypmod\":" + MetadataText(col_res.get(), i, 3) +
                         ",\"attnotnull\":" + (MetadataFlag(col_res.get(), i, 4) ? "true" : "false") +
                         ",\"attisdropped\":" + (MetadataFlag(col_res.get(), i, 5) ? "true" : "false") +
                         ",\"attidentity\":" + QuoteJSON(MetadataText(col_res.get(), i, 6)) +
                         ",\"attgenerated\":" + QuoteJSON(MetadataText(col_res.get(), i, 7)) +
                         ",\"attcollation\":" + QuoteJSON(MetadataText(col_res.get(), i, 8)) + "}";
          }

          const string indvalid_expr = has_indisvalid ? "i.indisvalid::text" : "'true'::text";
          const string indready_expr = has_indisready ? "i.indisready::text" : "'true'::text";
          const string indcoll_expr = has_indcollation ? "i.indcollation::text" : "''::text";
          const string indopt_expr = has_indoption ? "i.indoption::text" : "''::text";
          const string idx_sql =
              "SELECT i.indexrelid::text,i.indrelid::text,i.indisunique::text,i.indisprimary::text," +
              indvalid_expr + "," + indready_expr + ",i.indkey::text," + indcoll_expr +
              ",i.indclass::text," + indopt_expr +
              " FROM pg_catalog.pg_index i WHERE i.indrelid=$1::oid ORDER BY i.indexrelid LIMIT 257";
          auto idx_res = wrap(PQexecParams(raw, idx_sql.c_str(), 1, nullptr, rel_args, nullptr, nullptr, 0));
          if (!idx_res || PQresultStatus(idx_res.get()) != PGRES_TUPLES_OK) {
            const char *s = idx_res ? PQresultErrorField(idx_res.get(), PG_DIAG_SQLSTATE) : nullptr;
            error = s && strlen(s) == 5 ? s : "08006";
            throw IOException("DDL metadata unavailable");
          }
          for (int i = 0; i < PQntuples(idx_res.get()); i++) {
            if (i > 0)
              idxs_json += ",";
            idxs_json += "{\"indexrelid\":" + QuoteJSON(MetadataText(idx_res.get(), i, 0)) +
                         ",\"indrelid\":" + QuoteJSON(MetadataText(idx_res.get(), i, 1)) +
                         ",\"indisunique\":" + (MetadataFlag(idx_res.get(), i, 2) ? "true" : "false") +
                         ",\"indisprimary\":" + (MetadataFlag(idx_res.get(), i, 3) ? "true" : "false") +
                         ",\"indisvalid\":" + (MetadataFlag(idx_res.get(), i, 4) ? "true" : "false") +
                         ",\"indisready\":" + (MetadataFlag(idx_res.get(), i, 5) ? "true" : "false") +
                         ",\"indkey\":" + QuoteJSON(MetadataText(idx_res.get(), i, 6)) +
                         ",\"indcollation\":" + QuoteJSON(MetadataText(idx_res.get(), i, 7)) +
                         ",\"indclass\":" + QuoteJSON(MetadataText(idx_res.get(), i, 8)) +
                         ",\"indoption\":" + QuoteJSON(MetadataText(idx_res.get(), i, 9)) + "}";
          }

          const string conindid_expr = has_conindid ? "k.conindid::text" : "'0'::text";
          const string con_sql =
              "SELECT k.oid::text,k.conname::text,k.contype::text,k.conrelid::text,k.confrelid::text," +
              conindid_expr + ",coalesce(k.conkey::text,''),coalesce(k.confkey::text,'') "
              "FROM pg_catalog.pg_constraint k WHERE k.conrelid=$1::oid OR k.confrelid=$1::oid "
              "ORDER BY k.oid LIMIT 257";
          auto con_res = wrap(PQexecParams(raw, con_sql.c_str(), 1, nullptr, rel_args, nullptr, nullptr, 0));
          if (!con_res || PQresultStatus(con_res.get()) != PGRES_TUPLES_OK) {
            const char *s = con_res ? PQresultErrorField(con_res.get(), PG_DIAG_SQLSTATE) : nullptr;
            error = s && strlen(s) == 5 ? s : "08006";
            throw IOException("DDL metadata unavailable");
          }
          for (int i = 0; i < PQntuples(con_res.get()); i++) {
            if (i > 0)
              cons_json += ",";
            cons_json += "{\"oid\":" + QuoteJSON(MetadataText(con_res.get(), i, 0)) +
                         ",\"conname\":" + QuoteJSON(MetadataText(con_res.get(), i, 1)) +
                         ",\"contype\":" + QuoteJSON(MetadataText(con_res.get(), i, 2)) +
                         ",\"conrelid\":" + QuoteJSON(MetadataText(con_res.get(), i, 3)) +
                         ",\"confrelid\":" + QuoteJSON(MetadataText(con_res.get(), i, 4)) +
                         ",\"conindid\":" + QuoteJSON(MetadataText(con_res.get(), i, 5)) +
                         ",\"conkey\":" + FormatPGInt2ArrayJSON(MetadataText(con_res.get(), i, 6)) +
                         ",\"confkey\":" + FormatPGInt2ArrayJSON(MetadataText(con_res.get(), i, 7)) + "}";
          }
        }
        cols_json += "]";
        idxs_json += "]";
        cons_json += "]";

        document = "{";
        document += "\"contract_version\":1";
        document += ",\"product\":" + QuoteJSON(d.product);
        document += ",\"source_version\":" + QuoteJSON(MetadataText(hdr_res.get(), 0, 0));
        document += ",\"database\":" + QuoteJSON(MetadataText(hdr_res.get(), 0, 1));
        document += ",\"database_identity\":" + QuoteJSON(MetadataText(hdr_res.get(), 0, 2));
        document += ",\"server_identity\":" + QuoteJSON(server_identity);
        document += ",\"schema\":" + QuoteJSON(d.schema);
        document += ",\"name\":" + QuoteJSON(d.name);
        document += ",\"kind\":" + QuoteJSON(d.kind);
        document += ",\"namespace_identity\":" + QuoteJSON(MetadataText(hdr_res.get(), 0, 3));
        document += string(",\"namespace_present\":") + (MetadataFlag(hdr_res.get(), 0, 4) ? "true" : "false");
        document += ",\"presence\":" + QuoteJSON(MetadataText(hdr_res.get(), 0, 5));
        document += ",\"object_identity\":" + QuoteJSON(MetadataText(hdr_res.get(), 0, 6));
        document += ",\"observed_kind\":" + QuoteJSON(MetadataText(hdr_res.get(), 0, 7));
        document += ",\"owning_table\":" + QuoteJSON(MetadataText(hdr_res.get(), 0, 8));
        document += ",\"table_identity\":" + QuoteJSON(MetadataText(hdr_res.get(), 0, 9));
        document += ",\"metadata_complete\":false,\"identity_protection\":\"UNVERIFIED\"";
        document += ",\"columns\":" + cols_json;
        document += ",\"indexes\":" + idxs_json;
        document += ",\"constraints\":" + cons_json + "}";
        if (document.size() > 1024 * 1024) {
          error = "54000";
          throw IOException("DDL metadata bound exceeded");
        }
        stage.clear();
      }
    }
    if (stage == "source_metadata") {
      if (!result || PQresultStatus(result.get()) != PGRES_TUPLES_OK) {
        const char *s =
            result ? PQresultErrorField(result.get(), PG_DIAG_SQLSTATE) : nullptr;
        error = s && strlen(s) == 5 ? s : "08006";
        throw IOException("DDL metadata unavailable");
      }
      if (PQntuples(result.get()) != 1 || PQgetisnull(result.get(), 0, 0) ||
          PQgetlength(result.get(), 0, 0) > 1024 * 1024) {
        error = "54000";
        throw IOException("DDL metadata bound exceeded");
      }
      document = PQgetvalue(result.get(), 0, 0);
      stage.clear();
    }
  } catch (...) {
    if (error.empty())
      error = ctx.IsInterrupted() ? "57014" : "08006";
    document.clear();
  }
  if (pooled.HasConnection()) {
    deadline.reset();
    pooled.GetConnection().Close();
  }
  out.SetValue(0, 0, Value(error));
  out.SetValue(1, 0, Value(stage));
  out.SetValue(2, 0, Value(document));
  out.SetChildCardinality(1);
}
} // namespace
void RegisterPostgresDDLMetadata(ExtensionLoader &loader) {
  for (auto &product :
       {POSTGRES_CRUD_PRODUCT, GREENPLUM_CRUD_PRODUCT, KINGBASE_CRUD_PRODUCT}) {
    loader.RegisterFunction(TableFunction(
        Identifier(string(product) + "_ddl_capabilities"),
        vector<LogicalType>(2, LogicalType::VARCHAR), Scan, Bind, Init));
    loader.RegisterFunction(TableFunction(
        Identifier(string(product) + "_ddl_describe"),
        vector<LogicalType>(4, LogicalType::VARCHAR), Scan, Bind, Init));
  }
}
} // namespace duckdb
