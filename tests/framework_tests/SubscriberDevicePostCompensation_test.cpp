// SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "Poco/JSON/Object.h"
#include "Poco/JSON/Parser.h"
#include "Poco/Logger.h"
#include "Poco/Net/HTTPClientSession.h"
#include "Poco/Net/HTTPRequest.h"
#include "Poco/Net/HTTPRequestHandler.h"
#include "Poco/Net/HTTPRequestHandlerFactory.h"
#include "Poco/Net/HTTPResponse.h"
#include "Poco/Net/HTTPServer.h"
#include "Poco/Net/HTTPServerParams.h"
#include "Poco/Net/HTTPServerRequest.h"
#include "Poco/Net/HTTPServerResponse.h"
#include "Poco/Net/ServerSocket.h"
#include "Poco/NullChannel.h"
#include "Poco/StreamCopier.h"
#include "Poco/UUIDGenerator.h"
#include "Poco/Util/Application.h"

#include "RESTAPI/RESTAPI_sub_devices_handler.h"
#include "SerialNumberCache.h"
#include "StorageService.h"
#include "framework/AuthClient.h"
#include "framework/ConfigurationValidator.h"
#include "framework/KafkaManager.h"
#include "framework/MicroServiceFuncs.h"
#include "framework/MicroServiceNames.h"
#include "framework/RESTAPI_GenericServerAccounting.h"
#include "sdks/SDK_analytics.h"
#include "sdks/SDK_gw.h"

namespace {
	std::string gTestDbFilename;
	std::string gMockServiceUrl;
	std::string gActiveUserId = "root-user";
	OpenWifi::SecurityObjects::USER_ROLE gActiveUserRole = OpenWifi::SecurityObjects::ROOT;

	struct MockRequestRecord {
		std::string method;
		std::string uri;
		std::string body;
		std::string authorization;
		std::string apiKey;
		std::string internalName;
	};

	struct MockBackendState {
		std::mutex mutex;
		Poco::Net::HTTPResponse::HTTPStatus statusCode = Poco::Net::HTTPResponse::HTTP_OK;
		bool deviceConnected = true;

		Poco::Net::HTTPResponse::HTTPStatus startBoardStatus = Poco::Net::HTTPResponse::HTTP_OK;
		std::string nextBoardId = "board-001";

		Poco::Net::HTTPResponse::HTTPStatus stopBoardStatus = Poco::Net::HTTPResponse::HTTP_OK;
		std::vector<Poco::Net::HTTPResponse::HTTPStatus> setSubscriberStatuses;

		Poco::Net::HTTPResponse::HTTPStatus configureStatus = Poco::Net::HTTPResponse::HTTP_OK;
		std::string configureResponseJson = R"({"UUID":"cmd-ok","status":"completed","errorCode":0})";

		Poco::Net::HTTPResponse::HTTPStatus deleteCommandStatus = Poco::Net::HTTPResponse::HTTP_OK;

		std::vector<MockRequestRecord> requests;
		std::vector<std::string> setSubscriberCalls;
		std::vector<std::string> setSubscriberAuths;
		std::vector<std::string> deletedCommands;
		std::vector<std::string> stoppedBoards;

		void reset() {
			std::lock_guard<std::mutex> lock(mutex);
			statusCode = Poco::Net::HTTPResponse::HTTP_OK;
			deviceConnected = true;
			startBoardStatus = Poco::Net::HTTPResponse::HTTP_OK;
			nextBoardId = "board-001";
			stopBoardStatus = Poco::Net::HTTPResponse::HTTP_OK;
			setSubscriberStatuses.clear();
			configureStatus = Poco::Net::HTTPResponse::HTTP_OK;
			configureResponseJson = R"({"UUID":"cmd-ok","status":"completed","errorCode":0})";
			deleteCommandStatus = Poco::Net::HTTPResponse::HTTP_OK;
			requests.clear();
			setSubscriberCalls.clear();
			setSubscriberAuths.clear();
			deletedCommands.clear();
			stoppedBoards.clear();
		}
	};

	MockBackendState gMockState;

