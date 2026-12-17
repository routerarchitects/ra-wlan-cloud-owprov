//
// Created by stephane bourque on 2022-04-06.
//

#pragma once

//
//	License type: BSD 3-Clause License
//	License copy: https://github.com/Telecominfraproject/wlan-cloud-ucentralgw/blob/master/LICENSE
//
//	Created by Stephane Bourque on 2021-03-04.
//	Arilia Wireless Inc.
//

#pragma once

#include <cstddef>
#include <vector>

#include "RESTObjects/RESTAPI_ProvObjects.h"
#include "framework/orm.h"

namespace OpenWifi {

	typedef Poco::Tuple<std::string, std::string, std::string, std::string, uint64_t, uint64_t,
						std::string, std::string, std::string, std::string, std::string,
						std::string, std::string, std::string, std::string, std::string,
						std::string, std::string, std::string, std::string, std::string, bool,
						std::string, std::string>
		SubDeviceDBRecordType;

	class SubscriberDeviceDB
		: public ORM::DB<SubDeviceDBRecordType, ProvObjects::SubscriberDevice> {
	  public:
		SubscriberDeviceDB(OpenWifi::DBType T, Poco::Data::SessionPool &P, Poco::Logger &L);
		virtual ~SubscriberDeviceDB(){};
		bool Upgrade(uint32_t from, uint32_t &to) override;
		bool SearchSerialNumbers(const std::string &OperatorId, const std::string &SearchTerm,
								 bool IsSuffix, std::vector<std::string> &SerialNumbers,
								 std::size_t Limit = 50,
								 ORM::ReadErrors Errors = ORM::ReadErrors::Propagate);

	  private:
	};
} // namespace OpenWifi
