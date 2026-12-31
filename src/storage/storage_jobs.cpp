/*
 * SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
 * Copyright (c) 2025 Infernet Systems Pvt Ltd
 */

#include "storage/storage_jobs.h"

#include <set>
#include <sstream>
#include <unordered_set>

#include "Poco/Data/Session.h"
#include "Poco/Data/Statement.h"
#include "Poco/JSON/Array.h"
#include "Poco/JSON/Object.h"
#include "Poco/JSON/Parser.h"
#include "Poco/Tuple.h"
#include "fmt/format.h"
#include "framework/DbTransaction.h"

namespace OpenWifi {

	namespace {
		using JobRowTuple =
			Poco::Tuple<std::string, std::string, std::string, std::string, std::string,
						std::string, std::string, Poco::Int64, int, int, std::string>;

		constexpr const char *kSelectCols =
			"id, type, venue_id, COALESCE(revision, ''), requested_by, status, owner_instance, "
			"CAST(lease_generation AS bigint), CAST(attempt_count AS int), CAST(max_attempts AS int), devices::text";

		constexpr const char *kNowEpoch = "FLOOR(EXTRACT(EPOCH FROM NOW()))::bigint";

		bool ParseDevices(const std::string &JobId, const std::string &RawJson, Poco::Logger &Logger, std::map<std::string, std::string> &Devices) {
			Devices.clear();
			auto Reject = [&](const std::string &Reason) {
				Devices.clear();
				poco_error(Logger, fmt::format("Invalid devices JSON for durable job {}: {}", JobId, Reason));
				return false;
			};
			if (RawJson.empty())
				return Reject("empty");
			try {
				const auto Parsed = Poco::JSON::Parser().parse(RawJson);
				if (Parsed.type() != typeid(Poco::JSON::Object::Ptr))
					return Reject("non-object");
				auto Obj = Parsed.extract<Poco::JSON::Object::Ptr>();
				if (Obj.isNull())
					return Reject("null object");
				for (const auto &[Key, Val] : *Obj) {
					if (Key.empty() || !Val.isString())
						return Reject("malformed entry");
					const auto State = Val.convert<std::string>();
					if (State != "pending" && State != "succeeded" && State != "failed")
						return Reject(fmt::format("invalid state '{}' for '{}'", State, Key));
					Devices.emplace(Key, State);
				}
				return true;
			} catch (const Poco::Exception &E) {
				return Reject(E.displayText());
			} catch (...) {
				return Reject("parse error");
			}
		}

		DurableJobRecord RowToRecord(const JobRowTuple &R, Poco::Logger &Logger) {
			DurableJobRecord J;
			J.id = R.get<0>();
			J.type = R.get<1>();
			J.venue_id = R.get<2>();
			if (!R.get<3>().empty())
				J.revision = R.get<3>();
			J.requested_by = R.get<4>();
			J.status = R.get<5>();
			J.owner_instance = R.get<6>();
			J.lease_generation = static_cast<std::uint64_t>(R.get<7>());
			J.attempt_count = static_cast<std::uint32_t>(R.get<8>());
			J.max_attempts = static_cast<std::uint32_t>(R.get<9>());
			J.valid_devices = ParseDevices(J.id, R.get<10>(), Logger, J.devices);
			return J;
		}

		template <typename TupleT, typename OutT, typename MapFn, typename BuildFn>
		bool RunSelectQuery(OpenWifi::DBType Type, Poco::Data::SessionPool &Pool, Poco::Logger &Logger, std::vector<OutT> &Out, MapFn MapRow, BuildFn BuildStmt) {
			Out.clear();
			if (Type != OpenWifi::DBType::pgsql)
				return false;
			try {
				Poco::Data::Session Session = Pool.get();
				Poco::Data::Statement Stmt(Session);
				std::vector<TupleT> Rows;
				BuildStmt(Stmt, Rows);
				Stmt.execute();
				Out.reserve(Rows.size());
				for (const auto &R : Rows)
					Out.push_back(MapRow(R));
				return true;
			} catch (const Poco::Exception &E) {
				Logger.log(E);
			}
			return false;
		}

