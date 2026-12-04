/*
 * SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
 * Copyright (c) 2025 Infernet Systems Pvt Ltd
 * Portions copyright (c) Telecom Infra Project (TIP), BSD-3-Clause
 */

//
// Created by stephane bourque on 2022-02-21.
//

#include "storage_signup.h"

#include "RESTObjects/RESTAPI_SecurityObjects.h"
#include "StorageService.h"
#include "framework/OpenWifiTypes.h"
#include "framework/RESTAPI_utils.h"
#include "framework/utils.h"

#include "Signup.h"
#include "nlohmann/json.hpp"
#include "sdks/SDK_sec.h"

namespace OpenWifi {

	const static ORM::FieldVec SignupDB_Fields{
		// object info
		ORM::Field{"id", 64, true},
		ORM::Field{"name", ORM::FieldType::FT_TEXT},
		ORM::Field{"description", ORM::FieldType::FT_TEXT},
		ORM::Field{"notes", ORM::FieldType::FT_TEXT},
		ORM::Field{"created", ORM::FieldType::FT_BIGINT},
		ORM::Field{"modified", ORM::FieldType::FT_BIGINT},
		ORM::Field{"email", ORM::FieldType::FT_TEXT},
		ORM::Field{"userId", ORM::FieldType::FT_TEXT},
		ORM::Field{"serialNumber", ORM::FieldType::FT_TEXT},
		ORM::Field{"submitted", ORM::FieldType::FT_BIGINT},
		ORM::Field{"completed", ORM::FieldType::FT_BIGINT},
		ORM::Field{"status", ORM::FieldType::FT_TEXT},
		ORM::Field{"error", ORM::FieldType::FT_BIGINT},
		ORM::Field{"statusCode", ORM::FieldType::FT_BIGINT},
		ORM::Field{"macAddress", ORM::FieldType::FT_TEXT},
		ORM::Field{"deviceID", ORM::FieldType::FT_TEXT},
		ORM::Field{"registrationId", ORM::FieldType::FT_TEXT},
		ORM::Field{"operatorId", ORM::FieldType::FT_TEXT}};

	const static ORM::IndexVec SignupDB_Indexes{
		{std::string("signup5_email_index"),
		 ORM::IndexEntryVec{{std::string("email"), ORM::Indextype::ASC}}}};

	SignupDB::SignupDB(OpenWifi::DBType T, Poco::Data::SessionPool &P, Poco::Logger &L) noexcept
		: DB(T, "signups5", SignupDB_Fields, SignupDB_Indexes, P, L, "sig") {}

	bool SignupDB::GetIncompleteSignups(SignupDB::RecordVec &Signups) {
		try {
			return GetRecords(0, 10000, Signups, " completed=0 and error=0 ");
		} catch (const Poco::Exception &E) {
			Logger().log(E);
		}
		return false;
	}

