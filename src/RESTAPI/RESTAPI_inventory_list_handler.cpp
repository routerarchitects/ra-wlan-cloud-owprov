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

#include <charconv>

#include "RESTAPI_inventory_list_handler.h"
#include "RESTAPI/RESTAPI_db_helpers.h"
#include "StorageService.h"
#include "framework/utils.h"

namespace OpenWifi {
	namespace {
		void AppendWhere(std::string &Where, const std::string &Clause) {
			if (Clause.empty()) {
				return;
			}
			if (Where.empty()) {
				Where = Clause;
			} else {
				Where = "(" + Where + ") AND " + Clause;
			}
		}
	} // namespace

	void RESTAPI_inventory_list_handler::SendList(const ProvObjects::InventoryTagVec &Tags,
												  bool SerialOnly) {
		Poco::JSON::Array Array;
		for (const auto &i : Tags) {
			if (SerialOnly) {
				Array.add(i.serialNumber);
			} else {
				Poco::JSON::Object O;
				i.to_json(O);
				if (QB_.AdditionalInfo)
					AddExtendedInfo(i, O);
				Array.add(O);
			}
		}
		Poco::JSON::Object Answer;
		if (SerialOnly)
			Answer.set("serialNumbers", Array);
		else
			Answer.set("taglist", Array);
		ReturnObject(Answer);
	}

