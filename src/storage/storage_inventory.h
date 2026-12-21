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

#pragma once

#include <optional>
#include <set>
#include <vector>

#include "RESTObjects/RESTAPI_ProvObjects.h"
#include "framework/orm.h"

namespace OpenWifi {
	struct InventoryReadScope {
		std::set<std::string> AllowedEntities;
		std::set<std::string> AllowedVenues;
		std::set<std::string> DeniedVenues;
		bool AllowAll = false;
	};

	typedef Poco::Tuple<std::string, std::string, std::string, std::string, uint64_t, uint64_t,
						std::string, std::string, std::string, std::string, std::string,
						std::string, std::string, std::string, std::string, std::string,
						std::string, std::string, std::string, std::string, std::string,
						std::string, std::string, bool, uint64_t, uint64_t, std::string>
		InventoryDBRecordType;

	class InventoryDB : public ORM::DB<InventoryDBRecordType, ProvObjects::InventoryTag> {
	  public:
		InventoryDB(OpenWifi::DBType T, Poco::Data::SessionPool &P, Poco::Logger &L);
		virtual ~InventoryDB(){};
		bool CreateFromConnection(const std::string &SerialNumber,
								  const std::string &ConnectionInfo, const std::string &DeviceType,
								  const std::string &Locale,
								  const bool isConnection,
								  const std::string &Platform = "");

		bool GetRRMDeviceList(Types::UUIDvec_t &DeviceList, ORM::ReadErrors Errors = ORM::ReadErrors::Suppress);
		bool SearchSerialNumbers(const std::string &SearchTerm, bool IsSuffix,
								 const InventoryReadScope &Scope,
								 std::vector<std::string> &SerialNumbers,
								 std::size_t Limit = 50,
								 ORM::ReadErrors Errors = ORM::ReadErrors::Propagate);

		bool EvaluateDeviceIDRules(const std::string &id, ProvObjects::DeviceRules &Rules);
		bool EvaluateDeviceSerialNumberRules(const std::string &serialNumber,
											 ProvObjects::DeviceRules &Rules, ORM::ReadErrors Errors = ORM::ReadErrors::Suppress);
		bool MovePlacement(DbTransaction &tx, const ProvObjects::InventoryTag &before,
						   const ProvObjects::InventoryTag &after);
		bool CleanupAssociations(DbTransaction &tx, const ProvObjects::InventoryTag &record);
		bool CleanupConfiguration(DbTransaction &tx, const std::string &configId,
								  const std::string &inventoryId);
		std::optional<std::string> ResolveLifecycleEntity(const ProvObjects::InventoryTag &record,
													 DbTransaction *tx = nullptr);
		static bool LifecycleFieldsChanged(const ProvObjects::InventoryTag &before,
											   const ProvObjects::InventoryTag &after);
		bool QueueLifecycleUpdate(DbTransaction &tx, const ProvObjects::InventoryTag &saved,
								  const std::string &previousVenue);
		[[nodiscard]] bool IsMySQL() const { return Type_ == OpenWifi::DBType::mysql; }

		inline uint32_t Version() override { return 1; }

		bool Upgrade(uint32_t from, uint32_t &to) override;

        bool GetDevicesForVenue(const std::string &uuid, std::vector<std::string> &devices);
        bool GetDevicesUUIDForVenue(const std::string &uuid, std::vector<std::string> &devices);
        bool GetDevicesForVenue(const std::string &uuid, std::vector<ProvObjects::InventoryTag> &devices);

	  private:
		bool EnsureSerialUniqueIndex();
		bool EvaluateDeviceRules(const ProvObjects::InventoryTag &T,
								 ProvObjects::DeviceRules &Rules, ORM::ReadErrors Errors = ORM::ReadErrors::Suppress);
	};
} // namespace OpenWifi
