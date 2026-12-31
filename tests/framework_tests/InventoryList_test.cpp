// SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
// Copyright (c) 2025 Infernet Systems Pvt Ltd

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Poco/Data/SQLite/Connector.h"
#include "Poco/Data/Session.h"
#include "Poco/Data/Statement.h"
#include "Poco/JSON/Array.h"
#include "Poco/JSON/Object.h"
#include "Poco/JSON/Parser.h"
#include "Poco/Logger.h"
#include "Poco/Net/HTTPServerParams.h"
#include "Poco/Net/HTTPServerRequest.h"
#include "Poco/Net/HTTPServerResponse.h"
#include "Poco/Net/SocketAddress.h"
#include "Poco/TemporaryFile.h"

#include "RESTAPI/RESTAPI_inventory_list_handler.h"
#include "RESTAPI/RESTAPI_serial_number_search_handler.h"
#include "Signup.h"
#include "StorageService.h"
#include "framework/AuthClient.h"
#include "framework/MicroServiceFuncs.h"
#include "sdks/SDK_gw.h"
#include "sdks/SDK_sec.h"

namespace OpenWifi {
	void SetRrmPageHookForTesting(std::function<void(std::size_t)> Hook);

	namespace {
		std::string gTestDataDir;
		std::atomic<uint64_t> gUuidCounter{1};
		SecurityObjects::UserInfoAndPolicy gMockTokenUserInfo;
		bool gMockTokenValid = false;
		std::string gMockRrmDefault = "no";
	} // namespace

	const std::string &MicroServiceDataDirectory() { return gTestDataDir; }

	std::string MicroServiceConfigGetString(const std::string &Key,
											const std::string &DefaultValue) {
		if (Key == "storage.type")
			return "sqlite";
		if (Key == "storage.type.sqlite.db")
			return "inventory_list_test.db";
		if (Key == "rrm.default")
			return gMockRrmDefault;
		return DefaultValue;
	}

	bool MicroServiceConfigGetBool(const std::string &, bool DefaultValue) { return DefaultValue; }

	std::uint64_t MicroServiceConfigGetInt(const std::string &, std::uint64_t DefaultValue) {
		return DefaultValue;
	}

	std::string MicroServiceCreateUUID() {
		return "00000000-0000-4000-8000-" +
			   std::to_string(100000000000ULL + gUuidCounter.fetch_add(1));
	}

	bool MicroServiceIsValidAPIKEY(const Poco::Net::HTTPServerRequest &Request) {
		return Request.get("X-API-KEY", "") == "test-internal-key";
	}

	std::string MicroServiceRuntimeInstanceId() { return "owprov-inventory-list-test"; }
	std::string MicroServicePrivateEndPoint() { return "https://owprov-internal:17005"; }
	std::string MicroServicePublicEndPoint() { return "https://owprov:16005"; }
	std::uint64_t MicroServiceID() { return 1; }
	std::uint64_t MicroServiceDaemonBusTimer() { return 50; }
	std::string MicroServiceMakeSystemEventMessage(const char *) { return "{}"; }
	void MicroServiceRefreshRedisRegistration() {}
	void MicroServiceDeleteRedisRegistration() {}
	bool AllowExternalMicroServices() { return true; }

	SubSystemServer::SubSystemServer(const std::string &Name, const std::string &LoggingPrefix,
									 const std::string &SubSystemConfigPrefix)
		: Name_(Name), LoggerPrefix_(LoggingPrefix), SubSystemConfigPrefix_(SubSystemConfigPrefix) {
		Logger_ = std::make_unique<LoggerWrapper>(Poco::Logger::root());
	}

	void SubSystemServer::initialize(Poco::Util::Application &) {}

	bool AuthClient::RetrieveTokenInformation(const std::string &,
											  SecurityObjects::UserInfoAndPolicy &UInfo,
											  std::uint64_t, bool &Expired, bool &Contacted,
											  bool) {
		Contacted = true;
		Expired = false;
		if (!gMockTokenValid) {
			return false;
		}
		UInfo = gMockTokenUserInfo;
		return true;
	}

	bool AuthClient::IsAuthorized(const std::string &SessionToken,
								  SecurityObjects::UserInfoAndPolicy &UInfo, std::uint64_t TID,
								  bool &Expired, bool &Contacted, bool Sub) {
		return RetrieveTokenInformation(SessionToken, UInfo, TID, Expired, Contacted, Sub);
	}

	bool AuthClient::IsValidApiKey(const std::string &, SecurityObjects::UserInfoAndPolicy &,
								   std::uint64_t, bool &Expired, bool &Contacted,
								   bool &Suspended) {
		Expired = false;
		Contacted = true;
		Suspended = false;
		return false;
	}

	namespace SDK::Sec {
		namespace User {
			bool Exists(RESTAPIHandler *, const Types::UUID_t &) { return false; }
			bool Get(RESTAPIHandler *, const Types::UUID_t &, SecurityObjects::UserInfo &) {
				return false;
			}
		} // namespace User
		namespace Subscriber {
			bool Exists(RESTAPIHandler *, const Types::UUID_t &) { return false; }
			bool Get(RESTAPIHandler *, const Types::UUID_t &, SecurityObjects::UserInfo &) {
				return false;
			}
			bool Delete(RESTAPIHandler *, const Types::UUID_t &) { return true; }
			bool Search(RESTAPIHandler *, const std::string &, const std::string &,
						const std::string &, SecurityObjects::UserInfoList &) {
				return false;
			}
		} // namespace Subscriber
	}	  // namespace SDK::Sec

	namespace SDK::GW::Device {
		bool SetVenue(RESTAPIHandler *, const std::string &, const std::string &) { return true; }
		bool SetEntity(RESTAPIHandler *, const std::string &, const std::string &) { return true; }
		bool SetOwnerShip(RESTAPIHandler *, const std::string &, const std::string &,
						  const std::string &, const std::string &) {
			return true;
		}
	} // namespace SDK::GW::Device

	int Signup::Start() { return 0; }
	void Signup::Stop() {}
	void Signup::run() {}
	void Signup::onTimer(Poco::Timer &) {}

} // namespace OpenWifi

using namespace OpenWifi;

namespace {

	void Check(bool cond, const std::string &msg) {
		if (!cond) {
			throw std::runtime_error(msg);
		}
	}

	class MockHTTPServerResponse : public Poco::Net::HTTPServerResponse {
	  public:
		void sendContinue() override {}
		std::ostream &send() override {
			sent_ = true;
			return body_;
		}
		void sendFile(const std::string &, const std::string &) override { sent_ = true; }
		void sendBuffer(const void *pBuffer, std::size_t length) override {
			sent_ = true;
			body_.write(static_cast<const char *>(pBuffer), static_cast<std::streamsize>(length));
		}
		void redirect(const std::string &, HTTPStatus status) override {
			setStatus(status);
			sent_ = true;
		}
		void requireAuthentication(const std::string &) override {
			setStatus(HTTP_UNAUTHORIZED);
			sent_ = true;
		}
		bool sent() const override { return sent_; }