		template <typename Fn>
		bool RunJobQuery(OpenWifi::DBType Type, Poco::Data::SessionPool &Pool, Poco::Logger &Logger, std::vector<DurableJobRecord> &Out, Fn BuildStmt) {
			return RunSelectQuery<JobRowTuple>(
				Type, Pool, Logger, Out,
				[&](const JobRowTuple &R) { return RowToRecord(R, Logger); }, BuildStmt);
		}

		template <typename Fn>
		bool ExecJobUpdate(OpenWifi::DBType Type, Poco::Data::SessionPool &Pool, Poco::Logger &Logger, bool *Matched, Fn BuildStmt) {
			if (Matched != nullptr)
				*Matched = false;
			if (Type != OpenWifi::DBType::pgsql)
				return false;
			try {
				Poco::Data::Session Session = Pool.get();
				Poco::Data::Statement Stmt(Session);
				std::string ReturnedId;
				BuildStmt(Stmt, ReturnedId);
				Stmt.execute();
				if (Matched != nullptr)
					*Matched = !ReturnedId.empty();
				return true;
			} catch (const Poco::Exception &E) {
				Logger.log(E);
			}
			return false;
		}

		bool RunVenueStringQuery(DbTransaction &Tx, const char *Sql, const std::string &VenueId) {
			std::string tVenue = VenueId, Out;
			Poco::Data::Statement Stmt(Tx.Session());
			Stmt << Sql, Poco::Data::Keywords::into(Out), Poco::Data::Keywords::use(tVenue);
			Stmt.execute();
			return !Out.empty();
		}

		constexpr const char *kLockVenueSql = "SELECT id FROM venues WHERE id = $1 FOR UPDATE";
		constexpr const char *kRunningJobSql =
			"SELECT id FROM jobs WHERE venue_id = $1 AND status = 'running' LIMIT 1";
	} // namespace

	JobsDB::JobsDB(OpenWifi::DBType T, Poco::Data::SessionPool &P, Poco::Logger &L) : Type_(T), Pool_(P), Logger_(L) {}

	std::string JobsDB::ConvertParams(const std::string &Sql) const {
		std::string Out;
		Out.reserve(Sql.size() * 2 + 1);
		int Idx = 1;
		for (char C : Sql)
			Out += (C == '?') ? ("$" + std::to_string(Idx++)) : std::string(1, C);
		return Out;
	}

	bool JobsDB::Create() {
		if (Type_ != OpenWifi::DBType::pgsql)
			return false;
		try {
			Poco::Data::Session Session = Pool_.get();
			Session << std::string("CREATE TABLE IF NOT EXISTS jobs "
								   "(id TEXT PRIMARY KEY, type TEXT NOT NULL, venue_id TEXT NOT NULL, "
								   "revision TEXT NULL, requested_by TEXT NOT NULL, status TEXT NOT NULL, "
								   "owner_instance TEXT NOT NULL, lease_generation BIGINT NOT NULL, "
								   "lease_expires_at BIGINT NOT NULL, attempt_count INTEGER NOT NULL, "
								   "max_attempts INTEGER NOT NULL, devices JSONB NOT NULL, "
								   "created_at BIGINT NOT NULL DEFAULT ") + kNowEpoch + ", completed_at BIGINT NULL)",
				Poco::Data::Keywords::now;

			Session << "CREATE INDEX IF NOT EXISTS jobs_status_lease_idx ON jobs (status, lease_expires_at)",
				Poco::Data::Keywords::now;
			Session << "CREATE UNIQUE INDEX IF NOT EXISTS jobs_one_running_per_venue_idx ON jobs (venue_id) WHERE status = 'running'",
				Poco::Data::Keywords::now;
			return true;
		} catch (const Poco::Exception &E) {
			Logger_.log(E);
		}
		return false;
	}

