/*
 * SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
 * Copyright (c) 2025 Infernet Systems Pvt Ltd
 * Portions copyright (c) Telecom Infra Project (TIP), BSD-3-Clause
 */
//
// Created by stephane bourque on 2022-04-06.
//

#include "RESTAPI_sub_devices_handler.h"
#include "APConfig.h"
#include "Kafka_ProvUpdater.h"
#include "Poco/Net/HTTPServerResponse.h"
#include "Poco/String.h"
#include "RESTAPI/RESTAPI_db_helpers.h"
#include "SerialNumberCache.h"
#include "framework/RESTAPI_utils.h"
#include "framework/SyncSaga.h"
#include "framework/utils.h"
#include "sdks/SDK_analytics.h"
#include "sdks/SDK_gw.h"
#include "sdks/SDK_sec.h"
#include <algorithm>

namespace OpenWifi {
	bool RESTAPI_sub_devices_handler::ComputeDeviceConfiguration(
		const std::string &SerialNumber, Poco::JSON::Object::Ptr &Configuration) {
		auto Device = std::make_shared<APConfig>(SerialNumber, Logger());
		Configuration = Poco::makeShared<Poco::JSON::Object>();
		Logger().debug(Poco::format("%s: Computing configuration.", SerialNumber));
		if (!Device->Get(Configuration)) {
			Logger().debug(Poco::format("%s: Configuration is bad.", SerialNumber));
			return false;
		}
		return true;
	}

	bool RESTAPI_sub_devices_handler::PushConfigurationToDevice(const std::string &SerialNumber) {
		Poco::JSON::Object::Ptr Configuration;
		if (!ComputeDeviceConfiguration(SerialNumber, Configuration)) {
			return false;
		}
		auto Response = Poco::makeShared<Poco::JSON::Object>();
		Logger().debug(Poco::format("%s: Sending configuration push.", SerialNumber));
		if (SDK::GW::Device::Configure(this, SerialNumber, Configuration, Response)) {
			Logger().debug(Poco::format("%s: Sending configuration pushed.", SerialNumber));
			return true;
		}
		Logger().debug(Poco::format("%s: Sending configuration failed.", SerialNumber));
		return false;
	}

	bool RESTAPI_sub_devices_handler::PushConfigurationToDeviceForPost(
		const std::string &SerialNumber, SDK::GW::Device::ConfigureResult &Result,
		bool &ConfigComputeFailed) {
		ConfigComputeFailed = false;
		Result = {};
		Poco::JSON::Object::Ptr Configuration;
		if (!ComputeDeviceConfiguration(SerialNumber, Configuration)) {
			ConfigComputeFailed = true;
			return false;
		}
		Logger().debug(Poco::format("%s: Sending configuration push.", SerialNumber));
		Result = SDK::GW::Device::ConfigureWithDetails(this, SerialNumber, Configuration, 125000);
		if (Result.rpcAccepted) {
			Logger().debug(Poco::format("%s: Sending configuration pushed.", SerialNumber));
			return true;
		}
		Logger().warning(fmt::format(
			"[SUBSCRIBER_DEVICE_CREATE]: Configuration push failed for serial [{}]: "
			"httpStatus={}, commandErrorCode={}, commandStatus={}, commandUUID={}, errorText={}",
			SerialNumber, Result.httpStatus, Result.commandErrorCode, Result.commandStatus,
			Result.commandUUID, Result.errorText));
		if (Result.commandStatus != "completed" && !Result.commandUUID.empty()) {
			if (!SDK::GW::Device::DeleteCommand(nullptr, Result.commandUUID)) {
				poco_warning(Logger(),
							 fmt::format("[SUBSCRIBER_DEVICE_CREATE]: Failed to cancel pending "
										 "command [{}] for serial [{}].",
										 Result.commandUUID, SerialNumber));
			}
		}
		return false;
	}

	void RESTAPI_sub_devices_handler::SendConfigureFailureError(
		const SDK::GW::Device::ConfigureResult &Result, bool ConfigComputeFailed) {
		if (ConfigComputeFailed) {
			return BadRequest(RESTAPI::Errors::ConfigBlockInvalid);
		}
		if (Result.commandErrorCode == RESTAPI::Errors::DeviceIsAlreadyBusy.err_num) {
			return BadRequest(RESTAPI::Errors::DeviceIsAlreadyBusy, Result.errorText);
		}
		if (Result.commandErrorCode == RESTAPI::Errors::DeviceNotConnected.err_num ||
			Result.commandStatus == "pending") {
			return BadRequest(RESTAPI::Errors::DeviceNotConnected, Result.errorText);
		}
		if (Result.commandErrorCode != 0 ||
			Result.httpStatus == Poco::Net::HTTPResponse::HTTP_BAD_REQUEST) {
			return BadRequest(RESTAPI::Errors::CouldNotPerformCommand, Result.errorText);
		}
		return InternalError(RESTAPI::Errors::CouldNotPerformCommand);
	}

	bool RESTAPI_sub_devices_handler::LoadDeviceFromBinding(ProvObjects::SubscriberDevice &device,
															bool allowSerialLookup) {
		auto uuid = GetBinding("uuid");
		if (uuid.empty()) {
			BadRequest(RESTAPI::Errors::MissingUUID);
			return false;
		}

		if (Utils::ValidUUID(uuid)) {
			if (!DB_.GetRecord("id", uuid, device)) {
				NotFound();
				return false;
			}
			return true;
		}

		if (allowSerialLookup && Utils::ValidSerialNumber(uuid)) {
			if (!DB_.GetRecord("serialNumber", uuid, device)) {
				NotFound();
				return false;
			}
			return true;
		}

		BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
		return false;
	}

	bool RESTAPI_sub_devices_handler::ValidateDeleteRequest(const std::string &deviceIdOrSerial,
															ProvObjects::SubscriberDevice &device) {
		if (deviceIdOrSerial.empty()) {
			BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
			return false;
		}

		if (Utils::ValidSerialNumber(deviceIdOrSerial)) {
			if (!DB_.GetRecord("serialNumber", deviceIdOrSerial, device)) {
				NotFound();
				return false;
			}
		} else if (Utils::ValidUUID(deviceIdOrSerial)) {
			if (!DB_.GetRecord("id", deviceIdOrSerial, device)) {
				NotFound();
				return false;
			}
		} else {
			BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
			return false;
		}

		Poco::toLowerInPlace(device.deviceGroup);
		if (device.deviceGroup != "olg") {
			return true;
		}

		const auto subscriberDeviceCount =
			DB_.Count(DB_.OP("subscriberId", ORM::EQ, device.subscriberId));
		if (subscriberDeviceCount > 1) {
			poco_warning(Logger(),
						 fmt::format("[SUBSCRIBER_DEVICE_DELETE]: Rejecting delete for OLG "
									 "device [{}] of subscriber [{}]. Device count is [{}]; "
									 "AP devices must be deleted first.",
									 device.serialNumber, device.subscriberId,
									 subscriberDeviceCount));
			BadRequest(RESTAPI::Errors::MustDeleteAPDevicesBeforeOLG);
			return false;
		}

		return true;
	}

