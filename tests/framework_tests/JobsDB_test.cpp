// SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
// Copyright (c) 2025 Infernet Systems Pvt Ltd

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "Poco/AutoPtr.h"
#include "Poco/ConsoleChannel.h"
#include "Poco/Data/PostgreSQL/Connector.h"
#include "Poco/Data/SQLite/Connector.h"
#include "Poco/Data/Session.h"
#include "Poco/Data/SessionPool.h"
#include "Poco/Data/Statement.h"
#include "Poco/Logger.h"

#include "framework/DbTransaction.h"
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
		std::vector<std::string> Serials;
		TEST_ASSERT(Db.CreateVenueJob("j1", "venue_reboot", "v1", std::nullopt, "u1", "inst-1", 180,
									  3, Serials, Created) == OpenWifi::CreateJobStatus::Error,
					"SQLite CreateVenueJob must return Error");
		{
			OpenWifi::DbTransaction SqliteTx(SqlitePool.get(), Logger);
			TEST_ASSERT(Db.AuthorizeVenueTransfer(SqliteTx, "v1", "v2") ==
								OpenWifi::VenueTransferStatus::Error &&
							SqliteTx.HasFailed(),
						"SQLite AuthorizeVenueTransfer must return Error and mark tx failed");
		}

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

	const std::string DbName = GetEnvOr("PGDATABASE", "owprov_test");
	if (DbName != "owprov_test") {
		std::cerr << "[JobsDB_test] Refusing destructive tests against unexpected database '"
				  << DbName << "'; set PGDATABASE=owprov_test." << std::endl;
		return 1;
	}

	const std::string BaseConnStr =
		"host=" + Host + " user=" + GetEnvOr("PGUSER", "postgres") +
		" password=" + GetEnvOr("PGPASSWORD", "postgres") +
		" dbname=" + DbName +
		" port=" + GetEnvOr("PGPORT", "5432") + " connect_timeout=5";

	Poco::Data::PostgreSQL::Connector::registerConnector();
	const std::string TestSchema = "jobs_db_test_" + std::to_string(getpid());
	{
		Poco::Data::Session AdminSession("PostgreSQL", BaseConnStr);
		AdminSession << "CREATE SCHEMA IF NOT EXISTS " + TestSchema, Poco::Data::Keywords::now;
	}
	struct SchemaCleanup {
		std::string Conn;
		std::string Schema;
		~SchemaCleanup() {
			try {
				Poco::Data::Session S("PostgreSQL", Conn);
				S << "DROP SCHEMA IF EXISTS " + Schema + " CASCADE", Poco::Data::Keywords::now;
			} catch (...) {
			}
		}
	} CleanupGuard{BaseConnStr, TestSchema};

	Poco::Data::SessionPool Pool(
		"PostgreSQL", BaseConnStr + " options=-csearch_path=" + TestSchema, 4, 32, 60);

	auto ExecRaw = [&](const std::string &Sql) {
		Poco::Data::Session S = Pool.get();
		S << Sql, Poco::Data::Keywords::now;
	};

	OpenWifi::JobsDB Db(OpenWifi::DBType::pgsql, Pool, Logger);
	TEST_ASSERT(Db.Create(), "PostgreSQL JobsDB::Create must succeed");
	TEST_ASSERT(Db.Create(), "PostgreSQL JobsDB::Create must be idempotent");

	ExecRaw("CREATE TABLE IF NOT EXISTS venues (id TEXT PRIMARY KEY)");
	ExecRaw("CREATE TABLE IF NOT EXISTS inventory (id TEXT PRIMARY KEY, serialnumber TEXT NOT "
			"NULL, venue TEXT)");

	auto SeedVenue = [&](const std::string &VenueId, const std::vector<std::string> &Devs) {
		ExecRaw("INSERT INTO venues (id) VALUES ('" + VenueId + "') ON CONFLICT DO NOTHING");
		ExecRaw("DELETE FROM inventory WHERE venue = '" + VenueId + "'");
		for (const auto &Sn : Devs) {
			ExecRaw("INSERT INTO inventory (id, serialnumber, venue) VALUES ('" + VenueId + "-" +
					Sn + "', '" + Sn + "', '" + VenueId + "')");
		}
	};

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
		SeedVenue("venue-1", {"sn-1", "sn-2"});
		SeedVenue("sub-venue-1", {});

		constexpr int Racers = 8;
		std::atomic<bool> Gate{false};
		std::atomic<int> Created{0}, Conflicts{0};
		std::vector<std::future<void>> Futures;
		for (int i = 0; i < Racers; ++i) {
			Futures.push_back(std::async(std::launch::async, [&, i]() {
				while (!Gate.load())
					std::this_thread::yield();
				OpenWifi::DurableJobRecord Rec;
				std::vector<std::string> Serials;
				const auto St = Db.CreateVenueJob(
					"job-race-" + std::to_string(i), "venue_reboot", "venue-1", std::nullopt,
					"usr-1", "pod-" + std::to_string(i), 180, 3, Serials, Rec);
				if (St == OpenWifi::CreateJobStatus::Created) {
					TEST_ASSERT(Serials == (std::vector<std::string>{"sn-1", "sn-2"}),
								"Winner CreateVenueJob must enumerate venue-1 devices under lock");
					Created++;
				} else if (St == OpenWifi::CreateJobStatus::Conflict) {
					Conflicts++;
				}
			}));
		}
		Gate.store(true);
		for (auto &F : Futures)
			F.get();
		TEST_ASSERT(Created.load() == 1 && Conflicts.load() == Racers - 1,
					"Concurrent CreateVenueJob on same venue must yield 1 Created and 7 Conflict");

		OpenWifi::DurableJobRecord SubRec;
		std::vector<std::string> SubSerials;
		TEST_ASSERT(Db.CreateVenueJob("job-sub-1", "venue_reboot", "sub-venue-1", std::nullopt,
									  "usr-1", "pod-1", 180, 3, SubSerials, SubRec) ==
							OpenWifi::CreateJobStatus::Created &&
						SubSerials.empty(),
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
		std::vector<std::string> DummySerials;
		TEST_ASSERT(Db.CreateVenueJob("job-after-complete", "venue_config_update", "venue-1",
									  std::nullopt, "usr-1", "pod-a", 180, 3, DummySerials,
									  NextRec) == OpenWifi::CreateJobStatus::Created,
					"Completed job must release venue lock");
		TEST_ASSERT(Db.FailJob("job-after-complete", "pod-a", 1), "FailJob must succeed");
		TEST_ASSERT(Db.CreateVenueJob("job-after-fail", "venue_upgrade", "venue-1",
									  std::string("rev-1"), "usr-2", "pod-a", 180, 2, DummySerials,
									  NextRec) == OpenWifi::CreateJobStatus::Created,
					"Failed job must release venue lock");
		TEST_ASSERT(Db.FailJob("job-after-fail", "pod-a", 1), "Cleanup FailJob must succeed");
	}

	// 3. Concurrent failover (FOR UPDATE SKIP LOCKED) & exhaustion
	{
		SeedVenue("venue-rec", {"sn-a", "sn-b"});
		OpenWifi::DurableJobRecord Rec;
		std::vector<std::string> Serials;
		TEST_ASSERT(Db.CreateVenueJob("job-failover", "venue_reboot", "venue-rec", std::nullopt,
									  "usr-1", "pod-dead", 180, 2, Serials, Rec) ==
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
		// 3a. Concurrent device progress updates + completion
		{
			std::vector<std::string> Devices;
			for (int i = 0; i < 8; ++i)
				Devices.push_back("dev-" + std::to_string(i));
			SeedVenue("venue-conc", Devices);
			OpenWifi::DurableJobRecord ConcRec;
			std::vector<std::string> Enumerated;
			TEST_ASSERT(Db.CreateVenueJob("job-conc-devices", "venue_config_update", "venue-conc",
										  std::nullopt, "usr-1", "pod-conc", 180, 3, Enumerated,
										  ConcRec) == OpenWifi::CreateJobStatus::Created &&
							Enumerated.size() == 8,
						"CreateVenueJob for concurrent device updates must succeed");

			std::atomic<bool> ConcGate{false};
			std::atomic<int> UpdatedOk{0};
			std::vector<std::future<void>> DevFutures;
			for (int i = 0; i < 8; ++i) {
				DevFutures.push_back(std::async(std::launch::async, [&, i]() {
					while (!ConcGate.load())
						std::this_thread::yield();
					bool Valid = false;
					const char *State = (i % 2 == 0) ? "succeeded" : "failed";
					if (Db.UpdateDeviceStatus("job-conc-devices", "pod-conc", 1,
											  "dev-" + std::to_string(i), State, 180, Valid) &&
						Valid) {
						UpdatedOk++;
					}
				}));
			}
			ConcGate.store(true);
			for (auto &F : DevFutures)
				F.get();
			TEST_ASSERT(UpdatedOk.load() == 8,
						"All 8 concurrent device updates on same job must succeed");
			bool Done = false;
			TEST_ASSERT(Db.CompleteJobIfNoPendingDevices("job-conc-devices", "pod-conc", 1, Done) &&
							Done,
						"Job must complete once all concurrent device updates finish");
			std::vector<OpenWifi::JobStatusSummary> Summary;
			TEST_ASSERT(Db.GetJobsStatusForUser("usr-1", {"job-conc-devices"}, Summary) &&
							Summary.size() == 1 && Summary[0].status == "completed" &&
							Summary[0].succeeded_count == 4 && Summary[0].failed_count == 4 &&
							Summary[0].pending_count == 0,
						"All 8 concurrent device outcomes must be preserved without overwriting");
		}

		// 3b. Successful lease renewal prevents reclaim
		{
			SeedVenue("venue-renew", {"sn-1"});
			OpenWifi::DurableJobRecord LeaseRec;
			std::vector<std::string> Serials;
			TEST_ASSERT(Db.CreateVenueJob("job-renew-ok", "venue_reboot", "venue-renew",
										  std::nullopt, "usr-1", "pod-renew", 5, 3, Serials,
										  LeaseRec) == OpenWifi::CreateJobStatus::Created,
						"CreateVenueJob for lease renewal must succeed");
			const auto OrigExpires = [&]() {
				std::int64_t Val = 0;
				Poco::Data::Session S = Pool.get();
				S << "SELECT lease_expires_at FROM jobs WHERE id = 'job-renew-ok'",
					Poco::Data::Keywords::into(Val), Poco::Data::Keywords::now;
				return Val;
			}();
			bool Renewed = false;
			TEST_ASSERT(Db.RenewLease("job-renew-ok", "pod-renew", 1, 180, Renewed) && Renewed,
						"RenewLease for valid owner and unexpired lease must succeed");
			std::int64_t NewExpires = 0;
			{
				Poco::Data::Session S = Pool.get();
				S << "SELECT lease_expires_at FROM jobs WHERE id = 'job-renew-ok'",
					Poco::Data::Keywords::into(NewExpires), Poco::Data::Keywords::now;
			}
			TEST_ASSERT(NewExpires > OrigExpires,
						"RenewLease with longer duration must increase lease_expires_at");
			std::vector<OpenWifi::DurableJobRecord> Reclaimed;
			TEST_ASSERT(Db.ClaimExpiredJobs("pod-thief", 180, 4, Reclaimed) && Reclaimed.empty(),
						"Another replica must not claim a renewed job");
			TEST_ASSERT(Db.FailJob("job-renew-ok", "pod-renew", 1), "Cleanup FailJob must succeed");
		}

		// 3c. Recovery after earlier successes & failures preserves full counts for sync
		{
			SeedVenue("venue-rec-mixed", {"sn-1", "sn-2", "sn-3"});
			OpenWifi::DurableJobRecord Rec2;
			std::vector<std::string> Serials;
			TEST_ASSERT(Db.CreateVenueJob("job-rec-mixed", "venue_reboot", "venue-rec-mixed",
										  std::nullopt, "usr-1", "pod-dead", 180, 3, Serials,
										  Rec2) == OpenWifi::CreateJobStatus::Created,
						"CreateVenueJob for mixed recovery must succeed");
			bool Valid = false;
			TEST_ASSERT(Db.UpdateDeviceStatus("job-rec-mixed", "pod-dead", 1, "sn-1", "succeeded",
											  180, Valid) &&
							Valid,
						"sn-1 initial success must persist");
			TEST_ASSERT(Db.UpdateDeviceStatus("job-rec-mixed", "pod-dead", 1, "sn-2", "failed",
											  180, Valid) &&
							Valid,
						"sn-2 initial failure must persist");
			ExecRaw("UPDATE jobs SET lease_expires_at = lease_expires_at - 1000 WHERE id = "
					"'job-rec-mixed'");

			std::vector<OpenWifi::DurableJobRecord> Reclaimed;
			TEST_ASSERT(Db.ClaimExpiredJobs("pod-recover", 180, 4, Reclaimed) &&
							Reclaimed.size() == 1,
						"Recovering instance must claim expired mixed job");
			TEST_ASSERT(Reclaimed[0].lease_generation > 1,
						"Recovered job must have lease_generation > 1 (suppresses attempt-local notification)");
			TEST_ASSERT(Reclaimed[0].PendingDevices() == std::vector<std::string>{"sn-3"},
						"Recovered job must execute only pending device sn-3");
			TEST_ASSERT(Db.UpdateDeviceStatus("job-rec-mixed", "pod-recover",
											  Reclaimed[0].lease_generation, "sn-3", "succeeded",
											  180, Valid) &&
							Valid,
						"Recovered owner must persist sn-3 succeeded");
			bool Done = false;
			TEST_ASSERT(Db.CompleteJobIfNoPendingDevices("job-rec-mixed", "pod-recover",
														 Reclaimed[0].lease_generation, Done) &&
							Done,
						"Recovered job must complete");
			std::vector<OpenWifi::JobStatusSummary> Summary;
			TEST_ASSERT(Db.GetJobsStatusForUser("usr-1", {"job-rec-mixed"}, Summary) &&
							Summary.size() == 1 && Summary[0].status == "completed" &&
							Summary[0].succeeded_count == 2 && Summary[0].failed_count == 1 &&
							Summary[0].pending_count == 0,
						"Durable sync status after recovery must include earlier successes and failures");
		}
	}

	// 4. Batched user-scoped status query (isolation + >200 IDs)
	{
		SeedVenue("v-sync-1", {"s1", "s2", "s3"});
		SeedVenue("v-sync-2", {"s9"});
		OpenWifi::DurableJobRecord J;
		std::vector<std::string> Serials;
		TEST_ASSERT(Db.CreateVenueJob("job-u1-sync", "venue_reboot", "v-sync-1", std::nullopt,
									  "usr-1", "pod-1", 180, 3, Serials, J) ==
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
									  "usr-2", "pod-1", 180, 3, Serials, J) ==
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

	// 5. Cross-replica serialization between job creation and device transfers (two independent SessionPools)
	{
		Poco::Data::SessionPool Pool2(
			"PostgreSQL", BaseConnStr + " options=-csearch_path=" + TestSchema, 4, 16, 60);
		OpenWifi::JobsDB DbReplica2(OpenWifi::DBType::pgsql, Pool2, Logger);

		auto CheckTransfer = [&](OpenWifi::JobsDB &TargetDb, Poco::Data::SessionPool &TargetPool,
								 const std::string &Src, const std::string &Dst,
								 OpenWifi::VenueTransferStatus Expected, const char *Msg) {
			OpenWifi::DbTransaction Tx(TargetPool.get(), Logger);
			const auto St = TargetDb.AuthorizeVenueTransfer(Tx, Src, Dst);
			TEST_ASSERT(St == Expected, Msg);
			TEST_ASSERT(St == OpenWifi::VenueTransferStatus::Error ? Tx.HasFailed() :
						(St == OpenWifi::VenueTransferStatus::Allowed ? Tx.Commit() : Tx.Rollback()),
						Msg);
		};
		auto MoveDev = [&](OpenWifi::DbTransaction &Tx, const std::string &Sn, const std::string &Dst) {
			Tx.Session() << "UPDATE inventory SET venue = '" + Dst + "' WHERE serialnumber = '" + Sn + "'",
				Poco::Data::Keywords::now;
			TEST_ASSERT(Tx.Commit(), "Transfer commit must succeed");
		};

		// 5a. Bidirectional concurrent A -> B and B -> A transfers must not deadlock
		SeedVenue("lock-order-a", {"d-a"});
		SeedVenue("lock-order-b", {"d-b"});
		{
			std::atomic<bool> Gate{false};
			auto RunPair = [&](OpenWifi::JobsDB &D, Poco::Data::SessionPool &P, const std::string &A,
							   const std::string &B) {
				return std::async(std::launch::async, [&]() {
					while (!Gate.load())
						std::this_thread::yield();
					CheckTransfer(D, P, A, B, OpenWifi::VenueTransferStatus::Allowed,
								  "Bidirectional AuthorizeVenueTransfer must succeed without deadlock");
				});
			};
			auto F1 = RunPair(Db, Pool, "lock-order-a", "lock-order-b");
			auto F2 = RunPair(DbReplica2, Pool2, "lock-order-b", "lock-order-a");
			Gate.store(true);
			F1.get();
			F2.get();
		}

		// 5b. Forced Commit Order 1: Transfer wins venue lock first -> Job Creation excludes moved device
		SeedVenue("order1-a", {"order1-dev", "order1-stay"});
		SeedVenue("order1-b", {});
		{
			std::atomic<bool> TransferLocked{false};
			std::thread TransferThr([&]() {
				OpenWifi::DbTransaction Tx(Pool.get(), Logger);
				TEST_ASSERT(Db.AuthorizeVenueTransfer(Tx, "order1-a", "order1-b") ==
								OpenWifi::VenueTransferStatus::Allowed,
							"Order 1 transfer must acquire venue lock first");
				TransferLocked.store(true);
				std::this_thread::sleep_for(std::chrono::milliseconds(80));
				MoveDev(Tx, "order1-dev", "order1-b");
			});
			while (!TransferLocked.load())
				std::this_thread::yield();

			std::vector<std::string> Snapshot;
			OpenWifi::DurableJobRecord Rec;
			std::thread JobThr([&]() {
				TEST_ASSERT(DbReplica2.CreateVenueJob("job-order1", "venue_reboot", "order1-a",
													  std::nullopt, "usr-1", "pod-2", 180, 3,
													  Snapshot, Rec) == OpenWifi::CreateJobStatus::Created,
							"Order 1 job creation must succeed after transfer commits");
			});
			TransferThr.join();
			JobThr.join();
			TEST_ASSERT(Snapshot == (std::vector<std::string>{"order1-stay"}) &&
							Rec.devices.count("order1-dev") == 0,
						"When transfer commits first, CreateVenueJob snapshot must exclude moved device");
		}

		// 5c. Forced Commit Order 2: Job Creation wins lock first (PG trigger) -> Transfer gets Conflict
		SeedVenue("order2-a", {"order2-dev"});
		SeedVenue("order2-b", {});
		{
			auto WaitSql = [&](const std::string &Sql) {
				bool Ready = false;
				for (int i = 0; i < 200; ++i) {
					int N = 0;
					Poco::Data::Session S = Pool.get();
					S << Sql, Poco::Data::Keywords::into(N), Poco::Data::Keywords::now;
					if (N > 0) {
						Ready = true;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				TEST_ASSERT(Ready, "Timed out waiting for PostgreSQL lock condition: " + Sql);
			};
			ExecRaw("CREATE OR REPLACE FUNCTION " + TestSchema +
					".test_pause_job_insert() RETURNS trigger AS "
					"'BEGIN IF NEW.id = ''job-order2'' THEN PERFORM pg_advisory_lock(777001); "
					"PERFORM pg_advisory_unlock(777001); END IF; RETURN NEW; END;' LANGUAGE plpgsql");
			ExecRaw("CREATE TRIGGER trg_pause_job_insert BEFORE INSERT ON jobs FOR EACH ROW EXECUTE FUNCTION " +
					TestSchema + ".test_pause_job_insert()");

			Poco::Data::Session Ctrl = Pool.get();
			Ctrl << "SELECT pg_advisory_lock(777001)", Poco::Data::Keywords::now;
			std::vector<std::string> Snapshot;
			OpenWifi::DurableJobRecord Rec;
			std::thread JobThr([&]() {
				TEST_ASSERT(Db.CreateVenueJob("job-order2", "venue_config_update", "order2-a",
											  std::nullopt, "usr-1", "pod-1", 180, 3, Snapshot, Rec) ==
								OpenWifi::CreateJobStatus::Created,
							"Order 2 job creation must succeed");
			});
			WaitSql("SELECT COUNT(*) FROM pg_locks WHERE locktype = 'advisory' AND NOT granted AND classid = 0 AND objid = 777001");

			std::thread TransferThr([&]() {
				CheckTransfer(DbReplica2, Pool2, "order2-a", "order2-b",
							  OpenWifi::VenueTransferStatus::Conflict,
							  "When job creation wins first, waiting transfer must get Conflict");
			});
			WaitSql("SELECT COUNT(*) FROM pg_stat_activity WHERE pid <> pg_backend_pid() AND "
					"state = 'active' AND wait_event_type = 'Lock' AND query LIKE '%venues%'");
			Ctrl << "SELECT pg_advisory_unlock(777001)", Poco::Data::Keywords::now;
			TransferThr.join();
			JobThr.join();
			ExecRaw("DROP TRIGGER IF EXISTS trg_pause_job_insert ON jobs");
			ExecRaw("DROP FUNCTION IF EXISTS " + TestSchema + ".test_pause_job_insert()");

			std::string PersistedVenue;
			Poco::Data::Session S = Pool.get();
			S << "SELECT venue FROM inventory WHERE serialnumber = 'order2-dev'",
				Poco::Data::Keywords::into(PersistedVenue), Poco::Data::Keywords::now;
			TEST_ASSERT(PersistedVenue == "order2-a" &&
							Snapshot == (std::vector<std::string>{"order2-dev"}),
						"Rejected transfer must leave device in source venue");
		}

		// 5d. Concurrent tight race loop across two independent SessionPools
		SeedVenue("tight-b", {});
		for (int Round = 0; Round < 10; ++Round) {
			const std::string JobId = "job-tight-" + std::to_string(Round);
			const std::string DevSn = "tight-dev-" + std::to_string(Round);
			SeedVenue("tight-a", {DevSn});
			std::atomic<bool> Gate{false};
			OpenWifi::CreateJobStatus JobRes = OpenWifi::CreateJobStatus::Error;
			OpenWifi::VenueTransferStatus MoveRes = OpenWifi::VenueTransferStatus::Error;
			std::vector<std::string> Snapshot;
			OpenWifi::DurableJobRecord Rec;
			std::thread TJob([&]() {
				while (!Gate.load())
					std::this_thread::yield();
				JobRes = Db.CreateVenueJob(JobId, "venue_upgrade", "tight-a", std::string("rev-1"),
										   "usr-1", "pod-1", 180, 3, Snapshot, Rec);
			});
			std::thread TMove([&]() {
				while (!Gate.load())
					std::this_thread::yield();
				OpenWifi::DbTransaction Tx(Pool2.get(), Logger);
				MoveRes = DbReplica2.AuthorizeVenueTransfer(Tx, "tight-a", "tight-b");
				if (MoveRes == OpenWifi::VenueTransferStatus::Allowed)
					MoveDev(Tx, DevSn, "tight-b");
				else
					TEST_ASSERT(Tx.Rollback(), "Tight race conflicted transfer must roll back");
			});
			Gate.store(true);
			TJob.join();
			TMove.join();
			std::string FinalVenue;
			Poco::Data::Session S = Pool.get();
			S << "SELECT venue FROM inventory WHERE serialnumber = '" + DevSn + "'",
				Poco::Data::Keywords::into(FinalVenue), Poco::Data::Keywords::now;
			TEST_ASSERT(JobRes == OpenWifi::CreateJobStatus::Created &&
							((MoveRes == OpenWifi::VenueTransferStatus::Allowed && FinalVenue == "tight-b" && Snapshot.empty()) ||
							 (MoveRes == OpenWifi::VenueTransferStatus::Conflict && FinalVenue == "tight-a" && Snapshot == std::vector<std::string>{DevSn})),
						"Tight race must serialize transfer and job snapshot without overlap");
			ExecRaw("UPDATE jobs SET status = 'completed', completed_at = 1700000000 WHERE id = '" + JobId + "'");
		}

		// 5e. Entry/same-venue, expiry/recovery retention, terminal release, VenueNotFound, and fail-closed checks
		{
			SeedVenue("rel-c", {"rel-dev"});
			SeedVenue("rel-b", {});
			CheckTransfer(Db, Pool, "rel-c", "order2-a", OpenWifi::VenueTransferStatus::Allowed, "Idle->running B must succeed");
			CheckTransfer(Db, Pool, "", "order2-a", OpenWifi::VenueTransferStatus::Allowed, "Entity->running B must succeed");
			CheckTransfer(Db, Pool, "order2-a", "order2-a", OpenWifi::VenueTransferStatus::Allowed, "Same-venue edit must succeed");
			CheckTransfer(Db, Pool, "order2-a", "", OpenWifi::VenueTransferStatus::Conflict, "Venue->entity clear must block while running");

			ExecRaw("UPDATE jobs SET lease_expires_at = lease_expires_at - 1000 WHERE id = 'job-order2'");
			CheckTransfer(Db, Pool, "order2-a", "rel-b", OpenWifi::VenueTransferStatus::Conflict, "Expired running job must block transfer");
			std::vector<OpenWifi::DurableJobRecord> Reclaimed;
			TEST_ASSERT(Db.ClaimExpiredJobs("pod-2", 180, 8, Reclaimed) && !Reclaimed.empty(), "Reclaim job-order2");
			CheckTransfer(Db, Pool, "order2-a", "rel-b", OpenWifi::VenueTransferStatus::Conflict, "Recovered running job must block transfer");
			ExecRaw("UPDATE jobs SET lease_expires_at = lease_expires_at - 1000, attempt_count = max_attempts WHERE id = 'job-order2'");
			std::vector<OpenWifi::DurableJobRecord> Exhausted;
			TEST_ASSERT(Db.FailJobsWithExhaustedAttempts(Exhausted), "Exhaust job-order2");
			CheckTransfer(Db, Pool, "order2-a", "rel-b", OpenWifi::VenueTransferStatus::Allowed, "Exhausted terminal job must release lock");
			CheckTransfer(Db, Pool, "order2-a", "", OpenWifi::VenueTransferStatus::Allowed, "Exhausted job must allow venue clear");

			SeedVenue("rel-d", {"d1", "d2"});
			for (const char *Op : {"venue_config_update", "venue_reboot", "venue_upgrade"}) {
				OpenWifi::DurableJobRecord OpRec;
				std::vector<std::string> OpSerials;
				const std::string OpId = std::string("job-op-") + Op;
				TEST_ASSERT(Db.CreateVenueJob(OpId, Op, "rel-d",
											  std::string(Op) == "venue_upgrade" ? std::optional<std::string>("r1") : std::nullopt,
											  "usr-1", "pod-1", 180, 3, OpSerials, OpRec) == OpenWifi::CreateJobStatus::Created,
							Op);
				bool Valid = false, Completed = false;
				TEST_ASSERT(Db.UpdateDeviceStatus(OpId, "pod-1", 1, "d1", "succeeded", 180, Valid) && Valid, "Mark d1 succeeded");
				CheckTransfer(Db, Pool, "rel-d", "rel-b", OpenWifi::VenueTransferStatus::Conflict, "Partial terminal job must still block transfer");
				TEST_ASSERT(Db.UpdateDeviceStatus(OpId, "pod-1", 1, "d2", "failed", 180, Valid) && Valid &&
								Db.CompleteJobIfNoPendingDevices(OpId, "pod-1", 1, Completed) && Completed,
							"Complete mixed terminal job");
				CheckTransfer(Db, Pool, "rel-d", "rel-b", OpenWifi::VenueTransferStatus::Allowed, "Completed job must release lock");
			}

			OpenWifi::DurableJobRecord Rec;
			std::vector<std::string> Serials;
			TEST_ASSERT(Db.CreateVenueJob("job-missing-v", "venue_reboot", "does-not-exist",
										  std::nullopt, "usr-1", "pod-1", 180, 3, Serials, Rec) ==
							OpenWifi::CreateJobStatus::VenueNotFound,
						"CreateVenueJob for nonexistent venue must return VenueNotFound");

			ExecRaw("ALTER TABLE inventory RENAME TO inventory_hidden");
			TEST_ASSERT(Db.CreateVenueJob("job-enum-fail", "venue_reboot", "tight-a", std::nullopt,
										  "usr-1", "pod-1", 180, 3, Serials, Rec) == OpenWifi::CreateJobStatus::Error,
						"CreateVenueJob must return Error when enumeration fails");
			ExecRaw("ALTER TABLE inventory_hidden RENAME TO inventory");
			int Count = 0;
			{
				Poco::Data::Session S = Pool.get();
				S << "SELECT COUNT(*) FROM jobs WHERE id = 'job-enum-fail'",
					Poco::Data::Keywords::into(Count), Poco::Data::Keywords::now;
			}
			TEST_ASSERT(Count == 0, "Failed CreateVenueJob must not leave a job row behind");

			CheckTransfer(Db, Pool, "missing-src-venue", "tight-b", OpenWifi::VenueTransferStatus::Error,
						  "AuthorizeVenueTransfer must fail closed when venue lock misses row");
			ExecRaw("ALTER TABLE jobs RENAME TO jobs_hidden");
			CheckTransfer(Db, Pool, "tight-a", "tight-b", OpenWifi::VenueTransferStatus::Error,
						  "AuthorizeVenueTransfer must fail closed on jobs query DB error");
			ExecRaw("ALTER TABLE jobs_hidden RENAME TO jobs");
		}
	}

	std::cout << "[JobsDB_test] All SQLite rejection and PostgreSQL durability tests passed."
			  << std::endl;
	return 0;
#endif
}
