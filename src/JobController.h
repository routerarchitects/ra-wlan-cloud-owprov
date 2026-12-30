//
// Created by stephane bourque on 2021-10-28.
//

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "Poco/Exception.h"
#include "fmt/format.h"
#include "framework/SubSystemServer.h"
#include "framework/utils.h"
#include "storage/storage_jobs.h"

namespace OpenWifi {

	namespace ProvObjects {
		struct Venue;
	}

	class Job : public Poco::Runnable {
	  public:
		Job(const DurableJobRecord &Record, std::string Name, Poco::Logger &L) : record_(Record), name_(std::move(Name)), Logger_(L) {}

		virtual void run() = 0;
		[[nodiscard]] const std::string &Name() const { return name_; }
		[[nodiscard]] const std::string &JobId() const { return record_.id; }
		[[nodiscard]] const std::string &VenueId() const { return record_.venue_id; }
		[[nodiscard]] const std::string &RequestedBy() const { return record_.requested_by; }
		[[nodiscard]] const std::string &OwnerInstance() const { return record_.owner_instance; }
		[[nodiscard]] std::uint64_t LeaseGeneration() const { return record_.lease_generation; }
		[[nodiscard]] const std::optional<std::string> &Revision() const {
			return record_.revision;
		}
		[[nodiscard]] std::vector<std::string> PendingDevices() const {
			return record_.PendingDevices();
		}
		Poco::Logger &Logger() { return Logger_; }

		void Start() { started_ = Utils::Now(); }
		[[nodiscard]] uint64_t Started() const { return started_; }

		[[nodiscard]] bool IsOwnershipLost() const { return ownershipLost_.load(); }
		void MarkOwnershipLost() { ownershipLost_ = true; }
		void RequestStop() { stopRequested_ = true; }
		[[nodiscard]] bool IsStopRequested() const { return stopRequested_.load(); }
		[[nodiscard]] bool IsLocalLeaseExpired() const;
		[[nodiscard]] bool ShouldStop() const {
			return IsOwnershipLost() || IsStopRequested() || IsLocalLeaseExpired();
		}
		[[nodiscard]] uint64_t LastRenewedAt() const { return lastRenewedAt_.load(); }
		void NoteRenewed(std::uint64_t LeaseDurationSec, std::chrono::steady_clock::time_point BeforeCall);

		bool RecordDeviceResult(const std::string &SerialNumber, bool Success);
		bool LoadTargetVenue(ProvObjects::Venue &Venue);
		bool FinalizeDurableJob();
		void FailDurableJob();

		template <typename Fn>
		void ExecuteDeviceTask(const std::string &SerialNumber, Fn &&Work) {
			if (ShouldStop())
				return;
			std::optional<bool> Outcome;
			try {
				Outcome = Work();
			} catch (const Poco::Exception &E) {
				Logger_.log(E);
				Outcome = false;
			} catch (const std::exception &E) {
				poco_error(Logger_, fmt::format("{}: Device task failed with exception: {}", SerialNumber, E.what()));
				Outcome = false;
			} catch (...) {
				poco_error(Logger_, fmt::format("{}: Device task failed with unknown exception.", SerialNumber));
				Outcome = false;
			}
			if (Outcome.has_value())
				RecordDeviceResult(SerialNumber, *Outcome);
		}

		template <typename TaskT, typename MakeTaskFn, typename CollectFn>
		void RunBoundedDevicePool(const std::vector<std::string> &Devices, MakeTaskFn MakeTask, CollectFn Collect) {
			std::vector<std::unique_ptr<TaskT>> Tasks;
			Tasks.reserve(Devices.size());
			Poco::ThreadPool Pool;

			for (const auto &Sn : Devices) {
				if (ShouldStop())
					break;
				std::unique_ptr<TaskT> Task(MakeTask(Sn));
				while (!ShouldStop() && Pool.available() == 0)
					Poco::Thread::trySleep(5);
				if (ShouldStop())
					break;
				Pool.start(*Task);
				Tasks.push_back(std::move(Task));
			}

			Pool.joinAll();
			for (const auto &Task : Tasks)
				Collect(*Task);
		}

	  private:
		DurableJobRecord record_;
		std::string name_;
		Poco::Logger &Logger_;
		uint64_t started_ = 0;
		std::atomic_bool ownershipLost_{false};
		std::atomic_bool stopRequested_{false};
		std::atomic<uint64_t> lastRenewedAt_{0};
		std::atomic<std::int64_t> localDeadlineMs_{0};
	};

	class JobController : public SubSystemServer, Poco::Runnable {
	  public:
		using JobFactoryFn = Job *(*)(const DurableJobRecord &, Poco::Logger &);
		static auto instance() {
			static auto instance_ = new JobController;
			return instance_;
		}
		static std::uint64_t LeaseDurationSeconds();
		static std::uint64_t HeartbeatIntervalSeconds();
		static std::uint32_t MaxAttempts();
		static std::uint64_t ScanIntervalSeconds();
		static void SetTimingOverridesForTesting(std::uint64_t LeaseSec,
												 std::uint64_t HeartbeatSec);

		int Start() override;
		void Stop() override;
		~JobController() override;
		void run() override;
		inline void wakeup() { Thr_.wakeUp(); }

		void SetJobFactory(JobFactoryFn Factory) { jobFactory_ = Factory; }
		bool ScheduleJob(const DurableJobRecord &Record);

	  private:
		struct JobRunner;
		Poco::Thread Thr_;
		std::atomic_bool Running_ = false;
		std::list<std::shared_ptr<JobRunner>> jobs_;
		Poco::ThreadPool Pool_;
		JobFactoryFn jobFactory_ = nullptr;

		JobController() noexcept : SubSystemServer("JobController", "JOB-SVR", "job") {}
		void MarkLocalOwnershipLost(const std::string &JobId);
		void ScanAndRecoverJobs();
	};
	inline auto JobController() { return JobController::instance(); }

} // namespace OpenWifi
