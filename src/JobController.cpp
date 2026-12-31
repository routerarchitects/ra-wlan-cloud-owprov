//
// Created by stephane bourque on 2021-10-28.
//

#include "JobController.h"

#include <algorithm>
#include <exception>
#include <vector>

#include "Poco/Exception.h"
#include "Poco/NumberParser.h"
#include "Poco/String.h"
#include "StorageService.h"
#include "fmt/format.h"
#include "framework/MicroServiceFuncs.h"
#include "framework/utils.h"

namespace OpenWifi {

	void RegisterJobTypes();

	struct JobController::JobRunner : public Poco::Runnable, public std::enable_shared_from_this<JobRunner> {
		std::unique_ptr<Job> job;
		std::atomic_bool returned{false};

		explicit JobRunner(std::unique_ptr<Job> J) : job(std::move(J)) {}

		void run() final {
			auto KeepAlive = shared_from_this();
			try {
				job->run();
			} catch (const Poco::Exception &E) {
				job->Logger().log(E);
				job->MarkOwnershipLost();
			} catch (const std::exception &E) {
				poco_warning(job->Logger(), fmt::format("Job {} failed with exception: {}", job->JobId(), E.what()));
				job->MarkOwnershipLost();
			} catch (...) {
				poco_warning(job->Logger(), fmt::format("Job {} failed with unknown exception.", job->JobId()));
				job->MarkOwnershipLost();
			}
			returned.store(true, std::memory_order_release);
		}
	};

	JobController::~JobController() = default;

	namespace {
		constexpr std::uint64_t kDefaultLeaseSec = 180;
		constexpr std::uint64_t kDefaultHeartbeatSec = 30;
		constexpr std::uint64_t kMinProductionLeaseSec = 90; // 60s max OWGW timeout + 30s margin
		constexpr std::uint64_t kMaxProductionLeaseSec = 86400; // 24h cap prevents epoch/chrono overflow
		constexpr std::uint32_t kDefaultMaxAttempts = 3;
		constexpr std::uint32_t kMinMaxAttempts = 1;
		constexpr std::uint32_t kMaxMaxAttempts = 100; // total attempts; fits PostgreSQL INTEGER & uint32_t
		constexpr std::uint64_t kDefaultScanIntervalSec = 30;
		constexpr std::uint64_t kMinScanIntervalSec = 1;
		constexpr std::uint64_t kMaxScanIntervalSec = 86400; // 24h cap prevents scheduler overflow
		std::atomic<std::uint64_t> gTestLeaseOverrideSec{0}, gTestHeartbeatOverrideSec{0};

		std::uint64_t LeaseSafetyMarginSeconds(std::uint64_t LeaseDurationSec) {
			return std::min<std::uint64_t>(5, std::max<std::uint64_t>(1, LeaseDurationSec / 4));
		}

		std::uint64_t MaxHeartbeatSeconds(std::uint64_t LeaseSec) {
			const auto Margin = LeaseSafetyMarginSeconds(LeaseSec);
			const auto SafetyBound = LeaseSec > Margin + 1 ? (LeaseSec - Margin - 1) : std::uint64_t{1};
			return std::min(std::max<std::uint64_t>(1, LeaseSec / 3), SafetyBound);
		}

		std::uint64_t ReadPositiveConfigValue(const char *Key, std::uint64_t DefaultValue,
											  std::string *RawText = nullptr) {
			try {
				const auto Text = Poco::trim(MicroServiceConfigGetString(Key, std::to_string(DefaultValue)));
				if (RawText) *RawText = Text;
				Poco::Int64 Parsed = 0;
				return Poco::NumberParser::tryParse64(Text, Parsed) && Parsed > 0
						   ? static_cast<std::uint64_t>(Parsed)
						   : 0;
			} catch (...) {
				if (RawText) RawText->clear();
				return 0;
			}
		}

		std::uint64_t ReadBoundedOrDefault(const char *Key, std::uint64_t DefaultValue,
										   std::uint64_t MinValue, std::uint64_t MaxValue,
										   std::string *RawText = nullptr, bool *Valid = nullptr) {
			std::string Text;
			const auto Parsed = ReadPositiveConfigValue(Key, DefaultValue, &Text);
			if (RawText) *RawText = Text;
			const bool Ok = (Parsed >= MinValue && Parsed <= MaxValue);
			if (Valid) *Valid = Ok;
			return Ok ? Parsed : DefaultValue;
		}
	} // namespace

