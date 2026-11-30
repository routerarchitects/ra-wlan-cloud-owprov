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
#include "SerialNumberCache.h"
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
			!DB_.GetRecord(RESTAPI::Protocol::SERIALNUMBER, SerialNumber, Existing)) {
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
			AddExtendedInfo(Existing, Answer);
		}
		Existing.to_json(Answer);
		ReturnObject(Answer);
	}

	void RESTAPI_inventory_handler::DoDelete() {
		ProvObjects::InventoryTag Existing;
		std::string SerialNumber = GetBinding(RESTAPI::Protocol::SERIALNUMBER, "");
		if (SerialNumber.empty() ||
			!DB_.GetRecord(RESTAPI::Protocol::SERIALNUMBER, SerialNumber, Existing)) {
			return NotFound();
		}

		const auto subscriberAssociationExists =
			!Existing.subscriber.empty() ||
			StorageService()->SubscriberDeviceDB().Exists("serialNumber", Existing.serialNumber);
		if (subscriberAssociationExists) {
			poco_warning(Logger(), fmt::format("[INVENTORY_DELETE]: Rejecting delete for serial "
											   "[{}] because it is subscriber-associated. "
											   "Use subscriber device delete API.",
											   Existing.serialNumber));
			return BadRequest(RESTAPI::Errors::SubscriberDeviceDeleteRequiresSubscriberApi);
		}

		auto entityId = DB_.ResolveLifecycleEntity(Existing);
		if (!entityId) {
			return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
		}

		MoveUsage(StorageService()->PolicyDB(), DB_, Existing.managementPolicy, "",
				  Existing.info.id);
		RemoveMembership(StorageService()->VenueDB(), &ProvObjects::Venue::configurations,
						 Existing.venue, Existing.info.id);
		RemoveMembership(StorageService()->EntityDB(), &ProvObjects::Entity::configurations,
						 Existing.entity, Existing.info.id);
		MoveUsage(StorageService()->LocationDB(), DB_, Existing.location, "", Existing.info.id);
		MoveUsage(StorageService()->ContactDB(), DB_, Existing.contact, "", Existing.info.id);

		if (!Existing.deviceConfiguration.empty()) {
			ProvObjects::DeviceConfiguration DC;
			if (StorageService()->ConfigurationDB().GetRecord("id", Existing.deviceConfiguration,
															  DC)) {
				if (DC.subscriberOnly)
					StorageService()->ConfigurationDB().DeleteRecord("id",
																	 Existing.deviceConfiguration);
				else
					StorageService()->ConfigurationDB().DeleteInUse(
						"id", Existing.deviceConfiguration, DB_.Prefix(), Existing.info.id);
			}
		}

		MoveUsage(StorageService()->PolicyDB(), DB_, Existing.managementPolicy, "",
				  Existing.info.id);
		MoveUsage(StorageService()->LocationDB(), DB_, Existing.location, "", Existing.info.id);
		MoveUsage(StorageService()->ContactDB(), DB_, Existing.contact, "", Existing.info.id);
		MoveUsage(StorageService()->ConfigurationDB(), DB_, Existing.deviceConfiguration, "",
				  Existing.info.id);
		ManageMembership(StorageService()->EntityDB(), &ProvObjects::Entity::devices,
						 Existing.entity, "", Existing.info.id);
		ManageMembership(StorageService()->VenueDB(), &ProvObjects::Venue::devices, Existing.venue,
						 "", Existing.info.id);
		ProvObjects::InventoryTag deletedRecord;
		try {
			auto tx = StorageService()->BeginTransaction();
			if (!DB_.GetRecordForMutation(tx, Existing.info.id, deletedRecord)) {
				return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
			}
			if (deletedRecord.venue != Existing.venue || deletedRecord.entity != Existing.entity) {
				entityId = DB_.ResolveLifecycleEntity(deletedRecord, &tx);
			}
			if (!entityId || !DB_.DeleteRecord(tx, "id", deletedRecord.info.id) || !tx.Commit()) {
				return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
			}
		} catch (const Poco::Exception &E) {
			Logger_.log(E);
			return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
		}
		SerialNumberCache()->DeleteSerialNumber(SerialNumber);
		PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_deleted, deletedRecord, *entityId);
		return OK();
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

		if (UserInfo_.userinfo.userRole != SecurityObjects::ROOT) {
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

		const auto entityId = DB_.ResolveLifecycleEntity(NewObject);
		if (!entityId) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
						  "Venue must have a valid owning entity.");
		}

		std::vector<std::string> Errors;
		auto ObjectsCreated = CreateObjects(NewObject, *this, ParsedBody_, Errors);
		if (!Errors.empty()) {
			for (const auto &err : Errors) {
				if (err.find("timezone") != std::string::npos || err.find("Timezone") != std::string::npos) {
					return BadRequest(RESTAPI::Errors::InvalidTimezone);
				}
			}
			return BadRequest(RESTAPI::Errors::InvalidCreateObjectsRequest, Errors[0]);
		}

		if (DB_.CreateRecord(NewObject)) {
			PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_added, NewObject, *entityId);
			SDK::GW::Device::SetOwnerShip(this, SerialNumber, NewObject.entity, NewObject.venue,
										  NewObject.subscriber);
			SerialNumberCache()->AddSerialNumber(SerialNumber, NewObject.deviceType);
			MoveUsage(StorageService()->PolicyDB(), DB_, "", NewObject.managementPolicy,
					  NewObject.info.id);
			MoveUsage(StorageService()->LocationDB(), DB_, "", NewObject.location,
					  NewObject.info.id);
			MoveUsage(StorageService()->ContactDB(), DB_, "", NewObject.contact, NewObject.info.id);
			MoveUsage(StorageService()->ConfigurationDB(), DB_, "", NewObject.deviceConfiguration,
					  NewObject.info.id);
			ManageMembership(StorageService()->EntityDB(), &ProvObjects::Entity::devices, "",
							 NewObject.entity, NewObject.info.id);
			ManageMembership(StorageService()->VenueDB(), &ProvObjects::Venue::devices, "",
							 NewObject.venue, NewObject.info.id);
			ProvObjects::InventoryTag NewTag;
			if (!DB_.GetRecord("id", NewObject.info.id, NewTag)) {
				NewTag = NewObject;
			}
			Poco::JSON::Object Answer;
			NewTag.to_json(Answer);
			return ReturnObject(Answer);
		}
		InternalError(RESTAPI::Errors::RecordNotCreated);
	}

	void RESTAPI_inventory_handler::DoPut() {

		std::string SerialNumber = GetBinding(RESTAPI::Protocol::SERIALNUMBER, "");
		if (SerialNumber.empty() || !Utils::ValidSerialNumber(SerialNumber)) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
		}

		ProvObjects::InventoryTag Existing;
		if (SerialNumber.empty() ||
			!DB_.GetRecord(RESTAPI::Protocol::SERIALNUMBER, SerialNumber, Existing)) {
			return NotFound();
		}

		std::string previous_venue = Existing.venue;
		std::string previous_entity = Existing.entity;
		std::string persisted_subscriber = Existing.subscriber;

		auto RemoveSubscriber = GetParameter("removeSubscriber");
		if (!RemoveSubscriber.empty()) {
			if (Existing.subscriber == RemoveSubscriber) {
				poco_information(Logger(), fmt::format("{}: removing subscriber ({})", SerialNumber,
													   RemoveSubscriber));
				ProvObjects::DeviceConfiguration DC;
				if (StorageService()->ConfigurationDB().GetRecord(
						"id", Existing.deviceConfiguration, DC)) {
					poco_information(Logger(),
									 fmt::format("{}: removing configuration for subscriber ({})",
												 SerialNumber, RemoveSubscriber));
					if (DC.subscriberOnly) {
						if (!StorageService()->ConfigurationDB().DeleteRecord(
								"id", Existing.deviceConfiguration)) {
							poco_debug(Logger(), "Could not delete the subscriber configuration");
						}
					} else {
						poco_debug(Logger(), "Configurations is not for a subscriber.");
					}
					Existing.deviceConfiguration = "";
				}
				Existing.subscriber = "";
				Existing.devClass = Provisioning::DeviceClass::ANY;
				Poco::JSON::Object state;
				state.set("date", Utils::Now());
				state.set("method", "auto-discovery");
				state.set("last-operation", "returned to inventory");
				std::ostringstream OO;
				state.stringify(OO);
				Existing.state = OO.str();
				StorageService()->InventoryDB().UpdateRecord("id", Existing.info.id, Existing);

				// Delete subsriber and associated device records from other databases.
				StorageService()->SignupDB().DeleteRecord("userid", RemoveSubscriber);
				StorageService()->SubscriberDeviceDB().DeleteRecord("subscriberid", RemoveSubscriber);

				RemoveMembership(StorageService()->EntityDB(), &ProvObjects::Entity::devices, "id",
								 Existing.info.id);
				Poco::JSON::Object Answer;
				Existing.to_json(Answer);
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

		if (!UpdateObjectInfo(RawObject, UserInfo_.userinfo, Existing.info)) {
			return BadRequest(RESTAPI::Errors::NameMustBeSet);
		}

		if (RawObject->has("deviceRules"))
			Existing.deviceRules = NewObject.deviceRules;

		std::string FromPolicy, ToPolicy;
		if (!CreateMove(RawObject, "managementPolicy", &InventoryDB::RecordName::managementPolicy,
						Existing, FromPolicy, ToPolicy, StorageService()->PolicyDB()))
			return BadRequest(RESTAPI::Errors::EntityMustExist);

		std::string FromEntity, ToEntity;
		if (!CreateMove(RawObject, "entity", &InventoryDB::RecordName::entity, Existing, FromEntity,
						ToEntity, StorageService()->EntityDB()))
			return BadRequest(RESTAPI::Errors::EntityMustExist);

		std::string FromVenue, ToVenue;
		if (!CreateMove(RawObject, "venue", &InventoryDB::RecordName::venue, Existing, FromVenue,
						ToVenue, StorageService()->VenueDB()))
			return BadRequest(RESTAPI::Errors::VenueMustExist);

		if (RawObject->has("venue") && RawObject->has("entity") && !ToVenue.empty() && !ToEntity.empty()) {
			return BadRequest(RESTAPI::Errors::NotBoth);
		}

		if (OpenWifi::EntityDB::IsRoot(Existing.entity)) {
			return BadRequest(RESTAPI::Errors::ValidNonRootUUID);
		}

		if (RawObject->has("venue") && !ToVenue.empty() && !Existing.entity.empty() && !RawObject->has("entity")) {
			FromEntity = Existing.entity;
			ToEntity.clear();
			Existing.entity.clear();
		} else if (RawObject->has("entity") && !ToEntity.empty() && !Existing.venue.empty() && !RawObject->has("venue")) {
			FromVenue = Existing.venue;
			ToVenue.clear();
			Existing.venue.clear();
		}

		const bool isTransferring = (Existing.venue != previous_venue) || (Existing.entity != previous_entity);
		if (isTransferring && !persisted_subscriber.empty()) {
			return BadRequest(RESTAPI::Errors::StillInUse,
							  "Subscriber-assigned inventory cannot be transferred. Remove subscriber assignment first.");
		}

		if (isTransferring && UserInfo_.userinfo.userRole != SecurityObjects::ROOT) {
			if (Existing.venue.empty() && Existing.entity.empty()) {
				return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED);
			}

			if (!Existing.venue.empty()) {
				ProvObjects::Venue destVenueRecord;
				if (!StorageService()->VenueDB().GetRecord("id", Existing.venue, destVenueRecord)) {
					return BadRequest(RESTAPI::Errors::VenueMustExist);
				}
				if (!destVenueRecord.subscriber.empty()) {
					return BadRequest(RESTAPI::Errors::VenueAddDeviceRequiresSubscriberApi);
				}
				std::string destEntity = destVenueRecord.entity.empty() ? FindParentEntity(destVenueRecord) : destVenueRecord.entity;
				if (!IsScopeAuthorized(destEntity, Existing.venue, "inventory", Poco::Net::HTTPRequest::HTTP_PUT)) {
					return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED);
				}
			} else if (!Existing.entity.empty()) {
				if (!IsScopeAuthorized(Existing.entity, "", "inventory", Poco::Net::HTTPRequest::HTTP_PUT)) {
					return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED);
				}
			}
		}

		std::string FromLocation, ToLocation;
		if (!CreateMove(RawObject, "location", &InventoryDB::RecordName::location, Existing,
						FromLocation, ToLocation, StorageService()->LocationDB()))
			return BadRequest(RESTAPI::Errors::VenueMustExist);

		std::string FromContact, ToContact;
		if (!CreateMove(RawObject, "contact", &InventoryDB::RecordName::contact, Existing,
						FromContact, ToContact, StorageService()->ContactDB()))
			return BadRequest(RESTAPI::Errors::VenueMustExist);

		std::string FromConfiguration, ToConfiguration;
		if (!CreateMove(RawObject, "deviceConfiguration",
						&InventoryDB::RecordName::deviceConfiguration, Existing, FromConfiguration,
						ToConfiguration, StorageService()->ConfigurationDB()))
			return BadRequest(RESTAPI::Errors::ConfigurationMustExist);

		std::string NewSubScriber;
		if (AssignIfPresent(RawObject, "subscriber", NewSubScriber)) {
			if (!NewSubScriber.empty()) {
				if (NewSubScriber != Existing.subscriber) {
					SecurityObjects::UserInfo U;
					if (SDK::Sec::Subscriber::Get(this, NewSubScriber, U)) {
						Existing.subscriber = NewSubScriber;
					} else {
						return BadRequest(RESTAPI::Errors::SubscriberMustExist);
					}
				}
			} else {
				Existing.subscriber = "";
			}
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
		auto ObjectsCreated = CreateObjects(NewObject, *this, ParsedBody_, Errors);
		if (!Errors.empty()) {
			for (const auto &err : Errors) {
				if (err.find("timezone") != std::string::npos || err.find("Timezone") != std::string::npos) {
					return BadRequest(RESTAPI::Errors::InvalidTimezone);
				}
			}
			return BadRequest(RESTAPI::Errors::InvalidCreateObjectsRequest, Errors[0]);
		}

		if (!ObjectsCreated.empty()) {
			auto it = ObjectsCreated.find("configuration");
			if (it != ObjectsCreated.end()) {
				FromConfiguration = Existing.deviceConfiguration;
				ToConfiguration = it->second;
				Existing.deviceConfiguration = ToConfiguration;
			}
		}

		const bool venueChanged = Existing.venue != previous_venue;
		bool updated;
		ProvObjects::InventoryTag persistedRecord;
		std::optional<std::string> entityId;
		if (venueChanged) {
			try {
				auto tx = StorageService()->BeginTransaction();
				if (!DB_.UpdateRecord(tx, "id", Existing.info.id, Existing) ||
					!DB_.GetRecord(tx, "id", Existing.info.id, persistedRecord)) {
					return InternalError(RESTAPI::Errors::RecordNotUpdated);
				}
				if (persistedRecord.venue != previous_venue) {
					entityId = DB_.ResolveLifecycleEntity(persistedRecord, &tx);
					if (!entityId) {
						return InternalError(RESTAPI::Errors::RecordNotUpdated);
					}
				}
				updated = tx.Commit();
			} catch (const Poco::Exception &E) {
				Logger_.log(E);
				return InternalError(RESTAPI::Errors::RecordNotUpdated);
			}
		} else {
			updated = DB_.UpdateRecord("id", Existing.info.id, Existing);
		}
		if (updated) {
			if (entityId) {
				PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_venue_updated, persistedRecord,
												*entityId, previous_venue);
			}
			MoveUsage(StorageService()->PolicyDB(), DB_, FromPolicy, ToPolicy, Existing.info.id);
			MoveUsage(StorageService()->LocationDB(), DB_, FromLocation, ToLocation,
					  Existing.info.id);
			MoveUsage(StorageService()->ContactDB(), DB_, FromContact, ToContact, Existing.info.id);
			MoveUsage(StorageService()->ConfigurationDB(), DB_, FromConfiguration, ToConfiguration,
					  Existing.info.id);
			ManageMembership(StorageService()->EntityDB(), &ProvObjects::Entity::devices,
							 FromEntity, ToEntity, Existing.info.id);
			ManageMembership(StorageService()->VenueDB(), &ProvObjects::Venue::devices, FromVenue,
							 ToVenue, Existing.info.id);

			ProvObjects::SubscriberDevice subscriberDevice;
			if (StorageService()->SubscriberDeviceDB().GetRecord("serialNumber", SerialNumber,
																 subscriberDevice) &&
				subscriberDevice.deviceConfiguration != Existing.deviceConfiguration) {
				subscriberDevice.deviceConfiguration = Existing.deviceConfiguration;
				subscriberDevice.info.modified = Utils::Now();
				if (!StorageService()->SubscriberDeviceDB().UpdateRecord(
						"id", subscriberDevice.info.id, subscriberDevice)) {
					poco_warning(Logger(), fmt::format("[INVENTORY_UPDATE]: Failed to sync "
													   "subscriber-device configuration for "
													   "serial [{}].",
													   SerialNumber));
				}
			}

			SDK::GW::Device::SetOwnerShip(this, SerialNumber, Existing.entity, Existing.venue,
										  Existing.subscriber);

			// Attempt an automatic config push when the venue is set and different than what is
			// in DB.
			poco_information(Logger(), fmt::format("New Venue {} Old Venue {}", NewObject.venue, previous_venue));
			if (!NewObject.venue.empty() && NewObject.venue != previous_venue) {
				ComputeAndPushConfig(SerialNumber, Existing.deviceType, Logger());
			}

			ProvObjects::InventoryTag NewObjectCreated;
			DB_.GetRecord("id", Existing.info.id, NewObjectCreated);
			Poco::JSON::Object Answer;
			NewObject.to_json(Answer);
			return ReturnObject(Answer);
		}
		InternalError(RESTAPI::Errors::RecordNotUpdated);
	}
} // namespace OpenWifi
