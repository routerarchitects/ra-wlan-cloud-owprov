//
// Created for OpenWifi Prov V2 Management Role API
//

#include "RESTAPI_managementRole_v2_handler.h"

#include "Poco/JSON/Parser.h"
#include "Poco/String.h"
#include "Poco/StringTokenizer.h"
#include "RESTAPI/RESTAPI_db_helpers.h"
#include "RESTObjects/RESTAPI_ProvObjects.h"
#include "StorageService.h"
#include "fmt/format.h"
#include <set>

namespace OpenWifi {

	static bool ValidateAssignableUser(RESTAPIHandler *handler,
									   const std::string &requesterUserId,
									   SecurityObjects::USER_ROLE requesterRole,
									   const std::string &targetUserId,
									   std::string &ErrorDescription) {
		SecurityObjects::UserInfo TargetUser;
		if (!SDK::Sec::User::Get(handler, targetUserId, TargetUser)) {
			ErrorDescription = "The selected user could not be found.";
			return false;
		}

		if (requesterRole != SecurityObjects::ROOT && !handler->IsInternalServiceOnly()) {
			if (TargetUser.id == requesterUserId || TargetUser.createdBy != requesterUserId) {
				ErrorDescription = "You are not authorized to assign or modify roles for users you did not create.";
				return false;
			}
		}

		return true;
	}

	static bool AccessEntryGrants(const ProvObjects::ManagementPolicyEntry &entry, const std::string &resource, const std::string &accessRequired) {
		bool ResourceMatches = false;
		for (const auto &res : entry.resources) {
			if (Poco::icompare(res, resource) == 0 || res == "*" ||
				(Poco::icompare(resource, "subscriberDevice") == 0 && Poco::icompare(res, "inventory") == 0) ||
				(Poco::icompare(resource, "op_contact") == 0 && Poco::icompare(res, "contact") == 0) ||
				(Poco::icompare(resource, "op_location") == 0 && Poco::icompare(res, "location") == 0)) {
				ResourceMatches = true;
				break;
			}
		}
		if (!ResourceMatches) {
			return false;
		}

		for (const auto &acc : entry.access) {
			if (acc == "FULL" ||
				acc == accessRequired ||
				(accessRequired == "CREATE" && (acc == "MODIFY" || acc == "READWRITE")) ||
				(accessRequired == "UPDATE" && (acc == "UPDATE" || acc == "MODIFY" || acc == "READWRITE")) ||
				(accessRequired == "MODIFY" && (acc == "UPDATE" || acc == "READWRITE")) ||
				(accessRequired == "READ" && (acc == "READWRITE" || acc == "MODIFY" || acc == "CREATE" || acc == "UPDATE" || acc == "DELETE"))) {
				return true;
			}
		}
		return false;
	}

	static bool PolicyGrants(const ProvObjects::ManagementPolicy &policy, const std::string &resource, const std::string &accessRequired) {
		for (const auto &entry : policy.entries) {
			if (AccessEntryGrants(entry, resource, accessRequired)) {
				return true;
			}
		}
		return false;
	}