	void Job::NoteRenewed(std::uint64_t LeaseDurationSec, std::chrono::steady_clock::time_point BeforeCall) {
		lastRenewedAt_ = Utils::Now();
		const auto LeaseSec = static_cast<std::int64_t>(LeaseDurationSec);
		const auto MarginSec = static_cast<std::int64_t>(LeaseSafetyMarginSeconds(LeaseDurationSec));
		const auto Deadline = BeforeCall + std::chrono::seconds(LeaseSec - MarginSec);
		const auto DeadlineMs = std::chrono::duration_cast<std::chrono::milliseconds>(Deadline.time_since_epoch()).count();
		auto Cur = localDeadlineMs_.load();
		while (DeadlineMs > Cur && !localDeadlineMs_.compare_exchange_weak(Cur, DeadlineMs)) {
		}
	}

	bool Job::IsLocalLeaseExpired() const {
		const auto DeadlineMs = localDeadlineMs_.load();
		if (DeadlineMs <= 0)
			return true;
		const auto NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		return NowMs >= DeadlineMs;
	}

	bool Job::RecordDeviceResult(const std::string &SerialNumber, bool Success) {
		if (IsOwnershipLost())
			return false;
		// Accepted crash limitation: if OWGW already executed the command and OWPROV crashes before persisting this status, a recovering instance may resend the command.
		const auto LeaseSec = JobController::LeaseDurationSeconds();
		const auto BeforeCall = std::chrono::steady_clock::now();
		bool OwnershipValid = false;
		if (!StorageService()->JobsDB().UpdateDeviceStatus(record_.id, record_.owner_instance, record_.lease_generation, SerialNumber, Success ? "succeeded" : "failed", LeaseSec, OwnershipValid) || !OwnershipValid) {
			MarkOwnershipLost();
			return false;
		}
		NoteRenewed(LeaseSec, BeforeCall);
		return true;
	}

	bool Job::LoadTargetVenue(ProvObjects::Venue &Venue) {
		try {
			if (StorageService()->VenueDB().GetRecord("id", record_.venue_id, Venue,
													  ORM::ReadErrors::Propagate)) {
				return true;
			}
			poco_warning(Logger_, fmt::format("Venue {} no longer exists.", record_.venue_id));
			FailDurableJob();
		} catch (const ORM::ReadFailure &) {
			poco_warning(Logger_, fmt::format("Database error loading venue {} for job {}.",
											  record_.venue_id, record_.id));
			MarkOwnershipLost();
		}
		return false;
	}

	bool Job::FinalizeDurableJob() {
		if (IsOwnershipLost())
			return false;
		bool Completed = false;
		if (!StorageService()->JobsDB().CompleteJobIfNoPendingDevices(record_.id, record_.owner_instance, record_.lease_generation, Completed) || !Completed) {
			MarkOwnershipLost();
			return false;
		}
		return true;
	}

	void Job::FailDurableJob() {
		if (IsOwnershipLost())
			return;
		StorageService()->JobsDB().FailJob(record_.id, record_.owner_instance, record_.lease_generation);
		MarkOwnershipLost();
	}

	void JobController::SetTimingOverridesForTesting(std::uint64_t LeaseSec,
													 std::uint64_t HeartbeatSec) {
		gTestLeaseOverrideSec.store(LeaseSec, std::memory_order_relaxed);
		gTestHeartbeatOverrideSec.store(HeartbeatSec, std::memory_order_relaxed);
	}

	std::uint64_t JobController::LeaseDurationSeconds() {
		if (const auto Override = gTestLeaseOverrideSec.load(std::memory_order_relaxed); Override > 0)
			return Override;
		return std::clamp(ReadPositiveConfigValue("job.lease.duration", kDefaultLeaseSec),
						  kMinProductionLeaseSec, kMaxProductionLeaseSec);
	}

	std::uint64_t JobController::HeartbeatIntervalSeconds() {
		const auto LeaseSec = LeaseDurationSeconds();
		const auto Margin = LeaseSafetyMarginSeconds(LeaseSec);
		const auto SafetyBound = LeaseSec > Margin + 1 ? (LeaseSec - Margin - 1) : std::uint64_t{1};
		if (const auto Override = gTestHeartbeatOverrideSec.load(std::memory_order_relaxed); Override > 0)
			return std::min(Override, SafetyBound);
		const auto Raw = ReadPositiveConfigValue("job.heartbeat.interval", kDefaultHeartbeatSec);
		return Raw == 0 ? 1 : std::min(Raw, MaxHeartbeatSeconds(LeaseSec));
	}

	std::uint32_t JobController::MaxAttempts() {
		return static_cast<std::uint32_t>(ReadBoundedOrDefault(
			"job.max.attempts", kDefaultMaxAttempts, kMinMaxAttempts, kMaxMaxAttempts));
	}

	std::uint64_t JobController::ScanIntervalSeconds() {
		return ReadBoundedOrDefault("job.scan.interval", kDefaultScanIntervalSec,
									kMinScanIntervalSec, kMaxScanIntervalSec);
	}