	void RESTAPI_inventory_list_handler::DoGet() {
		const bool OrderSpec = GetBoolParameter("orderSpec");
		const bool RRMOnly = GetBoolParameter("rrmOnly");
		std::string After;
		std::string ModifiedAfterArg;
		const bool HasAfter = HasParameter("after", After);
		const bool HasModifiedAfter = HasParameter("modifiedAfter", ModifiedAfterArg);
		const bool Keyset = HasAfter || HasModifiedAfter;
		if (Keyset && (OrderSpec || RRMOnly || !QB_.Select.empty())) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters,
							  "after and modifiedAfter require an inventory listing.");
		}
		if (OrderSpec) {
			return ReturnFieldList(DB_, *this);
		}

		if (!After.empty() && !Utils::ValidSerialNumber(After)) {
			return BadRequest(RESTAPI::Errors::InvalidSerialNumber);
		}
		int64_t ModifiedAfter = 0;
		if (HasModifiedAfter) {
			const auto End = ModifiedAfterArg.data() + ModifiedAfterArg.size();
			const auto Parsed = std::from_chars(ModifiedAfterArg.data(), End, ModifiedAfter);
			if (Parsed.ec != std::errc{} || Parsed.ptr != End || ModifiedAfterArg.front() == '-') {
				return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
			}
		}

		const bool SerialOnly = GetBoolParameter("serialOnly");
		const bool Root = HasRootPrivileges();
		std::string OrderBy{" ORDER BY serialNumber ASC "};
		std::string OrderByArg;
		const bool HasOrderBy = HasParameter("orderBy", OrderByArg);
		if (HasOrderBy && (Root || Keyset)) {
			if (!DB_.PrepareOrderBy(OrderByArg, OrderBy) ||
				(Keyset && Poco::toLower(OrderByArg) != "serialnumber:a")) {
				return BadRequest(RESTAPI::Errors::InvalidLOrderBy);
			}
		}

		auto SendPage = [&](std::string Where) {
			if (ModifiedAfter > 0) {
				AppendWhere(Where, DB_.OP("modified", ORM::GTE, static_cast<uint64_t>(ModifiedAfter)));
			}
			if (!After.empty()) {
				AppendWhere(Where, DB_.OP("serialNumber", ORM::GT, After));
			}
			bool QuerySucceeded = false;
			if (QB_.CountOnly) {
				auto Count = DB_.Count(Where, &QuerySucceeded);
				if (Keyset && !QuerySucceeded) {
					return InternalError(RESTAPI::Errors::InternalError);
				}
				return ReturnCountOnly(Count);
			}
			ProvObjects::InventoryTagVec Tags;
			DB_.GetRecords(HasAfter ? 0 : QB_.Offset, QB_.Limit, Tags, Where, OrderBy,
						   &QuerySucceeded);
			if (Keyset && !QuerySucceeded) {
				return InternalError(RESTAPI::Errors::InternalError);
			}
			return SendList(Tags, SerialOnly);
		};

		if (Root) {
			std::string UUID;
			std::string Arg;

			if (!QB_.Select.empty()) {
				return ReturnRecordList<decltype(DB_)>("taglist", DB_, *this);
			}

			std::string Where;
			if (HasParameter("entity", UUID)) {
				Where = DB_.OP("entity", ORM::EQ, UUID);
			} else if (HasParameter("venue", UUID)) {
				Where = DB_.OP("venue", ORM::EQ, UUID);
			} else if (GetBoolParameter("subscribersOnly") && GetBoolParameter("unassigned")) {
				Where = " devClass='subscriber' and subscriber='' ";
			} else if (GetBoolParameter("subscribersOnly")) {
				Where = " devClass='subscriber' and subscriber!='' ";
			} else if (GetBoolParameter("unassigned")) {
				std::string Empty;
				Where = InventoryDB::OP(DB_.OP("venue", ORM::EQ, Empty), ORM::AND,
										DB_.OP("entity", ORM::EQ, Empty));
			} else if (HasParameter("subscriber", Arg) && !Arg.empty()) {
				Where = " subscriber='" + ORM::Escape(Arg) + "'";
				if (!Keyset) {
					ProvObjects::InventoryTagVec Tags;
					DB_.GetRecords(0, 100, Tags, Where);
					return SendList(Tags, SerialOnly);
				}
			} else if (RRMOnly && !QB_.CountOnly) {
				Types::UUIDvec_t DeviceList;
				DB_.GetRRMDeviceList(DeviceList);
				return ReturnObject("serialNumbers", DeviceList);
			}

			return SendPage(Where);
		}

		// Standard user flow:
		std::vector<ProvObjects::ManagementRole> Roles;
		std::set<std::string> AllowedEntities;
		std::set<std::string> AllowedVenues;
		std::set<std::string> DeniedVenues;
		auto RoleAllowsDeviceRead = [&](const ProvObjects::ManagementRole &role) {
			ProvObjects::ManagementPolicy Policy;
			if (!AuthCache::GetInstance()->GetPolicy(role.managementPolicy, Policy)) {
				if (!StorageService()->PolicyDB().GetRecord("id", role.managementPolicy, Policy)) {
					return false;
				}
				AuthCache::GetInstance()->SetPolicy(role.managementPolicy, Policy);
			}
			return PolicyAllows(Policy, "inventory", Poco::Net::HTTPRequest::HTTP_GET);
		};

		if (FindAllUserRoles(UserInfo_.userinfo.id, Roles)) {
			// 1. Process exact venue-scoped roles (ONLY exact venue, no child venue expansion)
			for (const auto &role : Roles) {
				if (!role.venue.empty()) {
					if (RoleAllowsDeviceRead(role)) {
						AllowedVenues.insert(role.venue);
					} else {
						DeniedVenues.insert(role.venue);
					}
				}
			}

			// 2. Process entity-scoped roles (Covers entity + all venues owned by entity, except denied exact venues)
			for (const auto &role : Roles) {
				if (role.venue.empty() && !role.entity.empty()) {
					if (RoleAllowsDeviceRead(role)) {
						AllowedEntities.insert(role.entity);
						ProvObjects::Entity EntRec;
						if (StorageService()->EntityDB().GetRecord("id", role.entity, EntRec)) {
							for (const auto &vId : EntRec.venues) {
								if (!DeniedVenues.count(vId)) {
									AllowedVenues.insert(vId);
								}
							}
						}
					}
				}
			}

			// 3. Enforce shadowing: remove any explicitly denied exact venues
			for (const auto &vId : DeniedVenues) {
				AllowedVenues.erase(vId);
			}
		}

		if (AllowedEntities.empty() && AllowedVenues.empty()) {
			ProvObjects::InventoryTagVec Tags;
			return SendList(Tags, SerialOnly);
		}

		if (!Keyset && HasOrderBy && !DB_.PrepareOrderBy(OrderByArg, OrderBy)) {
			return BadRequest(RESTAPI::Errors::InvalidLOrderBy);
		}

		// 2. Retrieve requested or matching tags using parameters
		ProvObjects::InventoryTagVec AllTags;
		std::string Arg;
		std::string paramUUID;
		std::string Where;

		if (GetBoolParameter("subscribersOnly") && GetBoolParameter("unassigned")) {
			Where = " devClass='subscriber' and subscriber='' ";
		} else if (GetBoolParameter("subscribersOnly")) {
			Where = " devClass='subscriber' and subscriber!='' ";
		} else if (GetBoolParameter("unassigned")) {
			std::string Empty;
			Where = InventoryDB::OP(DB_.OP("venue", ORM::EQ, Empty), ORM::AND, DB_.OP("entity", ORM::EQ, Empty));
		} else if (HasParameter("subscriber", Arg) && !Arg.empty()) {
			Where = " subscriber='" + ORM::Escape(Arg) + "'";
		} else if (HasParameter("entity", paramUUID)) {
			if (!AllowedEntities.count(paramUUID)) {
				ProvObjects::InventoryTagVec Tags;
				return SendList(Tags, SerialOnly);
			}
			Where = DB_.OP("entity", ORM::EQ, paramUUID);
		} else if (HasParameter("operatorId", paramUUID) || HasParameter("operator", paramUUID)) {
			std::string TargetEntId = paramUUID;
			ProvObjects::Entity E;
			if (StorageService()->EntityDB().GetRecord("operatorId", paramUUID, E)) {
				TargetEntId = E.info.id;
			} else if (StorageService()->EntityDB().GetRecord("id", paramUUID, E)) {
				TargetEntId = E.info.id;
			} else {
				ProvObjects::Operator O;
				if (StorageService()->OperatorDB().GetRecord("id", paramUUID, O) && !O.entityId.empty()) {
					TargetEntId = O.entityId;
				}
			}
			if (!AllowedEntities.count(TargetEntId)) {
				ProvObjects::InventoryTagVec Tags;
				return SendList(Tags, SerialOnly);
			}
			Where = DB_.OP("entity", ORM::EQ, TargetEntId);
		} else if (HasParameter("venue", paramUUID)) {
			if (!AllowedVenues.count(paramUUID)) {
				ProvObjects::InventoryTagVec Tags;
				return SendList(Tags, SerialOnly);
			}
			Where = DB_.OP("venue", ORM::EQ, paramUUID);
		} else if (RRMOnly) {
			Types::UUIDvec_t DeviceList;
			DB_.GetRRMDeviceList(DeviceList);
			for (const auto &id : DeviceList) {
				ProvObjects::InventoryTag tag;
				if (DB_.GetRecord("id", id, tag) || DB_.GetRecord(RESTAPI::Protocol::SERIALNUMBER, id, tag)) {
					AllTags.push_back(tag);
				}
			}
		}

		// Build SQL scope condition for non-ROOT users
		auto makeInClause = [](const std::string &field, const std::set<std::string> &ids) -> std::string {
			if (ids.empty()) return "";
			std::string res = field + " IN (";
			bool first = true;
			for (const auto &id : ids) {
				if (!first) res += ",";
				res += "'" + ORM::Escape(id) + "'";
				first = false;
			}
			res += ")";
			return res;
		};

		std::string entClause = makeInClause("entity", AllowedEntities);
		std::string venClause = makeInClause("venue", AllowedVenues);
		std::string scopeWhere;
		if (!entClause.empty() && !venClause.empty()) {
			scopeWhere = "(" + entClause + " OR " + venClause + ")";
		} else if (!entClause.empty()) {
			scopeWhere = entClause;
		} else if (!venClause.empty()) {
			scopeWhere = venClause;
		}

		std::string FinalWhere;
		if (!Where.empty() && !scopeWhere.empty()) {
			FinalWhere = "(" + Where + ") AND " + scopeWhere;
		} else if (!scopeWhere.empty()) {
			FinalWhere = scopeWhere;
		} else {
			FinalWhere = Where;
		}

		if (!QB_.Select.empty()) {
			ProvObjects::InventoryTagVec SelectedTags;
			for (const auto &id : QB_.Select) {
				ProvObjects::InventoryTag tag;
				if (DB_.GetRecord("id", id, tag)) {
					if (AllowedEntities.count(tag.entity) || AllowedVenues.count(tag.venue)) {
						SelectedTags.push_back(tag);
					}
				}
			}
			if (QB_.CountOnly) {
				return ReturnCountOnly(SelectedTags.size());
			}
			return SendList(SelectedTags, SerialOnly);
		}

		if (RRMOnly) {
			Types::UUIDvec_t DeviceList;
			DB_.GetRRMDeviceList(DeviceList);
			ProvObjects::InventoryTagVec RRMTags;
			for (const auto &id : DeviceList) {
				ProvObjects::InventoryTag tag;
				if (DB_.GetRecord("id", id, tag) || DB_.GetRecord(RESTAPI::Protocol::SERIALNUMBER, id, tag)) {
					if (AllowedEntities.count(tag.entity) || AllowedVenues.count(tag.venue)) {
						RRMTags.push_back(tag);
					}
				}
			}
			if (QB_.CountOnly) {
				return ReturnCountOnly(RRMTags.size());
			}
			return SendList(RRMTags, SerialOnly);
		}

		return SendPage(FinalWhere);
	}
} // namespace OpenWifi