	bool RESTAPI_sub_devices_handler::ValidateRequestFields(
		const SubscriberDeviceDB::RecordName &deviceObject) {
		// operatorId has no subscriber authorization semantics (requirements 4.6).
		const bool isSubscriber = IsSubscriber();

		if (!ValidDbId(deviceObject.managementPolicy, StorageService()->PolicyDB(), true,
					   RESTAPI::Errors::UnknownManagementPolicyUUID, *this) ||
			(!isSubscriber &&
			 !ValidDbId(deviceObject.operatorId, StorageService()->OperatorDB(), false,
					   RESTAPI::Errors::InvalidOperatorId, *this)) ||
			!ValidDbId(deviceObject.serviceClass, StorageService()->ServiceClassDB(), true,
					   RESTAPI::Errors::InvalidServiceClassId, *this) ||
			!ValidDbId(deviceObject.deviceConfiguration, StorageService()->ConfigurationDB(), true,
					   RESTAPI::Errors::ConfigurationMustExist, *this) ||
			(!isSubscriber && !ValidSubscriberId(deviceObject.subscriberId, true, *this)) ||
			!ValidDeviceRules(deviceObject.deviceRules, *this) ||
			!ValidSerialNumber(deviceObject.serialNumber, false, *this)) {
			return false;
		}
		return true;
	}

	bool RESTAPI_sub_devices_handler::UpdateConfiguration(
		DbTransaction &tx, SubscriberDeviceDB::RecordName &existingObject,
		SubscriberDeviceDB::RecordName &updateObject, const Poco::JSON::Object::Ptr &rawObject,
		bool &hasUpdatedConfiguration) {
		hasUpdatedConfiguration = false;
		const auto beforeUpdate = existingObject;

		if (rawObject->has("configuration")) {
			auto effectiveConfigurationId = updateObject.deviceConfiguration;
			if (effectiveConfigurationId.empty()) {
				effectiveConfigurationId = existingObject.deviceConfiguration;
			}

			// Explicit empty "configuration" in PUT means clear deviceConfiguration.
			if (updateObject.configuration.empty()) {
				hasUpdatedConfiguration = !effectiveConfigurationId.empty();
				updateObject.deviceConfiguration.clear();
			} else {
				auto effectiveManagementPolicy =
					rawObject->has("managementPolicy") ? updateObject.managementPolicy
													   : existingObject.managementPolicy;
				auto effectiveDeviceType =
					rawObject->has("deviceType") ? updateObject.deviceType : existingObject.deviceType;
				auto effectiveDeviceGroup =
					rawObject->has("deviceGroup") ? updateObject.deviceGroup : existingObject.deviceGroup;
				Poco::toLowerInPlace(effectiveDeviceGroup);

				const auto desiredDeviceTypes =
					std::vector<std::string>{effectiveDeviceType.empty() ? std::string("*")
																		 : effectiveDeviceType};

				auto &configurationDB = StorageService()->ConfigurationDB();
				ProvObjects::DeviceConfiguration existingConfigurationRecord;
				const auto hasExistingConfigurationRecord =
					!effectiveConfigurationId.empty() &&
					configurationDB.GetRecordForMutation(tx, effectiveConfigurationId, existingConfigurationRecord);
				if (tx.HasFailed()) {
					InternalError(RESTAPI::Errors::RecordNotUpdated);
					return false;
				}

				if (hasExistingConfigurationRecord) {
					const auto sameConfiguration =
						RESTAPI_utils::to_string(existingConfigurationRecord.configuration) ==
						RESTAPI_utils::to_string(updateObject.configuration);
					const auto sameDeviceTypes =
						RESTAPI_utils::to_string(existingConfigurationRecord.deviceTypes) ==
						RESTAPI_utils::to_string(desiredDeviceTypes);
					const auto sameRecord =
						sameConfiguration &&
						existingConfigurationRecord.managementPolicy == effectiveManagementPolicy &&
						sameDeviceTypes;
					if (!sameRecord) {
						existingConfigurationRecord.configuration = updateObject.configuration;
						existingConfigurationRecord.managementPolicy = effectiveManagementPolicy;
						existingConfigurationRecord.deviceTypes = desiredDeviceTypes;

						std::vector<std::string> errors;
						if (!ValidateConfigBlock(ConfigurationValidator::GetType(effectiveDeviceGroup),
												 existingConfigurationRecord, errors)) {
							BadRequest(RESTAPI::Errors::ConfigBlockInvalid);
							return false;
						}

						if (!configurationDB.UpdateRecord(tx, "id", existingConfigurationRecord.info.id,
														  existingConfigurationRecord)) {
							InternalError(RESTAPI::Errors::RecordNotUpdated);
							return false;
						}
						hasUpdatedConfiguration = true;
					}
					updateObject.deviceConfiguration = existingConfigurationRecord.info.id;
					updateObject.configuration.clear();
				} else {
					if (!CreateConfigurationRecord(tx, updateObject)) {
						return false;
					}
					hasUpdatedConfiguration = true;
				}
			}
		}

		auto projectedObject = existingObject;
		if (!ApplyPutRequest(updateObject, projectedObject, rawObject)) {
			return false;
		}

		// Ignore UpdateObjectInfo() timestamp-only differences for no-op PUT.
		projectedObject.info.modified = existingObject.info.modified;
		if (RESTAPI_utils::to_string(projectedObject) == RESTAPI_utils::to_string(existingObject)) {
			return true;
		}

		existingObject = projectedObject;
		if (!DB_.UpdateRecord(tx, "id", existingObject.info.id, existingObject)) {
			InternalError(RESTAPI::Errors::RecordNotUpdated);
			return false;
		}
		const auto hasDeviceConfigurationReferenceChange =
			rawObject->has("deviceConfiguration") &&
			beforeUpdate.deviceConfiguration != existingObject.deviceConfiguration;
		if (hasDeviceConfigurationReferenceChange) {
			hasUpdatedConfiguration = true;
		}
		return true;
	}

	bool RESTAPI_sub_devices_handler::ValidatePostConfiguration(
		const SubscriberDeviceDB::RecordName &newObject) {
		if (newObject.configuration.empty()) {
			return true;
		}
		auto targetDeviceGroup = newObject.deviceGroup;
		Poco::toLowerInPlace(targetDeviceGroup);
		ProvObjects::DeviceConfiguration tempConfig{};
		tempConfig.configuration = newObject.configuration;
		std::vector<std::string> errors;
		if (!ValidateConfigBlock(ConfigurationValidator::GetType(targetDeviceGroup), tempConfig,
								 errors)) {
			BadRequest(RESTAPI::Errors::ConfigBlockInvalid);
			return false;
		}
		return true;
	}

	bool RESTAPI_sub_devices_handler::CreateConfigurationRecord(
		DbTransaction &tx, SubscriberDeviceDB::RecordName &newObject) {
		if (newObject.configuration.empty()) {
			return true;
		}

		auto targetDeviceGroup = newObject.deviceGroup;
		Poco::toLowerInPlace(targetDeviceGroup);

		ProvObjects::DeviceConfiguration subscriberConfiguration{};
		ProvObjects::CreateObjectInfo(UserInfo_.userinfo, subscriberConfiguration.info);
		subscriberConfiguration.info.name =
			fmt::format("subscriber-device:{}", newObject.serialNumber);
		subscriberConfiguration.configuration = newObject.configuration;
		subscriberConfiguration.managementPolicy = newObject.managementPolicy;
		subscriberConfiguration.deviceTypes = {newObject.deviceType.empty() ? std::string("*")
																			: newObject.deviceType};
		// Claim configuration belongs exclusively to the subscriber (requirements 5.2.3).
		subscriberConfiguration.subscriber = newObject.subscriberId;
		subscriberConfiguration.subscriberOnly = true;

		std::vector<std::string> errors;
		if (!ValidateConfigBlock(ConfigurationValidator::GetType(targetDeviceGroup),
								 subscriberConfiguration, errors)) {
			BadRequest(RESTAPI::Errors::ConfigBlockInvalid);
			return false;
		}

		if (!StorageService()->ConfigurationDB().CreateRecord(tx, subscriberConfiguration)) {
			InternalError(RESTAPI::Errors::RecordNotCreated);
			return false;
		}

		newObject.deviceConfiguration = subscriberConfiguration.info.id;
		newObject.configuration.clear();
		return true;
	}