	int JobController::Start() {
		poco_information(Logger(), "Starting...");
		const auto EffectiveLease = LeaseDurationSeconds();
		const auto EffectiveHeartbeat = HeartbeatIntervalSeconds();
		const auto MaxHeartbeat = MaxHeartbeatSeconds(EffectiveLease);

		std::string RawLeaseText, RawHbText, RawAttemptsText, RawScanText;
		const auto RawLease = ReadPositiveConfigValue("job.lease.duration", kDefaultLeaseSec, &RawLeaseText);
		if (gTestLeaseOverrideSec.load(std::memory_order_relaxed) == 0 &&
			(RawLease < kMinProductionLeaseSec || RawLease > kMaxProductionLeaseSec)) {
			poco_warning(Logger(), fmt::format("Clamped unsafe job.lease.duration='{}' to {}s (valid [{}, {}]s).",
											   RawLeaseText, EffectiveLease, kMinProductionLeaseSec,
											   kMaxProductionLeaseSec));
		}
		const auto RawHb = ReadPositiveConfigValue("job.heartbeat.interval", kDefaultHeartbeatSec, &RawHbText);
		if (gTestHeartbeatOverrideSec.load(std::memory_order_relaxed) == 0 &&
			(RawHb == 0 || RawHb > MaxHeartbeat)) {
			poco_warning(Logger(), fmt::format("Clamped unsafe job.heartbeat.interval='{}' to {}s (valid [1, {}]s).",
											   RawHbText, EffectiveHeartbeat, MaxHeartbeat));
		}
		bool AttemptsValid = true, ScanValid = true;
		const auto EffectiveAttempts = ReadBoundedOrDefault(
			"job.max.attempts", kDefaultMaxAttempts, kMinMaxAttempts, kMaxMaxAttempts, &RawAttemptsText, &AttemptsValid);
		if (!AttemptsValid) {
			poco_warning(Logger(), fmt::format("Invalid job.max.attempts='{}'; using default {} (valid [{}, {}]).",
											   RawAttemptsText, EffectiveAttempts, kMinMaxAttempts, kMaxMaxAttempts));
		}
		const auto EffectiveScan = ReadBoundedOrDefault(
			"job.scan.interval", kDefaultScanIntervalSec, kMinScanIntervalSec, kMaxScanIntervalSec, &RawScanText, &ScanValid);
		if (!ScanValid) {
			poco_warning(Logger(), fmt::format("Invalid job.scan.interval='{}'; using default {}s (valid [{}, {}]s).",
											   RawScanText, EffectiveScan, kMinScanIntervalSec, kMaxScanIntervalSec));
		}
		RegisterJobTypes();
		if (!Running_) {
			Running_ = true;
			Thr_.start(*this);
		}
		return 0;
	}

	void JobController::Stop() {
		if (Running_) {
			poco_information(Logger(), "Stopping...");
			Running_ = false;
			{
				std::lock_guard G(Mutex_);
				for (const auto &Runner : jobs_) {
					if (Runner && Runner->job)
						Runner->job->RequestStop();
				}
			}
			Thr_.wakeUp();
			Thr_.join();
			Pool_.joinAll();
			std::lock_guard G(Mutex_);
			jobs_.clear();
			poco_information(Logger(), "Stopped...");
		}
	}

	bool JobController::ScheduleJob(const DurableJobRecord &Record) {
		if (!Running_)
			return false;
		auto AlreadyActive = [&](const std::shared_ptr<JobRunner> &Runner) {
			if (!Runner || !Runner->job)
				return false;
			const auto *CurrentJob = Runner->job.get();
			return CurrentJob->JobId() == Record.id &&
				   (!CurrentJob->IsOwnershipLost() ||
					CurrentJob->LeaseGeneration() >= Record.lease_generation);
		};
		{
			std::lock_guard G(Mutex_);
			if (std::any_of(jobs_.begin(), jobs_.end(), AlreadyActive))
				return true;
		}

		std::unique_ptr<Job> NewJob(jobFactory_ != nullptr ? jobFactory_(Record, Logger()) : nullptr);
		if (!NewJob) {
			poco_warning(Logger(), fmt::format("Failing invalid durable job {} (type='{}').", Record.id, Record.type));
			StorageService()->JobsDB().FailJob(Record.id, Record.owner_instance, Record.lease_generation);
			return false;
		}

		{
			std::lock_guard G(Mutex_);
			if (!Running_)
				return false;
			if (std::any_of(jobs_.begin(), jobs_.end(), AlreadyActive))
				return true;
			jobs_.push_back(std::make_shared<JobRunner>(std::move(NewJob)));
		}
		Thr_.wakeUp();
		return true;
	}

