// SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
// Copyright (c) 2025 Infernet Systems Pvt Ltd

#include <atomic>
#include <cstdlib>
#include <future>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Poco/AutoPtr.h"
#include "Poco/ConsoleChannel.h"
#include "Poco/Data/PostgreSQL/Connector.h"
#include "Poco/Data/SQLite/Connector.h"
#include "Poco/Data/Session.h"
#include "Poco/Data/SessionPool.h"
#include "Poco/Data/Statement.h"
#include "Poco/Logger.h"

#include "storage/storage_jobs.h"

#define TEST_ASSERT(cond, msg)                                                                     \
	do {                                                                                           \
		if (!(cond)) {                                                                             \
			std::cerr << "TEST FAILURE [" << __FILE__ << ":" << __LINE__ << "]: " << msg           \
					  << std::endl;                                                                \
			std::exit(1);                                                                          \
		}                                                                                          \
	} while (0)

namespace {

	void TestNonPostgresRejection(Poco::Logger &Logger) {
		Poco::Data::SQLite::Connector::registerConnector();
		Poco::Data::SessionPool SqlitePool("SQLite", ":memory:", 1, 2, 10);
		OpenWifi::JobsDB Db(OpenWifi::DBType::sqlite, SqlitePool, Logger);

		TEST_ASSERT(!Db.Create(), "SQLite JobsDB::Create must fail");
		OpenWifi::DurableJobRecord Created;
		TEST_ASSERT(Db.CreateVenueJob("j1", "venue_reboot", "v1", std::nullopt, "u1", {"sn1"},
									  "inst-1", 180, 3, Created) ==
						OpenWifi::CreateJobStatus::Error,
					"SQLite CreateVenueJob must return Error");

		std::vector<OpenWifi::DurableJobRecord> Jobs;
		TEST_ASSERT(!Db.ClaimExpiredJobs("inst-1", 180, 4, Jobs),
					"SQLite ClaimExpiredJobs must fail");
		bool Flag = true;
		TEST_ASSERT(!Db.RenewLease("j1", "inst-1", 1, 180, Flag) && !Flag,
					"SQLite RenewLease must fail");
		Flag = true;
		TEST_ASSERT(!Db.UpdateDeviceStatus("j1", "inst-1", 1, "sn1", "succeeded", 180, Flag) &&
						!Flag,
					"SQLite UpdateDeviceStatus must fail");
		Flag = true;
		TEST_ASSERT(!Db.CompleteJobIfNoPendingDevices("j1", "inst-1", 1, Flag) && !Flag,
					"SQLite CompleteJobIfNoPendingDevices must fail");
		TEST_ASSERT(!Db.FailJob("j1", "inst-1", 1), "SQLite FailJob must fail");
		TEST_ASSERT(!Db.FailJobsWithExhaustedAttempts(Jobs),
					"SQLite FailJobsWithExhaustedAttempts must fail");
		std::vector<OpenWifi::JobStatusSummary> Summaries;
		TEST_ASSERT(!Db.GetJobsStatusForUser("u1", {"j1"}, Summaries),
					"SQLite GetJobsStatusForUser must fail");

		OpenWifi::DurableJobRecord BadRec;
		BadRec.valid_devices = false;
		BadRec.devices["sn1"] = "pending";
		TEST_ASSERT(BadRec.PendingDevices().empty(),
					"Invalid devices record must yield empty PendingDevices");
	}

	std::string GetEnvOr(const char *Name, const std::string &Fallback) {
		const char *Val = std::getenv(Name);
		return (Val && *Val) ? std::string(Val) : Fallback;
	}

} // namespace