	bool RESTAPI_sub_devices_handler::ParsePutRequest(
		const std::string &uuid, SubscriberDeviceDB::RecordName &existingObject,
		SubscriberDeviceDB::RecordName &updateObject) {
		if (uuid.empty()) {
			BadRequest(RESTAPI::Errors::MissingUUID);
			return false;
		}

		const auto &rawObject = ParsedBody_;
		if (!updateObject.from_json(rawObject)) {
			BadRequest(RESTAPI::Errors::InvalidJSONDocument);
			return false;
		}

		if (!DB_.GetRecord("id", uuid, existingObject)) {
			NotFound();
			return false;
		}

		if (!ValidateRequestFields(updateObject)) {
			return false;
		}

		SubscriberDeviceDB::RecordName existingSerialNumber;
		if (DB_.GetRecord("serialNumber", updateObject.serialNumber, existingSerialNumber) &&
			existingSerialNumber.info.id != uuid) {
			BadRequest(RESTAPI::Errors::SerialNumberExists);
			return false;
		}

		if (!ValidateDeviceGroupForUpdate(existingObject, updateObject)) {
			return false;
		}
		return true;
	}

	bool RESTAPI_sub_devices_handler::ParsePostRequest(SubscriberDeviceDB::RecordName &newObject) {
		const auto &rawObject = ParsedBody_;
		if (!newObject.from_json(rawObject)) {
			BadRequest(RESTAPI::Errors::InvalidJSONDocument);
			return false;
		}
		if (IsSubscriber()) {
			newObject.subscriberId = UserInfo_.userinfo.id;
			ProvObjects::SignupEntry signupRecord;
			if (StorageService()->SignupDB().GetRecord("userid", newObject.subscriberId, signupRecord)) {
				newObject.operatorId = signupRecord.operatorId;
			} else {
				newObject.operatorId.clear();
			}
		}

		if (DB_.Exists("serialNumber", newObject.serialNumber)) {
			BadRequest(RESTAPI::Errors::SerialNumberExists);
			return false;
		}

		if (!ValidateRequestFields(newObject)) {
			return false;
		}

		return true;
	}

	bool
	RESTAPI_sub_devices_handler::ValidateDeviceGroup(SubscriberDeviceDB::RecordName &newObject) {
		if (!ParsedBody_->has("deviceGroup")) {
			poco_warning(Logger(),
						 fmt::format("[SUBSCRIBER_DEVICE_CREATE]: Rejecting serial [{}] for "
									 "subscriber [{}]. deviceGroup is required.",
									 newObject.serialNumber, newObject.subscriberId));
			BadRequest(RESTAPI::Errors::InvalidSubscriberDeviceGroup);
			return false;
		}

		Poco::toLowerInPlace(newObject.deviceGroup);

		if (newObject.deviceGroup != "olg" && newObject.deviceGroup != "ap") {
			poco_warning(Logger(),
						 fmt::format("[SUBSCRIBER_DEVICE_CREATE]: Rejecting serial [{}] for "
									 "subscriber [{}]. Invalid deviceGroup [{}].",
									 newObject.serialNumber, newObject.subscriberId,
									 newObject.deviceGroup));
			BadRequest(RESTAPI::Errors::InvalidSubscriberDeviceGroup);
			return false;
		}

		bool querySucceeded = false;
		const auto subscriberDeviceCount =
			DB_.Count(DB_.OP("subscriberId", ORM::EQ, newObject.subscriberId), &querySucceeded);
		if (!querySucceeded) {
			InternalError(RESTAPI::Errors::InternalError);
			return false;
		}

		if (subscriberDeviceCount == 0) {
			if (newObject.deviceGroup != "olg") {
				poco_warning(Logger(),
							 fmt::format("[SUBSCRIBER_DEVICE_CREATE]: Rejecting serial [{}] for "
										 "subscriber [{}]. First device must be olg, got [{}].",
										 newObject.serialNumber, newObject.subscriberId,
										 newObject.deviceGroup));
				BadRequest(RESTAPI::Errors::FirstSubscriberDeviceMustBeOLG);
				return false;
			}
		} else if (newObject.deviceGroup == "olg") {
			poco_warning(Logger(),
						 fmt::format("[SUBSCRIBER_DEVICE_CREATE]: Rejecting serial [{}] for "
									 "subscriber [{}]. Existing device count [{}]; "
									 "only first device can be olg.",
									 newObject.serialNumber, newObject.subscriberId,
									 subscriberDeviceCount));
			BadRequest(RESTAPI::Errors::OnlyFirstSubscriberDeviceCanBeOLG);
			return false;
		}

		return true;
	}

	bool RESTAPI_sub_devices_handler::ValidateDeviceGroupForUpdate(
		SubscriberDeviceDB::RecordName &existingObject,
		const SubscriberDeviceDB::RecordName &updateObject) {
		auto targetGroup = updateObject.deviceGroup;
		Poco::toLowerInPlace(targetGroup);
		if (targetGroup.empty()) {
			poco_warning(Logger(),
						 fmt::format("[SUBSCRIBER_DEVICE_UPDATE]: Rejecting serial [{}]. "
									 "deviceGroup is required.",
									 existingObject.serialNumber));
			BadRequest(RESTAPI::Errors::InvalidSubscriberDeviceGroup);
			return false;
		}

		if (targetGroup != "olg" && targetGroup != "ap") {
			poco_warning(Logger(), fmt::format("[SUBSCRIBER_DEVICE_UPDATE]: Rejecting serial [{}]. "
											   "Invalid deviceGroup [{}].",
											   existingObject.serialNumber, targetGroup));
			BadRequest(RESTAPI::Errors::InvalidSubscriberDeviceGroup);
			return false;
		}

		if (targetGroup != "olg") {
			return true;
		}

		const auto targetSubscriberId =
			updateObject.subscriberId.empty() ? existingObject.subscriberId : updateObject.subscriberId;
		const auto otherOlgCount = DB_.Count(fmt::format(
			" subscriberId='{}' and lower(deviceGroup)='olg' and id!='{}' ",
			ORM::Escape(targetSubscriberId), ORM::Escape(existingObject.info.id)));
		if (otherOlgCount > 0) {
			poco_warning(Logger(), fmt::format("[SUBSCRIBER_DEVICE_UPDATE]: Rejecting serial [{}]. "
											   "Only one OLG device is allowed per subscriber. "
											   "subscriber [{}], other OLG count [{}].",
											   existingObject.serialNumber, targetSubscriberId,
											   otherOlgCount));
			BadRequest(RESTAPI::Errors::OnlyFirstSubscriberDeviceCanBeOLG);
			return false;
		}

		return true;
	}