		std::string Body() const { return body_.str(); }

	  private:
		bool sent_ = false;
		std::ostringstream body_;
	};

	class MockHTTPServerRequest : public Poco::Net::HTTPServerRequest {
	  public:
		explicit MockHTTPServerRequest(Poco::Net::HTTPServerResponse &resp)
			: response_(resp), params_(new Poco::Net::HTTPServerParams) {}

		std::istream &stream() override { return emptyBody_; }
		void setBody(const std::string &body) {
			emptyBody_.str(body);
			emptyBody_.clear();
			setContentLength(static_cast<std::streamsize>(body.size()));
		}
		const Poco::Net::SocketAddress &clientAddress() const override { return clientAddr_; }
		const Poco::Net::SocketAddress &serverAddress() const override { return serverAddr_; }
		const Poco::Net::HTTPServerParams &serverParams() const override { return *params_; }
		Poco::Net::HTTPServerResponse &response() const override { return response_; }
		bool secure() const override { return true; }

	  private:
		Poco::Net::HTTPServerResponse &response_;
		Poco::AutoPtr<Poco::Net::HTTPServerParams> params_;
		Poco::Net::SocketAddress clientAddr_{"127.0.0.1", 12345};
		Poco::Net::SocketAddress serverAddr_{"127.0.0.1", 17005};
		std::istringstream emptyBody_;
	};

	struct HttpResult {
		Poco::Net::HTTPResponse::HTTPStatus status = Poco::Net::HTTPResponse::HTTP_OK;
		Poco::JSON::Object::Ptr body;
		std::string rawBody;
	};

	HttpResult InvokeInventoryGet(const std::string &uri, bool internal = true,
								  const std::string &bearerToken = "") {
		MockHTTPServerResponse resp;
		MockHTTPServerRequest req(resp);
		req.setMethod(Poco::Net::HTTPRequest::HTTP_GET);
		req.setURI(uri);
		if (!bearerToken.empty()) {
			req.set("Authorization", "Bearer " + bearerToken);
		} else if (internal) {
			req.set("X-API-KEY", "test-internal-key");
			req.set("X-INTERNAL-NAME", "owfms");
		}

		RESTAPIHandler::BindingMap bindings;
		RESTAPI_GenericServerAccounting server;
		RESTAPI_inventory_list_handler handler(bindings, Poco::Logger::root(), server, 1, internal);
		handler.handleRequest(req, resp);

		HttpResult res;
		res.status = resp.getStatus();
		res.rawBody = resp.Body();
		if (!res.rawBody.empty()) {
			Poco::JSON::Parser parser;
			auto parsed = parser.parse(res.rawBody);
			res.body = parsed.extract<Poco::JSON::Object::Ptr>();
		}
		return res;
	}

	ProvObjects::InventoryTag MakeTag(const std::string &serial, uint64_t modified,
									  const std::string &entity = "",
									  const std::string &venue = "",
									  const std::string &name = "") {
		ProvObjects::InventoryTag tag;
		tag.info.id = MicroServiceCreateUUID();
		tag.info.name = name.empty() ? serial : name;
		tag.info.created = modified;
		tag.info.modified = modified;
		tag.serialNumber = serial;
		tag.entity = entity;
		tag.venue = venue;
		tag.deviceType = "linksys_ea8300";
		tag.devClass = "any";
		tag.platform = "AP";
		return tag;
	}

	std::vector<std::string> ExtractSerials(const Poco::JSON::Object::Ptr &body,
											bool serialOnly) {
		std::vector<std::string> out;
		if (serialOnly) {
			auto arr = body->getArray("serialNumbers");
			for (std::size_t i = 0; i < arr->size(); ++i) {
				out.push_back(arr->getElement<std::string>(i));
			}
		} else {
			auto arr = body->getArray("taglist");
			for (std::size_t i = 0; i < arr->size(); ++i) {
				auto obj = arr->getObject(i);
				out.push_back(obj->getValue<std::string>("serialNumber"));
			}
		}
		return out;
	}

	void ClearInventoryTable() {
		Poco::Data::Session session = StorageService()->Pool().get();
		session << "DELETE FROM inventory", Poco::Data::Keywords::now;
	}

	void TestCompositeModifiedSerialIndex() {
		// Verify composite index (modified, serialnumber) exists after Storage::Start()
		auto VerifyIndex = [&]() {
			Poco::Data::Session session = StorageService()->Pool().get();
			std::vector<Poco::Tuple<int, int, std::string>> rows;
			session << "PRAGMA index_info('inventory_modified_serial_index')",
				Poco::Data::Keywords::into(rows), Poco::Data::Keywords::now;
			Check(rows.size() == 2,
				  "inventory_modified_serial_index must exist with 2 columns");
			Check(rows[0].get<2>() == "modified",
				  "inventory_modified_serial_index first column must be modified");
			Check(rows[1].get<2>() == "serialnumber",
				  "inventory_modified_serial_index second column must be serialnumber");
		};

		VerifyIndex();

		// Verify existing-table Upgrade() restores missing composite index
		{
			Poco::Data::Session session = StorageService()->Pool().get();
			session << "DROP INDEX inventory_modified_serial_index", Poco::Data::Keywords::now;
			std::vector<Poco::Tuple<int, int, std::string>> rows;
			session << "PRAGMA index_info('inventory_modified_serial_index')",
				Poco::Data::Keywords::into(rows), Poco::Data::Keywords::now;
			Check(rows.empty(), "dropped index should be absent before Upgrade()");
		}

		uint32_t toVersion = 0;
		Check(StorageService()->InventoryDB().Upgrade(0, toVersion),
			  "InventoryDB::Upgrade must succeed");
		VerifyIndex();
	}