	class MockServiceHandler : public Poco::Net::HTTPRequestHandler {
	  public:
		void handleRequest(Poco::Net::HTTPServerRequest &req,
						   Poco::Net::HTTPServerResponse &resp) override {
			std::string reqBody;
			Poco::StreamCopier::copyToString(req.stream(), reqBody);

			const std::string method = req.getMethod();
			const std::string uri = req.getURI();
			const std::string auth = req.has("Authorization") ? req.get("Authorization") : "";
			const std::string apiKey = req.has("X-API-KEY") ? req.get("X-API-KEY") : "";
			const std::string internalName =
				req.has("X-INTERNAL-NAME") ? req.get("X-INTERNAL-NAME") : "";

			resp.setContentType("application/json");

			auto sendJson = [&](Poco::Net::HTTPResponse::HTTPStatus st, const std::string &json) {
				resp.setStatus(st);
				resp.setContentLength(static_cast<std::streamsize>(json.size()));
				auto &out = resp.send();
				out << json;
			};

			if (method == "GET" && uri.rfind("/api/v1/subuser/", 0) == 0) {
				const std::string subBody = R"({"id":"sub-1","email":"sub1@example.com"})";
				resp.setStatus(Poco::Net::HTTPResponse::HTTP_OK);
				resp.setContentLength(static_cast<std::streamsize>(subBody.size()));
				auto &out = resp.send();
				out << subBody;
				return;
			}

			std::lock_guard<std::mutex> lock(gMockState.mutex);
			gMockState.requests.push_back(
				MockRequestRecord{method, uri, reqBody, auth, apiKey, internalName});

			if (method == "GET" && uri.rfind("/api/v1/device/", 0) == 0 &&
				uri.find("/status") != std::string::npos) {
				if (gMockState.statusCode != Poco::Net::HTTPResponse::HTTP_OK) {
					return sendJson(gMockState.statusCode, R"({"ErrorCode":500})");
				}
				return sendJson(Poco::Net::HTTPResponse::HTTP_OK,
								std::string(R"({"serialNumber":"dev","connected":)") +
									(gMockState.deviceConnected ? "true}" : "false}"));
			}

			if (method == "POST" && uri == "/api/v1/board/0") {
				if (gMockState.startBoardStatus != Poco::Net::HTTPResponse::HTTP_OK) {
					return sendJson(gMockState.startBoardStatus, R"({"ErrorCode":500})");
				}
				return sendJson(Poco::Net::HTTPResponse::HTTP_OK,
								R"({"id":")" + gMockState.nextBoardId + R"("})");
			}

			if (method == "DELETE" && uri.rfind("/api/v1/board/", 0) == 0) {
				const auto boardId = uri.substr(std::string("/api/v1/board/").size());
				gMockState.stoppedBoards.push_back(boardId);
				return sendJson(gMockState.stopBoardStatus, "{}");
			}

			if (method == "PUT" && uri.rfind("/api/v1/device/", 0) == 0) {
				std::string subValue;
				if (!reqBody.empty()) {
					Poco::JSON::Parser parser;
					auto obj = parser.parse(reqBody).extract<Poco::JSON::Object::Ptr>();
					if (obj && obj->has("subscriber")) {
						subValue = obj->get("subscriber").toString();
					}
				}
				gMockState.setSubscriberCalls.push_back(subValue);
				gMockState.setSubscriberAuths.push_back(auth);
				auto st = Poco::Net::HTTPResponse::HTTP_OK;
				if (!gMockState.setSubscriberStatuses.empty()) {
					st = gMockState.setSubscriberStatuses.front();
					gMockState.setSubscriberStatuses.erase(gMockState.setSubscriberStatuses.begin());
				}
				return sendJson(st, "{}");
			}

			if (method == "POST" && uri.rfind("/api/v1/device/", 0) == 0 &&
				uri.find("/configure") != std::string::npos) {
				return sendJson(gMockState.configureStatus, gMockState.configureResponseJson);
			}

			if (method == "DELETE" && uri.rfind("/api/v1/command/", 0) == 0) {
				const auto cmdUuid = uri.substr(std::string("/api/v1/command/").size());
				gMockState.deletedCommands.push_back(cmdUuid);
				return sendJson(gMockState.deleteCommandStatus, "{}");
			}

			return sendJson(Poco::Net::HTTPResponse::HTTP_NOT_FOUND, "{}");
		}
	};

	class MockServiceFactory : public Poco::Net::HTTPRequestHandlerFactory {
	  public:
		Poco::Net::HTTPRequestHandler *
		createRequestHandler(const Poco::Net::HTTPServerRequest &) override {
			return new MockServiceHandler;
		}
	};

	OpenWifi::RESTAPI_GenericServerAccounting gAccounting;

	class ProvSubDeviceFactory : public Poco::Net::HTTPRequestHandlerFactory {
	  public:
		Poco::Net::HTTPRequestHandler *
		createRequestHandler(const Poco::Net::HTTPServerRequest &req) override {
			OpenWifi::RESTAPIHandler::BindingMap bindings{{"uuid", "0"}};
			static std::atomic<uint64_t> tid{1};
			(void)req;
			return new OpenWifi::RESTAPI_sub_devices_handler(
				bindings, Poco::Logger::get("subdev-test"), gAccounting, tid++, false);
		}
	};

	void Check(bool cond, const std::string &msg) {
		if (!cond) {
			std::cerr << "TEST FAILURE: " << msg << '\n';
			std::exit(EXIT_FAILURE);
		}
	}

