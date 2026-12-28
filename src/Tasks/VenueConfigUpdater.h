//
// Created by stephane bourque on 2022-04-01.
//

#pragma once

#include "APConfig.h"
#include "JobController.h"
#include "StorageService.h"
#include "UI_Prov_WebSocketNotifications.h"
#include "framework/MicroServiceFuncs.h"
#include "sdks/SDK_gw.h"

namespace OpenWifi {

	[[maybe_unused]] static void GetRejectedLines(const Poco::JSON::Object::Ptr &Response,
												  Types::StringVec &Warnings) {
		try {
			if (Response->has("results")) {
				auto Results = Response->get("results").extract<Poco::JSON::Object::Ptr>();
				auto Status = Results->get("status").extract<Poco::JSON::Object::Ptr>();
				auto Rejected = Status->getArray("rejected");
				std::transform(
					Rejected->begin(), Rejected->end(), std::back_inserter(Warnings),
					[](auto i) -> auto { return i.toString(); });
			}
		} catch (...) {
		}
	}

	[[maybe_unused]] static void ComputeAndPushConfig(const std::string &SerialNumber, const std::string &DeviceType, Poco::Logger &Logger) {
		/*
		Generic Helper to compute a device's config and push it down to the device.
		*/
		poco_information(Logger, fmt::format("Attempting to push venue config for device {}", SerialNumber));
		auto DeviceConfig = std::make_shared<APConfig>(SerialNumber,
														DeviceType, Logger, false);
		auto Configuration = Poco::makeShared<Poco::JSON::Object>();
		try {
			if (DeviceConfig->Get(Configuration)) {
				std::ostringstream OS;
				Configuration->stringify(OS);
				auto Response = Poco::makeShared<Poco::JSON::Object>();
				poco_debug(Logger,
							fmt::format("{}: Pushing configuration.", SerialNumber));
				if (SDK::GW::Device::Configure(nullptr, SerialNumber, Configuration,
												Response)) {
					Logger.debug(
						fmt::format("{}: Configuration pushed.", SerialNumber));
					poco_information(Logger,
										fmt::format("{}: Updated.", SerialNumber));
				} else {
					poco_information(Logger,
										fmt::format("{}: Not updated.", SerialNumber));
				}
			} else {
				poco_debug(Logger,
							fmt::format("{}: Configuration is bad.", SerialNumber));
			}
		} catch (...) {
			poco_debug(Logger,
						fmt::format("{}: Configuration is bad (caused an exception).",
									SerialNumber));
		}
	}

	class VenueDeviceConfigUpdater : public Poco::Runnable {
	  public:
		VenueDeviceConfigUpdater(std::string Serial, Job &Parent) : SerialNumber(std::move(Serial)), parent_(Parent) {}

		void run() final {
			Utils::SetThreadName("venue-cfg");
			parent_.ExecuteDeviceTask(SerialNumber, [&]() -> std::optional<bool> {
				ProvObjects::InventoryTag Device;
				if (StorageService()->InventoryDB().GetRecord("serialNumber", SerialNumber, Device)) {
					parent_.Logger().debug(fmt::format("{}: Computing configuration.", SerialNumber));
					auto DeviceConfig = std::make_shared<APConfig>(Device.serialNumber, Device.deviceType, parent_.Logger(), false);
					auto Configuration = Poco::makeShared<Poco::JSON::Object>();
					try {
						if (DeviceConfig->Get(Configuration)) {
							if (parent_.ShouldStop())
								return std::nullopt;
							auto Response = Poco::makeShared<Poco::JSON::Object>();
							poco_debug(parent_.Logger(), fmt::format("{}: Pushing configuration.", SerialNumber));
							if (SDK::GW::Device::Configure(nullptr, SerialNumber, Configuration, Response)) {
								parent_.Logger().debug(fmt::format("{}: Configuration pushed.", SerialNumber));
								poco_information(parent_.Logger(), fmt::format("{}: Updated.", SerialNumber));
								updated_++;
								return true;
							}
							poco_information(parent_.Logger(), fmt::format("{}: Not updated.", SerialNumber));
							failed_++;
							return false;
						}
						poco_debug(parent_.Logger(), fmt::format("{}: Configuration is bad.", SerialNumber));
						bad_config_++;
						return false;
					} catch (...) {
						poco_debug(parent_.Logger(), fmt::format("{}: Configuration is bad (caused an exception).", SerialNumber));
						bad_config_++;
						return false;
					}
				}
				failed_++;
				return false;
			});
			Utils::SetThreadName("free");
		}

		uint64_t updated_ = 0, failed_ = 0, bad_config_ = 0;
		std::string SerialNumber;

	  private:
		Job &parent_;
	};

	class VenueConfigUpdater : public Job {
	  public:
		VenueConfigUpdater(const DurableJobRecord &Record, Poco::Logger &L) : Job(Record, "VenueConfigurationUpdater", L) {}

		inline virtual void run() {
			Utils::SetThreadName("venue-update");
			const auto Pending = PendingDevices();
			ProvWebSocketNotifications::ConfigUpdateList_t N;
			ProvObjects::Venue Venue;
			uint64_t Updated = 0, Failed = 0, BadConfigs = 0;
			if (LoadTargetVenue(Venue)) {
				N.content.title = fmt::format("Updating {} configurations", Venue.info.name);
				N.content.jobId = JobId();
				RunBoundedDevicePool<VenueDeviceConfigUpdater>(
					Pending,
					[&](const std::string &Sn) { return new VenueDeviceConfigUpdater(Sn, *this); },
					[&](const VenueDeviceConfigUpdater &Task) {
						Updated += Task.updated_;
						Failed += Task.failed_;
						BadConfigs += Task.bad_config_;
						if (Task.updated_)
							N.content.success.push_back(Task.SerialNumber);
						else if (Task.failed_)
							N.content.warning.push_back(Task.SerialNumber);
						else
							N.content.error.push_back(Task.SerialNumber);
					});
				N.content.details = fmt::format("Job {} Completed: {} updated, {} failed to update, {} bad configurations. ", JobId(), Updated, Failed, BadConfigs);
				if (FinalizeDurableJob()) {
					if (LeaseGeneration() == 1) {
						ProvWebSocketNotifications::VenueConfigUpdateCompletion(RequestedBy(), N);
					}
					poco_information(Logger(), N.content.details);
				}
			}
			Utils::SetThreadName("free");
		}
	};

} // namespace OpenWifi