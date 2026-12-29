/*
 * SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
 * Copyright (c) 2025 Infernet Systems Pvt Ltd
 */

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "Poco/Data/SessionPool.h"
#include "Poco/Logger.h"
#include "framework/StorageClass.h"

namespace OpenWifi {

	class DbTransaction;

	struct DurableJobRecord {
		std::string id;
		std::string type;
		std::string venue_id;
		std::optional<std::string> revision;
		std::string requested_by;
		std::string status;
		std::string owner_instance;
		std::uint64_t lease_generation = 0;
		std::uint32_t attempt_count = 0;
		std::uint32_t max_attempts = 0;
		std::map<std::string, std::string> devices;
		bool valid_devices = true;

		[[nodiscard]] std::vector<std::string> PendingDevices() const {
			std::vector<std::string> Out;
			if (!valid_devices)
				return Out;
			for (const auto &[Sn, State] : devices) {
				if (State == "pending")
					Out.push_back(Sn);
			}
			return Out;
		}
	};

	enum class CreateJobStatus { Created, Conflict, VenueNotFound, Error };
	enum class VenueTransferStatus { Allowed, Conflict, Error };

	struct JobStatusSummary {
		std::string id;
		std::string type;
		std::string venue_id;
		std::string status;
		int succeeded_count = 0;
		int failed_count = 0;
		int pending_count = 0;
	};

	class JobsDB {
	  public:
		JobsDB(OpenWifi::DBType T, Poco::Data::SessionPool &P, Poco::Logger &L);

		bool Create();

		CreateJobStatus CreateVenueJob(const std::string &Id, const std::string &Type,
									   const std::string &VenueId,
									   const std::optional<std::string> &Revision,
									   const std::string &RequestedBy,
									   const std::string &OwnerInstance,
									   std::uint64_t LeaseDurationSec, std::uint32_t MaxAttempts,
									   std::vector<std::string> &SerialNumbers,
									   DurableJobRecord &CreatedJob);

		VenueTransferStatus AuthorizeVenueTransfer(DbTransaction &tx, const std::string &SourceVenueId, const std::string &TargetVenueId);
		bool ClaimExpiredJobs(const std::string &NewOwnerInstance, std::uint64_t LeaseDurationSec, std::uint32_t Limit, std::vector<DurableJobRecord> &ClaimedJobs);
		bool RenewLease(const std::string &JobId, const std::string &OwnerInstance, std::uint64_t LeaseGeneration, std::uint64_t LeaseDurationSec, bool &Renewed);
		bool UpdateDeviceStatus(const std::string &JobId, const std::string &OwnerInstance, std::uint64_t LeaseGeneration, const std::string &SerialNumber,const std::string &NewDeviceStatus, std::uint64_t LeaseDurationSec, bool &OwnershipValid);
		bool CompleteJobIfNoPendingDevices(const std::string &JobId, const std::string &OwnerInstance, std::uint64_t LeaseGeneration, bool &Completed);
		bool FailJob(const std::string &JobId, const std::string &OwnerInstance, std::uint64_t LeaseGeneration);
		bool FailJobsWithExhaustedAttempts(std::vector<DurableJobRecord> &FailedJobs);
		bool GetJobsStatusForUser(const std::string &UserId, const std::vector<std::string> &JobIds, std::vector<JobStatusSummary> &Out);

	  private:
		OpenWifi::DBType Type_;
		Poco::Data::SessionPool &Pool_;
		Poco::Logger &Logger_;

		[[nodiscard]] std::string ConvertParams(const std::string &Sql) const;
	};

} // namespace OpenWifi
