// SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
// Copyright (c) 2025 Infernet Systems Pvt Ltd

#pragma once

#include <optional>
#include <string>

#include "framework/RESTAPI_Handler.h"

namespace OpenWifi {

	class RESTAPI_serial_number_search_handler : public RESTAPIHandler {
	  public:
		RESTAPI_serial_number_search_handler(const RESTAPIHandler::BindingMap &bindings,
											 Poco::Logger &L,
											 RESTAPI_GenericServerAccounting &Server,
											 uint64_t TransactionId, bool Internal)
			: RESTAPIHandler(bindings, L,
							 std::vector<std::string>{Poco::Net::HTTPRequest::HTTP_GET,
													  Poco::Net::HTTPRequest::HTTP_OPTIONS},
							 Server, TransactionId, Internal) {
			AuthorizationReadErrors_ = ORM::ReadErrors::Propagate;
		}
		static auto PathName() { return std::list<std::string>{"/api/v1/serialNumberSearch"}; }

	  private:
		std::optional<std::string> OperatorId_;

		bool ContinueProcessing() final;
		void DoGet() final;
		void DoPost() final{};
		void DoPut() final{};
		void DoDelete() final{};
	};

} // namespace OpenWifi
