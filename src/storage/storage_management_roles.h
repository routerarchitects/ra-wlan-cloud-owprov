//
//	License type: BSD 3-Clause License
//	License copy: https://github.com/Telecominfraproject/wlan-cloud-ucentralgw/blob/master/LICENSE
//
//	Created by Stephane Bourque on 2021-03-04.
//	Arilia Wireless Inc.
//

#pragma once

#include "RESTObjects/RESTAPI_ProvObjects.h"
#include "framework/orm.h"

namespace OpenWifi {
	typedef Poco::Tuple<std::string, std::string, std::string, std::string, uint64_t, uint64_t,
						std::string, std::string, std::string, std::string, std::string,
						std::string>
		ManagementRoleDBRecordType;

	class ManagementRoleDB
		: public ORM::DB<ManagementRoleDBRecordType, ProvObjects::ManagementRole> {
	  public:
		ManagementRoleDB(OpenWifi::DBType T, Poco::Data::SessionPool &P, Poco::Logger &L);
		virtual ~ManagementRoleDB(){};

		bool Create();
		bool HasPolicy(const std::string &PolicyId, bool &InUse);
		bool GetRolesByUser(const std::string &UserId, std::vector<ProvObjects::ManagementRole> &Roles, ORM::ReadErrors Errors = ORM::ReadErrors::Propagate);
		bool DeleteByFieldReturningUsers(OpenWifi::DbTransaction *tx,
										 const std::string &FieldName,
										 const std::string &FieldValue,
										 std::vector<std::string> &AffectedUsers);

	  private:
		bool Upgrade(uint32_t from, uint32_t &to) override;
	};
} // namespace OpenWifi
