#pragma once

#include "duckdb/common/exception.hpp"
#include "duckdb/main/client_context.hpp"
#include <libpq-fe.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace duckdb {

using SharedPGCancel = std::shared_ptr<PGcancel>;

inline SharedPGCancel MakeSharedPGCancel(PGconn *conn) {
	if (!conn) {
		return nullptr;
	}
	PGcancel *cancel = PQgetCancel(conn);
	if (!cancel) {
		return nullptr;
	}
	return SharedPGCancel(cancel, PQfreeCancel);
}

struct ActivePostgresQueryEntry {
	std::mutex cancel_mu;
	ClientContext *ctx = nullptr;
	SharedPGCancel cancel;
	std::atomic<bool> cancel_dispatched {false};
	std::atomic<bool> cancelled {false};
	std::atomic<bool> active {true};
};

// Single background dispatcher watching active libpq operations and dispatching
// PQcancel asynchronously within 25ms when DuckDB interrupts ClientContext.
// Zero CPU when idle, and never blocks the polling thread on network I/O.
class PostgresInterruptDispatcher {
public:
	static PostgresInterruptDispatcher &Instance() {
		static PostgresInterruptDispatcher instance;
		return instance;
	}

	void Register(const std::shared_ptr<ActivePostgresQueryEntry> &entry) {
		if (!entry) {
			return;
		}
		{
			std::lock_guard<std::mutex> lock(registry_mu);
			if (!thread_started && !stopping) {
				thread_started = true;
				worker = std::thread([this] { Run(); });
			}
			entries.push_back(entry);
		}
		cv.notify_one();
	}

	void Unregister(const std::shared_ptr<ActivePostgresQueryEntry> &entry) {
		if (!entry) {
			return;
		}
		bool now_empty = false;
		{
			std::lock_guard<std::mutex> lock(registry_mu);
			entries.erase(std::remove(entries.begin(), entries.end(), entry), entries.end());
			now_empty = entries.empty();
		}
		if (now_empty) {
			cv.notify_one();
		}
	}

	~PostgresInterruptDispatcher() {
		{
			std::lock_guard<std::mutex> lock(registry_mu);
			stopping = true;
		}
		cv.notify_all();
		if (worker.joinable()) {
			worker.join();
		}
	}

private:
	static constexpr int MAX_INFLIGHT_CANCELS = 64;

	PostgresInterruptDispatcher() = default;
	PostgresInterruptDispatcher(const PostgresInterruptDispatcher &) = delete;
	PostgresInterruptDispatcher &operator=(const PostgresInterruptDispatcher &) = delete;

	void Run() {
		while (true) {
			std::vector<std::shared_ptr<ActivePostgresQueryEntry>> snapshot;
			{
				std::unique_lock<std::mutex> lock(registry_mu);
				cv.wait(lock, [this] { return stopping || !entries.empty(); });
				if (stopping) {
					return;
				}
				snapshot = entries;
			}
			std::vector<std::pair<std::shared_ptr<ActivePostgresQueryEntry>, SharedPGCancel>> to_cancel;
			for (auto &entry : snapshot) {
				if (!entry->active.load(std::memory_order_acquire) ||
				    entry->cancel_dispatched.load(std::memory_order_acquire)) {
					continue;
				}
				// Hold cancel_mu briefly to inspect ctx and copy SharedPGCancel so
				// ~PostgresCancelGuard guarantees ctx is not dereferenced after free,
				// while PQcancel itself runs without holding cancel_mu.
				std::lock_guard<std::mutex> cancel_lock(entry->cancel_mu);
				if (!entry->active.load(std::memory_order_acquire) ||
				    entry->cancel_dispatched.load(std::memory_order_acquire)) {
					continue;
				}
				if (entry->ctx && entry->ctx->IsInterrupted()) {
					entry->cancelled.store(true, std::memory_order_release);
					entry->cancel_dispatched.store(true, std::memory_order_release);
					if (entry->cancel) {
						to_cancel.emplace_back(entry, entry->cancel);
					}
				}
			}
			snapshot.clear();
			for (auto &item : to_cancel) {
				auto &entry = item.first;
				auto &handle = item.second;
				if (inflight_cancels->fetch_add(1, std::memory_order_acq_rel) < MAX_INFLIGHT_CANCELS) {
					try {
						auto counter = inflight_cancels;
						std::thread([counter, handle] {
							struct CounterGuard {
								std::shared_ptr<std::atomic<int>> count;
								~CounterGuard() {
									count->fetch_sub(1, std::memory_order_acq_rel);
								}
							} counter_guard {counter};
							char errbuf[256] = {0};
							PQcancel(handle.get(), errbuf, sizeof(errbuf));
						}).detach();
					} catch (...) {
						inflight_cancels->fetch_sub(1, std::memory_order_acq_rel);
						entry->cancel_dispatched.store(false, std::memory_order_release);
					}
				} else {
					inflight_cancels->fetch_sub(1, std::memory_order_acq_rel);
					entry->cancel_dispatched.store(false, std::memory_order_release);
				}
			}
			{
				std::unique_lock<std::mutex> lock(registry_mu);
				if (stopping) {
					return;
				}
				cv.wait_for(lock, std::chrono::milliseconds(25), [this] { return stopping || entries.empty(); });
			}
		}
	}

	std::mutex registry_mu;
	std::condition_variable cv;
	std::vector<std::shared_ptr<ActivePostgresQueryEntry>> entries;
	std::shared_ptr<std::atomic<int>> inflight_cancels = std::make_shared<std::atomic<int>>(0);
	bool thread_started = false;
	bool stopping = false;
	std::thread worker;
};

class PostgresCancelGuard {
public:
	PostgresCancelGuard(ClientContext *ctx_p, PGconn *conn)
	    : PostgresCancelGuard(ctx_p, (ctx_p != nullptr && !ctx_p->IsInterrupted()) ? MakeSharedPGCancel(conn) : nullptr) {
	}

	PostgresCancelGuard(ClientContext *ctx_p, SharedPGCancel cached_cancel) : ctx(ctx_p) {
		if (ctx && ctx->IsInterrupted()) {
			throw InterruptException();
		}
		if (ctx != nullptr && cached_cancel != nullptr) {
			entry = std::make_shared<ActivePostgresQueryEntry>();
			entry->ctx = ctx;
			entry->cancel = std::move(cached_cancel);
			PostgresInterruptDispatcher::Instance().Register(entry);
		}
	}

	~PostgresCancelGuard() {
		if (!entry) {
			return;
		}
		entry->active.store(false, std::memory_order_release);
		PostgresInterruptDispatcher::Instance().Unregister(entry);
		// Wait only for any brief ctx inspection to finish; PQcancel runs unlocked
		// on a SharedPGCancel so blackholed peers never stall guard teardown.
		std::lock_guard<std::mutex> drain(entry->cancel_mu);
	}

	PostgresCancelGuard(const PostgresCancelGuard &) = delete;
	PostgresCancelGuard &operator=(const PostgresCancelGuard &) = delete;

	bool WasCancelled() const {
		if (entry && entry->cancelled.load(std::memory_order_acquire)) {
			return true;
		}
		return ctx != nullptr && ctx->IsInterrupted();
	}

private:
	ClientContext *ctx = nullptr;
	std::shared_ptr<ActivePostgresQueryEntry> entry;
};

} // namespace duckdb