	bool
	RESTAPI_sub_devices_handler::ApplyPutRequest(const SubscriberDeviceDB::RecordName &updateObject,
												 SubscriberDeviceDB::RecordName &existingObject,
												 const Poco::JSON::Object::Ptr &rawObject) {
		if (!ProvObjects::UpdateObjectInfo(rawObject, UserInfo_.userinfo, existingObject.info)) {
			BadRequest(RESTAPI::Errors::NameMustBeSet);
			return false;
		}
		AssignIfPresent(rawObject, "deviceType", existingObject.deviceType);
		AssignIfPresent(rawObject, "subscriberId", existingObject.subscriberId);
		AssignIfPresent(rawObject, "managementPolicy", existingObject.managementPolicy);
		AssignIfPresent(rawObject, "serviceClass", existingObject.serviceClass);
		AssignIfPresent(rawObject, "qrCode", existingObject.qrCode);
		AssignIfPresent(rawObject, "geoCode", existingObject.geoCode);
		if (rawObject->has("deviceRules")) {
			existingObject.deviceRules = updateObject.deviceRules;
		}
		AssignIfPresent(rawObject, "state", existingObject.state);
		AssignIfPresent(rawObject, "locale", existingObject.locale);
		AssignIfPresent(rawObject, "billingCode", existingObject.billingCode);
		AssignIfPresent(rawObject, "realMacAddress", existingObject.realMacAddress);
		AssignIfPresent(rawObject, "contact", updateObject.contact, existingObject.contact);
		AssignIfPresent(rawObject, "location", updateObject.location, existingObject.location);
		if (rawObject->has("deviceGroup")) {
			existingObject.deviceGroup = updateObject.deviceGroup;
		}
		if (rawObject->has("deviceConfiguration") || rawObject->has("configuration")) {
			existingObject.deviceConfiguration = updateObject.deviceConfiguration;
		}
		return true;
	}

	bool RESTAPI_sub_devices_handler::PrepareInventoryPlacement(
		const std::string &serial, const std::string &subscriberId,
		ProvObjects::InventoryTag &inventory, std::string &venueId) {
		auto *storage = StorageService();
		auto &db = storage->InventoryDB();
		db.GetRecord("serialNumber", serial, inventory);
		if (IsSubscriber() && (inventory.info.id.empty() ||
			(!inventory.subscriber.empty() && inventory.subscriber != subscriberId))) {
			NotFound();
			return false;
		}

		ProvObjects::Venue venue;
		if (subscriberId.empty() || !storage->VenueDB().GetRecord("subscriber", subscriberId, venue)) {
			return true;
		}
		venueId = venue.info.id;
		if (IsInternalServiceOnly() || UserInfo_.userinfo.userRole == SecurityObjects::ROOT ||
			(inventory.venue == venueId && inventory.entity.empty())) {
			return true;
		}

		ProvObjects::InventoryTag destination;
		destination.venue = venueId;
		const auto targetEntity = db.ResolveLifecycleEntity(destination);
		// Inventory with both fields set must pass the direct-entity check too.
		const auto sourceEntity = inventory.entity.empty() ? db.ResolveLifecycleEntity(inventory)
														   : std::optional<std::string>{inventory.entity};
		if (IsSubscriber()) {
			if (!targetEntity || !sourceEntity ||
				(!sourceEntity->empty() && *sourceEntity != *targetEntity)) {
				NotFound();
				return false;
			}
			return true;
		}

		const auto &method = Poco::Net::HTTPRequest::HTTP_PUT;
		const bool sourceAllowed = sourceEntity &&
			((inventory.venue.empty() && inventory.entity.empty()) ||
			 (inventory.entity.empty() && IsScopeAuthorized(*sourceEntity, inventory.venue, "inventory", method)) ||
			 (!inventory.entity.empty() && IsScopeAuthorized(*sourceEntity, "", "inventory", method)));
		bool sourceVenueAllowed = true;
		if (!inventory.venue.empty() && !inventory.entity.empty()) {
			const auto venueEntity = db.ResolveLifecycleEntity(inventory);
			sourceVenueAllowed = venueEntity && IsScopeAuthorized(*venueEntity, inventory.venue, "inventory", method);
		}
		if (!sourceAllowed || !sourceVenueAllowed || !targetEntity ||
			!IsScopeAuthorized(*targetEntity, venueId, "inventory", method)) {
			UnAuthorized(RESTAPI::Errors::ACCESS_DENIED, "Inventory placement transfer is outside the caller's scope.");
			return false;
		}
		return true;
	}

	bool RESTAPI_sub_devices_handler::LockInventory(DbTransaction &tx, const std::string &serial,
													  ProvObjects::InventoryTag &inventory) {
		auto &db = StorageService()->InventoryDB();
		ProvObjects::InventoryTag found;
		if (db.GetRecord(tx, "serialNumber", serial, found)) {
			db.GetRecordForMutation(tx, found.info.id, inventory);
		}
		return !tx.HasFailed();
	}

	bool RESTAPI_sub_devices_handler::InventoryPlacementMatches(
		const ProvObjects::InventoryTag &expected, const ProvObjects::InventoryTag &locked) const {
		return IsInternalServiceOnly() || UserInfo_.userinfo.userRole == SecurityObjects::ROOT ||
			(expected.info.id == locked.info.id && expected.venue == locked.venue &&
			 expected.entity == locked.entity && expected.subscriber == locked.subscriber);
	}

	bool RESTAPI_sub_devices_handler::SaveInventory(
		DbTransaction &tx, const SubscriberDeviceDB::RecordName &device,
		const ProvObjects::InventoryTag &before, const std::string &venueId, bool setConfiguration) {
		auto *storage = StorageService();
		auto &db = storage->InventoryDB();
		auto &venues = storage->VenueDB();

		// Scope was checked before opening the transaction. Confirm the same subscriber venue
		// still applies before writing the placement.
		ProvObjects::Venue venue;
		if (!device.subscriberId.empty()) {
			venues.GetRecord(tx, "subscriber", device.subscriberId, venue);
		}
		if (tx.HasFailed() || venue.info.id != venueId) {
			return false;
		}

		auto inventory = before;
		const bool creating = before.info.id.empty();
		if (creating) {
			ProvObjects::CreateObjectInfo(UserInfo_.userinfo, inventory.info);
			inventory.info.name = device.serialNumber;
			inventory.serialNumber = device.serialNumber;
			inventory.devClass = "any";
			inventory.platform = "AP";
		} else {
			inventory.info.modified = Utils::Now();
		}
		inventory.subscriber = device.subscriberId;
		inventory.deviceType = device.deviceType;
		inventory.managementPolicy = device.managementPolicy;
		if (setConfiguration || !device.deviceConfiguration.empty()) {
			inventory.deviceConfiguration = device.deviceConfiguration;
		}
		inventory.deviceRules = device.deviceRules;
		inventory.state = device.state;
		inventory.locale = device.locale;
		inventory.realMacAddress = device.realMacAddress;
		if (!venueId.empty()) {
			inventory.venue = venueId;
			inventory.entity.clear();
		}

		bool unchanged = false;
		if (!creating && db.IsMySQL()) {
			InventoryDBRecordType oldValues, newValues;
			db.Convert(before, oldValues);
			db.Convert(inventory, newValues);
			unchanged = oldValues == newValues;
		}

		auto saved = before;
		if (!unchanged) {
			const bool written = creating ? db.CreateRecord(tx, inventory)
										  : db.UpdateRecord(tx, "id", inventory.info.id, inventory);
			if (!written || !db.GetRecord(tx, "id", inventory.info.id, saved)) {
				return false;
			}
		}

		if (!MoveUsage(tx, storage->PolicyDB(), db, before.managementPolicy, saved.managementPolicy, saved.info.id) ||
			!MoveUsage(tx, storage->ConfigurationDB(), db, before.deviceConfiguration,
					   saved.deviceConfiguration, saved.info.id) ||
			!db.MovePlacement(tx, before, saved)) {
			return false;
		}

		const bool venueChanged = before.venue != saved.venue;
		if (!creating && !venueChanged &&
			!venues.ManipulateVectorMember(tx, &ProvObjects::Venue::devices, saved.venue, saved.info.id, true) &&
			tx.HasFailed()) {
			// A same-venue write repairs a missing membership when the venue still exists.
			return false;
		}

		std::optional<std::string> entityId;
		if (creating || venueChanged) {
			entityId = db.ResolveLifecycleEntity(saved, &tx);
			if (!entityId) {
				return false;
			}
		}
		tx.AfterCommit([saved, creating, entityId, previousVenue = before.venue]() {
			SerialNumberCache()->AddSerialNumber(saved.serialNumber, saved.deviceType);
			if (entityId) {
				const auto event = creating ? DeviceLifecycleEvent::device_added
											: DeviceLifecycleEvent::device_venue_updated;
				PublishDeviceLifecycleEvent(event, saved, *entityId, previousVenue);
			}
		});
		return true;
	}

