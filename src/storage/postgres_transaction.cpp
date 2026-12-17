#include "storage/postgres_transaction.hpp"
#include "storage/postgres_catalog.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "postgres_result.hpp"
#include "postgres_cancel_guard.hpp"

namespace duckdb {

PostgresTransaction::PostgresTransaction(PostgresCatalog &postgres_catalog, TransactionManager &manager,
                                         ClientContext &context)
    : Transaction(manager, context), access_mode(postgres_catalog.access_mode),
      isolation_level(postgres_catalog.isolation_level), transaction_read_only(postgres_catalog.transaction_read_only) {
	connection = postgres_catalog.GetConnectionPool().GetConnection();
}

PostgresTransaction::~PostgresTransaction() = default;

ClientContext &PostgresTransaction::GetContext() {
	return *context.lock();
}

void PostgresTransaction::Start() {
	transaction_state = PostgresTransactionState::TRANSACTION_NOT_YET_STARTED;
}
void PostgresTransaction::Commit() {
	if (transaction_state == PostgresTransactionState::TRANSACTION_STARTED) {
		transaction_state = PostgresTransactionState::TRANSACTION_FINISHED;
		GetConnectionRaw().Execute("COMMIT");
	}
}
void PostgresTransaction::Rollback() {
	if (transaction_state == PostgresTransactionState::TRANSACTION_STARTED) {
		transaction_state = PostgresTransactionState::TRANSACTION_FINISHED;
		GetConnectionRaw().Execute("ROLLBACK");
	}
}

string PostgresTransaction::GetBeginTransactionQuery() {
	return GetBeginTransactionQuery(isolation_level, transaction_read_only);
}

string PostgresTransaction::GetBeginTransactionQuery(PostgresIsolationLevel isolation_level, bool transaction_read_only) {
	string result = "BEGIN TRANSACTION ISOLATION LEVEL ";
	switch (isolation_level) {
	case PostgresIsolationLevel::READ_COMMITTED:
		result += "READ COMMITTED";
		break;
	case PostgresIsolationLevel::REPEATABLE_READ:
		result += "REPEATABLE READ";
		break;
	case PostgresIsolationLevel::SERIALIZABLE:
		result += "SERIALIZABLE";
		break;
	default:
		throw InternalException("Unsupported isolation level");
	}
	if (transaction_read_only) {
		result += " READ ONLY";
	}
	return result;
}

PostgresConnection &PostgresTransaction::GetConnectionWithoutTransaction() {
	if (transaction_state == PostgresTransactionState::TRANSACTION_STARTED) {
		throw std::runtime_error("Execution without a Transaction is not possible if a Transaction already started");
	}
	if (access_mode == AccessMode::READ_ONLY) {
		throw std::runtime_error("Execution without a Transaction is not possible in Read Only Mode");
	}
	return connection.GetConnection();
}

PostgresConnection &PostgresTransaction::GetConnection() {
	auto &con = GetConnectionRaw();
	if (transaction_state == PostgresTransactionState::TRANSACTION_NOT_YET_STARTED) {
		transaction_state = PostgresTransactionState::TRANSACTION_STARTED;
		string query = GetBeginTransactionQuery();
		auto ctx_ptr = context.lock();
		PostgresCancelGuard cancel_guard(ctx_ptr.get(), con.GetConn());
		try {
			con.Execute(query);
			if (cancel_guard.WasCancelled()) {
				throw InterruptException();
			}
		} catch (...) {
			transaction_state = PostgresTransactionState::TRANSACTION_NOT_YET_STARTED;
			if (cancel_guard.WasCancelled()) {
				throw InterruptException();
			}
			throw;
		}
	}
	return con;
}

PostgresConnection &PostgresTransaction::GetConnectionRaw() {
	return connection.GetConnection();
}

string PostgresTransaction::GetDSN() {
	return GetConnectionRaw().GetDSN();
}

unique_ptr<PostgresResult> PostgresTransaction::Query(const string &query) {
	auto &con = GetConnectionRaw();
	auto ctx_ptr = context.lock();
	PostgresCancelGuard cancel_guard(ctx_ptr.get(), con.GetConn());
	try {
		unique_ptr<PostgresResult> res;
		if (transaction_state == PostgresTransactionState::TRANSACTION_NOT_YET_STARTED) {
			transaction_state = PostgresTransactionState::TRANSACTION_STARTED;
			string transaction_start = GetBeginTransactionQuery();
			transaction_start += ";\n";
			res = con.Query(transaction_start + query);
		} else {
			res = con.Query(query);
		}
		if (cancel_guard.WasCancelled()) {
			throw InterruptException();
		}
		return res;
	} catch (...) {
		if (cancel_guard.WasCancelled()) {
			throw InterruptException();
		}
		throw;
	}
}

unique_ptr<PostgresResult> PostgresTransaction::QueryWithoutTransaction(const string &query) {
	auto &con = GetConnectionRaw();
	if (transaction_state == PostgresTransactionState::TRANSACTION_STARTED) {
		throw std::runtime_error("Execution without a Transaction is not possible if a Transaction already started");
	}
	if (access_mode == AccessMode::READ_ONLY) {
		throw std::runtime_error("Execution without a Transaction is not possible in Read Only Mode");
	}
	auto ctx_ptr = context.lock();
	PostgresCancelGuard cancel_guard(ctx_ptr.get(), con.GetConn());
	try {
		auto res = con.Query(query);
		if (cancel_guard.WasCancelled()) {
			throw InterruptException();
		}
		return res;
	} catch (...) {
		if (cancel_guard.WasCancelled()) {
			throw InterruptException();
		}
		throw;
	}
}

vector<unique_ptr<PostgresResult>> PostgresTransaction::ExecuteQueries(const string &queries) {
	auto &con = GetConnectionRaw();
	auto ctx_ptr = context.lock();
	PostgresCancelGuard cancel_guard(ctx_ptr.get(), con.GetConn());
	try {
		vector<unique_ptr<PostgresResult>> res;
		if (transaction_state == PostgresTransactionState::TRANSACTION_NOT_YET_STARTED) {
			transaction_state = PostgresTransactionState::TRANSACTION_STARTED;
			string transaction_start = GetBeginTransactionQuery();
			transaction_start += ";\n";
			res = con.ExecuteQueries(transaction_start + queries);
		} else {
			res = con.ExecuteQueries(queries);
		}
		if (cancel_guard.WasCancelled()) {
			throw InterruptException();
		}
		return res;
	} catch (...) {
		if (cancel_guard.WasCancelled()) {
			throw InterruptException();
		}
		throw;
	}
}

optional_ptr<CatalogEntry> PostgresTransaction::ReferenceEntry(shared_ptr<CatalogEntry> &entry) {
	auto &ref = *entry;
	referenced_entries.emplace(ref, entry);
	return ref;
}

string PostgresTransaction::GetTemporarySchema() {
	if (temporary_schema.empty()) {
		auto result = Query("SELECT nspname FROM pg_namespace WHERE oid = pg_my_temp_schema();");
		if (result->Count() < 1) {
			// no temporary tables exist yet in this connection
			// create a random temporary table and return
			Query("CREATE TEMPORARY TABLE __internal_temporary_table(i INTEGER)");
			result = Query("SELECT nspname FROM pg_namespace WHERE oid = pg_my_temp_schema();");
			if (result->Count() < 1) {
				throw BinderException("Could not find temporary schema pg_temp_NNN for this connection");
			}
		}
		temporary_schema = result->GetString(0, 0);
	}
	return temporary_schema;
}

PostgresTransaction &PostgresTransaction::Get(ClientContext &context, Catalog &catalog) {
	return Transaction::Get(context, catalog).Cast<PostgresTransaction>();
}

} // namespace duckdb