	CreateJobStatus JobsDB::CreateVenueJob(
		const std::string &Id, const std::string &Type, const std::string &VenueId,
		const std::optional<std::string> &Revision, const std::string &RequestedBy,
		const std::string &OwnerInstance, std::uint64_t LeaseDurationSec,
		std::uint32_t MaxAttempts, std::vector<std::string> &SerialNumbers,
		DurableJobRecord &CreatedJob) {
		SerialNumbers.clear();
		if (Type_ != OpenWifi::DBType::pgsql)
			return CreateJobStatus::Error;
		try {
			DbTransaction tx(Pool_.get(), Logger_);
			try {
				if (!RunVenueStringQuery(tx, kLockVenueSql, VenueId))
					return CreateJobStatus::VenueNotFound;
				if (RunVenueStringQuery(tx, kRunningJobSql, VenueId))
					return CreateJobStatus::Conflict;

				std::string tVenue = VenueId;
				Poco::Data::Statement EnumStmt(tx.Session());
				EnumStmt << "SELECT DISTINCT serialnumber FROM inventory WHERE venue = $1 ORDER BY serialnumber ASC", Poco::Data::Keywords::into(SerialNumbers), Poco::Data::Keywords::use(tVenue);
				EnumStmt.execute();

				std::map<std::string, std::string> DeviceStates;
				Poco::JSON::Object DevicesObj;
				for (const auto &Sn : SerialNumbers) {
					DeviceStates.emplace(Sn, "pending");
					DevicesObj.set(Sn, "pending");
				}
				std::ostringstream OS;
				DevicesObj.stringify(OS);
				std::string DevicesJson = OS.str();

				std::string tId = Id, tType = Type, tRev = Revision.value_or(""), tReq = RequestedBy, tOwner = OwnerInstance;
				Poco::Int64 tLease = static_cast<Poco::Int64>(LeaseDurationSec);
				int tMax = static_cast<int>(MaxAttempts);
				Poco::Data::Statement Stmt(tx.Session());
				std::string Sql =
					"INSERT INTO jobs "
					"(id, type, venue_id, revision, requested_by, status, owner_instance, "
					"lease_generation, lease_expires_at, attempt_count, max_attempts, devices, "
					"created_at, completed_at) VALUES (?, ?, ?, " +
					std::string(Revision.has_value() ? "?" : "NULL") +
					", ?, 'running', ?, 1, " + std::string(kNowEpoch) +
					" + CAST(? AS bigint), 1, ?, CAST(? AS jsonb), " +
					std::string(kNowEpoch) + ", NULL)";
				Stmt << ConvertParams(Sql), Poco::Data::Keywords::use(tId),
					Poco::Data::Keywords::use(tType), Poco::Data::Keywords::use(tVenue);
				if (Revision.has_value())
					Stmt, Poco::Data::Keywords::use(tRev);
				Stmt, Poco::Data::Keywords::use(tReq), Poco::Data::Keywords::use(tOwner),
					Poco::Data::Keywords::use(tLease), Poco::Data::Keywords::use(tMax),
					Poco::Data::Keywords::use(DevicesJson);
				Stmt.execute();
				if (!tx.Commit()) {
					SerialNumbers.clear();
					return CreateJobStatus::Error;
				}

				CreatedJob = DurableJobRecord{Id,		   Type,		 VenueId,
											  Revision,	   RequestedBy,	 "running",
											  OwnerInstance, 1,			 1,
											  MaxAttempts, std::move(DeviceStates)};
				return CreateJobStatus::Created;
			} catch (const Poco::Exception &E) {
				SerialNumbers.clear();
				tx.MarkFailed(E);
				if (detail::ExtractSqlState(E) == "23505" &&
					(E.displayText().find("jobs_one_running_per_venue_idx") != std::string::npos ||
					 E.message().find("jobs_one_running_per_venue_idx") != std::string::npos)) {
					return CreateJobStatus::Conflict;
				}
				Logger_.log(E);
			}
		} catch (const Poco::Exception &E) {
			SerialNumbers.clear();
			Logger_.log(E);
		}
		return CreateJobStatus::Error;
	}

