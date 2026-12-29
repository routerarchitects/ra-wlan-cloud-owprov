/*
 * SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
 * Copyright (c) 2025 Infernet Systems Pvt Ltd
 * Portions copyright (c) Telecom Infra Project (TIP), BSD-3-Clause
 */

//
//	License type: BSD 3-Clause License
//	License copy: https://github.com/Telecominfraproject/wlan-cloud-ucentralgw/blob/master/LICENSE
//
//	Created by Stephane Bourque on 2021-03-04.
//	Arilia Wireless Inc.
//

#include "RESTAPI_inventory_handler.h"

#include "APConfig.h"
#include "AutoDiscovery.h"
#include "DeviceTypeCache.h"
#include "Kafka_ProvUpdater.h"
#include "RESTAPI/RESTAPI_db_helpers.h"
#include "StorageService.h"
#include "Tasks/VenueConfigUpdater.h"
#include "framework/utils.h"
#include "sdks/SDK_gw.h"
#include "sdks/SDK_sec.h"

namespace OpenWifi {

	void RESTAPI_inventory_handler::DoGet() {

		ProvObjects::InventoryTag Existing;
		std::string SerialNumber = GetBinding(RESTAPI::Protocol::SERIALNUMBER, "");
		poco_debug(Logger(), fmt::format("{}: Retrieving inventory information.", SerialNumber));
		if (SerialNumber.empty() ||
			!DB_.GetRecord(RESTAPI::Protocol::SERIALNUMBER, SerialNumber, Existing, ORM::ReadErrors::Propagate)) {
			return NotFound();
		}
		poco_debug(Logger(), fmt::format("{},{}: Retrieving inventory information.",
										 Existing.serialNumber, Existing.info.id));

		Poco::JSON::Object Answer;
		std::string Arg;
		if (GetBoolParameter("config", false)) {
			bool Explain = GetBoolParameter("explain", false);

			APConfig Device(SerialNumber, Existing.deviceType, Logger(), Explain);

			auto Configuration = Poco::makeShared<Poco::JSON::Object>();
			if (Device.Get(Configuration)) {
				Answer.set("config", Configuration);
				if (Explain)
					Answer.set("explanation", Device.Explanation());
			} else {
				Answer.set("config", "none");
			}
			return ReturnObject(Answer);
		} else if (GetBoolParameter("firmwareOptions", false)) {
			ProvObjects::DeviceRules Rules;
			StorageService()->InventoryDB().EvaluateDeviceSerialNumberRules(SerialNumber, Rules);
			Answer.set("firmwareUpgrade", Rules.firmwareUpgrade);
			Answer.set("firmwareRCOnly", Rules.rcOnly == "yes");
			return ReturnObject(Answer);
		} else if (GetBoolParameter("rrmSettings", false)) {
			ProvObjects::DeviceRules Rules;
			StorageService()->InventoryDB().EvaluateDeviceSerialNumberRules(SerialNumber, Rules);
			if (Rules.rrm == "no" || Rules.rrm == "inherit") {
				Answer.set("rrm", Rules.rrm);
			} else {
				ProvObjects::RRMDetails D;
				Poco::JSON::Parser P;
				try {
					auto Obj = P.parse(Rules.rrm).extract<Poco::JSON::Object::Ptr>();
					Answer.set("rrm", Obj);
				} catch (...) {
					Answer.set("rrm", "invalid");
				}
			}
			return ReturnObject(Answer);
		} else if (GetBoolParameter("applyConfiguration", false)) {
			poco_debug(Logger(),
					   fmt::format("{}: Retrieving configuration.", Existing.serialNumber));
			auto Device =
				std::make_shared<APConfig>(SerialNumber, Existing.deviceType, Logger(), false);
			auto Configuration = Poco::makeShared<Poco::JSON::Object>();
			Poco::JSON::Object ErrorsObj, WarningsObj;
			ProvObjects::InventoryConfigApplyResult Results;
			poco_debug(Logger(),
					   fmt::format("{}: Computing configuration.", Existing.serialNumber));
			if (Device->Get(Configuration)) {
				std::ostringstream OS;
				Configuration->stringify(OS);
				Results.appliedConfiguration = OS.str();
				auto Response = Poco::makeShared<Poco::JSON::Object>();
				poco_debug(Logger(),
						   fmt::format("{}: Sending configuration push.", Existing.serialNumber));
				if (SDK::GW::Device::Configure(this, SerialNumber, Configuration, Response)) {
					poco_debug(Logger(), fmt::format("{}: Sending configuration pushed.",
													 Existing.serialNumber));
					GetRejectedLines(Response, Results.warnings);
					Results.errorCode = 0;
				} else {
					poco_debug(Logger(), fmt::format("{}: Sending configuration failed.",
													 Existing.serialNumber));
					Results.errorCode = 1;
				}
			} else {
				poco_debug(Logger(),
						   fmt::format("{}: Configuration is bad.", Existing.serialNumber));
				Results.errorCode = 1;
			}
			Results.to_json(Answer);
			return ReturnObject(Answer);
		} else if (GetBoolParameter("resolveConfig", false)) {
			poco_debug(Logger(),
					   fmt::format("{}: Retrieving configuration.", Existing.serialNumber));
			auto Device =
				std::make_shared<APConfig>(SerialNumber, Existing.deviceType, Logger(), false);
			auto Configuration = Poco::makeShared<Poco::JSON::Object>();
			Poco::JSON::Object ErrorsObj, WarningsObj;
			ProvObjects::InventoryConfigApplyResult Results;
			poco_debug(Logger(),
					   Poco::format("{}: Computing configuration.", Existing.serialNumber));
			if (Device->Get(Configuration)) {
				Answer.set("configuration", Configuration);
			} else {
				Answer.set("error", 1);
			}
			return ReturnObject(Answer);
		} else if (QB_.AdditionalInfo) {
			AddExtendedInfo<ORM::ReadErrors::Propagate>(Existing, Answer);
		}
		Existing.to_json(Answer);
		ReturnObject(Answer);
	}