	std::pair<int, std::string> SendPostToProv(uint16_t port, const std::string &body) {
		Poco::Net::HTTPClientSession session("127.0.0.1", port);
		Poco::Net::HTTPRequest req(Poco::Net::HTTPRequest::HTTP_POST,
									 "/api/v1/subscriberDevice/0",
									 Poco::Net::HTTPMessage::HTTP_1_1);
		req.setContentType("application/json");
		req.set("Authorization", "Bearer test-user-jwt");
		req.setContentLength(static_cast<std::streamsize>(body.size()));
		std::ostream &os = session.sendRequest(req);
		os << body;

		Poco::Net::HTTPResponse resp;
		std::istream &is = session.receiveResponse(resp);
		std::string respBody;
		Poco::StreamCopier::copyToString(is, respBody);
		return {static_cast<int>(resp.getStatus()), respBody};
	}

	void ResetDatabaseTables() {
		auto &storage = *OpenWifi::StorageService();
		storage.SubscriberDeviceDB().DeleteRecords(" id != '' ");
		storage.InventoryDB().DeleteRecords(" id != '' ");
		storage.ConfigurationDB().DeleteRecords(" id != '' ");
		storage.PolicyDB().DeleteRecords(" id != '' ");
		storage.VenueDB().DeleteRecords(" id != '' ");
		storage.EntityDB().DeleteRecords(" id != '' ");
		storage.OperatorDB().DeleteRecords(" id != '' ");
		storage.SignupDB().DeleteRecords(" id != '' ");
	}

	void SeedBaselineFixtures(const std::string &entityId, const std::string &venueId,
							  const std::string &opId, const std::string &subId,
							  const std::string &polOrigId, const std::string &polNewId,
							  const std::string &cfgOrigId) {
		auto &storage = *OpenWifi::StorageService();
		const uint64_t now = OpenWifi::Utils::Now();

		OpenWifi::ProvObjects::Operator op;
		op.info.id = opId;
		op.info.name = "Test Operator";
		op.info.created = op.info.modified = now;
		op.entityId = entityId;
		op.deviceRules.rrm = "inherit";
		Check(storage.OperatorDB().CreateRecord(op), "create operator");

		OpenWifi::ProvObjects::Entity ent;
		ent.info.id = entityId;
		ent.info.name = "Entity";
		ent.info.created = ent.info.modified = now;
		ent.operatorId = opId;
		ent.venues.push_back(venueId);
		Check(storage.EntityDB().CreateRecord(ent), "create entity");

		OpenWifi::ProvObjects::Venue venue;
		venue.info.id = venueId;
		venue.info.name = "Subscriber Venue";
		venue.info.created = venue.info.modified = now;
		venue.entity = entityId;
		venue.subscriber = subId;
		Check(storage.VenueDB().CreateRecord(venue), "create venue");

		OpenWifi::ProvObjects::ManagementPolicy polOrig;
		polOrig.info.id = polOrigId;
		polOrig.info.name = "Policy Orig";
		polOrig.info.created = polOrig.info.modified = now;
		Check(storage.PolicyDB().CreateRecord(polOrig), "create polOrig");

		OpenWifi::ProvObjects::ManagementPolicy polNew;
		polNew.info.id = polNewId;
		polNew.info.name = "Policy New";
		polNew.info.created = polNew.info.modified = now;
		Check(storage.PolicyDB().CreateRecord(polNew), "create polNew");

		OpenWifi::ProvObjects::DeviceConfiguration cfgOrig;
		cfgOrig.info.id = cfgOrigId;
		cfgOrig.info.name = "Config Orig";
		cfgOrig.info.created = cfgOrig.info.modified = now;
		cfgOrig.subscriberOnly = false;
		Check(storage.ConfigurationDB().CreateRecord(cfgOrig), "create cfgOrig");
	}

	void SeedPreExistingInventory(const std::string &invId, const std::string &serial,
								  const std::string &entityId, const std::string &polOrigId,
								  const std::string &cfgOrigId) {
		auto &storage = *OpenWifi::StorageService();
		const uint64_t now = OpenWifi::Utils::Now();

		OpenWifi::ProvObjects::InventoryTag inv;
		inv.info.id = invId;
		inv.info.name = serial;
		inv.info.created = inv.info.modified = now;
		inv.serialNumber = serial;
		inv.deviceType = "edgecore_eap101";
		inv.devClass = "entity";
		inv.platform = "AP";
		inv.entity = entityId;
		inv.managementPolicy = polOrigId;
		inv.deviceConfiguration = cfgOrigId;
		Check(storage.InventoryDB().CreateRecord(inv), "create pre-existing inventory");
		Check(storage.EntityDB().AddDevice("id", entityId, invId), "add device to entity");
		Check(storage.PolicyDB().AddInUse("id", polOrigId, storage.InventoryDB().Prefix(), invId),
			  "add polOrig inUse");
		Check(storage.ConfigurationDB().AddInUse("id", cfgOrigId, storage.InventoryDB().Prefix(),
												 invId),
			  "add cfgOrig inUse");
		OpenWifi::SerialNumberCache()->AddSerialNumber(serial, inv.deviceType);
	}