	static bool RequesterHasEqualOrStrongerPermission(const std::string &userId,
													  const std::string &entityId,
													  const std::string &venueId,
													  const ProvObjects::ManagementPolicy &TargetPolicy,
													  std::string &ErrorDescription) {
		std::vector<ProvObjects::ManagementRole> Roles;
		if (!AuthCache::GetInstance()->GetUserRoles(userId, Roles)) {
			StorageService()->RolesDB().Iterate([&](const ProvObjects::ManagementRole &role) {
				for (const auto &u : role.users) {
					if (u == userId) {
						Roles.push_back(role);
						break;
					}
				}
				return true;
			});
			if (!Roles.empty()) {
				AuthCache::GetInstance()->SetUserRoles(userId, Roles);
			}
		}

		std::vector<ProvObjects::ManagementPolicy> requesterPolicies;
		if (!venueId.empty()) {
			bool foundSpecificVenueRole = false;
			for (const auto &role : Roles) {
				if (role.venue == venueId) {
					foundSpecificVenueRole = true;
					ProvObjects::ManagementPolicy Policy;
					if (!AuthCache::GetInstance()->GetPolicy(role.managementPolicy, Policy)) {
						if (StorageService()->PolicyDB().GetRecord("id", role.managementPolicy, Policy)) {
							AuthCache::GetInstance()->SetPolicy(role.managementPolicy, Policy);
						} else {
							continue;
						}
					}
					requesterPolicies.push_back(Policy);
				}
			}
			if (!foundSpecificVenueRole) {
				for (const auto &role : Roles) {
					if (role.entity == entityId && (role.venue.empty() || role.venue == "")) {
						std::set<std::string> AllowedVenues;
						ProvObjects::Entity EntRec;
						if (StorageService()->EntityDB().GetRecord("id", role.entity, EntRec)) {
							for (const auto &vId : EntRec.venues) {
								RESTAPIHandler::GetDescendantVenues(vId, AllowedVenues);
							}
						}
						if (AllowedVenues.find(venueId) != AllowedVenues.end()) {
							ProvObjects::ManagementPolicy Policy;
							if (!AuthCache::GetInstance()->GetPolicy(role.managementPolicy, Policy)) {
								if (StorageService()->PolicyDB().GetRecord("id", role.managementPolicy, Policy)) {
									AuthCache::GetInstance()->SetPolicy(role.managementPolicy, Policy);
								} else {
									continue;
								}
							}
							requesterPolicies.push_back(Policy);
						}
					}
				}
			}
		} else {
			for (const auto &role : Roles) {
				if (role.entity == entityId && (role.venue.empty() || role.venue == "")) {
					ProvObjects::ManagementPolicy Policy;
					if (!AuthCache::GetInstance()->GetPolicy(role.managementPolicy, Policy)) {
						if (StorageService()->PolicyDB().GetRecord("id", role.managementPolicy, Policy)) {
							AuthCache::GetInstance()->SetPolicy(role.managementPolicy, Policy);
						} else {
							continue;
						}
					}
					requesterPolicies.push_back(Policy);
				}
			}
		}

		if (requesterPolicies.empty()) {
			ErrorDescription = "Requester holds no roles matching or governing the target scope.";
			return false;
		}

		for (const auto &targetEntry : TargetPolicy.entries) {
			for (const auto &targetRes : targetEntry.resources) {
				for (const auto &targetAcc : targetEntry.access) {
					bool granted = false;
					for (const auto &reqPolicy : requesterPolicies) {
						if (PolicyGrants(reqPolicy, targetRes, targetAcc)) {
							granted = true;
							break;
						}
					}
					if (!granted) {
						ErrorDescription = Poco::format("Cannot assign permissions stronger than held: missing '%s' on '%s'.", targetAcc, targetRes);
						return false;
					}
				}
			}
		}

		return true;
	}

