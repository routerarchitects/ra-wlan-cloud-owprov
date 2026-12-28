//
// Created by stephane bourque on 2022-05-04.
//

#pragma once

#include "APConfig.h"
#include "JobController.h"
#include "StorageService.h"
#include "UI_Prov_WebSocketNotifications.h"
#include "framework/MicroServiceFuncs.h"
#include "sdks/SDK_gw.h"

namespace OpenWifi {

	class VenueDeviceRebooter : public Poco::Runnable {
	  public:
		VenueDeviceRebooter(std::string Serial, Job &Parent)
			: SerialNumber(std::move(Serial)), parent_(Parent) {}

		void run() final {
			parent_.ExecuteDeviceTask(SerialNumber, [&]() -> std::optional<bool> {
				if (parent_.ShouldStop())
					return std::nullopt;
				const bool Ok = SDK::GW::Device::Reboot(SerialNumber, 0);
				if (Ok) {
					parent_.Logger().debug(fmt::format("{}: Rebooted.", SerialNumber));
					rebooted_++;
				} else {
					poco_information(parent_.Logger(),
									 fmt::format("{}: Not rebooted.", SerialNumber));
					failed_++;
				}
				return Ok;
			});
		}

		uint64_t rebooted_ = 0, failed_ = 0;
		std::string SerialNumber;

	  private:
		Job &parent_;
	};

	class VenueRebooter : public Job {
	  public:
		VenueRebooter(const DurableJobRecord &Record, Poco::Logger &L)
			: Job(Record, "VenueRebooter", L) {}

		inline virtual void run() final {
			Utils::SetThreadName("venue-reboot");
			ProvWebSocketNotifications::VenueRebootList_t N;
			const auto Pending = PendingDevices();
			ProvObjects::Venue Venue;
			uint64_t rebooted_ = 0, failed_ = 0;
			if (LoadTargetVenue(Venue)) {
				N.content.title = fmt::format("Rebooting {} devices.", Venue.info.name);
				N.content.jobId = JobId();
				RunBoundedDevicePool<VenueDeviceRebooter>(
					Pending, [&](const std::string &Sn) { return new VenueDeviceRebooter(Sn, *this); },
					[&](const VenueDeviceRebooter &Task) {
						if (Task.rebooted_)
							N.content.success.push_back(Task.SerialNumber);
						else
							N.content.warning.push_back(Task.SerialNumber);
						rebooted_ += Task.rebooted_;
						failed_ += Task.failed_;
					});
				N.content.details =
					fmt::format("Job {} Completed: {} rebooted, {} failed to reboot.", JobId(),
								rebooted_, failed_);
				if (FinalizeDurableJob()) {
					if (LeaseGeneration() == 1) {
						ProvWebSocketNotifications::VenueRebootCompletion(RequestedBy(), N);
					}
					poco_information(Logger(), N.content.details);
				}
			}
			Utils::SetThreadName("free");
		}
	};

} // namespace OpenWifi