	std::string MakeValidPostBody(const std::string &serial, const std::string &opId,
								  const std::string &subId, const std::string &polId,
								  const std::string &deviceGroup, bool includeConfig) {
		std::ostringstream os;
		os << R"({"name":"Test AP","serialNumber":")" << serial << R"(","operatorId":")" << opId
		   << R"(","subscriberId":")" << subId << R"(","deviceGroup":")" << deviceGroup
		   << R"(","deviceType":"edgecore_eap101")";
		if (!polId.empty()) {
			os << R"(,"managementPolicy":")" << polId << R"(")";
		}
		if (includeConfig) {
			os << R"(,"configuration":[{"name":"tp","weight":1,"configuration":"{\"third-party\":{\"key\":\"value\"}}"}]})";
		} else {
			os << "}";
		}
		return os.str();
	}
} // namespace

namespace OpenWifi {
	std::string MicroServiceConfigGetString(const std::string &Key,
											const std::string &DefaultValue) {
		if (Key == "storage.type")
			return "sqlite";
		if (Key == "storage.type.sqlite.db")
			return gTestDbFilename;
		return DefaultValue;
	}
	bool MicroServiceConfigGetBool(const std::string &, bool DefaultValue) { return DefaultValue; }
	std::uint64_t MicroServiceConfigGetInt(const std::string &, std::uint64_t DefaultValue) {
		return DefaultValue;
	}
	std::string MicroServiceCreateUUID() {
		return Poco::UUIDGenerator::defaultGenerator().createRandom().toString();
	}
	Types::MicroServiceMetaVec MicroServiceGetServices(const std::string &Type) {
		if (Type == uSERVICE_GATEWAY || Type == uSERVICE_ANALYTICS || Type == uSERVICE_SECURITY) {
			Types::MicroServiceMeta meta{};
			meta.Id = 1;
			meta.Type = Type;
			meta.PrivateEndPoint = gMockServiceUrl;
			meta.PublicEndPoint = gMockServiceUrl;
			meta.AccessKey = "internal-test-key";
			meta.Version = "1.0";
			return {meta};
		}
		return {};
	}
	Types::MicroServiceMetaVec MicroServiceGetServices() { return {}; }
	std::string MicroServicePublicEndPoint() { return "http://127.0.0.1:17005"; }
	std::string MicroServicePrivateEndPoint() { return "http://127.0.0.1:17005"; }
	std::string MicroServiceAccessKey() { return "internal-test-key"; }
	const std::string &MicroServiceDataDirectory() {
		static const std::string dir = "/tmp";
		return dir;
	}
	std::uint64_t MicroServiceID() { return 1; }
	std::string MicroServiceRuntimeInstanceId() { return "owprov-test"; }
	bool MicroServiceIsValidAPIKEY(const Poco::Net::HTTPServerRequest &) { return false; }
	bool MicroServiceNoAPISecurity() { return false; }
	bool AllowExternalMicroServices() { return false; }
	std::string MicroServiceConfigPath(const std::string &, const std::string &DefaultValue) {
		return DefaultValue;
	}
	std::uint64_t MicroServiceDaemonBusTimer() { return 50; }
	std::string MicroServiceMakeSystemEventMessage(const char *) { return "{}"; }
	void MicroServiceRefreshRedisRegistration() {}
	void MicroServiceDeleteRedisRegistration() {}
	Poco::ThreadPool &MicroServiceTimerPool() { return Poco::ThreadPool::defaultPool(); }

	bool AuthClient::IsAuthorized(const std::string &SessionToken,
								  SecurityObjects::UserInfoAndPolicy &UInfo, std::uint64_t,
								  bool &Expired, bool &Contacted, bool) {
		Expired = false;
		Contacted = true;
		UInfo = {};
		UInfo.webtoken.access_token_ = SessionToken;
		UInfo.userinfo.id = gActiveUserId;
		UInfo.userinfo.email = gActiveUserId + "@example.com";
		UInfo.userinfo.userRole = gActiveUserRole;
		return true;
	}
	bool AuthClient::RetrieveTokenInformation(const std::string &,
											  SecurityObjects::UserInfoAndPolicy &, std::uint64_t,
											  bool &, bool &, bool) {
		return true;
	}
	bool AuthClient::RetrieveApiKeyInformation(const std::string &,
											   SecurityObjects::UserInfoAndPolicy &, std::uint64_t,
											   bool &, bool &, bool &) {
		return false;
	}
	bool AuthClient::IsValidApiKey(const std::string &, SecurityObjects::UserInfoAndPolicy &,
								   std::uint64_t, bool &, bool &, bool &) {
		return false;
	}
} // namespace OpenWifi