	static bool RequesterCanCreateRoleOnScope(const std::string &userId,
											 const std::string &entityId,
											 const std::string &venueId) {
		std::vector<ProvObjects::ManagementRole> Roles;
		if (!AuthCache::GetInstance()->GetUserRoles(userId, Roles)) {
			StorageService()->RolesDB().Iterate([&](const ProvObjects::ManagementRole &role) {
				for (const auto &u : role.users) {
					if (u == userId) {
						Roles.push_back(role);
						break;
					}
				}
				return true;
			});
			if (!Roles.empty()) {
				AuthCache::GetInstance()->SetUserRoles(userId, Roles);
			}
		}

		auto roleAllowsRoleCreate = [](const ProvObjects::ManagementRole &role) -> bool {
			ProvObjects::ManagementPolicy Policy;
			if (!AuthCache::GetInstance()->GetPolicy(role.managementPolicy, Policy)) {
				if (!StorageService()->PolicyDB().GetRecord("id", role.managementPolicy, Policy)) {
					return false;
				}
				AuthCache::GetInstance()->SetPolicy(role.managementPolicy, Policy);
			}
			return PolicyGrants(Policy, "managementRole", "CREATE");
		};

		if (!venueId.empty()) {
			// Exact venue role precedence: check if requester has a role on this exact venue
			bool hasSpecificVenueRole = false;
			for (const auto &role : Roles) {
				if (role.venue == venueId) {
					hasSpecificVenueRole = true;
					if (roleAllowsRoleCreate(role)) {
						return true;
					}
				}
			}
			if (hasSpecificVenueRole) {
				// Specific venue role exists and did not grant managementRole:CREATE (shadows entity role)
				return false;
			}
			// Fallback to parent entity role
			for (const auto &role : Roles) {
				if (role.entity == entityId && (role.venue.empty() || role.venue == "")) {
					if (roleAllowsRoleCreate(role)) {
						return true;
					}
				}
			}
			return false;
		} else {
			for (const auto &role : Roles) {
				if (role.entity == entityId && (role.venue.empty() || role.venue == "")) {
					if (roleAllowsRoleCreate(role)) {
						return true;
					}
				}
			}
			return false;
		}
	}

	static bool FindExactExistingRole(ManagementRoleDB &DB,
									  const std::string &userId,
									  const std::string &entityId,
									  const std::string &venueId,
									  ProvObjects::ManagementRole &ExistingRole) {
		std::string WhereClause;
		if (venueId.empty()) {
			WhereClause = Poco::format("entity='%s' AND (venue IS NULL OR venue='') AND users LIKE '%%%s%%'",
									   ORM::Escape(entityId), ORM::Escape(userId));
		} else {
			WhereClause = Poco::format("entity='%s' AND venue='%s' AND users LIKE '%%%s%%'",
									   ORM::Escape(entityId), ORM::Escape(venueId), ORM::Escape(userId));
		}

		std::vector<ProvObjects::ManagementRole> CandidateRoles;
		if (DB.GetRecords(0, 50, CandidateRoles, WhereClause)) {
			for (const auto &role : CandidateRoles) {
				if (role.entity == entityId && role.venue == venueId) {
					for (const auto &u : role.users) {
						if (u == userId) {
							ExistingRole = role;
							return true;
						}
					}
				}
			}
		}
		return false;
	}

	static bool ParseVenueIds(const Poco::JSON::Object::Ptr &RawObj,
							  std::vector<std::string> &VenueIds,
							  std::string &Error) {
		VenueIds.clear();
		if (!RawObj || !RawObj->has("venueIds")) {
			return true;
		}

		if (!RawObj->isArray("venueIds")) {
			Error = "Field 'venueIds' must be a JSON array of venue UUIDs.";
			return false;
		}

		auto VenueArray = RawObj->getArray("venueIds");
		std::set<std::string> Seen;
		for (std::size_t i = 0; i < VenueArray->size(); ++i) {
			auto element = VenueArray->get(i);
			if (element.isEmpty() || !element.isString()) {
				Error = "Each item in 'venueIds' must be a valid non-empty venue UUID string.";
				return false;
			}
			std::string VenueId = Poco::trim(element.toString());
			if (VenueId.empty()) {
				Error = "Venue ID in 'venueIds' array must not be empty.";
				return false;
			}
			if (Seen.insert(VenueId).second) {
				VenueIds.emplace_back(VenueId);
			}
		}

		return true;
	}

	static bool ValidateVenueScope(const std::string &entityId, const std::string &venueId) {
		if (venueId.empty()) {
			return true;
		}

		ProvObjects::Venue VenueObj;
		if (!StorageService()->VenueDB().GetRecord("id", venueId, VenueObj)) {
			return false;
		}

		return VenueObj.entity == entityId;
	}