	void RESTAPI_inventory_handler::DoDelete() {
		const auto serialNumber = GetBinding(RESTAPI::Protocol::SERIALNUMBER, "");
		ProvObjects::InventoryTag existing;
		if (serialNumber.empty() ||
			!DB_.GetRecord(RESTAPI::Protocol::SERIALNUMBER, serialNumber, existing)) {
			return NotFound();
		}

		try {
			auto tx = StorageService()->BeginTransaction();
			ProvObjects::InventoryTag deleted;
			if (!DB_.GetRecordForMutation(tx, existing.info.id, deleted)) {
				return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
			}
			if (!InventoryScopeMatches(deleted)) {
				return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED, "Inventory ownership changed. Retry the request.");
			}
			ProvObjects::SubscriberDevice subscriberDevice;
			if (!deleted.subscriber.empty() || StorageService()->SubscriberDeviceDB().GetRecord(
					tx, "serialNumber", deleted.serialNumber, subscriberDevice)) {
				return BadRequest(RESTAPI::Errors::SubscriberDeviceDeleteRequiresSubscriberApi);
			}
			if (tx.HasFailed()) {
				return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
			}

			const auto entityId = DB_.ResolveLifecycleEntity(deleted, &tx);
			if (!entityId) {
				if (tx.HasFailed()) {
					return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
				}
				return BadRequest(RESTAPI::Errors::CouldNotBeDeleted,
								  "Repair the inventory venue ownership before deleting this device.");
			}
			if (StorageService()->Type() == OpenWifi::DBType::pgsql && !deleted.venue.empty()) {
				const auto TransferStatus = StorageService()->JobsDB().AuthorizeVenueTransfer(tx, deleted.venue, "");
				if (TransferStatus == VenueTransferStatus::Conflict) {
					(void)tx.Rollback();
					return Conflict(RESTAPI::Errors::VenueTransferBlockedByRunningJob);
				}
				if (TransferStatus != VenueTransferStatus::Allowed) {
					return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
				}
			}

			if (!DB_.DeleteRecord(tx, "id", deleted.info.id) ||
				!DB_.CleanupAssociations(tx, deleted) ||
				!StorageService()->VenueDB().ManipulateVectorMember(
					tx, &ProvObjects::Venue::configurations, deleted.venue, deleted.info.id, false) ||
				!StorageService()->EntityDB().ManipulateVectorMember(
					tx, &ProvObjects::Entity::configurations, deleted.entity, deleted.info.id, false) ||
				!DB_.CleanupConfiguration(tx, deleted.deviceConfiguration, deleted.info.id)) {
				return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
			}
			tx.AfterCommit([deleted, entityId = *entityId]() {
				PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_deleted, deleted, entityId);
			});
			if (!tx.Commit()) {
				return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
			}
		} catch (const Poco::Exception &e) {
			Logger_.log(e);
			return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
		}
		return OK();
	}

	bool RESTAPI_inventory_handler::InventoryScopeMatches(const ProvObjects::InventoryTag &record) const {
		if (!InventoryAuthorizationSnapshot_) {
			return true;
		}
		const auto &authorized = *InventoryAuthorizationSnapshot_;
		return authorized.info.id == record.info.id && authorized.venue == record.venue &&
			   authorized.entity == record.entity && authorized.subscriber == record.subscriber;
	}

	void RESTAPI_inventory_handler::DoPost() {
		std::string SerialNumber = GetBinding(RESTAPI::Protocol::SERIALNUMBER, "");
		Poco::toLowerInPlace(SerialNumber);
		if (SerialNumber.empty()) {
			return BadRequest(RESTAPI::Errors::MissingSerialNumber);
		}

		if (!NormalizeMac(SerialNumber)) {
			return BadRequest(RESTAPI::Errors::InvalidSerialNumber);
		}

		if (DB_.Exists(RESTAPI::Protocol::SERIALNUMBER, SerialNumber)) {
			return BadRequest(RESTAPI::Errors::SerialNumberExists);
		}

		const auto &RawObject = ParsedBody_;
		ProvObjects::InventoryTag NewObject;
		if (!NewObject.from_json(RawObject)) {
			return BadRequest(RESTAPI::Errors::InvalidJSONDocument);
		}

		NormalizeMac(NewObject.serialNumber);
		if (SerialNumber != NewObject.serialNumber) {
			return BadRequest(RESTAPI::Errors::SerialNumberMismatch);
		}

		if ((RawObject->has("deviceRules") && !ValidDeviceRules(NewObject.deviceRules, *this))) {
			return;
		}

		if (!Provisioning::DeviceClass::Validate(NewObject.devClass.c_str())) {
			return BadRequest(RESTAPI::Errors::InvalidDeviceClass);
		}

		if (NewObject.devClass.empty()) {
			NewObject.devClass = Provisioning::DeviceClass::ANY;
		}

		if (!ProvObjects::CreateObjectInfo(RawObject, UserInfo_.userinfo, NewObject.info)) {
			return BadRequest(RESTAPI::Errors::NameMustBeSet);
		}

		if (NewObject.deviceType.empty() ||
			!DeviceTypeCache()->IsAcceptableDeviceType(NewObject.deviceType)) {
			return BadRequest(RESTAPI::Errors::InvalidDeviceTypes);
		}

		if (OpenWifi::EntityDB::IsRoot(NewObject.entity) ||
			(!NewObject.entity.empty() &&
			 !StorageService()->EntityDB().Exists("id", NewObject.entity))) {
			return BadRequest(RESTAPI::Errors::ValidNonRootUUID);
		}

		ProvObjects::Venue venueRecord;
		if (!NewObject.venue.empty()) {
			if (!StorageService()->VenueDB().GetRecord("id", NewObject.venue, venueRecord)) {
				return BadRequest(RESTAPI::Errors::VenueMustExist);
			}
			if (!venueRecord.subscriber.empty()) {
				return BadRequest(RESTAPI::Errors::VenueAddDeviceRequiresSubscriberApi);
			}
		}

		if (!NewObject.venue.empty() && !NewObject.entity.empty()) {
			return BadRequest(RESTAPI::Errors::NotBoth);
		}

		const auto QueryEntity = GetParameter("entity", "");
		const auto QueryVenue = GetParameter("venue", "");
		if ((!QueryEntity.empty() && (NewObject.entity != QueryEntity || !NewObject.venue.empty())) ||
			(!QueryVenue.empty() && (NewObject.venue != QueryVenue || !NewObject.entity.empty()))) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
							  "Query parameter scope (entity/venue) does not match request body.");
		}

		if (!HasRootPrivileges()) {
			if (NewObject.venue.empty() && NewObject.entity.empty()) {
				return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED,
									"Entity or venue scope is required to create inventory.");
			}

			std::string AuthReason;
			const std::string TargetEntity =
				!NewObject.venue.empty()
					? (venueRecord.entity.empty() ? FindParentEntity(venueRecord) : venueRecord.entity)
					: NewObject.entity;
			if (!IsScopeAuthorized(TargetEntity, NewObject.venue, "inventory",
								   Poco::Net::HTTPRequest::HTTP_POST, &AuthReason)) {
				return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED, AuthReason);
			}
		}

		if (!NewObject.location.empty() &&
			!StorageService()->LocationDB().Exists("id", NewObject.location)) {
			return BadRequest(RESTAPI::Errors::LocationMustExist);
		}

		if (!NewObject.contact.empty() &&
			!StorageService()->ContactDB().Exists("id", NewObject.contact)) {
			return BadRequest(RESTAPI::Errors::ContactMustExist);
		}

		if (!NewObject.deviceConfiguration.empty() &&
			!StorageService()->ConfigurationDB().Exists("id", NewObject.deviceConfiguration)) {
			return BadRequest(RESTAPI::Errors::ConfigurationMustExist);
		}

		if (!NewObject.managementPolicy.empty() &&
			!StorageService()->PolicyDB().Exists("id", NewObject.managementPolicy)) {
			return BadRequest(RESTAPI::Errors::UnknownManagementPolicyUUID);
		}

		ProvObjects::InventoryTag saved;
		try {
			auto tx = StorageService()->BeginTransaction();
			std::vector<std::string> Errors;
			CreateObjects(NewObject, *this, ParsedBody_, Errors, &tx);
			if (!Errors.empty()) {
				for (const auto &i : Errors) {
					if (i.find("timezone") != std::string::npos) {
						return BadRequest(RESTAPI::Errors::InvalidTimezone);
					}
				}
				return BadRequest(RESTAPI::Errors::InvalidCreateObjectsRequest, Errors[0]);
			}

			if (!DB_.CreateRecord(tx, NewObject) ||
				!DB_.GetRecord(tx, "id", NewObject.info.id, saved)) {
				return InternalError(RESTAPI::Errors::RecordNotCreated);
			}
			const auto entityId = DB_.ResolveLifecycleEntity(saved, &tx);
			if (!entityId) {
				if (tx.HasFailed()) {
					return InternalError(RESTAPI::Errors::RecordNotCreated);
				}
				return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
								  "Venue must have a valid owning entity.");
			}
			auto *storage = StorageService();
			if (!MoveUsage(tx, storage->PolicyDB(), DB_, "", saved.managementPolicy, saved.info.id) ||
				!MoveUsage(tx, storage->LocationDB(), DB_, "", saved.location, saved.info.id) ||
				!MoveUsage(tx, storage->ContactDB(), DB_, "", saved.contact, saved.info.id) ||
				!MoveUsage(tx, storage->ConfigurationDB(), DB_, "", saved.deviceConfiguration, saved.info.id) ||
				!DB_.MovePlacement(tx, {}, saved)) {
				return InternalError(RESTAPI::Errors::RecordNotCreated);
			}
			tx.AfterCommit([saved, entityId = *entityId]() {
				PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_added, saved, entityId);
			});
			if (!tx.Commit()) {
				return InternalError(RESTAPI::Errors::RecordNotCreated);
			}
		} catch (const Poco::Exception &e) {
			Logger_.log(e);
			return InternalError(RESTAPI::Errors::RecordNotCreated);
		}

		SDK::GW::Device::SetOwnerShip(this, SerialNumber, saved.entity, saved.venue, saved.subscriber);
		Poco::JSON::Object Answer;
		saved.to_json(Answer);
		return ReturnObject(Answer);
	}

	void RESTAPI_inventory_handler::DoPut() try {

		std::string SerialNumber = GetBinding(RESTAPI::Protocol::SERIALNUMBER, "");
		if (SerialNumber.empty() || !Utils::ValidSerialNumber(SerialNumber)) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
		}

		ProvObjects::InventoryTag Existing;
		if (SerialNumber.empty() ||
			!DB_.GetRecord(RESTAPI::Protocol::SERIALNUMBER, SerialNumber, Existing)) {
			return NotFound();
		}

		auto RemoveSubscriber = GetParameter("removeSubscriber");
		if (!RemoveSubscriber.empty()) {
			if (Existing.subscriber == RemoveSubscriber) {
				poco_information(Logger(), fmt::format("{}: removing subscriber ({})", SerialNumber,
													   RemoveSubscriber));
				auto tx = StorageService()->BeginTransaction();
				ProvObjects::InventoryTag before;
				if (!DB_.GetRecordForMutation(tx, Existing.info.id, before)) {
					return InternalError(RESTAPI::Errors::RecordNotUpdated);
				}
				if (!InventoryScopeMatches(before)) {
					return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED,
										"Inventory ownership changed. Retry the request.");
				}
				if (before.subscriber != RemoveSubscriber) {
					return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
				}

				Existing = before;
				if (!Existing.deviceConfiguration.empty() &&
					!DB_.CleanupConfiguration(tx, Existing.deviceConfiguration, Existing.info.id)) {
					return InternalError(RESTAPI::Errors::RecordNotUpdated);
				}
				Existing.deviceConfiguration = "";
				Existing.subscriber = "";
				Existing.devClass = Provisioning::DeviceClass::ANY;
				Existing.info.modified = Utils::Now();
				Poco::JSON::Object state;
				state.set("date", Utils::Now());
				state.set("method", "auto-discovery");
				state.set("last-operation", "returned to inventory");
				std::ostringstream OO;
				state.stringify(OO);
				Existing.state = OO.str();

				ProvObjects::InventoryTag saved;
				if (!DB_.UpdateRecord(tx, "id", before.info.id, Existing) ||
					!DB_.GetRecord(tx, "id", before.info.id, saved)) {
					return InternalError(RESTAPI::Errors::RecordNotUpdated);
				}
				if (!DB_.QueueLifecycleUpdate(tx, saved, before.venue)) {
					if (tx.HasFailed()) {
						return InternalError(RESTAPI::Errors::RecordNotUpdated);
					}
					return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
									  "Venue must have a valid owning entity.");
				}
				if (!tx.Commit()) {
					return InternalError(RESTAPI::Errors::RecordNotUpdated);
				}

				// Delete subscriber and associated device records from other databases.
				StorageService()->SignupDB().DeleteRecord("userid", RemoveSubscriber);
				StorageService()->SubscriberDeviceDB().DeleteRecord("subscriberid", RemoveSubscriber);

				Poco::JSON::Object Answer;
				saved.to_json(Answer);
				SDK::GW::Device::SetSubscriber(nullptr, SerialNumber, "");
				return ReturnObject(Answer);
			} else {
				poco_information(Logger(), fmt::format("{}: wrong subscriber ({})", SerialNumber,
													   RemoveSubscriber));
			}
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
		}

		const auto &RawObject = ParsedBody_;
		ProvObjects::InventoryTag NewObject;
		if (!NewObject.from_json(RawObject)) {
			return BadRequest(RESTAPI::Errors::InvalidJSONDocument);
		}

		if ((RawObject->has("deviceRules") && !ValidDeviceRules(NewObject.deviceRules, *this))) {
			return;
		}

		if (!Provisioning::DeviceClass::Validate(NewObject.devClass.c_str())) {
			return BadRequest(RESTAPI::Errors::InvalidDeviceClass);
		}

		if (!NewObject.deviceType.empty() && NewObject.deviceType != Existing.deviceType) {
			if (!DeviceTypeCache()->IsAcceptableDeviceType(NewObject.deviceType)) {
				return BadRequest(RESTAPI::Errors::InvalidDeviceTypes);
			}
		}

		if (!InventoryScopeMatches(Existing)) {
			return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED, "Inventory ownership changed. Retry the request.");
		}

		// Authorization and the security service lookup use their normal sessions.
		// The locked row below must still match the scope that was authorized.
		if (!HasRootPrivileges()) {
			auto targetVenue = Existing.venue;
			auto targetEntity = Existing.entity;
			const bool hasVenue = AssignIfPresent(RawObject, "venue", targetVenue);
			const bool hasEntity = AssignIfPresent(RawObject, "entity", targetEntity);
			if (hasVenue && hasEntity && !targetVenue.empty() && !targetEntity.empty()) {
				return BadRequest(RESTAPI::Errors::NotBoth);
			}
			if (hasVenue && !hasEntity && !targetVenue.empty()) {
				targetEntity.clear();
			} else if (hasEntity && !hasVenue && !targetEntity.empty()) {
				targetVenue.clear();
			}
			if (targetVenue != Existing.venue || targetEntity != Existing.entity) {
				if (!Existing.subscriber.empty()) {
					return BadRequest(RESTAPI::Errors::StillInUse,
									  "Subscriber-assigned inventory cannot be transferred. Remove subscriber assignment first.");
				}
				if (!targetVenue.empty()) {
					ProvObjects::Venue venue;
					if (!StorageService()->VenueDB().GetRecord("id", targetVenue, venue)) {
						return BadRequest(RESTAPI::Errors::VenueMustExist);
					}
					if (!venue.subscriber.empty()) {
						return BadRequest(RESTAPI::Errors::VenueAddDeviceRequiresSubscriberApi);
					}
					targetEntity = venue.entity.empty() ? FindParentEntity(venue) : venue.entity;
				} else if (targetEntity.empty()) {
					return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED);
				} else if (EntityDB::IsRoot(targetEntity) ||
						   !StorageService()->EntityDB().Exists("id", targetEntity)) {
					return BadRequest(RESTAPI::Errors::EntityMustExist);
				}
				if (!IsScopeAuthorized(targetEntity, targetVenue, "inventory",
									   Poco::Net::HTTPRequest::HTTP_PUT)) {
					return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED);
				}
			}
		}

		std::string newSubscriber;
		const bool setSubscriber = AssignIfPresent(RawObject, "subscriber", newSubscriber);
		const bool verifySubscriber = setSubscriber && !newSubscriber.empty() &&
									  newSubscriber != Existing.subscriber;
		if (verifySubscriber) {
			SecurityObjects::UserInfo subscriber;
			if (!SDK::Sec::Subscriber::Get(this, newSubscriber, subscriber)) {
				return BadRequest(RESTAPI::Errors::SubscriberMustExist);
			}
		}

		auto tx = StorageService()->BeginTransaction();
		ProvObjects::InventoryTag before;
		if (!DB_.GetRecordForMutation(tx, Existing.info.id, before)) {
			return InternalError(RESTAPI::Errors::RecordNotUpdated);
		}
		if (!InventoryScopeMatches(before) ||
			(!HasRootPrivileges() &&
			 (before.venue != Existing.venue || before.entity != Existing.entity ||
			  before.subscriber != Existing.subscriber))) {
			return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED, "Inventory ownership changed. Retry the request.");
		}
		if (setSubscriber && !newSubscriber.empty() && !verifySubscriber &&
			newSubscriber != before.subscriber) {
			return BadRequest(RESTAPI::Errors::StillInUse, "Inventory subscriber changed. Retry the request.");
		}
		Existing = before;
		if (!UpdateObjectInfo(RawObject, UserInfo_.userinfo, Existing.info)) {
			return BadRequest(RESTAPI::Errors::NameMustBeSet);
		}

		if (RawObject->has("deviceRules"))
			Existing.deviceRules = NewObject.deviceRules;

		std::string from, to;
		auto *storage = StorageService();
		if (!CreateMove(RawObject, "managementPolicy", &InventoryDB::RecordName::managementPolicy,
						Existing, from, to, storage->PolicyDB(), &tx) ||
			!CreateMove(RawObject, "entity", &InventoryDB::RecordName::entity,
						Existing, from, to, storage->EntityDB(), &tx)) {
			return BadRequest(RESTAPI::Errors::EntityMustExist);
		}

		if (!CreateMove(RawObject, "venue", &InventoryDB::RecordName::venue,
						Existing, from, to, storage->VenueDB(), &tx)) {
			return BadRequest(RESTAPI::Errors::VenueMustExist);
		}
		if (RawObject->has("venue") && RawObject->has("entity") &&
			!Existing.venue.empty() && !Existing.entity.empty()) {
			return BadRequest(RESTAPI::Errors::NotBoth);
		}
		if (EntityDB::IsRoot(Existing.entity)) {
			return BadRequest(RESTAPI::Errors::ValidNonRootUUID);
		}
		if (RawObject->has("venue") && !RawObject->has("entity") && !Existing.venue.empty()) {
			Existing.entity.clear();
		} else if (RawObject->has("entity") && !RawObject->has("venue") && !Existing.entity.empty()) {
			Existing.venue.clear();
		}

		if ((Existing.venue != before.venue || Existing.entity != before.entity) &&
			!before.subscriber.empty()) {
			return BadRequest(RESTAPI::Errors::StillInUse,
							  "Subscriber-assigned inventory cannot be transferred. Remove subscriber assignment first.");
		}
		if (!CreateMove(RawObject, "location", &InventoryDB::RecordName::location,
						Existing, from, to, storage->LocationDB(), &tx) ||
			!CreateMove(RawObject, "contact", &InventoryDB::RecordName::contact,
						Existing, from, to, storage->ContactDB(), &tx)) {
			return BadRequest(RESTAPI::Errors::VenueMustExist);
		}
		if (!CreateMove(RawObject, "deviceConfiguration", &InventoryDB::RecordName::deviceConfiguration,
						Existing, from, to, storage->ConfigurationDB(), &tx)) {
			return BadRequest(RESTAPI::Errors::ConfigurationMustExist);
		}
		if (storage->Type() == OpenWifi::DBType::pgsql && before.venue != Existing.venue) {
			const auto TransferStatus =
				storage->JobsDB().AuthorizeVenueTransfer(tx, before.venue, Existing.venue);
			if (TransferStatus == VenueTransferStatus::Conflict) {
				(void)tx.Rollback();
				return Conflict(RESTAPI::Errors::VenueTransferBlockedByRunningJob);
			}
			if (TransferStatus != VenueTransferStatus::Allowed) {
				return InternalError(RESTAPI::Errors::RecordNotUpdated);
			}
		}
		if (setSubscriber) {
			Existing.subscriber = newSubscriber;
		}

		AssignIfPresent(RawObject, "doNotAllowOverrides", Existing.doNotAllowOverrides);

		const bool HasPlatformUpdate =
			(RawObject->has("platform") &&
			 !RawObject->getValue<std::string>("platform").empty()) ||
			(RawObject->has("deviceGroup") &&
			 !RawObject->getValue<std::string>("deviceGroup").empty());
		if (HasPlatformUpdate) {
			Poco::toUpperInPlace(NewObject.platform);
			Existing.platform = NewObject.platform;
		}

		if (RawObject->has("devClass") && NewObject.devClass != Existing.devClass) {
			Existing.devClass = NewObject.devClass;
		}

		if (RawObject->has("state") && NewObject.state != Existing.state) {
			Existing.state = NewObject.state;
		}

		if (RawObject->has("deviceType") && !NewObject.deviceType.empty() &&
			NewObject.deviceType != Existing.deviceType) {
			Existing.deviceType = NewObject.deviceType;
		}

		std::vector<std::string> Errors;
		auto ObjectsCreated = CreateObjects(NewObject, *this, ParsedBody_, Errors, &tx);
		if (!Errors.empty()) {
			for (const auto &err : Errors) {
				if (err.find("timezone") != std::string::npos || err.find("Timezone") != std::string::npos) {
					return BadRequest(RESTAPI::Errors::InvalidTimezone);
				}
			}
			return BadRequest(RESTAPI::Errors::InvalidCreateObjectsRequest, Errors[0]);
		}

		const auto configuration = ObjectsCreated.find("configuration");
		if (configuration != ObjectsCreated.end()) {
			Existing.deviceConfiguration = configuration->second;
		}

		bool unchanged = false;
		if (DB_.IsMySQL()) {
			// MySQL reports zero affected rows when all column values are unchanged.
			InventoryDBRecordType oldValues, newValues;
			DB_.Convert(before, oldValues);
			DB_.Convert(Existing, newValues);
			unchanged = oldValues == newValues;
		}

		auto saved = before;
		if (!unchanged &&
			(!DB_.UpdateRecord(tx, "id", before.info.id, Existing) ||
			 !DB_.GetRecord(tx, "id", before.info.id, saved))) {
			return InternalError(RESTAPI::Errors::RecordNotUpdated);
		}

		if (InventoryDB::LifecycleFieldsChanged(before, saved) &&
			!DB_.QueueLifecycleUpdate(tx, saved, before.venue)) {
			if (tx.HasFailed()) {
				return InternalError(RESTAPI::Errors::RecordNotUpdated);
			}
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
							  "Venue must have a valid owning entity.");
		}

		if (!MoveUsage(tx, storage->PolicyDB(), DB_, before.managementPolicy, saved.managementPolicy, saved.info.id) ||
			!MoveUsage(tx, storage->LocationDB(), DB_, before.location, saved.location, saved.info.id) ||
			!MoveUsage(tx, storage->ContactDB(), DB_, before.contact, saved.contact, saved.info.id) ||
			!MoveUsage(tx, storage->ConfigurationDB(), DB_, before.deviceConfiguration, saved.deviceConfiguration, saved.info.id) ||
			!DB_.MovePlacement(tx, before, saved) || !tx.Commit()) {
			return InternalError(RESTAPI::Errors::RecordNotUpdated);
		}

		ProvObjects::SubscriberDevice subscriberDevice;
		if (StorageService()->SubscriberDeviceDB().GetRecord("serialNumber", SerialNumber,
															 subscriberDevice) &&
			subscriberDevice.deviceConfiguration != saved.deviceConfiguration) {
			subscriberDevice.deviceConfiguration = saved.deviceConfiguration;
			subscriberDevice.info.modified = Utils::Now();
			if (!StorageService()->SubscriberDeviceDB().UpdateRecord(
					"id", subscriberDevice.info.id, subscriberDevice)) {
				poco_warning(Logger(), fmt::format("[INVENTORY_UPDATE]: Failed to sync "
												   "subscriber-device configuration for "
												   "serial [{}].",
												   SerialNumber));
			}
		}

		SDK::GW::Device::SetOwnerShip(this, SerialNumber, saved.entity, saved.venue,
									  saved.subscriber);

		if (!saved.venue.empty() && saved.venue != before.venue) {
			ComputeAndPushConfig(SerialNumber, saved.deviceType, Logger());
		}

		Poco::JSON::Object Answer;
		NewObject.to_json(Answer);
		return ReturnObject(Answer);
	} catch (const Poco::Exception &e) {
		Logger_.log(e);
		return InternalError(RESTAPI::Errors::RecordNotUpdated);
	}
} // namespace OpenWifi
