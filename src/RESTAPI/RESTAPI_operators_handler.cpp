/*
 * SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
 * Copyright (c) 2025 Infernet Systems Pvt Ltd
 * Portions copyright (c) Telecom Infra Project (TIP), BSD-3-Clause
 */
//
// Created by stephane bourque on 2022-04-06.
//

#include "RESTAPI_operators_handler.h"
#include "RESTAPI_db_helpers.h"
#include "framework/orm.h"
#include "framework/utils.h"

namespace OpenWifi {

	void RESTAPI_operators_handler::DoGet() {
		auto uuid = GetBinding("uuid", "");
		if (uuid.empty()) {
			return BadRequest(RESTAPI::Errors::MissingUUID);
		}

		OperatorDB::RecordName Existing;
		if (!DB_.GetRecord("id", uuid, Existing)) {
			return NotFound();
		}

		bool AllOperatorsAllowed = HasRootPrivileges();
		std::set<std::string> AllowedOperatorIds;

		if (!AllOperatorsAllowed) {
			auto RoleAllowsOperatorRead = [&](const ProvObjects::ManagementRole &role) {
				if (role.managementPolicy.empty()) return false;
				ProvObjects::ManagementPolicy Policy;
				if (!AuthCache::GetInstance()->GetPolicy(role.managementPolicy, Policy)) {
						return false;
				}
				return PolicyAllows(Policy, "operator", Poco::Net::HTTPRequest::HTTP_GET);
			};

			std::vector<ProvObjects::ManagementRole> Roles;
			if (FindAllUserRoles(UserInfo_.userinfo.id, Roles)) {
				auto &EntityDB = StorageService()->EntityDB();
				for (const auto &role : Roles) {
					if (role.entity.empty()) continue;
					if (!role.venue.empty()) {
						continue;
					}
					if (!RoleAllowsOperatorRead(role)) {
						continue;
					}
					ProvObjects::Entity ent;
					if (EntityDB.GetRecord("id", role.entity, ent) && !ent.operatorId.empty()) {
						AllowedOperatorIds.insert(ent.operatorId);
					}
				}
			}
		}

		if (!AllOperatorsAllowed && AllowedOperatorIds.count(uuid) == 0) {
			return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED);
		}