	void JobController::MarkLocalOwnershipLost(const std::string &JobId) {
		std::lock_guard G(Mutex_);
		for (const auto &Runner : jobs_) {
			if (Runner && Runner->job && Runner->job->JobId() == JobId)
				Runner->job->MarkOwnershipLost();
		}
	}

	void JobController::ScanAndRecoverJobs() {
		std::vector<DurableJobRecord> Exhausted;
		if (StorageService()->JobsDB().FailJobsWithExhaustedAttempts(Exhausted)) {
			for (const auto &J : Exhausted) {
				poco_warning(Logger(), fmt::format("Marked job {} for venue {} failed after exhausting attempts ({}/{}).", J.id, J.venue_id, J.attempt_count, J.max_attempts));
				MarkLocalOwnershipLost(J.id);
			}
		}

		const auto AvailableSlots = Pool_.available();
		if (!Running_ || AvailableSlots <= 0)
			return;

		const auto Limit = std::min<std::uint32_t>(4, static_cast<std::uint32_t>(AvailableSlots));
		std::vector<DurableJobRecord> Claimed;
		if (StorageService()->JobsDB().ClaimExpiredJobs(MicroServiceRuntimeInstanceId(), LeaseDurationSeconds(), Limit, Claimed)) {
			for (const auto &ClaimedJob : Claimed) {
				MarkLocalOwnershipLost(ClaimedJob.id);
				poco_information(Logger(), fmt::format("Reclaimed expired job {} (venue={}, owner={}, attempt={}/{}, "
								"lease_generation={}).",
								ClaimedJob.id, ClaimedJob.venue_id, ClaimedJob.owner_instance,
								ClaimedJob.attempt_count, ClaimedJob.max_attempts,
								ClaimedJob.lease_generation));
				ScheduleJob(ClaimedJob);
			}
		}
	}

	void JobController::run() {
		Utils::SetThreadName("job-controller");

		uint64_t LastScanAt = 0;
		while (Running_) {
			const uint64_t Now = Utils::Now();
			const uint64_t HeartbeatSec = HeartbeatIntervalSeconds();
			const uint64_t LeaseSec = LeaseDurationSeconds();
			std::vector<std::shared_ptr<JobRunner>> ToRenew;
			{
				std::lock_guard G(Mutex_);
				for (auto It = jobs_.begin(); It != jobs_.end();) {
					const auto &Runner = *It;
					Job *CurrentJob = Runner ? Runner->job.get() : nullptr;
					const bool Returned = Runner && Runner->returned.load(std::memory_order_acquire);
					if (CurrentJob == nullptr || Returned ||
						(CurrentJob->Started() == 0 &&
						 (CurrentJob->IsOwnershipLost() || CurrentJob->IsStopRequested()))) {
						if (Returned && CurrentJob != nullptr && !CurrentJob->IsOwnershipLost() &&
							!CurrentJob->IsStopRequested()) {
							poco_information(CurrentJob->Logger(), fmt::format("Completed {}: {}", CurrentJob->JobId(), CurrentJob->Name()));
						}
						It = jobs_.erase(It);
					} else {
						if (!CurrentJob->IsOwnershipLost() && (CurrentJob->LastRenewedAt() == 0 || Now >= CurrentJob->LastRenewedAt() + HeartbeatSec)) {
							ToRenew.push_back(Runner);
						}
						++It;
					}
				}
			}
			for (const auto &Runner : ToRenew) {
				if (!Running_)
					break;
				Job *Target = Runner->job.get();
				if (Target->IsOwnershipLost())
					continue;
				const auto BeforeCall = std::chrono::steady_clock::now();
				bool Renewed = false;
				if (StorageService()->JobsDB().RenewLease(Target->JobId(), Target->OwnerInstance(), Target->LeaseGeneration(), LeaseSec, Renewed)) {
					if (Renewed)
						Target->NoteRenewed(LeaseSec, BeforeCall);
					else
						Target->MarkOwnershipLost();
				}
			}

			{
				std::lock_guard G(Mutex_);
				for (const auto &Runner : jobs_) {
					if (!Runner || !Runner->job)
						continue;
					Job *CurrentJob = Runner->job.get();
					if (CurrentJob->Started() == 0 && !CurrentJob->IsOwnershipLost() &&
						CurrentJob->LastRenewedAt() != 0 && Pool_.available() > 0) {
						poco_information(CurrentJob->Logger(), fmt::format("Starting {} ({}, gen={})", CurrentJob->JobId(), CurrentJob->Name(), CurrentJob->LeaseGeneration()));
						CurrentJob->Start();
						Pool_.start(*Runner);
					}
				}
			}
			if (Now >= LastScanAt + ScanIntervalSeconds()) {
				LastScanAt = Now;
				ScanAndRecoverJobs();
			}
			Poco::Thread::trySleep(1000);
		}
	}
} // namespace OpenWifi