	VenueTransferStatus JobsDB::AuthorizeVenueTransfer(DbTransaction &tx, const std::string &SourceVenueId, const std::string &TargetVenueId) {
		if (Type_ != OpenWifi::DBType::pgsql) {
			tx.MarkFailed();
			return VenueTransferStatus::Error;
		}
		if (SourceVenueId == TargetVenueId)
			return VenueTransferStatus::Allowed;

		std::set<std::string> VenueIds;
		if (!SourceVenueId.empty())
			VenueIds.insert(SourceVenueId);
		if (!TargetVenueId.empty())
			VenueIds.insert(TargetVenueId);

		try {
			for (const auto &Vid : VenueIds) {
				if (!RunVenueStringQuery(tx, kLockVenueSql, Vid)) {
					tx.MarkFailed();
					return VenueTransferStatus::Error;
				}
			}
			if (!SourceVenueId.empty() && RunVenueStringQuery(tx, kRunningJobSql, SourceVenueId))
				return VenueTransferStatus::Conflict;
			return VenueTransferStatus::Allowed;
		} catch (const Poco::Exception &E) {
			Logger_.log(E);
			tx.MarkFailed(E);
		} catch (...) {
			tx.MarkFailed();
		}
		return VenueTransferStatus::Error;
	}

	bool JobsDB::ClaimExpiredJobs(const std::string &NewOwnerInstance,
								  std::uint64_t LeaseDurationSec, std::uint32_t Limit,
								  std::vector<DurableJobRecord> &ClaimedJobs) {
		ClaimedJobs.clear();
		if (Type_ != OpenWifi::DBType::pgsql)
			return false;
		if (Limit == 0)
			return true;
		std::string tOwner = NewOwnerInstance;
		Poco::Int64 tLease = static_cast<Poco::Int64>(LeaseDurationSec);
		int tLimit = static_cast<int>(Limit);
		return RunJobQuery(Type_, Pool_, Logger_, ClaimedJobs, [&](auto &S, auto &R) {
			S << ConvertParams(
					 std::string("UPDATE jobs "
								 "SET owner_instance = ?, lease_generation = lease_generation + 1, "
								 "attempt_count = attempt_count + 1, "
								 "lease_expires_at = ") +
					 kNowEpoch +
					 " + CAST(? AS bigint) "
					 "WHERE id IN (SELECT id FROM jobs "
					 "WHERE status = 'running' AND lease_expires_at < " +
					 kNowEpoch +
					 " AND attempt_count < max_attempts ORDER BY created_at LIMIT CAST(? AS int) "
					 "FOR UPDATE SKIP LOCKED) "
					 "AND status = 'running' AND lease_expires_at < " +
					 kNowEpoch + " AND attempt_count < max_attempts RETURNING " +
					 std::string(kSelectCols)),
				Poco::Data::Keywords::into(R), Poco::Data::Keywords::use(tOwner),
				Poco::Data::Keywords::use(tLease), Poco::Data::Keywords::use(tLimit);
		});
	}

