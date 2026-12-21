// SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
// Copyright (c) 2025 Infernet Systems Pvt Ltd

#include "RESTAPI_serial_number_search_handler.h"

#include <optional>
#include <set>
#include <vector>

#include "StorageService.h"
#include "framework/utils.h"

namespace OpenWifi {

	namespace {
		constexpr std::size_t kMinSearchChars = 2;
		constexpr std::size_t kMaxSearchChars = 30;

		struct ParsedSearch {
			std::string Term;
			bool Suffix = false;
		};

		std::optional<ParsedSearch> ParseSearchTerm(const std::string &RawSearch) {
			if (RawSearch.empty()) {
				return std::nullopt;
			}
			const bool Suffix = (RawSearch.front() == '*');
			std::string Term = Suffix ? RawSearch.substr(1) : RawSearch;
			if (Term.size() < kMinSearchChars || Term.size() > kMaxSearchChars || !Utils::ValidSerialNumber(Term)) {
				return std::nullopt;
			}
			return ParsedSearch{std::move(Term), Suffix};
		}

		bool ParseSearchOperatorParam(const std::string &Uri, std::optional<std::string> &OperatorId) {
			static const std::set<std::string> ForbiddenScopeParameters{
				"operator", "registrationId", "entity", "venue", "locationsForVenue", "subscriberId", "signupUUID"};
			OperatorId.reset();
			for (const auto &[Name, Value] : Poco::URI(Uri).getQueryParameters()) {
				if (Name == "operatorId") {
					if (OperatorId.has_value() || Value.empty()) {
						return false;
					}
					OperatorId = Value;
				} else if (ForbiddenScopeParameters.count(Name) != 0) {
					return false;
				}
			}
			return true;
		}
	} // namespace

	bool RESTAPI_serial_number_search_handler::ContinueProcessing() {
		if (!RESTAPIHandler::ContinueProcessing()) {
			return false;
		}
		if (Request->getMethod() == Poco::Net::HTTPRequest::HTTP_GET && (ParsedBody_ != nullptr || Request->getContentLength() > 0 || Request->has("Transfer-Encoding") || !ParseSearchOperatorParam(Request->getURI(), OperatorId_))) {
			BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
			return false;
		}
		return true;
	}

	void RESTAPI_serial_number_search_handler::DoGet() {
		std::string RawSearch;
		std::optional<ParsedSearch> Search;
		if (!HasParameter("search", RawSearch) || !(Search = ParseSearchTerm(RawSearch))) {
			return BadRequest(RESTAPI::Errors::MissingOrInvalidParameters);
		}

		constexpr auto ReadErrors = ORM::ReadErrors::Propagate;
		std::vector<std::string> SerialNumbers;

		if (OperatorId_.has_value()) {
			ProvObjects::Operator Op;
			if (!StorageService()->OperatorDB().GetRecord("id", *OperatorId_, Op, ReadErrors)) {
				return BadRequest(RESTAPI::Errors::OperatorIdMustExist);
			}
			if (!StorageService()->SubscriberDeviceDB().SearchSerialNumbers(*OperatorId_, Search->Term, Search->Suffix, SerialNumbers)) {
				return InternalError(RESTAPI::Errors::InternalError);
			}
			return ReturnObject("serialNumbers", SerialNumbers);
		}

		InventoryReadScope Scope;
		if (HasRootPrivileges()) {
			Scope.AllowAll = true;
		} else {
			Scope = ResolveInventoryReadScope(ReadErrors);
		}
		if (!StorageService()->InventoryDB().SearchSerialNumbers(Search->Term, Search->Suffix, Scope, SerialNumbers)) {
			return InternalError(RESTAPI::Errors::InternalError);
		}
		return ReturnObject("serialNumbers", SerialNumbers);
	}

} // namespace OpenWifi