	void TestKeysetAfterPagination() {
		ClearInventoryTable();
		auto &db = StorageService()->InventoryDB();

		// Insert out of serialNumber order to verify deterministic ordering
		const std::vector<std::string> initialSerials{
			"001122334405", "001122334402", "001122334404", "001122334401", "001122334403"};
		for (const auto &serial : initialSerials) {
			Check(db.CreateRecord(MakeTag(serial, 1000)), "Failed to seed " + serial);
		}

		// Page 1: limit=2
		auto p1 = InvokeInventoryGet("/api/v1/inventory?limit=2&serialOnly=true");
		Check(p1.status == Poco::Net::HTTPResponse::HTTP_OK, "Page 1 must return 200");
		Check(ExtractSerials(p1.body, true) ==
				  std::vector<std::string>({"001122334401", "001122334402"}),
			  "Page 1 must return first two serials in ascending order");

		// Simulate concurrent mutations behind the cursor: insert before cursor + delete before cursor
		Check(db.CreateRecord(MakeTag("001122334400", 1005)),
			  "Failed to insert concurrent pre-cursor row");
		Check(db.DeleteRecord("serialNumber", std::string("001122334401")),
			  "Failed to delete concurrent pre-cursor row");

		// Page 2: after=001122334402&limit=2 must not miss 001122334403 or duplicate 001122334402
		auto p2 = InvokeInventoryGet("/api/v1/inventory?after=001122334402&limit=2&serialOnly=true");
		Check(p2.status == Poco::Net::HTTPResponse::HTTP_OK, "Page 2 must return 200");
		Check(ExtractSerials(p2.body, true) ==
				  std::vector<std::string>({"001122334403", "001122334404"}),
			  "Page 2 with after=001122334402 must return 001122334403 and 001122334404");

		// Page 3: after=001122334404&limit=2
		auto p3 = InvokeInventoryGet("/api/v1/inventory?after=001122334404&limit=2&serialOnly=true");
		Check(p3.status == Poco::Net::HTTPResponse::HTTP_OK, "Page 3 must return 200");
		Check(ExtractSerials(p3.body, true) == std::vector<std::string>({"001122334405"}),
			  "Page 3 with after=001122334404 must return 001122334405");

		// Page 4: after=001122334405&limit=2 -> empty
		auto p4 = InvokeInventoryGet("/api/v1/inventory?after=001122334405&limit=2&serialOnly=true");
		Check(p4.status == Poco::Net::HTTPResponse::HTTP_OK, "Page 4 must return 200");
		Check(ExtractSerials(p4.body, true).empty(), "Page 4 after last serial must be empty");

		// Empty after= behaves like starting from the beginning
		auto pEmptyAfter = InvokeInventoryGet("/api/v1/inventory?after=&limit=2&serialOnly=true");
		Check(pEmptyAfter.status == Poco::Net::HTTPResponse::HTTP_OK, "Empty after= must return 200");
		Check(ExtractSerials(pEmptyAfter.body, true) ==
				  std::vector<std::string>({"001122334400", "001122334402"}),
			  "Empty after= must return first page");

		auto invalidAfter = InvokeInventoryGet("/api/v1/inventory?after=not-a-serial");
		Check(invalidAfter.status == Poco::Net::HTTPResponse::HTTP_BAD_REQUEST,
			  "Malformed serial cursor must return 400");
	}

	void TestModifiedAfterDeltaAndCombinedAfter() {
		ClearInventoryTable();
		auto &db = StorageService()->InventoryDB();

		Check(db.CreateRecord(MakeTag("001122334410", 100)), "Failed to seed 4410");
		Check(db.CreateRecord(MakeTag("001122334420", 200)), "Failed to seed 4420");
		Check(db.CreateRecord(MakeTag("001122334430", 250)), "Failed to seed 4430");
		Check(db.CreateRecord(MakeTag("001122334440", 200)), "Failed to seed 4440");
		Check(db.CreateRecord(MakeTag("001122334450", 300)), "Failed to seed 4450");
		Check(db.CreateRecord(MakeTag("001122334460", 150)), "Failed to seed 4460");
		{
			Poco::Data::Session session = StorageService()->Pool().get();
			session << "UPDATE inventory SET modified = NULL WHERE serialnumber = '001122334460'",
				Poco::Data::Keywords::now;
		}

		// Delta filter: modifiedAfter=200 must return rows with modified >= 200 ordered by serialNumber ASC
		auto deltaAll = InvokeInventoryGet("/api/v1/inventory?modifiedAfter=200&serialOnly=true");
		Check(deltaAll.status == Poco::Net::HTTPResponse::HTTP_OK,
			  "modifiedAfter=200 must return 200");
		Check(ExtractSerials(deltaAll.body, true) ==
				  std::vector<std::string>(
					  {"001122334420", "001122334430", "001122334440", "001122334450"}),
			  "modifiedAfter=200 must return only records with modified >= 200");

		// Delta filter with countOnly=true
		auto deltaCount = InvokeInventoryGet("/api/v1/inventory?modifiedAfter=200&countOnly=true");
		Check(deltaCount.status == Poco::Net::HTTPResponse::HTTP_OK,
			  "modifiedAfter=200&countOnly=true must return 200");
		Check(deltaCount.body->getValue<uint64_t>("count") == 4,
			  "modifiedAfter=200&countOnly=true must return count=4");

		// Combined modifiedAfter + after keyset traversal with full taglist payload
		auto dp1 = InvokeInventoryGet("/api/v1/inventory?modifiedAfter=200&limit=2");
		Check(dp1.status == Poco::Net::HTTPResponse::HTTP_OK, "Delta page 1 must return 200");
		Check(ExtractSerials(dp1.body, false) ==
				  std::vector<std::string>({"001122334420", "001122334430"}),
			  "Delta page 1 must return 4420 and 4430");

		auto dp2 =
			InvokeInventoryGet("/api/v1/inventory?modifiedAfter=200&after=001122334430&limit=2");
		Check(dp2.status == Poco::Net::HTTPResponse::HTTP_OK, "Delta page 2 must return 200");
		Check(ExtractSerials(dp2.body, false) ==
				  std::vector<std::string>({"001122334440", "001122334450"}),
			  "Delta page 2 must return 4440 and 4450");

		auto dp3 =
			InvokeInventoryGet("/api/v1/inventory?modifiedAfter=200&after=001122334450&limit=2");
		Check(dp3.status == Poco::Net::HTTPResponse::HTTP_OK, "Delta page 3 must return 200");
		Check(ExtractSerials(dp3.body, false).empty(), "Delta page 3 must be empty");

		// modifiedAfter=0 returns all records
		auto deltaZero = InvokeInventoryGet("/api/v1/inventory?modifiedAfter=0&serialOnly=true");
		Check(deltaZero.status == Poco::Net::HTTPResponse::HTTP_OK,
			  "modifiedAfter=0 must return 200");
		Check(ExtractSerials(deltaZero.body, true).size() == 6,
		  "modifiedAfter=0 must include all records, including a legacy NULL timestamp");

		// Invalid modifiedAfter must return 400 Bad Request
		for (const auto &bad : {"/api/v1/inventory?modifiedAfter=abc",
								"/api/v1/inventory?modifiedAfter=-1",
								"/api/v1/inventory?modifiedAfter=",
								"/api/v1/inventory?modifiedAfter=9223372036854775808",
								"/api/v1/inventory?modifiedAfter=99999999999999999999999999"}) {
			auto res = InvokeInventoryGet(bad);
			Check(res.status == Poco::Net::HTTPResponse::HTTP_BAD_REQUEST,
				  std::string("Invalid modifiedAfter must return 400: ") + bad);
		}
	}