int main() {
	using namespace OpenWifi;

	Poco::Logger::root().setChannel(new Poco::NullChannel);
	gTestDbFilename =
		"owprov_subdev_comp_test_" +
		Poco::UUIDGenerator::defaultGenerator().createRandom().toString() + ".db";
	const std::string fullDbPath = MicroServiceDataDirectory() + "/" + gTestDbFilename;

	class DummyApp : public Poco::Util::Application {};
	DummyApp app;
	StorageService()->initialize(app);
	SerialNumberCache()->initialize(app);
	ConfigurationValidator::instance()->initialize(app);
	KafkaManager()->initialize(app);
	AuthClient()->initialize(app);

	auto *mockParams = new Poco::Net::HTTPServerParams;
	mockParams->setKeepAlive(false);
	Poco::Net::ServerSocket mockSocket(Poco::Net::SocketAddress("127.0.0.1", 0));
	Poco::Net::HTTPServer mockServer(new MockServiceFactory, mockSocket, mockParams);
	mockServer.start();
	gMockServiceUrl = "http://127.0.0.1:" + std::to_string(mockSocket.address().port());

	auto *provParams = new Poco::Net::HTTPServerParams;
	provParams->setKeepAlive(false);
	Poco::Net::ServerSocket provSocket(Poco::Net::SocketAddress("127.0.0.1", 0));
	Poco::Net::HTTPServer provServer(new ProvSubDeviceFactory, provSocket, provParams);
	provServer.start();
	const uint16_t provPort = provSocket.address().port();

	Check(StorageService()->Start() == 0, "StorageService Start");
	Check(SerialNumberCache()->Start() == 0, "SerialNumberCache Start");
	Check(ConfigurationValidator::instance()->Start() == 0, "ConfigurationValidator Start");

	const std::string entityId = "00000000-0000-4000-8000-000000000010";
	const std::string venueId = "00000000-0000-4000-8000-000000000020";
	const std::string opId = "00000000-0000-4000-8000-000000000009";
	const std::string subId = "00000000-0000-4000-8000-000000000030";
	const std::string polOrigId = "00000000-0000-4000-8000-000000000040";
	const std::string polNewId = "00000000-0000-4000-8000-000000000041";
	const std::string cfgOrigId = "00000000-0000-4000-8000-000000000050";

	// 1. Direct SDK helper tests
	{
		gMockState.reset();
		bool connected = false;
		gMockState.deviceConnected = true;
		Check(SDK::GW::Device::IsDeviceConnected(nullptr, "aabbccddeeff", connected) && connected,
			  "IsDeviceConnected connected=true");
		gMockState.deviceConnected = false;
		Check(SDK::GW::Device::IsDeviceConnected(nullptr, "aabbccddeeff", connected) && !connected,
			  "IsDeviceConnected connected=false");
		gMockState.statusCode = Poco::Net::HTTPResponse::HTTP_NOT_FOUND;
		Check(SDK::GW::Device::IsDeviceConnected(nullptr, "aabbccddeeff", connected) && !connected,
			  "IsDeviceConnected 404 treated as disconnected");
		gMockState.statusCode = Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR;
		Check(!SDK::GW::Device::IsDeviceConnected(nullptr, "aabbccddeeff", connected),
			  "IsDeviceConnected 500 returns false");

		auto cfg = Poco::makeShared<Poco::JSON::Object>();
		gMockState.configureStatus = Poco::Net::HTTPResponse::HTTP_OK;
		gMockState.configureResponseJson = R"({"UUID":"u-1","status":"completed","errorCode":0})";
		auto r1 = SDK::GW::Device::ConfigureWithDetails(nullptr, "aabbccddeeff", cfg);
		Check(r1.rpcAccepted && r1.commandUUID == "u-1" && r1.commandStatus == "completed",
			  "ConfigureWithDetails completed ok");

		gMockState.configureResponseJson =
			R"({"UUID":"u-2","status":"completed","errorCode":2,"errorText":"bad config"})";
		auto r2 = SDK::GW::Device::ConfigureWithDetails(nullptr, "aabbccddeeff", cfg);
		Check(!r2.rpcAccepted && r2.commandErrorCode == 2 && r2.errorText == "bad config",
			  "ConfigureWithDetails errorCode=2 rejected");

		gMockState.configureResponseJson = R"({"UUID":"u-3","status":"pending","errorCode":0})";
		auto r3 = SDK::GW::Device::ConfigureWithDetails(nullptr, "aabbccddeeff", cfg);
		Check(!r3.rpcAccepted && r3.commandStatus == "pending" && r3.commandUUID == "u-3",
			  "ConfigureWithDetails pending rejected");

		gMockState.configureStatus = Poco::Net::HTTPResponse::HTTP_BAD_REQUEST;
		gMockState.configureResponseJson =
			R"({"ErrorCode":1145,"ErrorDescription":"Device is already busy"})";
		auto r4 = SDK::GW::Device::ConfigureWithDetails(nullptr, "aabbccddeeff", cfg);
		Check(!r4.rpcAccepted && r4.httpStatus == 400 && r4.commandErrorCode == 1145,
			  "ConfigureWithDetails 1145 parsed");

		Check(SDK::GW::Device::DeleteCommand(nullptr, "cmd-123"), "DeleteCommand 200");
		gMockState.deleteCommandStatus = Poco::Net::HTTPResponse::HTTP_NOT_FOUND;
		Check(SDK::GW::Device::DeleteCommand(nullptr, "cmd-404"), "DeleteCommand 404 ok");

		Poco::Net::HTTPServerResponse::HTTPStatus analyticsStatus =
			Poco::Net::HTTPServerResponse::HTTP_INTERNAL_SERVER_ERROR;
		gMockState.stopBoardStatus = Poco::Net::HTTPResponse::HTTP_NOT_FOUND;
		Check(SDK::Analytics::StopMonitoring("b-404", analyticsStatus), "StopMonitoring 404 ok");
		gMockState.stopBoardStatus = Poco::Net::HTTPResponse::HTTP_NO_CONTENT;
		Check(SDK::Analytics::StopMonitoring("b-204", analyticsStatus), "StopMonitoring 204 ok");
		gMockState.stopBoardStatus = Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR;
		Check(!SDK::Analytics::StopMonitoring("b-500", analyticsStatus), "StopMonitoring 500 fail");
	}

	// 2. Offline pre-check rejects with 400 DeviceNotConnected and touches nothing
	{
		ResetDatabaseTables();
		SeedBaselineFixtures(entityId, venueId, opId, subId, polOrigId, polNewId, cfgOrigId);
		const std::string invId = "00000000-0000-4000-8000-000000000060";
		const std::string serial = "aabbccddee01";
		SeedPreExistingInventory(invId, serial, entityId, polOrigId, cfgOrigId);
		gMockState.reset();
		gMockState.deviceConnected = false;

		auto [status, body] =
			SendPostToProv(provPort, MakeValidPostBody(serial, opId, subId, polNewId, "olg", true));
		Check(status == 400, "offline pre-check must return 400, got body: " + body);
		Check(body.find("1033") != std::string::npos,
			  "offline pre-check must report 1033, got body: " + body);
		Check(gMockState.requests.size() == 1, "only GET /status should run when offline");
		Check(StorageService()->SubscriberDeviceDB().Count(" id != '' ") == 0,
			  "offline pre-check leaves sub_devices4 empty");
		Check(StorageService()->ConfigurationDB().Count(" id != '' ") == 1,
			  "offline pre-check creates no inline configuration");
		ProvObjects::InventoryTag inv;
		Check(StorageService()->InventoryDB().GetRecord("id", invId, inv) &&
				  inv.entity == entityId && inv.venue.empty() && inv.subscriber.empty() &&
				  inv.managementPolicy == polOrigId && inv.deviceConfiguration == cfgOrigId,
			  "offline pre-check leaves inventory untouched");
	}

	// 3. Error 1145 triggers full reverse compensation & preserves pre-existing inventory/policies
	{
		ResetDatabaseTables();
		SeedBaselineFixtures(entityId, venueId, opId, subId, polOrigId, polNewId, cfgOrigId);
		const std::string invId = "00000000-0000-4000-8000-000000000061";
		const std::string serial = "aabbccddee02";
		SeedPreExistingInventory(invId, serial, entityId, polOrigId, cfgOrigId);
		gMockState.reset();
		gMockState.deviceConnected = true;
		gMockState.nextBoardId = "board-1145";
		gMockState.configureStatus = Poco::Net::HTTPResponse::HTTP_BAD_REQUEST;
		gMockState.configureResponseJson =
			R"({"ErrorCode":1145,"ErrorDescription":"Device is already busy"})";

		auto [status, body] =
			SendPostToProv(provPort, MakeValidPostBody(serial, opId, subId, polNewId, "olg", true));
		Check(status == 400, "1145 must return 400, got body: " + body);
		Check(body.find("1145") != std::string::npos,
			  "1145 ErrorCode description returned, got body: " + body);
		Check(gMockState.setSubscriberCalls.size() == 2 &&
				  gMockState.setSubscriberCalls[0] == subId &&
				  gMockState.setSubscriberCalls[1].empty(),
			  "1145 must set subscriber then revert subscriber to empty");
		Check(gMockState.setSubscriberAuths[1].empty(),
			  "1145 subscriber compensation must use internal API key (empty BearerToken)");
		Check(gMockState.stoppedBoards.size() == 1 && gMockState.stoppedBoards[0] == "board-1145",
			  "1145 must delete analytics board created during DoPost");

		Check(StorageService()->SubscriberDeviceDB().Count(" id != '' ") == 0,
			  "1145 rollback must delete sub_devices4");
		Check(StorageService()->ConfigurationDB().Count(" id != '' ") == 1,
			  "1145 rollback must delete inline config and keep cfgOrig");

		ProvObjects::InventoryTag inv;
		Check(StorageService()->InventoryDB().GetRecord("id", invId, inv), "inv still exists");
		Check(inv.entity == entityId && inv.venue.empty() && inv.subscriber.empty() &&
				  inv.managementPolicy == polOrigId && inv.deviceConfiguration == cfgOrigId,
			  "1145 rollback restores exact pre-existing inventory snapshot");

		ProvObjects::ManagementPolicy polOrig, polNew;
		StorageService()->PolicyDB().GetRecord("id", polOrigId, polOrig);
		StorageService()->PolicyDB().GetRecord("id", polNewId, polNew);
		Check(polOrig.inUse.size() == 1 && polNew.inUse.empty(),
			  "1145 rollback restores policy inUse");

		ProvObjects::DeviceConfiguration cfgOrig;
		StorageService()->ConfigurationDB().GetRecord("id", cfgOrigId, cfgOrig);
		Check(cfgOrig.inUse.size() == 1, "1145 rollback restores cfgOrig inUse");

		ProvObjects::Entity ent;
		ProvObjects::Venue venue;
		StorageService()->EntityDB().GetRecord("id", entityId, ent);
		StorageService()->VenueDB().GetRecord("id", venueId, venue);
		Check(ent.devices.size() == 1 && ent.devices[0] == invId,
			  "1145 rollback restores entity.devices");
		Check(venue.devices.empty() && venue.boards.empty(),
			  "1145 rollback clears venue.devices and venue.boards");
		Check(SerialNumberCache()->NumberExists(serial),
			  "1145 rollback keeps pre-existing serial in cache");
	}

	// 4. HTTP 200 errorCode=2 without pre-existing inventory removes all created artifacts
	{
		ResetDatabaseTables();
		SeedBaselineFixtures(entityId, venueId, opId, subId, polOrigId, polNewId, cfgOrigId);
		const std::string serial = "aabbccddee03";
		gMockState.reset();
		gMockState.deviceConnected = true;
		gMockState.nextBoardId = "board-err2";
		gMockState.configureStatus = Poco::Net::HTTPResponse::HTTP_OK;
		gMockState.configureResponseJson =
			R"({"UUID":"cmd-err2","status":"completed","errorCode":2,"errorText":"Invalid config"})";

		auto [status, body] =
			SendPostToProv(provPort, MakeValidPostBody(serial, opId, subId, polNewId, "olg", true));
		Check(status == 400 && body.find("1137") != std::string::npos,
			  "errorCode=2 must return 400 CouldNotPerformCommand, got body: " + body);
		Check(StorageService()->SubscriberDeviceDB().Count(" id != '' ") == 0,
			  "errorCode=2 deletes sub_devices4");
		Check(StorageService()->InventoryDB().Count(" id != '' ") == 0,
			  "errorCode=2 deletes newly created inventory");
		Check(StorageService()->ConfigurationDB().Count(" id != '' ") == 1,
			  "errorCode=2 deletes inline configuration");
		ProvObjects::Venue venue;
		StorageService()->VenueDB().GetRecord("id", venueId, venue);
		Check(venue.devices.empty() && venue.boards.empty(),
			  "errorCode=2 clears venue devices and boards");
		Check(!SerialNumberCache()->NumberExists(serial),
			  "errorCode=2 removes non-preexisting serial from cache");
	}

	// 5. HTTP 200 pending command cancels queued command UUID and compensates
	{
		ResetDatabaseTables();
		SeedBaselineFixtures(entityId, venueId, opId, subId, polOrigId, polNewId, cfgOrigId);
		const std::string serial = "aabbccddee04";
		gMockState.reset();
		gMockState.deviceConnected = true;
		gMockState.nextBoardId = "board-pend";
		gMockState.configureStatus = Poco::Net::HTTPResponse::HTTP_OK;
		gMockState.configureResponseJson =
			R"({"UUID":"pending-uuid-999","status":"pending","errorCode":0})";

		auto [status, body] =
			SendPostToProv(provPort, MakeValidPostBody(serial, opId, subId, polNewId, "olg", true));
		Check(status == 400 && body.find("1033") != std::string::npos,
			  "pending configure must fail with 400 DeviceNotConnected, got body: " + body);
		Check(gMockState.deletedCommands.size() == 1 &&
				  gMockState.deletedCommands[0] == "pending-uuid-999",
			  "pending configure must cancel command UUID in owgw");
		Check(StorageService()->SubscriberDeviceDB().Count(" id != '' ") == 0 &&
				  StorageService()->InventoryDB().Count(" id != '' ") == 0,
			  "pending configure compensates all DB records");
	}

	// 6. Best-effort resilience when SetSubscriber revert & StopMonitoring fail
	{
		ResetDatabaseTables();
		SeedBaselineFixtures(entityId, venueId, opId, subId, polOrigId, polNewId, cfgOrigId);
		const std::string serial = "aabbccddee05";
		gMockState.reset();
		gMockState.deviceConnected = true;
		gMockState.nextBoardId = "board-resilient";
		gMockState.setSubscriberStatuses = {Poco::Net::HTTPResponse::HTTP_OK,
											Poco::Net::HTTPResponse::HTTP_GATEWAY_TIMEOUT};
		gMockState.stopBoardStatus = Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR;
		gMockState.configureStatus = Poco::Net::HTTPResponse::HTTP_GATEWAY_TIMEOUT;
		gMockState.configureResponseJson = "{}";

		auto [status, body] =
			SendPostToProv(provPort, MakeValidPostBody(serial, opId, subId, polNewId, "olg", true));
		Check(status == 500,
			  "504 configure timeout maps to 500 CouldNotPerformCommand, got body: " + body);
		Check(StorageService()->SubscriberDeviceDB().Count(" id != '' ") == 0 &&
				  StorageService()->InventoryDB().Count(" id != '' ") == 0 &&
				  StorageService()->ConfigurationDB().Count(" id != '' ") == 1,
			  "DB still rolled back even when SetSubscriber revert and StopMonitoring fail");
	}

	// 7. Metadata-only DoPost (no configuration pushed) stays compatible when owgw/analytics fail
	{
		ResetDatabaseTables();
		SeedBaselineFixtures(entityId, venueId, opId, subId, polOrigId, polNewId, cfgOrigId);
		const std::string serial = "aabbccddee06";
		gMockState.reset();
		gMockState.startBoardStatus = Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR;
		gMockState.setSubscriberStatuses = {Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR};

		auto [status, body] =
			SendPostToProv(provPort, MakeValidPostBody(serial, opId, subId, polNewId, "olg", false));
		Check(status == 200, "metadata-only DoPost remains 200 OK, got body: " + body);
		Check(StorageService()->SubscriberDeviceDB().Count(" id != '' ") == 1 &&
				  StorageService()->InventoryDB().Count(" id != '' ") == 1,
			  "metadata-only DoPost persists records");
	}

	// 8. Happy path DoPost with full provisioning
	{
		ResetDatabaseTables();
		SeedBaselineFixtures(entityId, venueId, opId, subId, polOrigId, polNewId, cfgOrigId);
		const std::string serial = "aabbccddee07";
		gMockState.reset();
		gMockState.deviceConnected = true;
		gMockState.nextBoardId = "board-happy";
		gMockState.configureStatus = Poco::Net::HTTPResponse::HTTP_OK;
		gMockState.configureResponseJson =
			R"({"UUID":"cmd-happy","status":"completed","errorCode":0})";

		auto [status, body] =
			SendPostToProv(provPort, MakeValidPostBody(serial, opId, subId, polNewId, "olg", true));
		Check(status == 200, "happy path returns 200 OK, got body: " + body);
		Check(StorageService()->SubscriberDeviceDB().Count(" id != '' ") == 1 &&
				  StorageService()->InventoryDB().Count(" id != '' ") == 1 &&
				  StorageService()->ConfigurationDB().Count(" id != '' ") == 2,
			  "happy path commits sub_device, inventory, and inline configuration");
		ProvObjects::Venue venue;
		StorageService()->VenueDB().GetRecord("id", venueId, venue);
		Check(venue.boards.size() == 1 && venue.boards[0] == "board-happy" &&
				  venue.devices.size() == 1,
			  "happy path persists board and venue device membership");
		Check(SerialNumberCache()->NumberExists(serial),
			  "happy path adds serial to cache");
	}

	provServer.stop();
	mockServer.stop();
	SerialNumberCache()->Stop();
	StorageService()->Stop();
	std::filesystem::remove(fullDbPath);
	std::cout << "All subscriber device POST compensation tests passed.\n";
	return 0;
}