	bool JobsDB::RenewLease(const std::string &JobId, const std::string &OwnerInstance,
							std::uint64_t LeaseGeneration, std::uint64_t LeaseDurationSec,
							bool &Renewed) {
		Poco::Int64 tLease = static_cast<Poco::Int64>(LeaseDurationSec);
		std::string tId = JobId, tOwner = OwnerInstance;
		Poco::Int64 tGen = static_cast<Poco::Int64>(LeaseGeneration);
		return ExecJobUpdate(Type_, Pool_, Logger_, &Renewed, [&](auto &Stmt, auto &ReturnedId) {
			std::string Sql =
				std::string("UPDATE jobs SET lease_expires_at = ") + kNowEpoch +
				" + CAST(? AS bigint) "
				"WHERE id = ? AND owner_instance = ? AND lease_generation = CAST(? AS bigint) "
				"AND status = 'running' AND lease_expires_at >= " + kNowEpoch + " RETURNING id";
			Stmt << ConvertParams(Sql), Poco::Data::Keywords::into(ReturnedId),
				Poco::Data::Keywords::use(tLease), Poco::Data::Keywords::use(tId),
				Poco::Data::Keywords::use(tOwner), Poco::Data::Keywords::use(tGen);
		});
	}

	bool JobsDB::UpdateDeviceStatus(const std::string &JobId, const std::string &OwnerInstance,
									std::uint64_t LeaseGeneration,
									const std::string &SerialNumber,
									const std::string &NewDeviceStatus,
									std::uint64_t LeaseDurationSec, bool &OwnershipValid) {
		std::string tSnCond = SerialNumber, tSnPath = SerialNumber, tDevStatus = NewDeviceStatus,
					tId = JobId, tOwner = OwnerInstance;
		Poco::Int64 tLease = static_cast<Poco::Int64>(LeaseDurationSec);
		Poco::Int64 tGen = static_cast<Poco::Int64>(LeaseGeneration);
		return ExecJobUpdate(
			Type_, Pool_, Logger_, &OwnershipValid, [&](auto &Stmt, auto &ReturnedId) {
				std::string Sql =
					"UPDATE jobs "
					"SET devices = CASE WHEN devices ->> CAST(? AS text) = 'pending' "
					"THEN jsonb_set(devices, ARRAY[CAST(? AS text)], to_jsonb(CAST(? AS text)), "
					"false) ELSE devices END, "
					"lease_expires_at = " +
					std::string(kNowEpoch) +
					" + CAST(? AS bigint) "
					"WHERE id = ? AND owner_instance = ? AND lease_generation = CAST(? AS bigint) "
					"AND status = 'running' AND lease_expires_at >= " +
					kNowEpoch + " RETURNING id";
				Stmt << ConvertParams(Sql), Poco::Data::Keywords::into(ReturnedId),
					Poco::Data::Keywords::use(tSnCond), Poco::Data::Keywords::use(tSnPath),
					Poco::Data::Keywords::use(tDevStatus), Poco::Data::Keywords::use(tLease),
					Poco::Data::Keywords::use(tId), Poco::Data::Keywords::use(tOwner),
					Poco::Data::Keywords::use(tGen);
			});
	}

	bool JobsDB::CompleteJobIfNoPendingDevices(const std::string &JobId,
											   const std::string &OwnerInstance,
											   std::uint64_t LeaseGeneration, bool &Completed) {
		std::string tId = JobId, tOwner = OwnerInstance;
		Poco::Int64 tGen = static_cast<Poco::Int64>(LeaseGeneration);
		return ExecJobUpdate(
			Type_, Pool_, Logger_, &Completed, [&](auto &Stmt, auto &ReturnedId) {
				std::string Sql =
					"UPDATE jobs SET status = 'completed', completed_at = " +
					std::string(kNowEpoch) +
					" WHERE id = ? AND owner_instance = ? AND lease_generation = CAST(? AS bigint) "
					"AND status = 'running' AND lease_expires_at >= " +
					kNowEpoch +
					" AND NOT EXISTS (SELECT 1 FROM jsonb_each_text(devices) kv WHERE kv.value = "
					"'pending') RETURNING id";
				Stmt << ConvertParams(Sql), Poco::Data::Keywords::into(ReturnedId),
					Poco::Data::Keywords::use(tId), Poco::Data::Keywords::use(tOwner),
					Poco::Data::Keywords::use(tGen);
			});
	}