	void RESTAPI_sub_devices_handler::ReturnSubscriberDeviceObject(
		const ProvObjects::SubscriberDevice &device) {
		Poco::JSON::Object answer;
		device.to_json(answer);
		ReturnObject(answer);
	}

	bool RESTAPI_sub_devices_handler::StartMonitoring(
		const ProvObjects::SubscriberDevice &newObject, std::string &createdVenueId,
		std::string &createdBoardId) {
		createdVenueId.clear();
		createdBoardId.clear();
		std::string newObjectDeviceGroup = newObject.deviceGroup;
		Poco::toLowerInPlace(newObjectDeviceGroup);
		if (newObjectDeviceGroup != "olg" || newObject.subscriberId.empty()) {
			return true;
		}

		std::string venueId;
		std::string venueName;
		ProvObjects::Venue venueRecord;
		if (!newObject.subscriberId.empty() &&
			StorageService()->VenueDB().GetRecord("subscriber", newObject.subscriberId,
												  venueRecord)) {
			venueId = venueRecord.info.id;
			venueName = venueRecord.info.name;
		}
		if (venueId.empty()) {
			return true;
		}

		auto &venueDB = StorageService()->VenueDB();
		if (!venueRecord.boards.empty()) {
			return true;
		}

		Poco::JSON::Object boardBody;
		boardBody.set("name", venueRecord.info.name.empty() ? venueName : venueRecord.info.name);

		Poco::JSON::Array venueList;
		Poco::JSON::Object venueEntry;
		venueEntry.set("id", venueRecord.info.id);
		venueEntry.set("name", venueRecord.info.name.empty() ? venueName : venueRecord.info.name);
		venueEntry.set("retention", static_cast<uint64_t>(604800));
		venueEntry.set("interval", static_cast<uint64_t>(60));
		venueEntry.set("monitorSubVenues", true);
		venueList.add(venueEntry);
		boardBody.set("venueList", venueList);

		Poco::JSON::Object::Ptr boardResponse;
		Poco::Net::HTTPServerResponse::HTTPStatus boardStatus =
			Poco::Net::HTTPServerResponse::HTTP_INTERNAL_SERVER_ERROR;
		if (!SDK::Analytics::StartMonitoring(boardBody, boardResponse, boardStatus)) {
			poco_error(Logger(),
					   fmt::format("[SUBSCRIBER_PROVISIONING]: Failed to start monitoring "
								   "for venue [{}], status [{}].",
								   venueId, static_cast<int>(boardStatus)));
			return false;
		}

		if (!boardResponse || !boardResponse->has("id")) {
			poco_error(Logger(), fmt::format("[SUBSCRIBER_PROVISIONING]: Monitoring started for "
											 "venue [{}] but no board id returned.",
											 venueId));
			return false;
		}

		auto boardId = boardResponse->get("id").toString();
		if (boardId.empty()) {
			poco_error(Logger(), fmt::format("[SUBSCRIBER_PROVISIONING]: Monitoring started for "
											 "venue [{}] but board id is empty.",
											 venueId));
			return false;
		}

		Poco::Net::HTTPServerResponse::HTTPStatus stopStatus =
			Poco::Net::HTTPServerResponse::HTTP_INTERNAL_SERVER_ERROR;
		try {
			auto tx = StorageService()->BeginTransaction();
			ProvObjects::Venue lockedVenue;
			if (!venueDB.GetRecordForMutation(tx, venueId, lockedVenue)) {
				poco_error(Logger(),
						   fmt::format("[SUBSCRIBER_PROVISIONING]: Venue [{}] not found after "
									   "monitoring start.",
									   venueId));
				SDK::Analytics::StopMonitoring(boardId, stopStatus);
				return false;
			}
			if (std::find(lockedVenue.boards.begin(), lockedVenue.boards.end(), boardId) ==
				lockedVenue.boards.end()) {
				lockedVenue.boards.push_back(boardId);
				lockedVenue.info.modified = Utils::Now();
				if (!venueDB.UpdateRecord(tx, "id", lockedVenue.info.id, lockedVenue)) {
					poco_error(Logger(), fmt::format("[SUBSCRIBER_PROVISIONING]: Failed to persist "
													 "board [{}] for venue [{}].",
													 boardId, venueId));
					SDK::Analytics::StopMonitoring(boardId, stopStatus);
					return false;
				}
			}
			if (!tx.Commit()) {
				poco_error(Logger(), fmt::format("[SUBSCRIBER_PROVISIONING]: Failed to commit "
												 "board [{}] for venue [{}].",
												 boardId, venueId));
				SDK::Analytics::StopMonitoring(boardId, stopStatus);
				return false;
			}
		} catch (const Poco::Exception &e) {
			Logger().log(e);
			SDK::Analytics::StopMonitoring(boardId, stopStatus);
			return false;
		}

		createdVenueId = venueId;
		createdBoardId = boardId;
		return true;
	}

	bool RESTAPI_sub_devices_handler::CompensateMonitoring(const std::string &venueId,
														   const std::string &boardId) {
		if (boardId.empty()) {
			return true;
		}
		Poco::Net::HTTPServerResponse::HTTPStatus boardStatus =
			Poco::Net::HTTPServerResponse::HTTP_INTERNAL_SERVER_ERROR;
		if (!SDK::Analytics::StopMonitoring(boardId, boardStatus)) {
			poco_error(Logger(),
					   fmt::format("[SUBSCRIBER_PROVISIONING]: Failed to stop monitoring "
								   "for board [{}], venue [{}], status [{}].",
								   boardId, venueId, static_cast<int>(boardStatus)));
			return false;
		}
		if (venueId.empty()) {
			return true;
		}
		try {
			auto tx = StorageService()->BeginTransaction();
			if (!StorageService()->VenueDB().ManipulateVectorMember(
					tx, &ProvObjects::Venue::boards, venueId, boardId, false) ||
				!tx.Commit()) {
				poco_error(Logger(),
						   fmt::format("[SUBSCRIBER_PROVISIONING]: Failed to remove board [{}] "
									   "from venue [{}] during compensation.",
									   boardId, venueId));
				return false;
			}
			return true;
		} catch (const Poco::Exception &e) {
			Logger().log(e);
			return false;
		}
	}