	void TestOffsetLimitAndFiltersCompatibility() {
		ClearInventoryTable();
		auto &db = StorageService()->InventoryDB();

		const std::string entA = "entity-a-uuid";
		const std::string entB = "entity-b-uuid";
		const std::string ven1 = "venue-1-uuid";

		auto first = MakeTag("001122334401", 100, entA, "", "alpha");
		auto second = MakeTag("001122334402", 200, entA, ven1, "charlie");
		first.subscriber = second.subscriber = "test-subscriber";
		Check(db.CreateRecord(first), "seed 01");
		Check(db.CreateRecord(second), "seed 02");
		Check(db.CreateRecord(MakeTag("001122334403", 300, entA, "", "bravo")), "seed 03");
		Check(db.CreateRecord(MakeTag("001122334404", 300, entB, "", "delta")), "seed 04");

		// Legacy offset/limit when after and modifiedAfter are omitted
		auto legacyPage = InvokeInventoryGet("/api/v1/inventory?offset=1&limit=2&serialOnly=true");
		Check(legacyPage.status == Poco::Net::HTTPResponse::HTTP_OK, "Legacy offset/limit must return 200");
		Check(ExtractSerials(legacyPage.body, true) ==
				  std::vector<std::string>({"001122334402", "001122334403"}),
			  "Legacy offset=1&limit=2 must return 2nd and 3rd serials");

		// Legacy custom orderBy when after is omitted
		auto customOrder = InvokeInventoryGet("/api/v1/inventory?orderBy=name:d&limit=2&serialOnly=true");
		Check(customOrder.status == Poco::Net::HTTPResponse::HTTP_OK, "Legacy orderBy=name:d must return 200");
		Check(ExtractSerials(customOrder.body, true) ==
				  std::vector<std::string>({"001122334404", "001122334402"}),
			  "Legacy orderBy=name:d must sort by name descending");

		// Legacy countOnly when after and modifiedAfter are omitted
		auto totalCount = InvokeInventoryGet("/api/v1/inventory?countOnly=true");
		Check(totalCount.status == Poco::Net::HTTPResponse::HTTP_OK, "Legacy countOnly must return 200");
		Check(totalCount.body->getValue<uint64_t>("count") == 4, "Legacy countOnly must return 4");

		auto subscriberList = InvokeInventoryGet(
			"/api/v1/inventory?subscriber=test-subscriber&offset=1&limit=1&countOnly=true&serialOnly=true");
		Check(subscriberList.status == Poco::Net::HTTPResponse::HTTP_OK &&
				  subscriberList.body->has("serialNumbers") &&
				  ExtractSerials(subscriberList.body, true).size() == 2,
			  "Legacy subscriber listing must retain its fixed first page and serialNumbers response");

		// Entity filter combined with modifiedAfter + after
		auto entDelta = InvokeInventoryGet(
			"/api/v1/inventory?entity=" + entA + "&modifiedAfter=200&after=001122334402&serialOnly=true");
		Check(entDelta.status == Poco::Net::HTTPResponse::HTTP_OK,
			  "entity + modifiedAfter + after must return 200");
		Check(ExtractSerials(entDelta.body, true) == std::vector<std::string>({"001122334403"}),
			  "entity + modifiedAfter + after must filter to entity A records after cursor");

		// Venue filter without delta/cursor
		auto venList = InvokeInventoryGet("/api/v1/inventory?venue=" + ven1 + "&serialOnly=true");
		Check(venList.status == Poco::Net::HTTPResponse::HTTP_OK, "venue filter must return 200");
		Check(ExtractSerials(venList.body, true) == std::vector<std::string>({"001122334402"}),
			  "venue filter must return only matching venue record");

		// Incompatible orderBy with after must return 400; compatible serialNumber:a must return 200
		auto badOrder1 = InvokeInventoryGet("/api/v1/inventory?after=001122334401&orderBy=name:a");
		Check(badOrder1.status == Poco::Net::HTTPResponse::HTTP_BAD_REQUEST,
			  "after with orderBy=name:a must return 400");
		auto badOrder2 =
			InvokeInventoryGet("/api/v1/inventory?after=001122334401&orderBy=serialNumber:d");
		Check(badOrder2.status == Poco::Net::HTTPResponse::HTTP_BAD_REQUEST,
			  "after with orderBy=serialNumber:d must return 400");
		auto goodOrder = InvokeInventoryGet(
			"/api/v1/inventory?after=001122334401&orderBy=serialNumber:a&limit=2&serialOnly=true");
		Check(goodOrder.status == Poco::Net::HTTPResponse::HTTP_OK,
			  "after with orderBy=serialNumber:a must return 200");
		Check(ExtractSerials(goodOrder.body, true) ==
				  std::vector<std::string>({"001122334402", "001122334403"}),
			  "after with orderBy=serialNumber:a must return ordered page");
	}