	bool JobsDB::FailJob(const std::string &JobId, const std::string &OwnerInstance, std::uint64_t LeaseGeneration) {
		std::string tId = JobId, tOwner = OwnerInstance;
		Poco::Int64 tGen = static_cast<Poco::Int64>(LeaseGeneration);
		return ExecJobUpdate(Type_, Pool_, Logger_, nullptr, [&](auto &Stmt, auto &) {
			std::string Sql =
				"UPDATE jobs SET status = 'failed', completed_at = " + std::string(kNowEpoch) +
				" WHERE id = ? AND owner_instance = ? AND lease_generation = CAST(? AS bigint) "
				"AND status = 'running' AND lease_expires_at >= " +
				std::string(kNowEpoch);
			Stmt << ConvertParams(Sql), Poco::Data::Keywords::use(tId),
				Poco::Data::Keywords::use(tOwner), Poco::Data::Keywords::use(tGen);
		});
	}

	bool JobsDB::FailJobsWithExhaustedAttempts(std::vector<DurableJobRecord> &FailedJobs) {
		return RunJobQuery(Type_, Pool_, Logger_, FailedJobs, [&](auto &S, auto &R) {
			S << (std::string("UPDATE jobs SET status = 'failed', completed_at = ") + kNowEpoch +
				  " WHERE status = 'running' AND lease_expires_at < " + kNowEpoch +
				  " AND attempt_count >= max_attempts RETURNING " + std::string(kSelectCols)),
				Poco::Data::Keywords::into(R);
		});
	}

	bool JobsDB::GetJobsStatusForUser(const std::string &UserId, const std::vector<std::string> &JobIds, std::vector<JobStatusSummary> &Out) {
		Out.clear();
		if (UserId.empty())
			return false;
		Poco::JSON::Array IdsArray;
		std::unordered_set<std::string> Seen;
		for (const auto &Id : JobIds) {
			if (!Id.empty() && Seen.insert(Id).second)
				IdsArray.add(Id);
		}
		if (Seen.empty())
			return Type_ == OpenWifi::DBType::pgsql;

		std::ostringstream OS;
		IdsArray.stringify(OS);
		std::string tUserId = UserId;
		std::string tJobIdsJson = OS.str();
		using SummaryTuple = Poco::Tuple<std::string, std::string, std::string, std::string, int, int, int>;
		return RunSelectQuery<SummaryTuple>(
			Type_, Pool_, Logger_, Out,
			[](const SummaryTuple &R) {
				return JobStatusSummary{R.get<0>(), R.get<1>(), R.get<2>(), R.get<3>(), R.get<4>(), R.get<5>(), R.get<6>()};
			},
			[&](auto &Stmt, auto &Rows) {
				Stmt << ConvertParams(
							"SELECT j.id, j.type, j.venue_id, j.status, "
							"COALESCE(c.succeeded_count, 0)::int, "
							"COALESCE(c.failed_count, 0)::int, "
							"COALESCE(c.pending_count, 0)::int "
							"FROM jobs j LEFT JOIN LATERAL ("
							"SELECT COUNT(*) FILTER (WHERE kv.value = 'succeeded') AS succeeded_count, "
							"COUNT(*) FILTER (WHERE kv.value = 'failed') AS failed_count, "
							"COUNT(*) FILTER (WHERE kv.value = 'pending') AS pending_count "
							"FROM jsonb_each_text(j.devices) kv) c ON TRUE "
							"WHERE j.requested_by = ? "
							"AND j.id IN (SELECT jsonb_array_elements_text(CAST(? AS jsonb)))"),
					Poco::Data::Keywords::into(Rows), Poco::Data::Keywords::use(tUserId),
					Poco::Data::Keywords::use(tJobIdsJson);
			});
	}

} // namespace OpenWifi