	bool RESTAPI_sub_devices_handler::StopMonitoring(
		const ProvObjects::SubscriberDevice &existingObject) {
		std::string existingObjectDeviceGroup = existingObject.deviceGroup;
		Poco::toLowerInPlace(existingObjectDeviceGroup);
		if (existingObjectDeviceGroup != "olg" || existingObject.subscriberId.empty()) {
			return true;
		}

		ProvObjects::Venue venueRecord;
		if (!StorageService()->VenueDB().GetRecord("subscriber", existingObject.subscriberId,
												   venueRecord)) {
			return true;
		}
		if (venueRecord.info.id.empty() || venueRecord.boards.empty()) {
			return true;
		}

		for (const auto &boardId : venueRecord.boards) {
			if (boardId.empty()) {
				continue;
			}

			Poco::Net::HTTPServerResponse::HTTPStatus boardStatus =
				Poco::Net::HTTPServerResponse::HTTP_INTERNAL_SERVER_ERROR;
			if (!SDK::Analytics::StopMonitoring(boardId, boardStatus)) {
				poco_error(Logger(),
						   fmt::format("[SUBSCRIBER_PROVISIONING]: Failed to stop "
									   "monitoring for board [{}], venue [{}], status [{}].",
									   boardId, venueRecord.info.id,
									   static_cast<int>(boardStatus)));
				return false;
			}
		}

		venueRecord.boards.clear();
		venueRecord.info.modified = Utils::Now();
		if (!StorageService()->VenueDB().UpdateRecord("id", venueRecord.info.id, venueRecord)) {
			poco_error(Logger(), fmt::format("[SUBSCRIBER_PROVISIONING]: Failed to clear boards "
											 "for venue [{}] after stop monitoring.",
											 venueRecord.info.id));
			return false;
		}
		return true;
	}

	void RESTAPI_sub_devices_handler::DoGet() {
		ProvObjects::SubscriberDevice existingObject;
		// Reuse device pre-loaded and ownership-verified in AuthorizeSubscriberRequest (sec 4.2.5)
		if (MemoizedDeviceLoaded_) {
			existingObject = MemoizedSubscriberDevice_;
		} else if (!LoadDeviceFromBinding(existingObject, true)) {
			return;
		}
		return ReturnSubscriberDeviceObject(existingObject);
	}

	void RESTAPI_sub_devices_handler::DoDelete() {
		auto deviceIdOrSerial = GetBinding("uuid", "");
		poco_debug(Logger(), fmt::format("[SUBSCRIBER_DEVICE_DELETE]: Received delete request for "
								 "[{}].",
								 deviceIdOrSerial));

		ProvObjects::SubscriberDevice existingObject;
		// Reuse device pre-loaded and ownership-verified in AuthorizeSubscriberRequest (sec 4.2.5)
		if (MemoizedDeviceLoaded_) {
			existingObject = MemoizedSubscriberDevice_;
			// Still run OLG prerequisite check
			std::string grp = existingObject.deviceGroup;
			Poco::toLowerInPlace(grp);
			if (grp == "olg") {
				bool querySucceeded = false;
				const auto subscriberDeviceCount =
					DB_.Count(DB_.OP("subscriberId", ORM::EQ, existingObject.subscriberId), &querySucceeded);
				if (!querySucceeded)
					return InternalError(RESTAPI::Errors::InternalError);
				if (subscriberDeviceCount > 1) {
					poco_warning(Logger(),
								 fmt::format("[SUBSCRIBER_DEVICE_DELETE]: Rejecting delete for OLG "
											 "device [{}] of subscriber [{}]. Device count is [{}]; "
											 "AP devices must be deleted first.",
											 existingObject.serialNumber, existingObject.subscriberId,
											 subscriberDeviceCount));
					return BadRequest(RESTAPI::Errors::MustDeleteAPDevicesBeforeOLG);
				}
			}
		} else if (!ValidateDeleteRequest(deviceIdOrSerial, existingObject)) {
			return;
		}
		try {
			auto tx = StorageService()->BeginTransaction();
			ProvObjects::SubscriberDevice lockedDevice;
			if (!DB_.GetRecordForMutation(tx, existingObject.info.id, lockedDevice)) {
				if (tx.HasFailed()) {
					return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
				}
				return NotFound();
			}
			if (lockedDevice.serialNumber != existingObject.serialNumber ||
				lockedDevice.subscriberId != existingObject.subscriberId ||
				lockedDevice.operatorId != existingObject.operatorId ||
				lockedDevice.deviceGroup != existingObject.deviceGroup) {
				return BadRequest(RESTAPI::Errors::StillInUse, "Subscriber device changed. Retry the request.");
			}

			auto &inventoryDB = StorageService()->InventoryDB();
			ProvObjects::InventoryTag inventory;
			if (!LockInventory(tx, existingObject.serialNumber, inventory)) {
				return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
			}
			const bool hasInventory = !inventory.info.id.empty();

			std::optional<std::string> entityId;
			if (hasInventory) {
				entityId = inventoryDB.ResolveLifecycleEntity(inventory, &tx);
				if (!entityId) {
					if (tx.HasFailed()) {
						return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
					}
					return BadRequest(RESTAPI::Errors::CouldNotBeDeleted,
									  "Repair the inventory venue ownership before deleting this device.");
				}
			}

			if (!DB_.DeleteRecord(tx, "id", lockedDevice.info.id) ||
				(hasInventory && (!inventoryDB.DeleteRecord(tx, "id", inventory.info.id) ||
								  !inventoryDB.CleanupAssociations(tx, inventory))) ||
				!inventoryDB.CleanupConfiguration(tx, lockedDevice.deviceConfiguration, inventory.info.id) ||
				(hasInventory && inventory.deviceConfiguration != lockedDevice.deviceConfiguration &&
				 !inventoryDB.CleanupConfiguration(tx, inventory.deviceConfiguration, inventory.info.id))) {
				return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
			}
			if (hasInventory) {
				tx.AfterCommit([inventory, entityId = *entityId]() {
					SerialNumberCache()->DeleteSerialNumber(inventory.serialNumber);
					PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_deleted, inventory, entityId);
				});
			}
			if (!tx.Commit()) {
				return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
			}
			existingObject = std::move(lockedDevice);
		} catch (const Poco::Exception &e) {
			Logger().log(e);
			return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
		}

		if (!StopMonitoring(existingObject)) {
			poco_warning(Logger(), fmt::format("[SUBSCRIBER_DEVICE_DELETE]: Failed to stop monitoring for [{}].",
											   existingObject.serialNumber));
		}