	void TestScopedNonRootDeltaAndAfter() {
		ClearInventoryTable();

		auto &invDb = StorageService()->InventoryDB();
		auto &entDb = StorageService()->EntityDB();
		auto &polDb = StorageService()->PolicyDB();
		auto &roleDb = StorageService()->RolesDB();

		const std::string entAllowed = "scoped-ent-allowed";
		const std::string entOther = "scoped-ent-other";
		const std::string userId = "scoped-user-1";
		const std::string policyId = "scoped-policy-inv-read";
		const std::string roleId = "scoped-role-inv-read";

		ProvObjects::Entity eAllowed;
		eAllowed.info.id = entAllowed;
		eAllowed.info.name = "Allowed Entity";
		eAllowed.info.created = eAllowed.info.modified = 100;
		eAllowed.parent = EntityDB::RootUUID();
		entDb.DeleteRecord("id", entAllowed);
		Check(entDb.CreateRecord(eAllowed), "Failed to create allowed entity");

		ProvObjects::Entity eOther;
		eOther.info.id = entOther;
		eOther.info.name = "Other Entity";
		eOther.info.created = eOther.info.modified = 100;
		eOther.parent = EntityDB::RootUUID();
		entDb.DeleteRecord("id", entOther);
		Check(entDb.CreateRecord(eOther), "Failed to create other entity");

		ProvObjects::ManagementPolicy pol;
		pol.info.id = policyId;
		pol.info.name = "Inventory Read";
		pol.info.created = pol.info.modified = 100;
		pol.entries.push_back(ProvObjects::ManagementPolicyEntry{
			.users = {}, .resources = {"inventory"}, .access = {"READ"}, .policy = ""});
		polDb.DeleteRecord("id", policyId);
		Check(polDb.CreateRecord(pol), "Failed to create scoped policy");

		ProvObjects::ManagementRole role;
		role.info.id = roleId;
		role.info.name = "Entity Inventory Reader";
		role.info.created = role.info.modified = 100;
		role.managementPolicy = policyId;
		role.users = {userId};
		role.entity = entAllowed;
		roleDb.DeleteRecord("id", roleId);
		Check(roleDb.CreateRecord(role), "Failed to create scoped role");

		Check(invDb.CreateRecord(MakeTag("001122335501", 100, entAllowed)), "seed 5501");
		Check(invDb.CreateRecord(MakeTag("001122335502", 200, entAllowed)), "seed 5502");
		Check(invDb.CreateRecord(MakeTag("001122335503", 300, entOther)), "seed 5503");
		Check(invDb.CreateRecord(MakeTag("001122335504", 350, entAllowed)), "seed 5504");

		gMockTokenValid = true;
		gMockTokenUserInfo = SecurityObjects::UserInfoAndPolicy{};
		gMockTokenUserInfo.userinfo.id = userId;
		gMockTokenUserInfo.userinfo.email = "scoped@example.com";
		gMockTokenUserInfo.userinfo.userRole = SecurityObjects::ADMIN;

		auto cnt = InvokeInventoryGet("/api/v1/inventory?modifiedAfter=200&countOnly=true", false,
									  "scoped-token");
		Check(cnt.status == Poco::Net::HTTPResponse::HTTP_OK, "Scoped countOnly must return 200");
		Check(cnt.body->getValue<uint64_t>("count") == 2,
			  "Scoped countOnly with modifiedAfter=200 must exclude entOther and old records");

		auto p1 = InvokeInventoryGet("/api/v1/inventory?modifiedAfter=200&limit=1&serialOnly=true",
									 false, "scoped-token");
		Check(p1.status == Poco::Net::HTTPResponse::HTTP_OK, "Scoped page 1 must return 200");
		Check(ExtractSerials(p1.body, true) == std::vector<std::string>({"001122335502"}),
			  "Scoped page 1 must return 5502");

		auto p2 = InvokeInventoryGet(
			"/api/v1/inventory?modifiedAfter=200&after=001122335502&limit=1&serialOnly=true", false,
			"scoped-token");
		Check(p2.status == Poco::Net::HTTPResponse::HTTP_OK, "Scoped page 2 must return 200");
		Check(ExtractSerials(p2.body, true) == std::vector<std::string>({"001122335504"}),
			  "Scoped page 2 must return 5504 and skip entOther 5503");

		// A global inventory read role can authorize a listing without assigning
		// any visible entities or venues.
		role.entity.clear();
		Check(roleDb.UpdateRecord("id", roleId, role), "Create a global read role");
		for (const std::string query : {"countOnly=true", "countOnly=true&serialOnly=true"}) {
			auto empty = InvokeInventoryGet("/api/v1/inventory?" + query, false, "scoped-token");
			Check(empty.status == Poco::Net::HTTPResponse::HTTP_OK &&
					  empty.body->getValue<uint64_t>("count") == 0,
				  "An authorized empty scope returns a numeric zero count");
		}
		auto emptyList = InvokeInventoryGet("/api/v1/inventory", false, "scoped-token");
		auto emptySerials = InvokeInventoryGet("/api/v1/inventory?serialOnly=true", false, "scoped-token");
		Check(ExtractSerials(emptyList.body, false).empty() &&
				  ExtractSerials(emptySerials.body, true).empty(), "Empty lists retain their existing fields");

		auto session = StorageService()->Pool().get();
		for (const std::string table : {"roles", "policies"}) {
			session << "ALTER TABLE " + table + " RENAME TO failed_lookup", Poco::Data::Keywords::now;
			auto failed = InvokeInventoryGet("/api/v1/inventory?countOnly=true", false, "scoped-token");
			session << "ALTER TABLE failed_lookup RENAME TO " + table, Poco::Data::Keywords::now;
			Check(failed.status == Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR,
				  "Failed role or policy reads must fail closed with 500");
		}

		gMockTokenValid = false;
	}

	void TestKeysetCanonicalizesCursor() {
		ClearInventoryTable();
		auto &db = StorageService()->InventoryDB();
		Check(db.CreateRecord(MakeTag("aabb00000001", 100)), "Seed first cursor record");
		Check(db.CreateRecord(MakeTag("aabb00000002", 100)), "Seed second cursor record");
		auto page = InvokeInventoryGet("/api/v1/inventory?after=AABB00000001&limit=1&serialOnly=true");
		Check(page.status == Poco::Net::HTTPResponse::HTTP_OK &&
				  ExtractSerials(page.body, true) == std::vector<std::string>{"aabb00000002"},
			  "Uppercase cursor must resume after the canonical lowercase serial");
	}

	void TestInventoryQueryFailure() {
		auto session = StorageService()->Pool().get();
		session << "ALTER TABLE inventory RENAME TO inventory_unavailable", Poco::Data::Keywords::now;
		for (const std::string query : {"limit=2", "countOnly=true", "offset=1&limit=2",
									   "after=&limit=2", "modifiedAfter=100", "subscriber=test",
									   "select=001122335501"}) {
			auto result = InvokeInventoryGet("/api/v1/inventory?" + query);
			Check(result.status == Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR,
				  "Inventory database failure must return 500 for " + query);
		}
		session << "ALTER TABLE inventory_unavailable RENAME TO inventory", Poco::Data::Keywords::now;
		Check(InvokeInventoryGet("/api/v1/inventory?limit=2").status ==
				  Poco::Net::HTTPResponse::HTTP_OK, "Inventory must recover after the database recovers");
	}