		Poco::JSON::Object Answer;
		Existing.to_json(Answer);
		return ReturnObject(Answer);
	}

	void RESTAPI_operators_handler::DoDelete() {
		auto uuid = GetBinding("uuid", "");
		if (uuid.empty()) {
			return BadRequest(RESTAPI::Errors::MissingUUID);
		}

		OperatorDB::RecordName Existing;
		if (!DB_.GetRecord("id", uuid, Existing)) {
			return NotFound();
		}

		if (Existing.defaultOperator) {
			return BadRequest(RESTAPI::Errors::CannotDeleteDefaultOperator);
		}

		//  Let's see if there are any subscribers in this operator
		auto Count =
			StorageService()->SignupDB().Count(fmt::format(" operatorId='{}'", uuid));
		if (Count > 0) {
			return BadRequest(RESTAPI::Errors::StillInUse);
		}

		ProvObjects::Entity LinkedEntity;
		bool HaveLinkedEntity = false;

		if (!Existing.entityId.empty()) {
			HaveLinkedEntity =
				StorageService()->EntityDB().GetRecord("id", Existing.entityId, LinkedEntity);
		}

		if (!HaveLinkedEntity) {
			const auto where = fmt::format(" operatorId='{}' ", ORM::Escape(Existing.info.id));
			HaveLinkedEntity = StorageService()->EntityDB().GetRecord(LinkedEntity, where);
		}

		if (HaveLinkedEntity) {
			if (LinkedEntity.info.id == EntityDB::RootUUID()) {
				return BadRequest(RESTAPI::Errors::StillInUse);
			}

			if (!LinkedEntity.operatorId.empty() && LinkedEntity.operatorId != Existing.info.id) {
				return BadRequest(RESTAPI::Errors::StillInUse);
			}

			if (!LinkedEntity.children.empty() || !LinkedEntity.devices.empty() ||
				!LinkedEntity.venues.empty() || !LinkedEntity.locations.empty() ||
				!LinkedEntity.contacts.empty() || !LinkedEntity.configurations.empty()) {
				return BadRequest(RESTAPI::Errors::StillInUse);
			}
		}

		std::vector<std::string> AffectedUsers;
		try {
			auto tx = StorageService()->BeginTransaction();

			if (HaveLinkedEntity) {
				// 1. Delete all management roles assigned to this companion entity in one atomic statement (no record cap)
				std::string WhereRoles = "entity='" + ORM::Escape(LinkedEntity.info.id) + "'";
				constexpr uint64_t PageSize = 500;
				uint64_t Offset = 0;
				while (true) {
					ManagementRoleDB::RecordVec LinkedRoles;
					if (!StorageService()->RolesDB().GetRecords(tx, Offset, PageSize, LinkedRoles, WhereRoles, " ORDER BY id ASC ") ||
						LinkedRoles.empty()) {
						break;
					}
					for (const auto &r : LinkedRoles) {
						AffectedUsers.insert(AffectedUsers.end(), r.users.begin(), r.users.end());
					}
					if (LinkedRoles.size() < PageSize) {
						break;
					}
					Offset += PageSize;
				}
				if (!StorageService()->RolesDB().DeleteRecordsUnsafe(tx, WhereRoles, [AffectedUsers]() {
						AuthCache::GetInstance()->InvalidateUsers(AffectedUsers);
					})) {
					return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
				}

				// 2. Clean up policy in-use tracking for the companion entity
				MoveUsage(StorageService()->PolicyDB(), StorageService()->EntityDB(),
						  LinkedEntity.managementPolicy, "", LinkedEntity.info.id);

				// 3. Delete companion entity
				if (!StorageService()->EntityDB().DeleteRecord(tx, "id", LinkedEntity.info.id)) {
					return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
				}

				if (!LinkedEntity.parent.empty()) {
					StorageService()->EntityDB().DeleteChild("id", LinkedEntity.parent, LinkedEntity.info.id);
				}
			}

			// 4. Delete the operator
			if (!DB_.DeleteRecord(tx, "id", uuid)) {
				return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
			}

			// 5. Delete service classes
			std::string scWhere = fmt::format("operatorId='{}'", ORM::Escape(uuid));
			if (!StorageService()->ServiceClassDB().DeleteRecordsUnsafe(tx, scWhere, []() {})) {
				return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
			}

			if (!tx.Commit()) {
				return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
			}
		} catch (const Poco::Exception &E) {
			Logger_.log(E);
			return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
		}
		return OK();
	}

	void RESTAPI_operators_handler::DoPost() {

		const auto &RawObject = ParsedBody_;
		ProvObjects::Operator NewObject;
		if (!NewObject.from_json(RawObject)) {
			return BadRequest(RESTAPI::Errors::InvalidJSONDocument);
		}

		if (NewObject.defaultOperator) {
			return BadRequest(RESTAPI::Errors::CannotCreateDefaultOperator);
		}

		if ((RawObject->has("deviceRules") && !ValidDeviceRules(NewObject.deviceRules, *this))) {
			return;
		}

		if (RawObject->has("managementPolicy") &&
			!StorageService()->PolicyDB().Exists("id", NewObject.managementPolicy)) {
			return BadRequest(RESTAPI::Errors::UnknownManagementPolicyUUID);
		}

		if (!ValidSourceIP(NewObject.sourceIP)) {
			return BadRequest(RESTAPI::Errors::InvalidIPAddresses);
		}

		Poco::toLowerInPlace(NewObject.registrationId);
		if (NewObject.registrationId.empty() ||
			DB_.Exists("registrationId", NewObject.registrationId)) {
			return BadRequest(RESTAPI::Errors::InvalidRegistrationOperatorName);
		}

		if (RawObject->has("entityId")) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
		}

		if (!HasRootPrivileges()) {
			if (!IsScopeAuthorized(EntityDB::RootUUID(), "", "operator", Poco::Net::HTTPRequest::HTTP_POST) ||
				!IsScopeAuthorized(EntityDB::RootUUID(), "", "entity", Poco::Net::HTTPRequest::HTTP_POST)) {
				return UnAuthorized(RESTAPI::Errors::ACCESS_DENIED);
			}
		}

		if (!ProvObjects::CreateObjectInfo(RawObject, UserInfo_.userinfo, NewObject.info)) {
			return BadRequest(RESTAPI::Errors::NameMustBeSet);
		}

		ProvObjects::Entity NewEntity;
		ProvObjects::CreateObjectInfo(UserInfo_.userinfo, NewEntity.info);
		NewEntity.info.name = "Operator-entity:" + NewObject.info.name;
		NewEntity.info.description = NewObject.info.description;
		NewEntity.parent = EntityDB::RootUUID();
		NewEntity.operatorId = NewObject.info.id;
		NewObject.entityId = NewEntity.info.id;

		if (!StorageService()->EntityDB().CreateRecord(NewEntity)) {
			return InternalError(RESTAPI::Errors::RecordNotCreated);
		}
		StorageService()->EntityDB().AddChild("id", NewEntity.parent, NewEntity.info.id);

		if (DB_.CreateRecord(NewObject)) {

			// Create the default service...
			ProvObjects::ServiceClass DefSer;
			DefSer.info.id = MicroServiceCreateUUID();
			DefSer.info.name = "Default Service Class";
			DefSer.defaultService = true;
			DefSer.info.created = DefSer.info.modified = Utils::Now();
			DefSer.operatorId = NewObject.info.id;
			DefSer.period = "monthly";
			DefSer.billingCode = "basic";
			DefSer.currency = "USD";
			if (!StorageService()->ServiceClassDB().CreateRecord(DefSer)) {
				DB_.DeleteRecord("id", NewObject.info.id);
				StorageService()->EntityDB().DeleteChild("id", NewEntity.parent, NewEntity.info.id);
				StorageService()->EntityDB().DeleteRecord("id", NewEntity.info.id);
				return InternalError(RESTAPI::Errors::RecordNotCreated);
			}

			if (!AutoCreateCreatorRole(NewEntity.info.id, "", NewEntity.parent, "")) {
				StorageService()->ServiceClassDB().DeleteRecord("id", DefSer.info.id);
				DB_.DeleteRecord("id", NewObject.info.id);
				StorageService()->EntityDB().DeleteChild("id", NewEntity.parent, NewEntity.info.id);
				StorageService()->EntityDB().DeleteRecord("id", NewEntity.info.id);
				return InternalError(RESTAPI::Errors::RecordNotCreated);
			}

			ProvObjects::Operator New;
			DB_.GetRecord("id", NewObject.info.id, New);
			Poco::JSON::Object Answer;
			New.to_json(Answer);
			return ReturnObject(Answer);
		}

		StorageService()->EntityDB().DeleteChild("id", NewEntity.parent, NewEntity.info.id);
		StorageService()->EntityDB().DeleteRecord("id", NewEntity.info.id);
		return InternalError(RESTAPI::Errors::RecordNotCreated);
	}

	void RESTAPI_operators_handler::DoPut() {
		auto uuid = GetBinding("uuid", "");
		if (uuid.empty()) {
			return BadRequest(RESTAPI::Errors::MissingUUID);
		}

		ProvObjects::Operator Existing;
		if (!DB_.GetRecord("id", uuid, Existing)) {
			return NotFound();
		}

		const auto &RawObject = ParsedBody_;
		ProvObjects::Operator UpdatedObj;
		if (!UpdatedObj.from_json(RawObject)) {
			return BadRequest(RESTAPI::Errors::InvalidJSONDocument);
		}

		if ((RawObject->has("deviceRules") && !ValidDeviceRules(UpdatedObj.deviceRules, *this))) {
			return;
		}

		if (RawObject->has("managementPolicy")) {
			if (!StorageService()->PolicyDB().Exists("id", UpdatedObj.managementPolicy)) {
				return BadRequest(RESTAPI::Errors::UnknownManagementPolicyUUID);
			}
			Existing.managementPolicy = UpdatedObj.managementPolicy;
		}

		ProvObjects::UpdateObjectInfo(RawObject, UserInfo_.userinfo, Existing.info);

		if (RawObject->has("variables")) {
			Existing.variables = UpdatedObj.variables;
		}

		if (RawObject->has("sourceIP")) {
			if (!UpdatedObj.sourceIP.empty() && !ValidSourceIP(UpdatedObj.sourceIP)) {
				return BadRequest(RESTAPI::Errors::InvalidIPAddresses);
			}
			Existing.sourceIP = UpdatedObj.sourceIP;
		}

		if (RawObject->has("deviceRules"))
			Existing.deviceRules = UpdatedObj.deviceRules;

		if (RawObject->has("entityId")) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
		}

		return ReturnUpdatedObject(DB_, Existing, *this);
	}

} // namespace OpenWifi
