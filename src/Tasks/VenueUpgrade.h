//
// Created by stephane bourque on 2022-05-12.
//

#pragma once

#include "APConfig.h"
#include "JobController.h"
#include "StorageService.h"
#include "UI_Prov_WebSocketNotifications.h"
#include "framework/MicroServiceFuncs.h"
#include "sdks/SDK_fms.h"
#include "sdks/SDK_gw.h"

namespace OpenWifi {
	class VenueDeviceUpgrade : public Poco::Runnable {
	  public:
		VenueDeviceUpgrade(std::string Serial, std::string Revision,
						   const ProvObjects::DeviceRules &Rules, Job &Parent)
			: SerialNumber(std::move(Serial)), revision_(std::move(Revision)), rules_(Rules),
			  parent_(Parent) {}

		void run() final {
			parent_.ExecuteDeviceTask(SerialNumber, [&]() -> std::optional<bool> {
				ProvObjects::InventoryTag Device;
				if (!StorageService()->InventoryDB().GetRecord("serialNumber", SerialNumber,
															   Device)) {
					not_connected_++;
					return false;
				}
				Storage::ApplyRules(rules_, Device.deviceRules);
				if (Device.deviceRules.firmwareUpgrade == "no") {
					poco_debug(parent_.Logger(),
							   fmt::format("Skipped Upgrade: {} : Venue rules prevent upgrading",
										   SerialNumber));
					skipped_++;
					return false;
				}
				FMSObjects::Firmware F;
				if (!SDK::FMS::Firmware::GetFirmware(Device.deviceType, revision_, F)) {
					poco_information(
						parent_.Logger(),
						fmt::format("{}: Not Upgraded. No firmware available.", SerialNumber));
					no_firmware_++;
					return false;
				}
				if (parent_.ShouldStop())
					return std::nullopt;
				std::string Status;
				if (!SDK::GW::Device::Upgrade(nullptr, SerialNumber, 0, F.uri, Status)) {
					poco_information(
						parent_.Logger(),
						fmt::format("{}: Not Upgraded to {}.", SerialNumber, revision_));
					not_connected_++;
					return false;
				}
				if (Status == "pending") {
					pending_++;
					poco_debug(parent_.Logger(),
							   fmt::format("Upgrade Pending: {} : {}", SerialNumber, Status));
				} else {
					upgraded_++;
					poco_debug(parent_.Logger(),
							   fmt::format("Upgrade Success: {} : {}", SerialNumber, Status));
				}
				return true;
			});
		}

		std::uint64_t upgraded_ = 0, not_connected_ = 0, skipped_ = 0, no_firmware_ = 0, pending_ = 0;
		std::string SerialNumber;

	  private:
		std::string revision_;
		ProvObjects::DeviceRules rules_;
		Job &parent_;
	};

	class VenueUpgrade : public Job {
	  public:
		VenueUpgrade(const DurableJobRecord &Record, Poco::Logger &L)
			: Job(Record, "VenueFirmwareUpgrade", L) {}

		inline virtual void run() final {
			Utils::SetThreadName("venue-upgr");
			if (!Revision().has_value() || Revision()->empty()) {
				Logger().warning(
					fmt::format("Job {} missing required firmware revision.", JobId()));
				FailDurableJob();
				Utils::SetThreadName("free");
				return;
			}
			const auto &Revision_ = *Revision();
			const auto Pending = PendingDevices();
			ProvWebSocketNotifications::VenueFWUpgradeList_t N;
			ProvObjects::Venue Venue;
			uint64_t upgraded_ = 0, not_connected_ = 0, skipped_ = 0, no_firmware_ = 0, pending_ = 0;
			if (LoadTargetVenue(Venue)) {
				N.content.title = fmt::format("Upgrading {} devices.", Venue.info.name);
				N.content.jobId = JobId();
				ProvObjects::DeviceRules Rules;
				try {
					StorageService()->VenueDB().EvaluateDeviceRules(
						Venue.info.id, Rules, ORM::ReadErrors::Propagate);
				} catch (const ORM::ReadFailure &) {
					poco_warning(Logger(), fmt::format(
						"Firmware rule lookup failed for job {}, venue {}, generation {}",
						JobId(), Venue.info.id, LeaseGeneration()));
					MarkOwnershipLost();
					Utils::SetThreadName("free");
					return;
				}
				RunBoundedDevicePool<VenueDeviceUpgrade>(
					Pending,
					[&](const std::string &Sn) {
						return new VenueDeviceUpgrade(Sn, Revision_, Rules, *this);
					},
					[&](const VenueDeviceUpgrade &Task) {
						if (Task.upgraded_)
							N.content.success.push_back(Task.SerialNumber);
						else if (Task.skipped_)
							N.content.skipped.push_back(Task.SerialNumber);
						else if (Task.not_connected_)
							N.content.not_connected.push_back(Task.SerialNumber);
						else if (Task.no_firmware_)
							N.content.no_firmware.push_back(Task.SerialNumber);
						else if (Task.pending_)
							N.content.pending.push_back(Task.SerialNumber);
						upgraded_ += Task.upgraded_;
						skipped_ += Task.skipped_;
						no_firmware_ += Task.no_firmware_;
						not_connected_ += Task.not_connected_;
						pending_ += Task.pending_;
					});
				N.content.details = fmt::format(
					"Job {} Completed: {} upgraded, {} not connected, {} skipped, {} no firmware, {} pending.",
					JobId(), upgraded_, not_connected_, skipped_, no_firmware_, pending_);
				if (FinalizeDurableJob()) {
					if (LeaseGeneration() == 1) {
						ProvWebSocketNotifications::VenueFWUpgradeCompletion(RequestedBy(), N);
					}
					poco_information(Logger(), N.content.details);
				}
			}
			Utils::SetThreadName("free");
		}
	};
} // namespace OpenWifi