	void TestSerialNumberSearch() {
		ClearInventoryTable();
		auto runSearch = [](const std::string &uri, const std::string &body = "",
							const std::string &transferEncoding = "",
							const std::string &contentType = "application/json") {
			MockHTTPServerResponse resp;
			MockHTTPServerRequest req(resp);
			req.setMethod(Poco::Net::HTTPRequest::HTTP_GET);
			req.setURI(uri);
			req.set("Authorization", "Bearer test-token");
			if (!body.empty()) {
				req.setBody(body);
				if (!contentType.empty())
					req.setContentType(contentType);
			}
			if (!transferEncoding.empty()) {
				req.set("Transfer-Encoding", transferEncoding);
			}
			RESTAPIHandler::BindingMap bindings;
			RESTAPI_GenericServerAccounting server;
			RESTAPI_serial_number_search_handler handler(bindings, Poco::Logger::root(), server, 1, false);
			handler.handleRequest(req, resp);
			std::vector<std::string> sns;
			if (resp.getStatus() == Poco::Net::HTTPResponse::HTTP_OK && !resp.Body().empty()) {
				Poco::JSON::Parser parser;
				auto obj = parser.parse(resp.Body()).extract<Poco::JSON::Object::Ptr>();
				if (auto arr = obj->getArray("serialNumbers")) {
					for (std::size_t i = 0; i < arr->size(); ++i)
						sns.push_back(arr->getElement<std::string>(i));
				}
			} else if (resp.getStatus() != Poco::Net::HTTPResponse::HTTP_OK) {
				Check(resp.Body().find("serialNumbers") == std::string::npos,
					  "rejected request must not return serialNumbers");
			}
			return std::make_pair(static_cast<int>(resp.getStatus()), sns);
		};

		ProvObjects::Entity entAllowed, entOther, entOp1, entOp2;
		entAllowed.info.id = "sn-ent-allowed";
		entAllowed.info.name = "SN Allowed";
		entAllowed.venues = {"sn-ven-allowed", "sn-ven-denied"};
		entOther.info.id = "sn-ent-other";
		entOther.info.name = "SN Other";
		entOp1.info.id = "sn-op1-ent";
		entOp1.info.name = "SN Op1 Ent";
		entOp2.info.id = "sn-op2-ent";
		entOp2.info.name = "SN Op2 Ent";
		Check(StorageService()->EntityDB().CreateRecord(entAllowed), "create sn-ent-allowed");
		Check(StorageService()->EntityDB().CreateRecord(entOther), "create sn-ent-other");
		Check(StorageService()->EntityDB().CreateRecord(entOp1), "create sn-op1-ent");
		Check(StorageService()->EntityDB().CreateRecord(entOp2), "create sn-op2-ent");

		ProvObjects::Venue venAllowed, venDenied;
		venAllowed.info.id = "sn-ven-allowed";
		venAllowed.info.name = "SN Allowed Ven";
		venAllowed.entity = "sn-ent-allowed";
		venDenied.info.id = "sn-ven-denied";
		venDenied.info.name = "SN Denied Ven";
		venDenied.entity = "sn-ent-allowed";
		Check(StorageService()->VenueDB().CreateRecord(venAllowed), "create sn-ven-allowed");
		Check(StorageService()->VenueDB().CreateRecord(venDenied), "create sn-ven-denied");

		ProvObjects::Operator op1, op2;
		op1.info.id = "sn-op-1";
		op1.info.name = "SN Op 1";
		op1.entityId = "sn-op1-ent";
		op2.info.id = "sn-op-2";
		op2.info.name = "SN Op 2";
		op2.entityId = "sn-op2-ent";
		Check(StorageService()->OperatorDB().CreateRecord(op1), "create sn-op-1");
		Check(StorageService()->OperatorDB().CreateRecord(op2), "create sn-op-2");

		auto addInv = [](const std::string &sn, const std::string &ent, const std::string &ven) {
			ProvObjects::InventoryTag tag;
			tag.info.id = sn;
			tag.info.name = sn;
			tag.serialNumber = sn;
			tag.entity = ent;
			tag.venue = ven;
			tag.deviceType = "edgecore_eap101";
			tag.devClass = "any";
			Check(StorageService()->InventoryDB().CreateRecord(tag), "create inv " + sn);
		};
		addInv("aabbcc112233", "sn-ent-allowed", "");
		addInv("AABBDD112233", "sn-ent-allowed", "sn-ven-allowed");
		addInv("aabbee998877", "sn-ent-allowed", "sn-ven-denied");
		addInv("aabbff445566", "sn-ent-other", "");
		for (int i = 0; i < 55; ++i) {
			char buf[32];
			std::snprintf(buf, sizeof(buf), "deadbeef%04x", i);
			addInv(buf, "sn-ent-other", "");
		}

		auto addSub = [](const std::string &sn, const std::string &opId, const std::string &subId) {
			ProvObjects::SubscriberDevice dev;
			dev.info.id = sn;
			dev.info.name = sn;
			dev.serialNumber = sn;
			dev.operatorId = opId;
			dev.subscriberId = subId;
			dev.deviceType = "edgecore_eap101";
			Check(StorageService()->SubscriberDeviceDB().CreateRecord(dev), "create sub " + sn);
		};
		addSub("112233aabbcc", "sn-op-1", "sub-1");
		addSub("112233ddeeff", "sn-op-1", "sub-2");
		addSub("112233998877", "sn-op-2", "sub-3");

		ProvObjects::ManagementPolicy polInvOnly, polSubOnly, polDeny;
		polInvOnly.info.id = "sn-pol-inv";
		polInvOnly.info.name = "SN Inv Only";
		polInvOnly.entries = {ProvObjects::ManagementPolicyEntry{{}, {"inventory"}, {"READ"}}};
		polSubOnly.info.id = "sn-pol-sub";
		polSubOnly.info.name = "SN Sub Only";
		polSubOnly.entries = {ProvObjects::ManagementPolicyEntry{{}, {"subscriberDevice"}, {"READ"}}};
		polDeny.info.id = "sn-pol-deny";
		polDeny.info.name = "SN Deny";
		polDeny.entries = {ProvObjects::ManagementPolicyEntry{{}, {"inventory"}, {"!READ"}}};
		Check(StorageService()->PolicyDB().CreateRecord(polInvOnly), "create sn-pol-inv");
		Check(StorageService()->PolicyDB().CreateRecord(polSubOnly), "create sn-pol-sub");
		Check(StorageService()->PolicyDB().CreateRecord(polDeny), "create sn-pol-deny");

		ProvObjects::ManagementRole r1, r2, r3, r4;
		r1.info.id = "sn-role-inv";
		r1.info.name = "SN Role Inv";
		r1.entity = "sn-ent-allowed";
		r1.managementPolicy = "sn-pol-inv";
		r1.users = {"sn-user-inv"};
		r2.info.id = "sn-role-deny";
		r2.info.name = "SN Role Deny";
		r2.venue = "sn-ven-denied";
		r2.managementPolicy = "sn-pol-deny";
		r2.users = {"sn-user-inv"};
		r3.info.id = "sn-role-sub";
		r3.info.name = "SN Role Sub";
		r3.entity = "sn-op1-ent";
		r3.managementPolicy = "sn-pol-sub";
		r3.users = {"sn-user-sub"};
		r4.info.id = "sn-role-ven";
		r4.info.name = "SN Role Ven";
		r4.venue = "sn-ven-allowed";
		r4.managementPolicy = "sn-pol-inv";
		r4.users = {"sn-user-ven"};
		Check(StorageService()->RolesDB().CreateRecord(r1), "create sn-role-inv");
		Check(StorageService()->RolesDB().CreateRecord(r2), "create sn-role-deny");
		Check(StorageService()->RolesDB().CreateRecord(r3), "create sn-role-sub");
		Check(StorageService()->RolesDB().CreateRecord(r4), "create sn-role-ven");

		// 1. Search functionality (ROOT)
		gMockTokenValid = true;
		gMockTokenUserInfo = {};
		gMockTokenUserInfo.userinfo.id = "sn-root";
		gMockTokenUserInfo.userinfo.userRole = SecurityObjects::ROOT;

		auto [stPrefix, snsPrefix] = runSearch("/api/v1/serialNumberSearch?search=AABB");
		Check(stPrefix == 200 && snsPrefix.size() == 4, "prefix AABB -> 200 with 4 matches");
		auto [stSuffix, snsSuffix] = runSearch("/api/v1/serialNumberSearch?search=*2233");
		Check(stSuffix == 200 && snsSuffix.size() == 2, "suffix *2233 -> 200 with 2 matches");
		auto [stEmpty, snsEmpty] = runSearch("/api/v1/serialNumberSearch?search=9999");
		Check(stEmpty == 200 && snsEmpty.empty(), "no matches -> 200 empty array");
		auto [stLimit, snsLimit] = runSearch("/api/v1/serialNumberSearch?search=deadbeef");
		Check(stLimit == 200 && snsLimit.size() == 50, "server-side limit -> 50");

		// 2. Input validation
		Check(runSearch("/api/v1/serialNumberSearch").first == 400, "missing search -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=a").first == 400, "1 char -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=*a").first == 400, "* + 1 char -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=0123456789abcdef0123456789abcde").first == 400, "31 chars -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=aa-bb").first == 400, "hyphen -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=aa*bb").first == 400, "mid wildcard -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=**aa").first == 400, "double wildcard -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=aa&operatorId=").first == 400, "empty operatorId -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=aa&operatorId=sn-op-1&operatorId=sn-op-2").first == 400, "dup operatorId -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=112233&operatorId=sn-op-1&entity=sn-ent-allowed").first == 400,
			  "conflicting entity query param -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=112233&operatorId=sn-op-1&venue=sn-ven-allowed").first == 400,
			  "conflicting venue query param -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=aabb", R"({"entity":"sn-ent-allowed"})").first == 400,
			  "GET with JSON entity body -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=aabb", R"({"venue":"sn-ven-allowed"})").first == 400,
			  "GET with JSON venue body -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=aabb", "not-json", "", "text/plain").first == 400,
			  "GET with non-JSON body -> 400");
		Check(runSearch("/api/v1/serialNumberSearch?search=aabb", "", "chunked").first == 400,
			  "GET with Transfer-Encoding -> 400");

		// 3. RBAC isolation
		gMockTokenUserInfo.userinfo.id = "sn-user-inv";
		gMockTokenUserInfo.userinfo.userRole = SecurityObjects::ADMIN;
		auto [stInv, snsInv] = runSearch("/api/v1/serialNumberSearch?search=aabb");
		Check(stInv == 200 && snsInv == std::vector<std::string>({"aabbcc112233", "AABBDD112233"}),
			  "inv-only user sees exact scoped devices (ven-denied & ent-other excluded)");
		Check(runSearch("/api/v1/serialNumberSearch?search=112233&operatorId=sn-op-1").first == 403, "inv-only user operator search -> 403");

		gMockTokenUserInfo.userinfo.id = "sn-user-ven";
		auto [stVen, snsVen] = runSearch("/api/v1/serialNumberSearch?search=aabb");
		Check(stVen == 200 && snsVen == std::vector<std::string>({"AABBDD112233"}),
			  "venue-only user sees exact venue device only");

		gMockTokenUserInfo.userinfo.id = "sn-user-sub";
		auto [stSubOp1, snsSubOp1] = runSearch("/api/v1/serialNumberSearch?search=112233&operatorId=sn-op-1");
		Check(stSubOp1 == 200 && snsSubOp1 == std::vector<std::string>({"112233aabbcc", "112233ddeeff"}),
			  "sub-only user sees exact sn-op-1 devices across subscribers");
		Check(runSearch("/api/v1/serialNumberSearch?search=112233&operatorId=sn-op-2").first == 403, "sub-only user sn-op-2 -> 403");
		Check(runSearch("/api/v1/serialNumberSearch?search=aabb").first == 403, "sub-only user inventory -> 403");

		gMockTokenUserInfo.userinfo.id = "sn-subscriber";
		gMockTokenUserInfo.userinfo.userRole = SecurityObjects::SUBSCRIBER;
		Check(runSearch("/api/v1/serialNumberSearch?search=aabb").first == 403, "subscriber principal -> 403");

		// 4. Database failure propagation
		gMockTokenUserInfo.userinfo.id = "sn-root";
		gMockTokenUserInfo.userinfo.userRole = SecurityObjects::ROOT;
		auto session = StorageService()->Pool().get();
		session << "ALTER TABLE inventory RENAME TO inventory_unavailable", Poco::Data::Keywords::now;
		Check(runSearch("/api/v1/serialNumberSearch?search=aabb").first == 500, "db failure -> 500");
		Check(runSearch("/api/v1/serialNumberSearch?search=aabb", R"({"entity":"sn-ent-allowed"})").first == 400,
			  "rejected GET body must not invoke inventory search");
		session << "ALTER TABLE inventory_unavailable RENAME TO inventory", Poco::Data::Keywords::now;
		Check(runSearch("/api/v1/serialNumberSearch?search=aabb").first == 200, "db recovery -> 200");

		session << "ALTER TABLE sub_devices4 RENAME TO sub_devices4_unavailable", Poco::Data::Keywords::now;
		Check(runSearch("/api/v1/serialNumberSearch?search=112233&operatorId=sn-op-1").first == 500,
			  "subscriber-device database failure -> 500");
		Check(runSearch("/api/v1/serialNumberSearch?search=112233&operatorId=sn-op-1&entity=sn-ent-allowed").first == 400,
			  "rejected conflicting query must not invoke subscriber-device search");
		session << "ALTER TABLE sub_devices4_unavailable RENAME TO sub_devices4", Poco::Data::Keywords::now;
		Check(runSearch("/api/v1/serialNumberSearch?search=112233&operatorId=sn-op-1").first == 200,
			  "subscriber-device database recovery -> 200");
	}

	void TestGetRRMDeviceList() {
		ClearInventoryTable();
		gMockRrmDefault = "no";
		struct HookGuard {
			~HookGuard() { OpenWifi::SetRrmPageHookForTesting(nullptr); }
		} hookGuard;

		Types::UUIDvec_t list;
		Check(StorageService()->InventoryDB().GetRRMDeviceList(list, ORM::ReadErrors::Propagate) &&
				  list.empty(),
			  "empty inventory -> empty RRM list");

		ProvObjects::Entity ent;
		ent.info.id = "rrm-ent";
		ent.info.name = "RRM Ent";
		ent.deviceRules.rrm = "yes";
		Check(StorageService()->EntityDB().CreateRecord(ent), "create rrm-ent");

		ProvObjects::Venue ven;
		ven.info.id = "rrm-ven";
		ven.info.name = "RRM Ven";
		ven.entity = "rrm-ent";
		ven.deviceRules.rrm = "yes";
		Check(StorageService()->VenueDB().CreateRecord(ven), "create rrm-ven");

		auto addRrmInv = [](const std::string &sn, const std::string &rrm,
							const std::string &entId = "", const std::string &venId = "") {
			ProvObjects::InventoryTag tag;
			tag.info.id = sn;
			tag.info.name = sn;
			tag.serialNumber = sn;
			tag.entity = entId;
			tag.venue = venId;
			tag.deviceType = "edgecore_eap101";
			tag.devClass = "any";
			tag.deviceRules.rrm = rrm;
			Check(StorageService()->InventoryDB().CreateRecord(tag), "create rrm inv " + sn);
		};

		// Global default rrm.default is "no", different from parent venue/entity "yes":
		// - explicit "yes" -> included (lowercased)
		// - explicit "no" -> excluded
		// - unresolved "inherit" -> falls back to global default "no" -> excluded
		// - venue "inherit" (venue rrm="yes") -> venue overrides global default -> included
		// - entity "inherit" (venue="", entity="rrm-ent") -> excluded due to pre-existing
		//   InventoryDB::EvaluateDeviceRules() passing T.venue instead of T.entity to EntityDB
		addRrmInv("AA0000000001", "yes");
		addRrmInv("aa0000000002", "no");
		addRrmInv("aa0000000003", "inherit");
		addRrmInv("AA0000000004", "inherit", "rrm-ent", "rrm-ven");
		addRrmInv("aa0000000005", "inherit", "rrm-ent", "");

		// Seed 105 mixed-case devices across 50-row boundaries (eligible & excluded on both sides)
		std::vector<std::string> expected{"aa0000000001", "aa0000000004"};
		for (int i = 0; i < 105; ++i) {
			char buf[32];
			std::snprintf(buf, sizeof(buf), "BB%010X", i);
			const bool eligible = (i % 2 == 0);
			addRrmInv(buf, eligible ? "yes" : "no");
			if (eligible)
				expected.push_back(Poco::toLower(std::string(buf)));
		}
		std::sort(expected.begin(), expected.end());

		list.clear();
		Check(StorageService()->InventoryDB().GetRRMDeviceList(list, ORM::ReadErrors::Propagate),
			  "GetRRMDeviceList across 101+ devices must succeed");
		Check(list == expected,
			  "GetRRMDeviceList must return complete sorted, lowercased, deduplicated eligible serials");

		// Deterministic later-page database failure after page 0 succeeds (via test-only hook)
		auto session = StorageService()->Pool().get();
		bool injectedFailure = false;
		OpenWifi::SetRrmPageHookForTesting([&](std::size_t page) {
			if (page == 1 && !injectedFailure) {
				injectedFailure = true;
				session << "ALTER TABLE inventory RENAME TO inventory_unavailable",
					Poco::Data::Keywords::now;
			}
		});
		list = {"sentinel"};
		bool threw = false;
		try {
			StorageService()->InventoryDB().GetRRMDeviceList(list, ORM::ReadErrors::Propagate);
		} catch (const ORM::ReadFailure &) {
			threw = true;
		}
		OpenWifi::SetRrmPageHookForTesting(nullptr);
		session << "ALTER TABLE inventory_unavailable RENAME TO inventory", Poco::Data::Keywords::now;
		Check(injectedFailure, "later-page failure hook must have fired on page 1");
		Check(threw, "later-page ReadErrors::Propagate failure must throw ORM::ReadFailure");
		Check(list == Types::UUIDvec_t{"sentinel"},
			  "failed GetRRMDeviceList must not append partial results");

		list.clear();
		Check(StorageService()->InventoryDB().GetRRMDeviceList(list, ORM::ReadErrors::Propagate) &&
				  list == expected,
			  "GetRRMDeviceList must recover after DB recovery");

		// Deterministic mutation-between-pages (F3):
		// Keyset cursor after page 0 is BB000000002F (2 "AA..." + 48 "BB..." rows).
		// On page 1: delete pre-cursor excluded row BB0000000001, insert pre-cursor eligible
		// row AA0000000000 (not seen by this scan), and insert post-cursor eligible row
		// cc0000000002 (included on a later page). Continuously eligible devices—including
		// boundary-eligible BB0000000030—are neither skipped nor duplicated.
		bool mutated = false;
		OpenWifi::SetRrmPageHookForTesting([&](std::size_t page) {
			if (page == 1 && !mutated) {
				mutated = true;
				StorageService()->InventoryDB().DeleteRecord("serialNumber", "BB0000000001");
				addRrmInv("AA0000000000", "yes");
				addRrmInv("cc0000000002", "yes");
			}
		});
		list.clear();
		Check(StorageService()->InventoryDB().GetRRMDeviceList(list, ORM::ReadErrors::Propagate),
			  "GetRRMDeviceList with mutation between pages must succeed");
		OpenWifi::SetRrmPageHookForTesting(nullptr);
		Check(mutated, "mutation hook must have executed on page 1");
		expected.push_back("cc0000000002");
		std::sort(expected.begin(), expected.end());
		Check(list == expected,
			  "continuously eligible devices must not be skipped or duplicated; pre-cursor insert excluded and post-cursor insert included");
		Check(std::count(list.begin(), list.end(), "bb0000000030") == 1,
			  "boundary-eligible device bb0000000030 must appear exactly once");
	}

	void TestGetDevicesForVenueErrorPropagation() {
		ClearInventoryTable();
		std::vector<std::string> serials;
		Check(StorageService()->InventoryDB().GetDevicesForVenue("empty-venue-id", serials) &&
				  serials.empty(),
			  "empty venue must return true with empty serial list");

		ProvObjects::InventoryTag tag;
		tag.info.id = "venue-dev-1";
		tag.info.name = "venue-dev-1";
		tag.serialNumber = "cc0000000001";
		tag.venue = "venue-read-test";
		tag.deviceType = "edgecore_eap101";
		tag.devClass = "any";
		Check(StorageService()->InventoryDB().CreateRecord(tag), "create venue device");

		serials.clear();
		Check(StorageService()->InventoryDB().GetDevicesForVenue("venue-read-test", serials) &&
				  serials == std::vector<std::string>{"cc0000000001"},
			  "GetDevicesForVenue must return seeded venue device");

		auto session = StorageService()->Pool().get();
		session << "ALTER TABLE inventory RENAME TO inventory_unavailable", Poco::Data::Keywords::now;
		const bool ok =
			StorageService()->InventoryDB().GetDevicesForVenue("venue-read-test", serials);
		session << "ALTER TABLE inventory_unavailable RENAME TO inventory", Poco::Data::Keywords::now;
		Check(!ok && serials.empty(),
			  "GetDevicesForVenue must return false and clear partial results on read failure");
	}

} // namespace

int main() {
	gTestDataDir = Poco::TemporaryFile::tempName();
	std::filesystem::create_directories(gTestDataDir);

	Check(StorageService()->Start() == 0, "StorageService must start on SQLite");

	int exitCode = EXIT_SUCCESS;
	try {
		TestCompositeModifiedSerialIndex();
		TestKeysetAfterPagination();
		TestModifiedAfterDeltaAndCombinedAfter();
		TestOffsetLimitAndFiltersCompatibility();
		TestScopedNonRootDeltaAndAfter();
		TestKeysetCanonicalizesCursor();
		TestInventoryQueryFailure();
		TestSerialNumberSearch();
		TestGetRRMDeviceList();
		TestGetDevicesForVenueErrorPropagation();
	} catch (const std::exception &e) {
		std::cerr << "TEST FAILURE: " << e.what() << '\n';
		exitCode = EXIT_FAILURE;
	}

	StorageService()->Stop();
	std::filesystem::remove_all(gTestDataDir);
	if (exitCode == EXIT_SUCCESS) {
		std::cout << "InventoryList_test passed.\n";
	}
	return exitCode;
}