		if (!SDK::GW::Device::Delete(this, existingObject.serialNumber)) {
			poco_warning(Logger(), fmt::format("[SUBSCRIBER_DEVICE_DELETE]: Failed to delete serial "
											 "[{}] from owgw.",
											 existingObject.serialNumber));
		}
		return OK();
	}

	bool RESTAPI_sub_devices_handler::CompensatePostDatabase(
		const SubscriberDeviceDB::RecordName &createdDevice,
		const ProvObjects::InventoryTag &preExistingInventory, bool hadPreExistingInventory,
		const std::string &createdConfigId) {
		try {
			auto *storage = StorageService();
			auto tx = storage->BeginTransaction();

			ProvObjects::SubscriberDevice currentDevice;
			if (DB_.GetRecordForMutation(tx, createdDevice.info.id, currentDevice)) {
				if (!DB_.DeleteRecord(tx, "id", currentDevice.info.id)) {
					return false;
				}
			} else if (tx.HasFailed()) {
				return false;
			}

			auto &inventoryDB = storage->InventoryDB();
			if (hadPreExistingInventory) {
				ProvObjects::InventoryTag currentInventory;
				if (inventoryDB.GetRecordForMutation(tx, preExistingInventory.info.id,
													 currentInventory)) {
					if (!MoveUsage(tx, storage->PolicyDB(), inventoryDB,
								   currentInventory.managementPolicy,
								   preExistingInventory.managementPolicy,
								   currentInventory.info.id) ||
						!MoveUsage(tx, storage->ConfigurationDB(), inventoryDB,
								   currentInventory.deviceConfiguration,
								   preExistingInventory.deviceConfiguration,
								   currentInventory.info.id) ||
						!inventoryDB.MovePlacement(tx, currentInventory, preExistingInventory) ||
						!inventoryDB.UpdateRecord(tx, "id", preExistingInventory.info.id,
												  preExistingInventory)) {
						return false;
					}
					std::optional<std::string> restoredEntityId;
					if (currentInventory.venue != preExistingInventory.venue) {
						restoredEntityId =
							inventoryDB.ResolveLifecycleEntity(preExistingInventory, &tx);
					}
					tx.AfterCommit([preExistingInventory, restoredEntityId,
									previousVenue = currentInventory.venue]() {
						SerialNumberCache()->AddSerialNumber(preExistingInventory.serialNumber,
															 preExistingInventory.deviceType);
						if (restoredEntityId) {
							PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_venue_updated,
														preExistingInventory, *restoredEntityId,
														previousVenue);
						}
					});
				} else if (tx.HasFailed()) {
					return false;
				}
			} else {
				ProvObjects::InventoryTag currentInventory;
				if (inventoryDB.GetRecord(tx, "serialNumber", createdDevice.serialNumber,
										  currentInventory)) {
					ProvObjects::InventoryTag lockedInventory;
					if (inventoryDB.GetRecordForMutation(tx, currentInventory.info.id,
														 lockedInventory)) {
						std::optional<std::string> entityId =
							inventoryDB.ResolveLifecycleEntity(lockedInventory, &tx);
						if (!inventoryDB.DeleteRecord(tx, "id", lockedInventory.info.id) ||
							!inventoryDB.CleanupAssociations(tx, lockedInventory)) {
							return false;
						}
						if (!lockedInventory.deviceConfiguration.empty() &&
							lockedInventory.deviceConfiguration != createdConfigId &&
							!inventoryDB.CleanupConfiguration(tx,
															  lockedInventory.deviceConfiguration,
															  lockedInventory.info.id)) {
							return false;
						}
						tx.AfterCommit([lockedInventory, entityId]() {
							SerialNumberCache()->DeleteSerialNumber(lockedInventory.serialNumber);
							if (entityId) {
								PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_deleted,
															lockedInventory, *entityId);
							}
						});
					} else if (tx.HasFailed()) {
						return false;
					}
				} else if (tx.HasFailed()) {
					return false;
				}
			}

			if (!createdConfigId.empty()) {
				auto &configDB = storage->ConfigurationDB();
				ProvObjects::DeviceConfiguration cfg;
				if (configDB.GetRecordForMutation(tx, createdConfigId, cfg)) {
					if (!configDB.DeleteRecord(tx, "id", createdConfigId)) {
						return false;
					}
				} else if (tx.HasFailed()) {
					return false;
				}
			}

			return tx.Commit();
		} catch (const Poco::Exception &e) {
			Logger().log(e);
			return false;
		}
	}

	bool RESTAPI_sub_devices_handler::CommitPostDatabase(
		SubscriberDeviceDB::RecordName &newObject, const ProvObjects::InventoryTag &expectedInventory,
		const std::string &venueId, ProvObjects::InventoryTag &preExistingInventory,
		bool &hadPreExistingInventory, std::string &createdConfigId, bool &httpResponseSent) {
		httpResponseSent = false;
		try {
			// A new claim has no subscriber-device row to lock. The existing
			// inventory row, when present, serializes claims of the same serial.
			auto tx = StorageService()->BeginTransaction();
			ProvObjects::InventoryTag inventory;
			if (!LockInventory(tx, newObject.serialNumber, inventory)) {
				InternalError(RESTAPI::Errors::RecordNotCreated);
				httpResponseSent = true;
				return false;
			}
			if (!InventoryPlacementMatches(expectedInventory, inventory)) {
				if (IsSubscriber()) {
					NotFound();
				} else {
					BadRequest(RESTAPI::Errors::StillInUse,
							   "Inventory placement changed. Retry the request.");
				}
				httpResponseSent = true;
				return false;
			}

			ProvObjects::SubscriberDevice claimed;
			if (DB_.GetRecord(tx, "serialNumber", newObject.serialNumber, claimed)) {
				BadRequest(RESTAPI::Errors::SerialNumberExists);
				httpResponseSent = true;
				return false;
			}
			if (tx.HasFailed()) {
				InternalError(RESTAPI::Errors::RecordNotCreated);
				httpResponseSent = true;
				return false;
			}

			preExistingInventory = inventory;
			hadPreExistingInventory = !preExistingInventory.info.id.empty();

			if (IsSubscriber()) {
				newObject.deviceType = inventory.deviceType;
				newObject.managementPolicy = inventory.managementPolicy;
				newObject.deviceRules = inventory.deviceRules;
				newObject.state = inventory.state;
				newObject.locale = inventory.locale;
				newObject.realMacAddress = inventory.realMacAddress;
			}
			const bool hadInlineConfig = !newObject.configuration.empty();
			if (!CreateConfigurationRecord(tx, newObject)) {
				httpResponseSent = true;
				return false;
			}
			if (hadInlineConfig) {
				createdConfigId = newObject.deviceConfiguration;
			}
			if (!DB_.CreateRecord(tx, newObject) ||
				!SaveInventory(tx, newObject, inventory, venueId, false) || !tx.Commit()) {
				InternalError(RESTAPI::Errors::RecordNotCreated);
				httpResponseSent = true;
				return false;
			}
			return true;
		} catch (const Poco::Exception &e) {
			Logger().log(e);
			InternalError(RESTAPI::Errors::RecordNotCreated);
			httpResponseSent = true;
			return false;
		}
	}

	void RESTAPI_sub_devices_handler::DoPost() {
		SubscriberDeviceDB::RecordName newObject = {};
		if (!ParsePostRequest(newObject)) {
			return;
		}

		if (!ValidateDeviceGroup(newObject)) {
			return;
		}

		poco_information(Logger(),
						 fmt::format("[SUBSCRIBER_DEVICE_CREATE]: subscriber [{}], serial [{}], "
									 "deviceGroup [{}].",
									 newObject.subscriberId, newObject.serialNumber,
									 newObject.deviceGroup));

		ProvObjects::InventoryTag expectedInventory;
		std::string venueId;
		if (!PrepareInventoryPlacement(newObject.serialNumber, newObject.subscriberId, expectedInventory, venueId)) {
			return;
		}

		const auto shouldPushConfiguration =
			ParsedBody_->has("configuration") && !newObject.configuration.empty();
		if (shouldPushConfiguration) {
			if (!ValidatePostConfiguration(newObject)) {
				return;
			}
			bool connected = false;
			if (!SDK::GW::Device::IsDeviceConnected(this, newObject.serialNumber, connected)) {
				return InternalError(RESTAPI::Errors::InternalError);
			}
			if (!connected) {
				return BadRequest(RESTAPI::Errors::DeviceNotConnected);
			}
		}

		ProvObjects::CreateObjectInfo(ParsedBody_, UserInfo_.userinfo, newObject.info);
		ProvObjects::InventoryTag preExistingInventory;
		bool hadPreExistingInventory = false;
		std::string createdConfigId;
		bool dbResponseSent = false;

		if (!shouldPushConfiguration) {
			if (!CommitPostDatabase(newObject, expectedInventory, venueId, preExistingInventory,
									hadPreExistingInventory, createdConfigId, dbResponseSent)) {
				return;
			}
			std::string createdVenueId;
			std::string createdBoardId;
			if (!StartMonitoring(newObject, createdVenueId, createdBoardId)) {
				poco_warning(Logger(),
							 fmt::format("[SUBSCRIBER_DEVICE_CREATE]: Failed to start monitoring "
										 "for subscriber [{}], serial [{}].",
										 newObject.subscriberId, newObject.serialNumber));
			}
			if (!SDK::GW::Device::SetSubscriber(this, newObject.serialNumber,
												newObject.subscriberId)) {
				poco_warning(Logger(),
							 fmt::format("[SUBSCRIBER_DEVICE_CREATE]: Failed to set subscriber "
										 "[{}] on gateway for serial [{}].",
										 newObject.subscriberId, newObject.serialNumber));
			}
			return ReturnSubscriberDeviceObject(newObject);
		}

		std::string createdVenueId;
		std::string createdBoardId;
		SDK::GW::Device::ConfigureResult configResult;
		bool configComputeFailed = false;

		SyncSaga saga(Logger(), "SUBSCRIBER_DEVICE_CREATE");
		saga.AddStep(
			"local-db-claim",
			[&]() {
				return CommitPostDatabase(newObject, expectedInventory, venueId,
										  preExistingInventory, hadPreExistingInventory,
										  createdConfigId, dbResponseSent);
			},
			[&]() {
				return CompensatePostDatabase(newObject, preExistingInventory,
											  hadPreExistingInventory, createdConfigId);
			});
		saga.AddStep(
			"analytics-monitoring",
			[&]() { return StartMonitoring(newObject, createdVenueId, createdBoardId); },
			[&]() {
				return createdBoardId.empty() ||
					   CompensateMonitoring(createdVenueId, createdBoardId);
			});
		saga.AddStep(
			"gateway-subscriber",
			[&]() {
				return SDK::GW::Device::SetSubscriber(this, newObject.serialNumber,
													  newObject.subscriberId);
			},
			[&]() {
				return SDK::GW::Device::SetSubscriber(nullptr, newObject.serialNumber,
													  preExistingInventory.subscriber);
			});
		saga.AddStep("gateway-configure", [&]() {
			return PushConfigurationToDeviceForPost(newObject.serialNumber, configResult,
													configComputeFailed);
		});

		if (!saga.Execute()) {
			if (dbResponseSent) {
				return;
			}
			if (saga.FailedStep() == "gateway-configure") {
				return SendConfigureFailureError(configResult, configComputeFailed);
			}
			return InternalError(RESTAPI::Errors::InternalError);
		}

		return ReturnSubscriberDeviceObject(newObject);
	}

	void RESTAPI_sub_devices_handler::DoPut() {
		auto uuid = GetBinding("uuid");
		SubscriberDeviceDB::RecordName existingObject;
		SubscriberDeviceDB::RecordName updateObject;
		bool hasUpdatedConfiguration = false;
		if (!ParsePutRequest(uuid, existingObject, updateObject)) {
			return;
		}

		const auto &rawObject = ParsedBody_;
		const bool setConfiguration = rawObject->has("deviceConfiguration") || rawObject->has("configuration");
		const bool shouldSyncInventory = setConfiguration || rawObject->has("subscriberId") ||
			rawObject->has("deviceType") || rawObject->has("managementPolicy") ||
			rawObject->has("deviceRules") || rawObject->has("state") ||
			rawObject->has("locale") || rawObject->has("realMacAddress");
		auto subscriberId = existingObject.subscriberId;
		AssignIfPresent(rawObject, "subscriberId", subscriberId);
		ProvObjects::InventoryTag expectedInventory;
		std::string venueId;
		if (shouldSyncInventory &&
			!PrepareInventoryPlacement(existingObject.serialNumber, subscriberId, expectedInventory, venueId)) {
			return;
		}

		try {
			auto tx = StorageService()->BeginTransaction();
			ProvObjects::SubscriberDevice lockedDevice;
			if (!DB_.GetRecordForMutation(tx, uuid, lockedDevice)) {
				if (tx.HasFailed()) {
					return InternalError(RESTAPI::Errors::RecordNotUpdated);
				}
				return NotFound();
			}
			ProvObjects::InventoryTag inventory;
			if (!LockInventory(tx, existingObject.serialNumber, inventory)) {
				return InternalError(RESTAPI::Errors::RecordNotUpdated);
			}
			if (lockedDevice.serialNumber != existingObject.serialNumber ||
				lockedDevice.subscriberId != existingObject.subscriberId ||
				lockedDevice.operatorId != existingObject.operatorId ||
				lockedDevice.deviceGroup != existingObject.deviceGroup ||
				(shouldSyncInventory && !InventoryPlacementMatches(expectedInventory, inventory))) {
				return BadRequest(RESTAPI::Errors::StillInUse, "Subscriber device placement changed. Retry the request.");
			}

			const auto previousConfiguration = lockedDevice.deviceConfiguration;
			existingObject = std::move(lockedDevice);
			if (!UpdateConfiguration(tx, existingObject, updateObject, rawObject, hasUpdatedConfiguration)) {
				return;
			}
			auto &inventoryDB = StorageService()->InventoryDB();
			if (shouldSyncInventory && !SaveInventory(tx, existingObject, inventory, venueId, setConfiguration)) {
				return InternalError(RESTAPI::Errors::RecordNotUpdated);
			}
			if (rawObject->has("configuration") && existingObject.deviceConfiguration.empty() &&
				!inventoryDB.CleanupConfiguration(tx, previousConfiguration, "")) {
				return InternalError(RESTAPI::Errors::RecordNotUpdated);
			}
			if (!tx.Commit()) {
				return InternalError(RESTAPI::Errors::RecordNotUpdated);
			}
		} catch (const Poco::Exception &e) {
			Logger().log(e);
			return InternalError(RESTAPI::Errors::RecordNotUpdated);
		}

		if (hasUpdatedConfiguration) {
			(void)PushConfigurationToDevice(existingObject.serialNumber);
		}

		return ReturnSubscriberDeviceObject(existingObject);
	}

} // namespace OpenWifi