	void RESTAPI_managementRole_v2_handler::DoPost() {
		std::string UUID = GetBinding(RESTAPI::Protocol::ID, "");
		if (UUID.empty()) {
			return BadRequest(RESTAPI::Errors::MissingUUID);
		}

		const auto &RawObj = ParsedBody_;
		ProvObjects::ManagementRole NewObject;
		if (!NewObject.from_json(RawObj)) {
			return BadRequest(RESTAPI::Errors::InvalidJSONDocument);
		}

		if (!CreateObjectInfo(RawObj, UserInfo_.userinfo, NewObject.info)) {
			return BadRequest(RESTAPI::Errors::NameMustBeSet);
		}

		if (NewObject.entity.empty() ||
			!StorageService()->EntityDB().Exists("id", NewObject.entity)) {
			return BadRequest(RESTAPI::Errors::EntityMustExist);
		}

		// V2 strictly extracts venueIds array (single venue string is not used)
		std::vector<std::string> Scopes;
		std::string VenueParseError;
		if (!ParseVenueIds(RawObj, Scopes, VenueParseError)) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters, VenueParseError);
		}
		if (Scopes.empty()) {
			Scopes.emplace_back("");
		}

		// Validate system policy exists in DB
		ProvObjects::ManagementPolicy TargetPolicy;
		if (NewObject.managementPolicy.empty()) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
							  "Management policy is required and cannot be empty.");
		}
		if (!StorageService()->PolicyDB().GetRecord("id", NewObject.managementPolicy, TargetPolicy)) {
			return BadRequest(RESTAPI::Errors::UnknownManagementPolicyUUID);
		}

		for (const auto &venueId : Scopes) {
			if (!ValidateVenueScope(NewObject.entity, venueId)) {
				return BadRequest(RESTAPI::Errors::VenueMustExist);
			}
		}

		if (UserInfo_.userinfo.userRole != SecurityObjects::ROOT && !IsInternalServiceOnly()) {
			for (const auto &venueId : Scopes) {
				if (!RequesterCanCreateRoleOnScope(UserInfo_.userinfo.id, NewObject.entity, venueId)) {
					return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
									  venueId.empty() ? "User lacks managementRole:CREATE authority on target entity."
													  : Poco::format("User lacks managementRole:CREATE authority on target venue '%s'.", venueId));
				}

				std::string PrivilegeError;
				if (!RequesterHasEqualOrStrongerPermission(UserInfo_.userinfo.id, NewObject.entity, venueId, TargetPolicy, PrivilegeError)) {
					return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters, PrivilegeError);
				}
			}
		}

		if (NewObject.users.size() != 1) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters, "Management role must contain exactly one user in the users array.");
		}
		std::string UserId = NewObject.users[0];
		std::string UserValidationError;
		if (!ValidateAssignableUser(this, UserInfo_.userinfo.id, UserInfo_.userinfo.userRole, UserId, UserValidationError)) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters, UserValidationError);
		}

		std::vector<ProvObjects::ManagementRole> SavedRoles;
		std::vector<ProvObjects::ManagementRole> NewlyCreatedRoles;
		std::vector<ProvObjects::ManagementRole> OriginalUpdatedRoles;

		bool BatchFailed = false;
		for (std::size_t idx = 0; idx < Scopes.size(); ++idx) {
			ProvObjects::ManagementRole RoleForScope = NewObject;
			RoleForScope.venue = Scopes[idx];
			if (idx > 0) {
				RoleForScope.info.id = MicroServiceCreateUUID();
			}

			ProvObjects::ManagementRole ExistingRole;
			if (FindExactExistingRole(DB_, UserId, RoleForScope.entity, RoleForScope.venue, ExistingRole)) {
				ProvObjects::ManagementRole Snapshot = ExistingRole;
				ExistingRole.managementPolicy = RoleForScope.managementPolicy;
				ExistingRole.info.modified = Utils::Now();

				if (!DB_.UpdateRecord("id", ExistingRole.info.id, ExistingRole)) {
					BatchFailed = true;
					break;
				}
				OriginalUpdatedRoles.emplace_back(Snapshot);
				SavedRoles.emplace_back(ExistingRole);
				continue;
			}

			if (!DB_.CreateRecord(RoleForScope)) {
				BatchFailed = true;
				break;
			}
			NewlyCreatedRoles.emplace_back(RoleForScope);
			SavedRoles.emplace_back(RoleForScope);
		}

		if (BatchFailed) {
			for (auto it = NewlyCreatedRoles.rbegin(); it != NewlyCreatedRoles.rend(); ++it) {
				if (!DB_.DeleteRecord("id", it->info.id)) {
					poco_error(Logger(), fmt::format("Rollback failed to delete newly created management role '{}' (user '{}', entity '{}', venue '{}').", it->info.id, UserId, it->entity, it->venue));
				}
			}
			for (auto it = OriginalUpdatedRoles.rbegin(); it != OriginalUpdatedRoles.rend(); ++it) {
				if (!DB_.UpdateRecord("id", it->info.id, *it)) {
					poco_error(Logger(), fmt::format("Rollback failed to restore original management role '{}' (user '{}', entity '{}', venue '{}').", it->info.id, UserId, it->entity, it->venue));
				}
			}
			AuthCache::GetInstance()->Clear();
			return InternalError(RESTAPI::Errors::RecordNotCreated);
		}

		AuthCache::GetInstance()->Clear();

		// V2 always returns {"roles": [...]} envelope
		Poco::JSON::Object Answer;
		Poco::JSON::Array RolesArray;
		for (const auto &role : SavedRoles) {
			Poco::JSON::Object RoleObject;
			role.to_json(RoleObject);
			RolesArray.add(RoleObject);
		}
		Answer.set("roles", RolesArray);
		return ReturnObject(Answer);
	}

	void RESTAPI_managementRole_v2_handler::DoGet() {
		ProvObjects::ManagementRole Existing;
		std::string UUID = GetBinding(RESTAPI::Protocol::ID, "");
		if (UUID.empty() || !DB_.GetRecord(RESTAPI::Protocol::ID, UUID, Existing)) {
			return NotFound();
		}

		Poco::JSON::Object Answer;
		std::string Arg;
		if (HasParameter("expandInUse", Arg) && Arg == "true") {
			Storage::ExpandedListMap M;
			std::vector<std::string> Errors;
			Poco::JSON::Object Inner;
			if (StorageService()->ExpandInUse(Existing.inUse, M, Errors)) {
				for (const auto &[type, list] : M) {
					Poco::JSON::Array ObjList;
					for (const auto &i : list.entries) {
						Poco::JSON::Object O;
						i.to_json(O);
						ObjList.add(O);
					}
					Inner.set(type, ObjList);
				}
			}
			Answer.set("entries", Inner);
			return ReturnObject(Answer);
		}

		if (QB_.AdditionalInfo)
			AddExtendedInfo(Existing, Answer);
		Existing.to_json(Answer);
		ReturnObject(Answer);
	}

	void RESTAPI_managementRole_v2_handler::DoDelete() {
		ProvObjects::ManagementRole Existing;
		std::string UUID = GetBinding(RESTAPI::Protocol::ID, "");
		if (UUID.empty() || !DB_.GetRecord(RESTAPI::Protocol::ID, UUID, Existing)) {
			return NotFound();
		}

		if (UserInfo_.userinfo.userRole != SecurityObjects::ROOT && !IsInternalServiceOnly()) {
			for (const auto &userId : Existing.users) {
				std::string UserValidationError;
				if (!ValidateAssignableUser(this, UserInfo_.userinfo.id, UserInfo_.userinfo.userRole, userId, UserValidationError)) {
					return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters, UserValidationError);
				}
			}
		}

		if (!DB_.DeleteRecord("id", Existing.info.id)) {
			return InternalError(RESTAPI::Errors::CouldNotBeDeleted);
		}
		AuthCache::GetInstance()->Clear();
		return OK();
	}

	void RESTAPI_managementRole_v2_handler::DoPut() {
		ProvObjects::ManagementRole Existing;
		std::string UUID = GetBinding(RESTAPI::Protocol::ID, "");
		if (UUID.empty() || !DB_.GetRecord(RESTAPI::Protocol::ID, UUID, Existing)) {
			return NotFound();
		}

		const auto &RawObject = ParsedBody_;
		ProvObjects::ManagementRole NewObject;
		if (!NewObject.from_json(RawObject)) {
			return BadRequest(RESTAPI::Errors::InvalidJSONDocument);
		}

		if (!UpdateObjectInfo(RawObject, UserInfo_.userinfo, Existing.info)) {
			return BadRequest(RESTAPI::Errors::NameMustBeSet);
		}

		if (UserInfo_.userinfo.userRole != SecurityObjects::ROOT && !IsInternalServiceOnly()) {
			for (const auto &userId : Existing.users) {
				std::string UserValidationError;
				if (!ValidateAssignableUser(this, UserInfo_.userinfo.id, UserInfo_.userinfo.userRole, userId, UserValidationError)) {
					return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters, UserValidationError);
				}
			}
		}

		if (RawObject->has("entity")) {
			std::string RequestedEntity = RawObject->get("entity").toString();
			if (RequestedEntity != Existing.entity) {
				return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
					"Entity ID, Venue ID, and User ID are immutable. To change scope, delete the existing role and create a new role.");
			}
		}

		if (RawObject->has("venue")) {
			std::string RequestedVenue = RawObject->get("venue").toString();
			if (RequestedVenue != Existing.venue) {
				return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
					"Entity ID, Venue ID, and User ID are immutable. To change scope, delete the existing role and create a new role.");
			}
		}

		if (RawObject->has("venueIds")) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
				"Entity ID, Venue ID, and User ID are immutable. To change scope, delete the existing role and create a new role.");
		}

		if (RawObject->has("users")) {
			if (NewObject.users != Existing.users) {
				return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
					"Entity ID, Venue ID, and User ID are immutable. To change scope, delete the existing role and create a new role.");
			}
		}

		std::string EffectivePolicyUUID = Existing.managementPolicy;
		if (RawObject->has("managementPolicy")) {
			EffectivePolicyUUID = RawObject->get("managementPolicy").toString();
		}

		std::string EffectiveEntity = Existing.entity;
		std::string EffectiveVenue = Existing.venue;

		if (EffectivePolicyUUID.empty()) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
							  "Management policy is required and cannot be empty.");
		}

		ProvObjects::ManagementPolicy TargetPolicy;
		if (!StorageService()->PolicyDB().GetRecord("id", EffectivePolicyUUID, TargetPolicy)) {
			return BadRequest(RESTAPI::Errors::UnknownManagementPolicyUUID);
		}
		if (UserInfo_.userinfo.userRole != SecurityObjects::ROOT && !IsInternalServiceOnly()) {
			std::string PrivilegeError;
			if (!RequesterHasEqualOrStrongerPermission(UserInfo_.userinfo.id, EffectiveEntity, EffectiveVenue, TargetPolicy, PrivilegeError)) {
				return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters, PrivilegeError);
			}
		}

		// Validate venue belongs to entity
		if (!EffectiveVenue.empty()) {
			ProvObjects::Venue VenueObj;
			if (!StorageService()->VenueDB().GetRecord("id", EffectiveVenue, VenueObj)) {
				return BadRequest(RESTAPI::Errors::VenueMustExist);
			}
			if (VenueObj.entity != EffectiveEntity) {
				return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
			}
		}

		Existing.managementPolicy = EffectivePolicyUUID;
		Existing.entity = EffectiveEntity;
		Existing.venue = EffectiveVenue;

		if (DB_.UpdateRecord("id", UUID, Existing)) {
			AuthCache::GetInstance()->Clear();

			ProvObjects::ManagementRole NewRecord;
			DB_.GetRecord("id", UUID, NewRecord);
			Poco::JSON::Object Answer;
			NewRecord.to_json(Answer);
			return ReturnObject(Answer);
		}
		InternalError(RESTAPI::Errors::RecordNotUpdated);
	}

} // namespace OpenWifi