int main() {
	Poco::AutoPtr<Poco::ConsoleChannel> Channel(new Poco::ConsoleChannel);
	Poco::Logger &Logger = Poco::Logger::root();
	Logger.setChannel(Channel);

	TestNonPostgresRejection(Logger);

#ifdef SMALL_BUILD
	std::cout << "[JobsDB_test] SMALL_BUILD enabled: skipping PostgreSQL tests." << std::endl;
	return 77;
#else
	std::string Host = GetEnvOr("PGHOST", "");
	if (Host.empty())
		Host = GetEnvOr("TEST_POSTGRES_HOST", "");
	if (Host.empty()) {
		std::cout << "[JobsDB_test] PGHOST/TEST_POSTGRES_HOST not set; skipping PostgreSQL tests."
				  << std::endl;
		return 77;
	}

	const std::string ConnStr =
		"host=" + Host + " user=" + GetEnvOr("PGUSER", "postgres") +
		" password=" + GetEnvOr("PGPASSWORD", "postgres") +
		" dbname=" + GetEnvOr("PGDATABASE", "owprov_test") +
		" port=" + GetEnvOr("PGPORT", "5432") + " connect_timeout=5";

	Poco::Data::PostgreSQL::Connector::registerConnector();
	Poco::Data::SessionPool Pool("PostgreSQL", ConnStr, 4, 32, 60);

	auto ExecRaw = [&](const std::string &Sql) {
		Poco::Data::Session S = Pool.get();
		S << Sql, Poco::Data::Keywords::now;
	};

	ExecRaw("DROP TABLE IF EXISTS jobs");
	OpenWifi::JobsDB Db(OpenWifi::DBType::pgsql, Pool, Logger);
	TEST_ASSERT(Db.Create(), "PostgreSQL JobsDB::Create must succeed");
	TEST_ASSERT(Db.Create(), "PostgreSQL JobsDB::Create must be idempotent");

	// Verify epoch BIGINT columns
	for (const char *Col : {"lease_expires_at", "created_at", "completed_at"}) {
		Poco::Data::Session S = Pool.get();
		std::string DataType;
		std::string ColName = Col;
		S << "SELECT data_type FROM information_schema.columns "
			 "WHERE table_schema = current_schema() AND lower(table_name) = 'jobs' "
			 "AND lower(column_name) = $1",
			Poco::Data::Keywords::into(DataType), Poco::Data::Keywords::use(ColName),
			Poco::Data::Keywords::now;
		TEST_ASSERT(DataType == "bigint",
					std::string(Col) + " must be BIGINT epoch column, got: " + DataType);
	}

	// 1. Concurrent venue exclusivity + sub-venue independence
	{
		constexpr int Racers = 8;
		std::atomic<bool> Gate{false};
		std::atomic<int> Created{0}, Conflicts{0};
		std::vector<std::future<void>> Futures;
		for (int i = 0; i < Racers; ++i) {
			Futures.push_back(std::async(std::launch::async, [&, i]() {
				while (!Gate.load())
					std::this_thread::yield();
				OpenWifi::DurableJobRecord Rec;
				const auto St = Db.CreateVenueJob(
					"job-race-" + std::to_string(i), "venue_reboot", "venue-1", std::nullopt,
					"usr-1", {"sn-1", "sn-2"}, "pod-" + std::to_string(i), 180, 3, Rec);
				if (St == OpenWifi::CreateJobStatus::Created)
					Created++;
				else if (St == OpenWifi::CreateJobStatus::Conflict)
					Conflicts++;
			}));
		}
		Gate.store(true);
		for (auto &F : Futures)
			F.get();
		TEST_ASSERT(Created.load() == 1 && Conflicts.load() == Racers - 1,
					"Concurrent CreateVenueJob on same venue must yield 1 Created and 7 Conflict");

		OpenWifi::DurableJobRecord SubRec;
		TEST_ASSERT(Db.CreateVenueJob("job-sub-1", "venue_reboot", "sub-venue-1", std::nullopt,
									  "usr-1", {}, "pod-1", 180, 3, SubRec) ==
						OpenWifi::CreateJobStatus::Created,
					"Sub-venue must not be blocked by parent venue job");
		bool SubCompleted = false;
		TEST_ASSERT(Db.CompleteJobIfNoPendingDevices("job-sub-1", "pod-1", 1, SubCompleted) &&
						SubCompleted,
					"Empty-device sub-venue job must complete");
	}

	// 2. Lease fencing, device updates, completion, and venue lock release
	{
		std::string WinnerId, WinnerOwner;
		{
			Poco::Data::Session S = Pool.get();
			S << "SELECT id, owner_instance FROM jobs WHERE venue_id = 'venue-1' AND status = "
				 "'running'",
				Poco::Data::Keywords::into(WinnerId), Poco::Data::Keywords::into(WinnerOwner),
				Poco::Data::Keywords::now;
		}
		bool Valid = true;
		TEST_ASSERT(Db.UpdateDeviceStatus(WinnerId, "wrong-owner", 1, "sn-1", "succeeded", 180,
										  Valid) &&
						!Valid,
					"Wrong owner must fail UpdateDeviceStatus fencing");
		TEST_ASSERT(Db.UpdateDeviceStatus(WinnerId, WinnerOwner, 99, "sn-1", "succeeded", 180,
										  Valid) &&
						!Valid,
					"Stale generation must fail UpdateDeviceStatus fencing");
		TEST_ASSERT(Db.UpdateDeviceStatus(WinnerId, WinnerOwner, 1, "sn-1", "succeeded", 180,
										  Valid) &&
						Valid,
					"Valid owner must persist sn-1 succeeded");

		bool Completed = true;
		TEST_ASSERT(Db.CompleteJobIfNoPendingDevices(WinnerId, WinnerOwner, 1, Completed) &&
						!Completed,
					"Job with pending sn-2 must not complete");
		TEST_ASSERT(Db.UpdateDeviceStatus(WinnerId, WinnerOwner, 1, "sn-2", "failed", 180, Valid) &&
						Valid,
					"Valid owner must persist sn-2 failed");
		TEST_ASSERT(Db.CompleteJobIfNoPendingDevices(WinnerId, WinnerOwner, 1, Completed) &&
						Completed,
					"Job with no pending devices must complete even when one device failed");

		OpenWifi::DurableJobRecord NextRec;
		TEST_ASSERT(Db.CreateVenueJob("job-after-complete", "venue_config_update", "venue-1",
									  std::nullopt, "usr-1", {"sn-1"}, "pod-a", 180, 3, NextRec) ==
						OpenWifi::CreateJobStatus::Created,
					"Completed job must release venue lock");
		TEST_ASSERT(Db.FailJob("job-after-complete", "pod-a", 1), "FailJob must succeed");
		TEST_ASSERT(Db.CreateVenueJob("job-after-fail", "venue_upgrade", "venue-1",
									  std::string("rev-1"), "usr-2", {"sn-1"}, "pod-a", 180, 2,
									  NextRec) == OpenWifi::CreateJobStatus::Created,
					"Failed job must release venue lock");
		TEST_ASSERT(Db.FailJob("job-after-fail", "pod-a", 1), "Cleanup FailJob must succeed");
	}

	// 3. Concurrent failover (FOR UPDATE SKIP LOCKED) & exhaustion
	{
		OpenWifi::DurableJobRecord Rec;
		TEST_ASSERT(Db.CreateVenueJob("job-failover", "venue_reboot", "venue-rec", std::nullopt,
									  "usr-1", {"sn-a", "sn-b"}, "pod-dead", 180, 2, Rec) ==
						OpenWifi::CreateJobStatus::Created,
					"CreateVenueJob for failover must succeed");
		bool Valid = false;
		TEST_ASSERT(Db.UpdateDeviceStatus("job-failover", "pod-dead", 1, "sn-a", "succeeded", 180,
										  Valid) &&
						Valid,
					"sn-a update must succeed");
		ExecRaw("UPDATE jobs SET lease_expires_at = lease_expires_at - 1000 WHERE id = "
				"'job-failover'");

		bool Renewed = true;
		TEST_ASSERT(Db.RenewLease("job-failover", "pod-dead", 1, 180, Renewed) && !Renewed,
					"Expired lease must not renew");

		std::atomic<int> ClaimWinners{0};
		OpenWifi::DurableJobRecord ClaimedRec;
		std::mutex Mu;
		std::atomic<bool> Gate{false};
		std::vector<std::future<void>> Futures;
		for (int i = 0; i < 6; ++i) {
			Futures.push_back(std::async(std::launch::async, [&, i]() {
				while (!Gate.load())
					std::this_thread::yield();
				std::vector<OpenWifi::DurableJobRecord> Batch;
				TEST_ASSERT(Db.ClaimExpiredJobs("pod-alive-" + std::to_string(i), 180, 4, Batch),
							"ClaimExpiredJobs query must succeed");
				if (!Batch.empty()) {
					std::lock_guard L(Mu);
					ClaimWinners += static_cast<int>(Batch.size());
					ClaimedRec = Batch.front();
				}
			}));
		}
		Gate.store(true);
		for (auto &F : Futures)
			F.get();

		TEST_ASSERT(ClaimWinners.load() == 1, "Only one replica may reclaim expired job");
		TEST_ASSERT(ClaimedRec.attempt_count == 2 && ClaimedRec.lease_generation == 2,
					"Reclaim must increment attempt_count and lease_generation");
		TEST_ASSERT(ClaimedRec.requested_by == "usr-1", "Reclaim must preserve requested_by");
		TEST_ASSERT(ClaimedRec.PendingDevices() == std::vector<std::string>{"sn-b"},
					"Reclaim must skip succeeded sn-a and retain pending sn-b");

		// Expire at attempt 2/2 -> exhaustion
		ExecRaw("UPDATE jobs SET lease_expires_at = lease_expires_at - 1000 WHERE id = "
				"'job-failover'");
		std::vector<OpenWifi::DurableJobRecord> ReclaimedAgain, Exhausted;
		TEST_ASSERT(Db.ClaimExpiredJobs("pod-x", 180, 4, ReclaimedAgain) && ReclaimedAgain.empty(),
					"Exhausted job must not be reclaimed");
		TEST_ASSERT(Db.FailJobsWithExhaustedAttempts(Exhausted) && Exhausted.size() == 1 &&
						Exhausted[0].id == "job-failover",
					"Exhausted job must transition to failed");
	}

	// 4. Batched user-scoped status query (isolation + >200 IDs)
	{
		OpenWifi::DurableJobRecord J;
		TEST_ASSERT(Db.CreateVenueJob("job-u1-sync", "venue_reboot", "v-sync-1", std::nullopt,
									  "usr-1", {"s1", "s2", "s3"}, "pod-1", 180, 3, J) ==
						OpenWifi::CreateJobStatus::Created,
					"Create job-u1-sync");
		bool Valid = false;
		TEST_ASSERT(Db.UpdateDeviceStatus("job-u1-sync", "pod-1", 1, "s1", "succeeded", 180, Valid) &&
						Valid,
					"Update s1 for job-u1-sync");
		TEST_ASSERT(Db.UpdateDeviceStatus("job-u1-sync", "pod-1", 1, "s2", "failed", 180, Valid) &&
						Valid,
					"Update s2 for job-u1-sync");

		TEST_ASSERT(Db.CreateVenueJob("job-u2-sync", "venue_reboot", "v-sync-2", std::nullopt,
									  "usr-2", {"s9"}, "pod-1", 180, 3, J) ==
						OpenWifi::CreateJobStatus::Created,
					"Create job-u2-sync");

		std::vector<OpenWifi::JobStatusSummary> Out;
		TEST_ASSERT(Db.GetJobsStatusForUser("usr-1", {"job-u1-sync", "job-u2-sync", "missing"},
											Out),
					"GetJobsStatusForUser for usr-1 must succeed");
		TEST_ASSERT(Out.size() == 1 && Out[0].id == "job-u1-sync" && Out[0].succeeded_count == 1 &&
						Out[0].failed_count == 1 && Out[0].pending_count == 1,
					"GetJobsStatusForUser must isolate by requested_by and return exact counts");

		TEST_ASSERT(Db.GetJobsStatusForUser("usr-2", {"job-u1-sync"}, Out) && Out.empty(),
					"User 2 must not receive User 1 job status");

		// >200 IDs must not be silently truncated
		std::vector<std::string> BulkIds;
		BulkIds.reserve(205);
		for (int i = 0; i < 205; ++i) {
			const std::string Id = "bulk-job-" + std::to_string(i);
			BulkIds.push_back(Id);
			ExecRaw("INSERT INTO jobs (id, type, venue_id, requested_by, status, owner_instance, "
					"lease_generation, lease_expires_at, attempt_count, max_attempts, devices, "
					"created_at, completed_at) VALUES ('" +
					Id + "', 'venue_reboot', 'v-bulk-" + std::to_string(i) +
					"', 'usr-bulk', 'completed', 'pod-1', 1, 1700000180, 1, 3, "
					"'{\"s1\":\"succeeded\"}'::jsonb, 1700000000, 1700000005)");
		}
		TEST_ASSERT(Db.GetJobsStatusForUser("usr-bulk", BulkIds, Out) && Out.size() == 205,
					"GetJobsStatusForUser must return all 205 matching jobs without 200-ID cap");
	}

	ExecRaw("DROP TABLE IF EXISTS jobs");
	std::cout << "[JobsDB_test] All SQLite rejection and PostgreSQL durability tests passed."
			  << std::endl;
	return 0;
#endif
}
