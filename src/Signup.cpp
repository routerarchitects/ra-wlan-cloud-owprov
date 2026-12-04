/*
 * SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
 * Copyright (c) 2025 Infernet Systems Pvt Ltd
 * Portions copyright (c) Telecom Infra Project (TIP), BSD-3-Clause
 */

//
// Created by stephane bourque on 2022-02-22.
//

#include "Signup.h"
#include "StorageService.h"
#include "framework/MicroServiceFuncs.h"
#include "framework/utils.h"
#include "sdks/SDK_gw.h"

namespace OpenWifi {

	int Signup::Start() {
		poco_information(Logger(), "Starting...");
		GracePeriod_ = MicroServiceConfigGetInt("signup.graceperiod", 60 * 60);
		LingerPeriod_ = MicroServiceConfigGetInt("signup.lingerperiod", 24 * 60 * 60);

		SignupDB::RecordVec Signups_;
		StorageService()->SignupDB().GetIncompleteSignups(Signups_);

		for (const auto &i : Signups_) {
			OutstandingSignups_[i.info.id] = i;
		}

		TimerCallback_ = std::make_unique<Poco::TimerCallback<Signup>>(*this, &Signup::onTimer);
		Timer_.setStartInterval(60 * 1000);				// first run in 20 seconds
		Timer_.setPeriodicInterval(1 * 60 * 60 * 1000); // 1 hours
		Timer_.start(*TimerCallback_);

		Worker_.start(*this);
		return 0;
	}

	void Signup::Stop() {
		poco_information(Logger(), "Stopping...");
		Running_ = false;
		Timer_.stop();
		Worker_.wakeUp();
		Worker_.join();
		poco_information(Logger(), "Stopped...");
	}

	void Signup::onTimer([[maybe_unused]] Poco::Timer &timer) {
		std::lock_guard G(Mutex_);
		StorageService()->SignupDB().RemoveIncompleteSignups();
	}

	bool Signup::CompleteSignup(const std::string &serialNumber, ProvObjects::SignupEntry &pending) {
		auto *storage = StorageService();
		auto &inventory = storage->InventoryDB();
		ProvObjects::InventoryTag observed;
		if (!inventory.GetRecord("serialNumber", serialNumber, observed) || observed.deviceType.empty()) {
			return false;
		}

		const auto serviceClass = storage->ServiceClassDB().DefaultForOperator(pending.operatorId);
		try {
			auto tx = storage->BeginTransaction();
			auto &signups = storage->SignupDB();
			ProvObjects::SignupEntry signup;
			if (!signups.GetRecordForMutation(tx, pending.info.id, signup)) {
				return false;
			}
			if (signup.completed != 0 || signup.statusCode != ProvObjects::SignupWaitingForDevice ||
				signup.macAddress != pending.macAddress || signup.operatorId != pending.operatorId) {
				pending = std::move(signup);
				return false;
			}

			ProvObjects::InventoryTag device;
			if (!inventory.GetRecordForMutation(tx, observed.info.id, device) ||
				device.deviceType.empty() || device.serialNumber != serialNumber) {
				return false;
			}

			const auto now = Utils::Now();
			Poco::JSON::Object state;
			state.set("method", "signup");
			state.set("date", now);
			state.set("status", "completed");
			std::ostringstream stateJson;
			state.stringify(stateJson);
			device.subscriber = signup.userId;
			device.info.modified = now;
			device.realMacAddress = signup.macAddress;
			device.state = stateJson.str();

			ProvObjects::SubscriberDevice subscriberDevice;
			subscriberDevice.info.id = MicroServiceCreateUUID();
			subscriberDevice.info.modified = subscriberDevice.info.created = now;
			subscriberDevice.info.name = device.realMacAddress;
			subscriberDevice.operatorId = signup.operatorId;
			subscriberDevice.serialNumber = serialNumber;
			subscriberDevice.realMacAddress = signup.macAddress;
			subscriberDevice.locale = device.locale;
			subscriberDevice.deviceType = device.deviceType;
			subscriberDevice.state = device.state;
			subscriberDevice.subscriberId = signup.userId;
			subscriberDevice.serviceClass = serviceClass;

			signup.status = "signup completed";
			signup.serialNumber = serialNumber;
			signup.statusCode = ProvObjects::SignupSuccess;
			signup.completed = signup.info.modified = now;
			signup.error = 0;

			auto &subscriberDevices = storage->SubscriberDeviceDB();
			ProvObjects::SubscriberDevice existingSubscriberDevice;
			if (subscriberDevices.GetRecord(tx, "serialNumber", serialNumber, existingSubscriberDevice) &&
				!subscriberDevices.DeleteRecord(tx, "id", existingSubscriberDevice.info.id)) {
				return false;
			}
			if (tx.HasFailed() ||
				!inventory.UpdateRecord(tx, "id", device.info.id, device) ||
				!subscriberDevices.CreateRecord(tx, subscriberDevice) ||
				!signups.UpdateRecord(tx, "id", signup.info.id, signup) ||
				!inventory.QueueLifecycleUpdate(tx, device, device.venue) || !tx.Commit()) {
				return false;
			}

			pending = std::move(signup);
		} catch (const Poco::Exception &error) {
			Logger().log(error);
			return false;
		}

		SDK::GW::Device::SetSubscriber(serialNumber, pending.userId);
		poco_information(Logger(), fmt::format("Completed signup for {}", serialNumber));
		return true;
	}

	void Signup::run() {
		Running_ = true;
		Utils::SetThreadName("signup-mgr");
		while (Running_) {
			Poco::Thread::trySleep(5000);

			if (!Running_)
				break;

			std::lock_guard guard(Mutex_);
			for (auto &[uuid, signup] : OutstandingSignups_) {
				if (signup.statusCode != ProvObjects::SignupWaitingForDevice ||
					!Utils::ValidSerialNumber(signup.macAddress)) {
					continue;
				}
				const auto macAddress = signup.macAddress;
				const auto firstSerial = Utils::SerialNumberToInt(macAddress);
				for (uint64_t offset = 0; offset < 4; ++offset) {
					if (CompleteSignup(Utils::IntToSerialNumber(firstSerial + offset), signup) ||
						signup.statusCode != ProvObjects::SignupWaitingForDevice || signup.macAddress != macAddress) {
						break;
					}
				}
			}

			for (auto it = OutstandingSignups_.begin(); it != OutstandingSignups_.end();) {
				if (it->second.completed != 0)
					it = OutstandingSignups_.erase(it);
				else
					++it;
			}
		}
	}
} // namespace OpenWifi