	void SignupDB::RemoveIncompleteSignups() {
		auto &inventory = StorageService()->InventoryDB();
		auto releaseInventory = [&](DbTransaction &tx, const RecordName &signup) {
			if (signup.statusCode != ProvObjects::SignupWaitingForDevice || signup.serialNumber.empty()) {
				return true;
			}

			ProvObjects::InventoryTag found, device;
			if (!inventory.GetRecord(tx, "serialNumber", signup.serialNumber, found) ||
				!inventory.GetRecordForMutation(tx, found.info.id, device)) {
				return !tx.HasFailed();
			}
			if (device.serialNumber != signup.serialNumber ||
				(!device.subscriber.empty() && device.subscriber != signup.userId) ||
				(!device.devClass.empty() && device.devClass != "any" && device.devClass != "subscriber")) {
				return true;
			}

			auto state = nlohmann::json::parse(device.state, nullptr, false);
			if (!state.is_object() || state["method"] != "signup" || state["signupUUID"] != signup.info.id) {
				return true;
			}
			state["claimer"] = "";
			state["claimerId"] = "";
			state["signupUUID"] = "";
			device.state = state.dump();
			device.subscriber.clear();
			device.info.modified = Utils::Now();
			device.info.notes.push_back(SecurityObjects::NoteInfo{
				.created = device.info.modified,
				.createdBy = "signup-bot",
				.note = "Device release from signup process."});
			return inventory.UpdateRecord(tx, "id", device.info.id, device) &&
				   inventory.QueueLifecycleUpdate(tx, device, device.venue);
		};

		Types::StringVec toDelete;
		const auto now = Utils::Now();
		Iterate([&](const RecordName &record) {
			if (record.completed != 0 || record.submitted > now) {
				return true;
			}
			const auto age = now - record.submitted;
			if (age > Signup()->LingerPeriod()) {
				toDelete.push_back(record.info.id);
				return true;
			}
			if (age <= Signup()->GracePeriod()) {
				return true;
			}

			try {
				auto tx = StorageService()->BeginTransaction();
				RecordName signup;
				if (!GetRecordForMutation(tx, record.info.id, signup) || signup.completed != 0 ||
					signup.submitted != record.submitted) {
					return true;
				}
				if (signup.statusCode != ProvObjects::SignupTimedOut) {
					if (!releaseInventory(tx, signup)) {
						return true;
					}
					signup.statusCode = ProvObjects::SignupTimedOut;
					signup.status = "timedOut";
					signup.info.modified = now;
					if (!UpdateRecord(tx, "id", signup.info.id, signup)) {
						return true;
					}
				}
				if (tx.Commit()) {
					SDK::Sec::Subscriber::Delete(nullptr, signup.userId);
				}
			} catch (const Poco::Exception &error) {
				Logger().log(error);
			}
			return true;
		});

		for (const auto &id : toDelete) {
			DeleteRecord("id", id);
		}
	}
} // namespace OpenWifi

template <>
void ORM::DB<OpenWifi::SignupDBRecordType, OpenWifi::ProvObjects::SignupEntry>::Convert(
	const OpenWifi::SignupDBRecordType &In, OpenWifi::ProvObjects::SignupEntry &Out) {
	Out.info.id = In.get<0>();
	Out.info.name = In.get<1>();
	Out.info.description = In.get<2>();
	Out.info.notes =
		OpenWifi::RESTAPI_utils::to_object_array<OpenWifi::SecurityObjects::NoteInfo>(In.get<3>());
	Out.info.created = In.get<4>();
	Out.info.modified = In.get<5>();
	Out.email = In.get<6>();
	Out.userId = In.get<7>();
	Out.serialNumber = In.get<8>();
	Out.submitted = In.get<9>();
	Out.completed = In.get<10>();
	Out.status = In.get<11>();
	Out.error = In.get<12>();
	Out.statusCode = In.get<13>();
	Out.macAddress = In.get<14>();
	Out.deviceID = In.get<15>();
	Out.registrationId = In.get<16>();
	Out.operatorId = In.get<17>();
}

template <>
void ORM::DB<OpenWifi::SignupDBRecordType, OpenWifi::ProvObjects::SignupEntry>::Convert(
	const OpenWifi::ProvObjects::SignupEntry &In, OpenWifi::SignupDBRecordType &Out) {
	Out.set<0>(In.info.id);
	Out.set<1>(In.info.name);
	Out.set<2>(In.info.description);
	Out.set<3>(OpenWifi::RESTAPI_utils::to_string(In.info.notes));
	Out.set<4>(In.info.created);
	Out.set<5>(In.info.modified);
	Out.set<6>(In.email);
	Out.set<7>(In.userId);
	Out.set<8>(In.serialNumber);
	Out.set<9>(In.submitted);
	Out.set<10>(In.completed);
	Out.set<11>(In.status);
	Out.set<12>(In.error);
	Out.set<13>(In.statusCode);
	Out.set<14>(In.macAddress);
	Out.set<15>(In.deviceID);
	Out.set<16>(In.registrationId);
	Out.set<17>(In.operatorId);
}
