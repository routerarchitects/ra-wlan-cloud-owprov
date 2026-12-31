// SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
// Copyright (c) 2025 Infernet Systems Pvt Ltd

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <vector>

#include "Poco/JSON/Array.h"
#include "Poco/JSON/Object.h"
#include "Poco/JSON/Parser.h"
#include "Poco/Net/HTTPRequestHandler.h"
#include "Poco/Net/HTTPRequestHandlerFactory.h"
#include "Poco/Net/HTTPServer.h"
#include "Poco/Net/HTTPServerParams.h"
#include "Poco/Net/HTTPServerRequest.h"
#include "Poco/Net/HTTPServerResponse.h"
#include "Poco/Net/ServerSocket.h"
#include "Poco/ThreadPool.h"
#include "Poco/URI.h"
#include "Poco/Util/Application.h"
#include "nlohmann/json.hpp"

#define private public
#define protected public
#include "DeviceTypeCache.h"
#include "JobController.h"
#include "Tasks/VenueUpgrade.h"
#include "framework/EventBusManager.h"
#include "framework/KafkaManager.h"
#undef private
#undef protected

#include "AutoDiscovery.h"
#include "Poco/Channel.h"
#include "Poco/Data/PostgreSQL/Connector.h"
#include "Poco/Message.h"
#include "Poco/SplitterChannel.h"
#include "RESTAPI/RESTAPI_configurations_handler.h"
#include "RESTAPI/RESTAPI_inventory_handler.h"
#include "RESTAPI/RESTAPI_sub_devices_handler.h"
#include "RESTAPI/RESTAPI_entity_handler.h"
#include "RESTAPI/RESTAPI_venue_handler.h"
#include "UI_Prov_WebSocketNotifications.h"
#include "sdks/SDK_fms.h"
#include "Signup.h"
#include "StorageService.h"
#include "Tasks/VenueConfigUpdater.h"
#include "framework/AppServiceRegistry.h"
#include "framework/AuthClient.h"
#include "framework/ConfigurationValidator.h"
#include "framework/KafkaTopics.h"
#include "framework/OpenAPIRequests.h"
#include "framework/RESTAPI_GenericServerAccounting.h"

namespace {
	std::string gTestDataDir;
	std::atomic<uint64_t> gUuidSeq{1};
	std::string gMockFmsEndpoint;
	bool gUsePostgresStorage = false;
	std::string gPgHost, gPgPort = "5432", gPgUser = "postgres", gPgPassword = "postgres",
						 gPgDatabase = "owprov_test", gLimitedUserId;
	std::optional<std::string> gTestLeaseDurationStr, gTestHeartbeatStr,
		gTestScanIntervalStr, gTestMaxAttemptsStr;
	std::atomic<int> gConfigureCalls{0}, gSetOwnerShipCalls{0}, gSetSubscriberCalls{0},
		gActiveTestJobs{0}, gStartedTestJobs{0}, gUpgradeCalls{0}, gFirmwareRequests{0},
		gFwUpgradeCompletions{0};
	std::atomic<bool> gPauseTestJobs{false}, gPauseInFlightDevice{false},
		gInFlightDeviceEntered{false}, gUseRealConfigUpdater{false};
} // namespace

namespace OpenWifi {

	const std::string &MicroServiceDataDirectory() { return gTestDataDir; }

	std::string MicroServiceConfigGetString(const std::string &Key,
											const std::string &DefaultValue) {
		if (gUsePostgresStorage) {
			if (Key == "storage.type")
				return "postgresql";
			if (Key == "storage.type.postgresql.host")
				return gPgHost;
			if (Key == "storage.type.postgresql.port")
				return gPgPort;
			if (Key == "storage.type.postgresql.username")
				return gPgUser;
			if (Key == "storage.type.postgresql.password")
				return gPgPassword;
			if (Key == "storage.type.postgresql.database")
				return gPgDatabase;
			if (Key == "storage.type.postgresql.connectiontimeout")
				return "5";
		} else {
			if (Key == "storage.type")
				return "sqlite";
			if (Key == "storage.type.sqlite.db")
				return "device_type_cache_test.db";
		}
		if (Key == "job.lease.duration" && gTestLeaseDurationStr.has_value())
			return *gTestLeaseDurationStr;
		if (Key == "job.heartbeat.interval" && gTestHeartbeatStr.has_value())
			return *gTestHeartbeatStr;
		if (Key == "job.scan.interval" && gTestScanIntervalStr.has_value())
			return *gTestScanIntervalStr;
		if (Key == "job.max.attempts" && gTestMaxAttemptsStr.has_value())
			return *gTestMaxAttemptsStr;
		return DefaultValue;
	}

	bool MicroServiceConfigGetBool(const std::string &, bool DefaultValue) { return DefaultValue; }

	std::uint64_t MicroServiceConfigGetInt(const std::string &Key, std::uint64_t DefaultValue) {
		if (Key == "storage.type.sqlite.maxsessions")
			return 4;
		if (Key == "storage.type.postgresql.maxsessions")
			return 16;
		if (Key == "job.scan.interval")
			return 1;
		return DefaultValue;
	}

	std::string MicroServiceRuntimeInstanceId() { return "owprov-test"; }
	std::string MicroServicePublicEndPoint() { return "https://owprov:16005"; }
	std::string MicroServicePrivateEndPoint() { return "https://owprov-internal:17005"; }
	std::uint64_t MicroServiceID() { return 12345; }
	bool MicroServiceIsValidAPIKEY(const Poco::Net::HTTPServerRequest &) { return true; }
	bool MicroServiceNoAPISecurity() { return false; }
	std::string MicroServiceCreateUUID() {
		return "00000000-0000-4000-8000-" +
			   Poco::format("%012u", static_cast<unsigned>(gUuidSeq.fetch_add(1)));
	}
	void MicroServiceRefreshRedisRegistration() {}
	void MicroServiceDeleteRedisRegistration() {}
	std::uint64_t MicroServiceDaemonBusTimer() { return 50; }
	std::string MicroServiceMakeSystemEventMessage(const char *) { return "{}"; }

	Types::MicroServiceMetaVec MicroServiceGetServices(const std::string &Type) {
		if (Type == uSERVICE_FIRMWARE && !gMockFmsEndpoint.empty()) {
			Types::MicroServiceMeta Meta;
			Meta.Type = uSERVICE_FIRMWARE;
			Meta.PrivateEndPoint = gMockFmsEndpoint;
			Meta.PublicEndPoint = gMockFmsEndpoint;
			Meta.AccessKey = "test-fms-key";
			return {Meta};
		}
		return {};
	}
	Types::MicroServiceMetaVec MicroServiceGetServices() { return {}; }
	std::string MicroServiceAccessKey() { return "test-access-key"; }
	std::optional<OpenWifi::Types::MicroServiceMeta>
	MicroServicePrivateAccessKey(const std::string &) {
		return std::nullopt;
	}
	Poco::ThreadPool &MicroServiceTimerPool() { return Poco::ThreadPool::defaultPool(); }
	std::string MicroServiceConfigPath(const std::string &, const std::string &DefaultValue) {
		return DefaultValue;
	}
	std::string MicroServiceGetPublicAPIEndPoint() { return "https://owprov:16005/api/v1"; }
	bool AllowExternalMicroServices() { return false; }

	namespace SDK {
		namespace GW::Device {
			bool Reboot(const std::string &, uint64_t) { return true; }
			bool Upgrade(RESTAPIHandler *, const std::string &, uint64_t, const std::string &,
						 std::string &) {
				gUpgradeCalls++;
				return true;
			}
			bool Configure(RESTAPIHandler *, const std::string &, Poco::JSON::Object::Ptr &,
						   Poco::JSON::Object::Ptr &) {
				gConfigureCalls++;
				if (gPauseInFlightDevice.load()) {
					gInFlightDeviceEntered = true;
					while (gPauseInFlightDevice.load())
						Poco::Thread::trySleep(10);
				}
				return true;
			}
			bool Delete(RESTAPIHandler *, const std::string &) { return true; }
			bool SetVenue(RESTAPIHandler *, const std::string &, const std::string &) {
				return true;
			}
			bool SetSubscriber(RESTAPIHandler *, const std::string &, const std::string &) {
				gSetSubscriberCalls++;
				return true;
			}
			bool SetEntity(RESTAPIHandler *, const std::string &, const std::string &) {
				return true;
			}
			bool SetOwnerShip(RESTAPIHandler *, const std::string &, const std::string &,
							  const std::string &, const std::string &) {
				gSetOwnerShipCalls++;
				return true;
			}
		} // namespace GW::Device

		namespace FMS::Firmware {
			bool GetFirmware(const std::string &, const std::string &rev,
							 FMSObjects::Firmware &F) {
				gFirmwareRequests++;
				F.revision = rev;
				F.uri = "https://fms.local/fw.bin";
				return rev == "rev-1";
			}
			bool GetDeviceTypeFirmwares(const std::string &, std::vector<FMSObjects::Firmware> &) {
				return false;
			}
		}

		namespace Sec {
			namespace User {
				bool Exists(RESTAPIHandler *, const Types::UUID_t &) { return true; }
				bool Get(RESTAPIHandler *, const Types::UUID_t &User,
						 SecurityObjects::UserInfo &UserInfo) {
					UserInfo.id = User;
					return true;
				}
			} // namespace User
			namespace Subscriber {
				bool Exists(RESTAPIHandler *, const Types::UUID_t &) { return true; }
				bool Get(RESTAPIHandler *, const Types::UUID_t &User,
						 SecurityObjects::UserInfo &UserInfo) {
					UserInfo.id = User;
					UserInfo.userRole = SecurityObjects::SUBSCRIBER;
					return true;
				}
				bool Delete(RESTAPIHandler *, const Types::UUID_t &) { return true; }
			} // namespace Subscriber
		} // namespace Sec

		namespace Analytics {
			bool StartMonitoring(const Poco::JSON::Object &, Poco::JSON::Object::Ptr &response,
								 Poco::Net::HTTPServerResponse::HTTPStatus &Status) {
				response = new Poco::JSON::Object;
				response->set("id", "test-board");
				Status = Poco::Net::HTTPServerResponse::HTTP_OK;
				return true;
			}
			bool StopMonitoring(const std::string &,
								Poco::Net::HTTPServerResponse::HTTPStatus &Status) {
				Status = Poco::Net::HTTPServerResponse::HTTP_OK;
				return true;
			}
		} // namespace Analytics
	} // namespace SDK

	namespace {
		class PausedTestJob : public Job {
		  public:
			PausedTestJob(const DurableJobRecord &Rec, Poco::Logger &L)
				: Job(Rec, "PausedTestJob", L) {}
			void run() final {
				struct ActiveGuard {
					ActiveGuard() {
						gActiveTestJobs.fetch_add(1);
						gStartedTestJobs.fetch_add(1);
					}
					~ActiveGuard() { gActiveTestJobs.fetch_sub(1); }
				} activeGuard;
				Start();
				if (gPauseInFlightDevice.load()) {
					const auto pending = PendingDevices();
					if (!pending.empty()) {
						const std::string inFlightSn = pending.front();
						ExecuteDeviceTask(inFlightSn, [&]() -> std::optional<bool> {
							gInFlightDeviceEntered = true;
							while (gPauseInFlightDevice.load() && !ShouldStop()) {
								Poco::Thread::trySleep(10);
							}
							return true;
						});
					}
				}
				while (gPauseTestJobs.load() && !ShouldStop()) {
					Poco::Thread::trySleep(10);
				}
			}
		};
		Job *CreateTestJob(const DurableJobRecord &Rec, Poco::Logger &L) {
			if (Rec.type == "venue_config_update" && gUseRealConfigUpdater.load())
				return new VenueConfigUpdater(Rec, L);
			if (Rec.type == "venue_upgrade") {
				if (!Rec.revision.has_value() || Rec.revision->empty())
					return nullptr;
				if (!gPauseTestJobs.load() && *Rec.revision == "rev-1")
					return new VenueUpgrade(Rec, L);
			}
			return new PausedTestJob(Rec, L);
		}
	} // namespace

	void RegisterJobTypes() { JobController()->SetJobFactory(&CreateTestJob); }

	namespace ProvWebSocketNotifications {
		void VenueFWUpgradeCompletion(const std::string &, VenueFWUpgradeList_t &) {
			gFwUpgradeCompletions++;
		}
		void VenueConfigUpdateCompletion(const std::string &, ConfigUpdateList_t &) {}
		void VenueRebootCompletion(const std::string &, VenueRebootList_t &) {}
	}

	bool AuthClient::IsAuthorized(const std::string &Token, SecurityObjects::UserInfoAndPolicy &U,
								  std::uint64_t, bool &, bool &Contacted, bool) {
		Contacted = true;
		if (Token == "pg-root-token") {
			U.userinfo.id = "pg-root-user";
			U.userinfo.email = "root@test.local";
			U.userinfo.userRole = SecurityObjects::ROOT;
			return true;
		}
		if (Token == "pg-limited-token" && !gLimitedUserId.empty()) {
			U.userinfo.id = gLimitedUserId;
			U.userinfo.email = "limited@test.local";
			U.userinfo.userRole = SecurityObjects::ADMIN;
			return true;
		}
		return false;
	}
	bool AuthClient::IsValidApiKey(const std::string &, SecurityObjects::UserInfoAndPolicy &,
								   std::uint64_t, bool &, bool &, bool &) {
		return false;
	}
	bool AuthClient::RetrieveTokenInformation(const std::string &,
											  SecurityObjects::UserInfoAndPolicy &, std::uint64_t,
											  bool &, bool &, bool) {
		return false;
	}
	bool AuthClient::RetrieveApiKeyInformation(const std::string &,
											   SecurityObjects::UserInfoAndPolicy &,
											   std::uint64_t, bool &, bool &, bool &) {
		return false;
	}

	bool ConfigurationValidator::Validate(ConfigurationType, const std::string &, std::string &,
										  bool) {
		return true;
	}
	int ConfigurationValidator::Start() { return 0; }
	void ConfigurationValidator::Stop() {}
	void ConfigurationValidator::reinitialize(Poco::Util::Application &) {}

} // namespace OpenWifi

using namespace OpenWifi;

namespace {

	void Check(bool condition, const std::string &message) {
		if (!condition) {
			throw std::runtime_error(message);
		}
	}

	struct MockFmsState {
		std::mutex mutex;
		std::vector<std::string> deviceSetTypes{"edgecore_eap101"};
		std::vector<std::string> missingDeviceSetTypes{"discovered_ap_x1"};
		std::atomic<bool> omitMissingDeviceSet{false};
		std::atomic<bool> malformedDeviceSet{false};
		std::atomic<bool> failDeviceSet{false};
		std::atomic<int> deviceSetRequests{0};
	};

	class MockFmsRequestHandler : public Poco::Net::HTTPRequestHandler {
	  public:
		explicit MockFmsRequestHandler(MockFmsState &state) : state_(state) {}

		void handleRequest(Poco::Net::HTTPServerRequest &request,
						   Poco::Net::HTTPServerResponse &response) override {
			Poco::URI uri(request.getURI());
			const auto params = uri.getQueryParameters();
			bool hasDeviceSet = false;
			for (const auto &p : params) {
				if (p.first == "deviceSet" && p.second == "true")
					hasDeviceSet = true;
			}

			response.setContentType("application/json");
			if (!hasDeviceSet) {
				response.setStatus(Poco::Net::HTTPResponse::HTTP_BAD_REQUEST);
				auto &out = response.send();
				out << R"({"ErrorCode":400,"ErrorDescription":"missing deviceSet=true"})";
				return;
			}

			state_.deviceSetRequests.fetch_add(1);
			if (state_.failDeviceSet.load()) {
				response.setStatus(Poco::Net::HTTPResponse::HTTP_SERVICE_UNAVAILABLE);
				response.send() << "{}";
				return;
			}
			if (state_.malformedDeviceSet.load()) {
				response.setStatus(Poco::Net::HTTPResponse::HTTP_OK);
				response.send() << R"({"deviceTypes":["bad"],"missingDeviceSet":"invalid"})";
				return;
			}

			std::vector<std::string> avail, missing;
			{
				std::lock_guard<std::mutex> lock(state_.mutex);
				avail = state_.deviceSetTypes;
				missing = state_.missingDeviceSetTypes;
			}

			Poco::JSON::Object body;
			Poco::JSON::Array arr;
			for (const auto &t : avail) {
				arr.add(t);
			}
			body.set("deviceTypes", arr);
			if (!state_.omitMissingDeviceSet.load()) {
				Poco::JSON::Object missingObj;
				Poco::JSON::Array missingArr;
				for (const auto &t : missing) {
					missingArr.add(t);
				}
				missingObj.set("deviceTypes", missingArr);
				body.set("missingDeviceSet", missingObj);
			}
			response.setStatus(Poco::Net::HTTPResponse::HTTP_OK);
			auto &out = response.send();
			body.stringify(out);
		}

	  private:
		MockFmsState &state_;
	};

	class MockFmsHandlerFactory : public Poco::Net::HTTPRequestHandlerFactory {
	  public:
		explicit MockFmsHandlerFactory(MockFmsState &state) : state_(state) {}
		Poco::Net::HTTPRequestHandler *
		createRequestHandler(const Poco::Net::HTTPServerRequest &) override {
			return new MockFmsRequestHandler(state_);
		}

	  private:
		MockFmsState &state_;
	};

	void DispatchFirmwareEvent(const std::string &payloadJson) {
		auto &notifiers = KafkaManager()->BroadcastConsumer().Notifiers_;
		const auto it = notifiers.find(KafkaTopics::FIRMWARE_EVENTS);
		Check(it != notifiers.end() && !it->second.empty(),
			  "DeviceTypeCache must register a BroadcastConsumer watcher on firmware_events");
		for (const auto &entry : it->second) {
			std::string err;
			const auto outcome = entry.first("edgecore_eap101", payloadJson, err);
			Check(outcome == Types::KafkaHandlerOutcome::Success,
				  "firmware_events watcher must return Success");
		}
	}

	template <typename Predicate>
	bool WaitUntil(Predicate pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (std::chrono::steady_clock::now() < deadline) {
			if (pred()) {
				return true;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		return pred();
	}

	void TestKafkaFirmwareEventRefreshesAndMergesDeviceSets(MockFmsState &fms) {
		Check(!DeviceTypeCache()->IsAcceptableDeviceType("discovered_ap_x1"),
			  "discovered_ap_x1 should not be cached before refresh");

		const int beforeDeviceSet = fms.deviceSetRequests.load();

		DispatchFirmwareEvent(R"({"event":"firmware_uploaded","deviceType":"edgecore_eap101"})");

		Check(WaitUntil([&]() {
				  return fms.deviceSetRequests.load() > beforeDeviceSet &&
						 DeviceTypeCache()->IsAcceptableDeviceType("discovered_ap_x1");
			  }),
			  "firmware_events must trigger immediate refresh via deviceSet=true");

		Check(DeviceTypeCache()->IsAcceptableDeviceType("edgecore_eap101"),
			  "cataloged deviceSet type must be accepted");
		Check(DeviceTypeCache()->IsAcceptableDeviceType("discovered_ap_x1"),
			  "discovered missingDeviceSet type must be accepted");
		Check(!DeviceTypeCache()->IsAcceptableDeviceType("unknown_model"),
			  "unknown deviceType must be rejected");
		Check(DeviceTypeCache()->Timer_.getPeriodicInterval() == 1 * 60 * 60 * 1000,
			  "periodic 1h fallback timer must remain configured");
	}

	void TestFirmwareDeleteEventRemovesDeletedTypes(MockFmsState &fms) {
		{
			std::lock_guard<std::mutex> lock(fms.mutex);
			fms.missingDeviceSetTypes = {"discovered_sw_y2"};
		}

		const int beforeDeviceSet = fms.deviceSetRequests.load();
		DispatchFirmwareEvent(R"({"event":"firmware_deleted","deviceType":"discovered_ap_x1"})");

		Check(WaitUntil([&]() {
				  return fms.deviceSetRequests.load() > beforeDeviceSet &&
						 DeviceTypeCache()->IsAcceptableDeviceType("discovered_sw_y2") &&
						 !DeviceTypeCache()->IsAcceptableDeviceType("discovered_ap_x1");
			  }),
			  "firmware_deleted event must refresh cache, add new discovered type, and drop removed type");

		Check(DeviceTypeCache()->AreAcceptableDeviceTypes(
				  {"edgecore_eap101", "discovered_sw_y2", "*"}, true),
			  "AreAcceptableDeviceTypes must accept cataloged, discovered, and wildcard types");
		Check(!DeviceTypeCache()->AreAcceptableDeviceTypes(
				  {"edgecore_eap101", "discovered_ap_x1"}, true),
			  "AreAcceptableDeviceTypes must reject removed/unknown types");
	}

	void TestFailedRefreshPreservesCacheAndRetries(MockFmsState &fms) {
		auto checkFailure = [&](std::atomic<bool> &failFlag, const std::string &oldCatalogType,
								const std::string &oldDiscoveredType, const std::string &nextType) {
			{
				std::lock_guard<std::mutex> lock(fms.mutex);
				fms.deviceSetTypes = {"replacement_catalog"};
				fms.missingDeviceSetTypes = {nextType};
			}
			failFlag = true;
			const int before = fms.deviceSetRequests.load();
			DispatchFirmwareEvent(R"({"eventType":"discovered_catalog_changed"})");
			Check(WaitUntil([&]() { return fms.deviceSetRequests.load() >= before + 2; }),
				  "failed refresh must retry without a second event");
			Check(DeviceTypeCache()->AreAcceptableDeviceTypes({oldCatalogType, oldDiscoveredType}) &&
					  !DeviceTypeCache()->IsAcceptableDeviceType(nextType),
				  "failed refresh must keep the last complete cache");
			failFlag = false;
			Check(WaitUntil([&]() { return DeviceTypeCache()->IsAcceptableDeviceType(nextType); }),
				  "retry must load the discovered type after FMS recovers");
		};

		checkFailure(fms.failDeviceSet, "edgecore_eap101", "discovered_sw_y2", "next_discovery");
		checkFailure(fms.malformedDeviceSet, "replacement_catalog", "next_discovery", "later_discovery");

		// Legacy FMS compatibility (without additive missingDeviceSet) still succeeds cleanly.
		fms.omitMissingDeviceSet = true;
		{
			std::lock_guard<std::mutex> lock(fms.mutex);
			fms.deviceSetTypes = {"legacy_only_ap"};
			fms.missingDeviceSetTypes = {"ignored_missing"};
		}
		DispatchFirmwareEvent(R"({"eventType":"discovered_catalog_changed"})");
		Check(WaitUntil([&]() {
				  return DeviceTypeCache()->IsAcceptableDeviceType("legacy_only_ap") &&
						 !DeviceTypeCache()->IsAcceptableDeviceType("ignored_missing");
			  }),
			  "legacy FMS response without missingDeviceSet must still populate deviceSet types");
		fms.omitMissingDeviceSet = false;

		{
			std::lock_guard<std::mutex> lock(fms.mutex);
			fms.deviceSetTypes = {"edgecore_eap101"};
			fms.missingDeviceSetTypes = {"discovered_sw_y2"};
		}
		DispatchFirmwareEvent(R"({"eventType":"discovered_catalog_changed"})");
		Check(WaitUntil([&]() { return DeviceTypeCache()->IsAcceptableDeviceType("discovered_sw_y2"); }),
			  "discovery-only event must refresh the cache");
	}

	class FakeHTTPServerResponse : public Poco::Net::HTTPServerResponse {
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
			setStatusAndReason(status);
			sent_ = true;
		}
		void requireAuthentication(const std::string &) override {
			setStatusAndReason(HTTP_UNAUTHORIZED);
			sent_ = true;
		}
		bool sent() const override { return sent_; }
		std::string BodyString() const { return body_.str(); }

	  private:
		bool sent_ = false;
		std::ostringstream body_;
	};

	class FakeHTTPServerRequest : public Poco::Net::HTTPServerRequest {
	  public:
		FakeHTTPServerRequest(const std::string &method, const std::string &uri,
							  const std::string &body, Poco::Net::HTTPServerResponse &response,
							  const std::string &bearerToken = "")
			: body_(body), response_(response), params_(new Poco::Net::HTTPServerParams) {
			setMethod(method);
			setURI(uri);
			if (bearerToken.empty()) {
				set("X-INTERNAL-NAME", "owprov-test");
				set("X-API-KEY", "test-key");
			} else {
				set("Authorization", "Bearer " + bearerToken);
			}
			if (!body.empty()) {
				setContentType("application/json");
				setContentLength(static_cast<std::streamsize>(body.size()));
			}
		}
		std::istream &stream() override { return body_; }
		const Poco::Net::SocketAddress &clientAddress() const override { return addr_; }
		const Poco::Net::SocketAddress &serverAddress() const override { return addr_; }
		const Poco::Net::HTTPServerParams &serverParams() const override { return *params_; }
		Poco::Net::HTTPServerResponse &response() const override { return response_; }
		bool secure() const override { return true; }

	  private:
		std::istringstream body_;
		Poco::Net::SocketAddress addr_{"127.0.0.1", 16005};
		Poco::Net::HTTPServerResponse &response_;
		Poco::AutoPtr<Poco::Net::HTTPServerParams> params_;
	};

	template <typename HandlerT>
	Poco::Net::HTTPServerResponse::HTTPStatus
	InvokeHandler(const std::string &method, const std::string &uri,
				  const RESTAPIHandler::BindingMap &bindings, const std::string &body,
				  std::string *responseBody = nullptr, const std::string &bearerToken = "") {
		static RESTAPI_GenericServerAccounting accounting;
		static std::atomic<uint64_t> txId{1};
		FakeHTTPServerResponse response;
		FakeHTTPServerRequest request(method, uri, body, response, bearerToken);
		HandlerT handler(bindings, Poco::Logger::root(), accounting, txId.fetch_add(1),
						 bearerToken.empty());
		handler.handleRequest(request, response);
		if (responseBody != nullptr) {
			*responseBody = response.BodyString();
		}
		return response.getStatus();
	}

	template <typename Handler>
	void CheckLookupFailure(const std::string &table, const std::string &path,
							const std::string &binding, const std::string &existing,
							const std::string &missing) {
		using Status = Poco::Net::HTTPResponse;
		auto get = [&](const std::string &id) {
			return InvokeHandler<Handler>("GET", path + id, {{binding, id}}, "");
		};
		Check(get(existing) == Status::HTTP_OK, table + " existing record must return 200");
		Check(get(missing) == Status::HTTP_NOT_FOUND, table + " missing record must return 404");

		auto session = StorageService()->Pool().get();
		session << "ALTER TABLE " + table + " RENAME TO unavailable", Poco::Data::Keywords::now;
		const auto failed = get(missing);
		session << "ALTER TABLE unavailable RENAME TO " + table, Poco::Data::Keywords::now;
		Check(failed == Status::HTTP_INTERNAL_SERVER_ERROR, table + " failed query must return 500");
		Check(get(existing) == Status::HTTP_OK && get(missing) == Status::HTTP_NOT_FOUND,
			  table + " lookup status must recover when the database recovers");
	}

	void TestRecordLookupStatuses() {
		const std::string missing = MicroServiceCreateUUID();
		ProvObjects::Entity entity;
		entity.info.id = MicroServiceCreateUUID();
		entity.info.name = "lookup entity";
		Check(StorageService()->EntityDB().CreateRecord(entity), "Seed lookup entity");

		ProvObjects::Venue venue;
		venue.info.id = MicroServiceCreateUUID();
		venue.info.name = "lookup venue";
		venue.entity = entity.info.id;
		Check(StorageService()->VenueDB().CreateRecord(venue), "Seed lookup venue");

		ProvObjects::InventoryTag device;
		device.info.id = MicroServiceCreateUUID();
		device.info.name = "lookup inventory";
		device.serialNumber = "aabb00000001";
		device.entity = entity.info.id;
		Check(StorageService()->InventoryDB().CreateRecord(device), "Seed lookup inventory");

		CheckLookupFailure<RESTAPI_entity_handler>("entities", "/api/v1/entity/", "uuid",
												   entity.info.id, missing);
		CheckLookupFailure<RESTAPI_venue_handler>("venues", "/api/v1/venue/", "uuid",
												  venue.info.id, missing);
		CheckLookupFailure<RESTAPI_inventory_handler>("inventory", "/api/v1/inventory/", "serialnumber",
													  device.serialNumber, "aabb00000002");

		{
			auto session = StorageService()->Pool().get();
			session << "ALTER TABLE inventory RENAME TO unavailable", Poco::Data::Keywords::now;
			const auto status = InvokeHandler<RESTAPI_venue_handler>(
				Poco::Net::HTTPRequest::HTTP_PUT,
				"/api/v1/venue/" + venue.info.id + "?rebootAllDevices=true",
				{{"uuid", venue.info.id}}, "{}");
			session << "ALTER TABLE unavailable RENAME TO inventory", Poco::Data::Keywords::now;
			Check(status == Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR,
				  "Venue bulk operation must return 500 when device enumeration fails");
		}

		StorageService()->Pool().shutdown();
		using Status = Poco::Net::HTTPResponse;
		Check(InvokeHandler<RESTAPI_entity_handler>("GET", "/api/v1/entity/" + missing,
				  {{"uuid", missing}}, "") == Status::HTTP_INTERNAL_SERVER_ERROR,
			  "Entity lookup with an unavailable pool must return 500");
		Check(InvokeHandler<RESTAPI_venue_handler>("GET", "/api/v1/venue/" + missing,
				  {{"uuid", missing}}, "") == Status::HTTP_INTERNAL_SERVER_ERROR,
			  "Venue lookup with an unavailable pool must return 500");
		Check(InvokeHandler<RESTAPI_inventory_handler>("GET", "/api/v1/inventory/aabb00000002",
				  {{"serialnumber", "aabb00000002"}}, "") == Status::HTTP_INTERNAL_SERVER_ERROR,
			  "Inventory lookup with an unavailable pool must return 500");
	}

	void TestRestEndpointsAcceptDiscoveredAndRejectUnknownTypes(MockFmsState &fms) {
		// Ensure discovered_ap_x1 is NOT currently in cache, while discovered_sw_y2 IS.
		Check(!DeviceTypeCache()->IsAcceptableDeviceType("discovered_ap_x1"),
			  "precondition: discovered_ap_x1 is absent from cache");

		// 1. Unknown/unrecognized deviceType must be rejected on inventory POST and configuration POST.
		{
			const nlohmann::json invBody = {
				{"serialNumber", "bb0000000001"},
				{"name", "unknown-inv"},
				{"deviceType", "unrecognized_z9"},
				{"devClass", "any"},
			};
			std::string respBody;
			const auto status = InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_POST, "/api/v1/inventory/bb0000000001",
				{{"serialnumber", "bb0000000001"}}, invBody.dump(), &respBody);
			Check(status == Poco::Net::HTTPResponse::HTTP_BAD_REQUEST &&
					  respBody.find("1010:") != std::string::npos,
				  "inventory POST with unrecognized deviceType must return 400 (1010), got: " +
					  respBody);
		}
		{
			const nlohmann::json cfgBody = {
				{"name", "unknown-cfg"},
				{"deviceTypes", {"unrecognized_z9"}},
				{"configuration", nlohmann::json::array()},
			};
			std::string respBody;
			const auto status = InvokeHandler<RESTAPI_configurations_handler>(
				Poco::Net::HTTPRequest::HTTP_POST, "/api/v1/configuration/0", {{"uuid", "0"}},
				cfgBody.dump(), &respBody);
			Check(status == Poco::Net::HTTPResponse::HTTP_BAD_REQUEST &&
					  respBody.find("1010:") != std::string::npos,
				  "configuration POST with unrecognized deviceType must return 400 (1010), got: " +
					  respBody);
		}

		// 2. Discovered missingDeviceSet type (discovered_sw_y2) must be accepted on inventory POST
		//    and configuration POST before any firmware is uploaded for it.
		{
			const nlohmann::json invBody = {
				{"serialNumber", "bb0000000002"},
				{"name", "discovered-inv"},
				{"deviceType", "discovered_sw_y2"},
				{"platform", "SWITCH"},
				{"devClass", "any"},
			};
			std::string respBody;
			const auto status = InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_POST, "/api/v1/inventory/bb0000000002",
				{{"serialnumber", "bb0000000002"}}, invBody.dump(), &respBody);
			Check(status == Poco::Net::HTTPResponse::HTTP_OK,
				  "inventory POST with discovered missingDeviceSet type must return 200, got " +
					  std::to_string(static_cast<int>(status)) + ": " + respBody);
		}

		std::string createdConfigUuid;
		{
			const nlohmann::json cfgBody = {
				{"name", "discovered-cfg"},
				{"deviceTypes", {"discovered_sw_y2"}},
				{"configuration", nlohmann::json::array()},
			};
			std::string respBody;
			const auto status = InvokeHandler<RESTAPI_configurations_handler>(
				Poco::Net::HTTPRequest::HTTP_POST, "/api/v1/configuration/0", {{"uuid", "0"}},
				cfgBody.dump(), &respBody);
			Check(status == Poco::Net::HTTPResponse::HTTP_OK,
				  "configuration POST with discovered missingDeviceSet type must return 200");
			const auto parsed = nlohmann::json::parse(respBody);
			createdConfigUuid = parsed.at("id").get<std::string>();
			Check(!createdConfigUuid.empty(), "created configuration must return id");
		}

		// 3. A discovery-only event refreshes FMS missingDeviceSet so a newly discovered type is accepted.
		//    Inventory and configuration PUT accept it after refresh.
		{
			std::lock_guard<std::mutex> lock(fms.mutex);
			fms.missingDeviceSetTypes.push_back("discovered_ap_x1");
		}
		const int beforeDeviceSet = fms.deviceSetRequests.load();
		DispatchFirmwareEvent(R"({"eventType":"discovered_catalog_changed"})");
		Check(WaitUntil([&]() {
				  return fms.deviceSetRequests.load() > beforeDeviceSet &&
						 DeviceTypeCache()->IsAcceptableDeviceType("discovered_ap_x1");
			  }),
			  "cache must pick up newly discovered_ap_x1 after firmware_events");

		{
			const nlohmann::json invPut = {{"deviceType", "discovered_ap_x1"}, {"devClass", "any"}};
			std::string respBody;
			const auto status = InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_PUT, "/api/v1/inventory/bb0000000002",
				{{"serialnumber", "bb0000000002"}}, invPut.dump(), &respBody);
			Check(status == Poco::Net::HTTPResponse::HTTP_OK,
				  "inventory PUT with newly discovered type must return 200, got: " + respBody);

			const nlohmann::json badInvPut = {{"deviceType", "unrecognized_z9"}, {"devClass", "any"}};
			std::string badRespBody;
			const auto badStatus = InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_PUT, "/api/v1/inventory/bb0000000002",
				{{"serialnumber", "bb0000000002"}}, badInvPut.dump(), &badRespBody);
			Check(badStatus == Poco::Net::HTTPResponse::HTTP_BAD_REQUEST &&
					  badRespBody.find("1010:") != std::string::npos,
				  "inventory PUT with unrecognized type must return 400 (1010), got: " +
					  badRespBody);
		}

		{
			const nlohmann::json cfgPut = {
				{"name", "discovered-cfg-updated"},
				{"deviceTypes", {"discovered_ap_x1"}},
			};
			std::string respBody;
			const auto status = InvokeHandler<RESTAPI_configurations_handler>(
				Poco::Net::HTTPRequest::HTTP_PUT, "/api/v1/configuration/" + createdConfigUuid,
				{{"uuid", createdConfigUuid}}, cfgPut.dump(), &respBody);
			Check(status == Poco::Net::HTTPResponse::HTTP_OK,
				  "configuration PUT with newly discovered type must return 200, got: " + respBody);

			const nlohmann::json badCfgPut = {
				{"name", "discovered-cfg-bad"},
				{"deviceTypes", {"unrecognized_z9"}},
			};
			std::string badRespBody;
			const auto badStatus = InvokeHandler<RESTAPI_configurations_handler>(
				Poco::Net::HTTPRequest::HTTP_PUT, "/api/v1/configuration/" + createdConfigUuid,
				{{"uuid", createdConfigUuid}}, badCfgPut.dump(), &badRespBody);
			Check(badStatus == Poco::Net::HTTPResponse::HTTP_BAD_REQUEST &&
					  badRespBody.find("1010:") != std::string::npos,
				  "configuration PUT with unrecognized type must return 400 (1010), got: " +
					  badRespBody);
		}
	}

	std::string EnvOr(const char *Name, const std::string &Fallback) {
		const char *V = std::getenv(Name);
		return (V && *V) ? std::string(V) : Fallback;
	}

	std::string ReadJobDevicesJson(const std::string &jobId) {
		std::string json, idCopy = jobId;
		Poco::Data::Session s = StorageService()->Pool().get();
		s << "SELECT devices::text FROM jobs WHERE id = $1", Poco::Data::Keywords::into(json),
			Poco::Data::Keywords::use(idCopy), Poco::Data::Keywords::now;
		return json;
	}

	void SetJobTerminalStatus(const std::string &jobId, const std::string &status) {
		std::string idCopy = jobId, stCopy = status;
		Poco::Data::Session s = StorageService()->Pool().get();
		s << "UPDATE jobs SET status = $1, completed_at = 1700000000 WHERE id = $2",
			Poco::Data::Keywords::use(stCopy), Poco::Data::Keywords::use(idCopy),
			Poco::Data::Keywords::now;
	}

	void ExpireJobLease(const std::string &jobId) {
		std::string idCopy = jobId;
		std::uint64_t expired = Utils::Now() - 10;
		Poco::Data::Session s = StorageService()->Pool().get();
		s << "UPDATE jobs SET lease_expires_at = $1 WHERE id = $2",
			Poco::Data::Keywords::use(expired), Poco::Data::Keywords::use(idCopy),
			Poco::Data::Keywords::now;
	}

	struct CaptureChannel : public Poco::Channel {
		std::mutex m;
		std::vector<std::string> lines;
		void log(const Poco::Message &msg) override {
			std::lock_guard<std::mutex> g(m);
			lines.push_back(msg.getText());
		}
		bool containsAll(const std::vector<std::string> &needles) {
			std::lock_guard<std::mutex> g(m);
			for (const auto &line : lines) {
				if (std::all_of(needles.begin(), needles.end(), [&](const std::string &n) {
						return line.find(n) != std::string::npos;
					}))
					return true;
			}
			return false;
		}
	};

	void TestVenueUpgradeRuleLookupFailurePostgres(CaptureChannel &ctrlCap) {
		struct ScanGuard {
			ScanGuard() {
				JobController()->Stop();
				gTestScanIntervalStr = "1";
				JobController()->Start();
			}
			~ScanGuard() {
				JobController()->Stop();
				gTestScanIntervalStr.reset();
				JobController()->Start();
			}
		} scanGuard;
		struct JobSummary {
			std::string status, revision;
			std::uint32_t attempt_count = 0;
			std::uint64_t lease_generation = 0;
		};

		auto mkEnt = [&](const std::string &name, const std::string &parentId,
						 const std::string &fwRule) {
			ProvObjects::Entity e;
			e.info.id = MicroServiceCreateUUID();
			e.info.name = name;
			e.parent = parentId;
			e.deviceRules.rrm = "inherit";
			e.deviceRules.rcOnly = "inherit";
			e.deviceRules.firmwareUpgrade = fwRule;
			Check(StorageService()->EntityDB().CreateRecord(e), "seed F2A entity " + name);
			return e.info.id;
		};
		auto mkVen = [&](const std::string &name, const std::string &entityId,
						 const std::string &parentId, const std::string &fwRule) {
			ProvObjects::Venue v;
			v.info.id = MicroServiceCreateUUID();
			v.info.name = name;
			v.entity = entityId;
			v.parent = parentId;
			v.deviceRules.rrm = "inherit";
			v.deviceRules.rcOnly = "inherit";
			v.deviceRules.firmwareUpgrade = fwRule;
			Check(StorageService()->VenueDB().CreateRecord(v), "seed F2A venue " + name);
			return v.info.id;
		};
		auto mkDev = [&](const std::string &sn, const std::string &venueId) {
			ProvObjects::InventoryTag t;
			t.info.id = MicroServiceCreateUUID();
			t.info.name = sn;
			t.serialNumber = sn;
			t.deviceType = "edgecore_eap101";
			t.devClass = "any";
			t.venue = venueId;
			t.deviceRules.rrm = "inherit";
			t.deviceRules.rcOnly = "inherit";
			t.deviceRules.firmwareUpgrade = "inherit";
			Check(StorageService()->InventoryDB().CreateRecord(t), "seed F2A device " + sn);
		};

		const auto ancestorEnt = mkEnt("f2a-ancestor-ent", EntityDB::RootUUID(), "no");
		const auto childEnt = mkEnt("f2a-child-ent", ancestorEnt, "inherit");
		const auto parentVen = mkVen("f2a-parent-ven", childEnt, "", "inherit");
		const auto childVen = mkVen("f2a-child-ven", "", parentVen, "inherit");
		const auto overrideVen = mkVen("f2a-override-ven", childEnt, "", "yes");
		const std::string snPending = "ff2a00000001", snPriorDone = "ff2a00000002",
						  snOverride = "ff2a00000003";
		mkDev(snPending, childVen);
		mkDev(snPriorDone, childVen);
		mkDev(snOverride, overrideVen);

		{
			Poco::Data::Session s = StorageService()->Pool().get();
			s << "CREATE TABLE IF NOT EXISTS f2a_fault_cfg ("
				 "tbl TEXT PRIMARY KEY, target_id TEXT NOT NULL, fail_on_call INT NOT NULL, "
				 "call_count INT NOT NULL DEFAULT 0)",
				Poco::Data::Keywords::now;
			s << "CREATE OR REPLACE FUNCTION f2a_fault_check(p_tbl TEXT, p_id TEXT) "
				 "RETURNS BOOLEAN LANGUAGE plpgsql AS $$ "
				 "DECLARE v_target TEXT; v_fail INT; v_cnt INT; BEGIN "
				 "SELECT target_id, fail_on_call, call_count INTO v_target, v_fail, v_cnt "
				 "FROM f2a_fault_cfg WHERE tbl = p_tbl; "
				 "IF FOUND AND (v_target = '*' OR v_target = p_id) THEN "
				 "v_cnt := v_cnt + 1; "
				 "UPDATE f2a_fault_cfg SET call_count = v_cnt WHERE tbl = p_tbl; "
				 "IF v_fail < 0 OR (v_fail > 0 AND v_cnt = v_fail) THEN "
				 "RAISE EXCEPTION 'injected f2a read failure on % (%)', p_tbl, p_id; "
				 "END IF; END IF; RETURN TRUE; END; $$",
				Poco::Data::Keywords::now;
		}

		auto wrapFaultViews = [&](bool enable) {
			Poco::Data::Session s = StorageService()->Pool().get();
			for (const std::string tbl : {"venues", "entities", "inventory"}) {
				const std::string keyCol = (tbl == "inventory") ? "serialnumber" : "id";
				if (enable) {
					s << "ALTER TABLE " + tbl + " RENAME TO " + tbl + "_backing",
						Poco::Data::Keywords::now;
					s << "DO $$ DECLARE cols TEXT; BEGIN "
						 "SELECT string_agg(CASE WHEN column_name = 'name' THEN "
						 "'CASE WHEN f2a_fault_check(''' || '" + tbl + "' || ''', " + keyCol + ") THEN name ELSE name END AS name' "
						 "ELSE quote_ident(column_name) END, ', ' ORDER BY ordinal_position) INTO cols "
						 "FROM information_schema.columns "
						 "WHERE table_schema = current_schema() AND table_name = '" + tbl + "_backing'; "
						 "EXECUTE 'CREATE VIEW " + tbl + " AS SELECT ' || cols || ' FROM " + tbl + "_backing'; "
						 "END $$",
						Poco::Data::Keywords::now;
				} else {
					s << "DROP VIEW IF EXISTS " + tbl, Poco::Data::Keywords::now;
					s << "ALTER TABLE " + tbl + "_backing RENAME TO " + tbl,
						Poco::Data::Keywords::now;
				}
			}
		};
		wrapFaultViews(true);

		auto setFault = [&](const std::string &tbl, const std::string &targetId, int failOnCall) {
			Poco::Data::Session s = StorageService()->Pool().get();
			std::string t = tbl, id = targetId;
			int foc = failOnCall;
			s << "DELETE FROM f2a_fault_cfg WHERE tbl <> 'inventory'", Poco::Data::Keywords::now;
			if (!t.empty()) {
				s << "INSERT INTO f2a_fault_cfg (tbl, target_id, fail_on_call, call_count) "
					 "VALUES ($1, $2, $3, 0)",
					Poco::Data::Keywords::use(t), Poco::Data::Keywords::use(id),
					Poco::Data::Keywords::use(foc), Poco::Data::Keywords::now;
			}
		};
		auto faultCallCount = [&](const std::string &tbl) {
			Poco::Data::Session s = StorageService()->Pool().get();
			std::string t = tbl;
			int cnt = 0;
			s << "SELECT COALESCE(MAX(call_count), 0) FROM f2a_fault_cfg WHERE tbl = $1",
				Poco::Data::Keywords::into(cnt), Poco::Data::Keywords::use(t),
				Poco::Data::Keywords::now;
			return cnt;
		};
		auto readJobSummary = [&](const std::string &jobId) {
			JobSummary sum;
			std::string jid = jobId;
			Poco::Data::Session s = StorageService()->Pool().get();
			s << "SELECT status, attempt_count, lease_generation, COALESCE(revision, '') "
				 "FROM jobs WHERE id = $1",
				Poco::Data::Keywords::into(sum.status),
				Poco::Data::Keywords::into(sum.attempt_count),
				Poco::Data::Keywords::into(sum.lease_generation),
				Poco::Data::Keywords::into(sum.revision),
				Poco::Data::Keywords::use(jid), Poco::Data::Keywords::now;
			return sum;
		};
		auto createUpgradeJob = [&](const std::string &venueId, bool seedPriorDone,
									uint32_t maxAttempts = 3) {
			const std::string jobId = MicroServiceCreateUUID();
			std::vector<std::string> sns;
			DurableJobRecord rec;
			Check(StorageService()->JobsDB().CreateVenueJob(
					  jobId, "venue_upgrade", venueId, std::string("rev-1"), "pg-root-user",
					  MicroServiceRuntimeInstanceId(), 120, maxAttempts, sns, rec) ==
					  CreateJobStatus::Created,
				  "create F2A upgrade job");
			if (seedPriorDone) {
				bool ov = false;
				Check(StorageService()->JobsDB().UpdateDeviceStatus(
						  rec.id, rec.owner_instance, rec.lease_generation, snPriorDone,
						  "succeeded", 120, ov) && ov,
					  "seed prior succeeded device");
				rec.devices[snPriorDone] = "succeeded";
			}
			return rec;
		};
		auto hasActiveJobs = [&]() {
			std::lock_guard<std::recursive_mutex> g(JobController()->Mutex_);
			return !JobController()->jobs_.empty();
		};
		auto resetCounters = [&]() {
			gUpgradeCalls.store(0);
			gFirmwareRequests.store(0);
			gFwUpgradeCompletions.store(0);
			Poco::Data::Session s = StorageService()->Pool().get();
			s << "INSERT INTO f2a_fault_cfg (tbl, target_id, fail_on_call, call_count) "
				 "VALUES ('inventory', '*', 0, 0) "
				 "ON CONFLICT (tbl) DO UPDATE SET call_count = 0",
				Poco::Data::Keywords::now;
		};
		auto runInThread = [](VenueUpgrade &job) {
			job.NoteRenewed(120, std::chrono::steady_clock::now());
			job.Start();
			Poco::Thread t("f2a-worker");
			t.start(job);
			t.join();
		};

		const std::vector<std::tuple<std::string, std::string, std::string, int>> faultCases{
			{"second-venue-read", "venues", childVen, 2},
			{"parent-venue-read", "venues", parentVen, 1},
			{"ancestor-entity-read", "entities", ancestorEnt, 1},
		};
		for (const auto &[label, tbl, targetId, failOnCall] : faultCases) {
			for (const uint32_t gen : {1u, 2u}) {
				auto rec = createUpgradeJob(childVen, true);
				if (gen == 2u) {
					Poco::Data::Session s = StorageService()->Pool().get();
					std::string jid = rec.id;
					s << "UPDATE jobs SET lease_generation = 2, attempt_count = 2 WHERE id = $1",
						Poco::Data::Keywords::use(jid), Poco::Data::Keywords::now;
					rec.lease_generation = 2;
					rec.attempt_count = 2;
				}
				Poco::AutoPtr<CaptureChannel> chan(new CaptureChannel());
				Poco::Logger &capLog = Poco::Logger::create("f2a-cap-" + label + "-" + std::to_string(gen),
															 chan, Poco::Message::PRIO_TRACE);
				setFault(tbl, targetId, failOnCall);
				resetCounters();
				VenueUpgrade job(rec, capLog);
				runInThread(job);
				setFault("", "", 0);

				Check(job.IsOwnershipLost(),
					  label + " must mark ownership lost on ORM::ReadFailure");
				Check(gUpgradeCalls.load() == 0 && gFirmwareRequests.load() == 0 &&
						  gFwUpgradeCompletions.load() == 0 && faultCallCount("inventory") == 0,
					  label + " must start no device workers, FMS/OWGW calls, or completion notification");
				Check(chan->containsAll({rec.id, childVen, "generation " + std::to_string(gen)}),
					  label + " diagnostic must log job ID, venue ID, and lease generation");
				const auto after = readJobSummary(rec.id);
				const auto devs = nlohmann::json::parse(ReadJobDevicesJson(rec.id));
				Check(after.status == "running" && after.attempt_count == gen &&
						  after.revision == "rev-1" && devs.at(snPending) == "pending" &&
						  devs.at(snPriorDone) == "succeeded",
					  label + " must keep parent running, attempt_count unchanged, pending untouched, prior done intact");
				SetJobTerminalStatus(rec.id, "failed");
			}
		}

		// Recovery after DB restores with inherited deny ("no")
		{
			auto rec = createUpgradeJob(childVen, true);
			setFault("entities", ancestorEnt, 1);
			resetCounters();
			{
				VenueUpgrade initial(rec, JobController()->Logger());
				runInThread(initial);
				Check(initial.IsOwnershipLost(), "initial attempt must fail on DB read");
			}
			setFault("", "", 0);
			ExpireJobLease(rec.id);
			Check(WaitUntil([&]() { return readJobSummary(rec.id).status == "completed"; }),
				  "recovered deny job must complete");
			const auto devs = nlohmann::json::parse(ReadJobDevicesJson(rec.id));
			Check(readJobSummary(rec.id).attempt_count == 2 && devs.at(snPending) == "failed" &&
					  devs.at(snPriorDone) == "succeeded" && gFirmwareRequests.load() == 0 &&
					  gUpgradeCalls.load() == 0,
				  "recovered job with inherited deny must skip pending without FMS/OWGW calls");
		}

		// Recovery after DB restores with inherited allow ("yes")
		{
			wrapFaultViews(false);
			ProvObjects::Entity anc;
			Check(StorageService()->EntityDB().GetRecord("id", ancestorEnt, anc), "load ancestor");
			anc.deviceRules.firmwareUpgrade = "yes";
			Check(StorageService()->EntityDB().UpdateRecord("id", ancestorEnt, anc), "allow ancestor");
			wrapFaultViews(true);

			auto rec = createUpgradeJob(childVen, true);
			setFault("venues", parentVen, 1);
			resetCounters();
			{
				VenueUpgrade initial(rec, JobController()->Logger());
				runInThread(initial);
				Check(initial.IsOwnershipLost(), "initial attempt must fail on parent venue read");
			}
			setFault("", "", 0);
			ExpireJobLease(rec.id);
			Check(WaitUntil([&]() { return readJobSummary(rec.id).status == "completed"; }),
				  "recovered allow job must complete");
			const auto devs = nlohmann::json::parse(ReadJobDevicesJson(rec.id));
			Check(readJobSummary(rec.id).attempt_count == 2 && devs.at(snPending) == "succeeded" &&
					  devs.at(snPriorDone) == "succeeded" && gUpgradeCalls.load() == 1 &&
					  faultCallCount("inventory") >= 1,
				  "recovered allow job must upgrade only pending device");

			wrapFaultViews(false);
			anc.deviceRules.firmwareUpgrade = "no";
			Check(StorageService()->EntityDB().UpdateRecord("id", ancestorEnt, anc), "restore deny");
			wrapFaultViews(true);
		}

		// Explicit override ("yes") overrides inherited deny ("no")
		{
			auto rec = createUpgradeJob(overrideVen, false);
			resetCounters();
			VenueUpgrade job(rec, JobController()->Logger());
			runInThread(job);
			const auto devs = nlohmann::json::parse(ReadJobDevicesJson(rec.id));
			Check(readJobSummary(rec.id).status == "completed" &&
					  devs.at(snOverride) == "succeeded" && gUpgradeCalls.load() == 1,
				  "explicit venue override must allow upgrade despite ancestor deny");
		}

		// Persistent read failure exhausts max_attempts via background scanner and releases venue
		{
			auto rec = createUpgradeJob(childVen, false, 2);
			setFault("entities", ancestorEnt, -1);
			{
				VenueUpgrade attempt1(rec, JobController()->Logger());
				runInThread(attempt1);
				Check(attempt1.IsOwnershipLost(), "attempt 1 must relinquish on persistent error");
			}
			ExpireJobLease(rec.id);
			Check(WaitUntil([&]() {
					  const auto r = readJobSummary(rec.id);
					  return r.attempt_count == 2 && r.lease_generation == 2 &&
							 ctrlCap.containsAll({rec.id, childVen, "generation 2"}) &&
							 !hasActiveJobs();
				  },
				  std::chrono::milliseconds(5000)),
				  "attempt 2 must log rule lookup failure and relinquish ownership");
			ExpireJobLease(rec.id);
			Check(WaitUntil([&]() { return readJobSummary(rec.id).status == "failed"; }),
				  "persistent failure must mark parent failed after attempt exhaustion");
			setFault("", "", 0);
			wrapFaultViews(false);
			DurableJobRecord nextRec;
			std::vector<std::string> sns;
			Check(StorageService()->JobsDB().CreateVenueJob(
					  MicroServiceCreateUUID(), "venue_upgrade", childVen, std::string("rev-1"),
					  "pg-root-user", MicroServiceRuntimeInstanceId(), 120, 3, sns, nextRec) ==
					  CreateJobStatus::Created,
				  "venue must accept a new job after attempt exhaustion");
			SetJobTerminalStatus(nextRec.id, "failed");
		}

		{
			Poco::Data::Session s = StorageService()->Pool().get();
			s << "DROP FUNCTION IF EXISTS f2a_fault_check(TEXT, TEXT)", Poco::Data::Keywords::now;
			s << "DROP TABLE IF EXISTS f2a_fault_cfg", Poco::Data::Keywords::now;
		}
		std::cout << "[DeviceTypeCacheIntegration_test] PostgreSQL VenueUpgrade F2A rule lookup tests passed.\n";
	}

	void TestVenueJobTransferLockingPostgres(Poco::Util::Application &app) {
		gPgHost = EnvOr("PGHOST", EnvOr("TEST_POSTGRES_HOST", ""));
		if (gPgHost.empty()) {
			std::cout << "[DeviceTypeCacheIntegration_test] PGHOST not set; skipping PostgreSQL transfer-lock handler tests.\n";
			return;
		}
		gPgPort = EnvOr("PGPORT", "5432");
		gPgUser = EnvOr("PGUSER", "postgres");
		gPgPassword = EnvOr("PGPASSWORD", "postgres");
		gPgDatabase = EnvOr("PGDATABASE", "owprov_test");
		Check(gPgDatabase == "owprov_test", "Set PGDATABASE=owprov_test for PostgreSQL tests");

		const std::string baseConn = "host=" + gPgHost + " user=" + gPgUser +
									 " password=" + gPgPassword + " dbname=" + gPgDatabase +
									 " port=" + gPgPort + " connect_timeout=5";
		Poco::Data::PostgreSQL::Connector::registerConnector();
		const std::string schema = "dtc_venue_lock_pg_" + std::to_string(getpid());
		{
			Poco::Data::Session admin("PostgreSQL", baseConn);
			admin << "CREATE SCHEMA IF NOT EXISTS " + schema, Poco::Data::Keywords::now;
			Poco::Data::SessionPool tmpPool(
				"PostgreSQL", baseConn + " options=-csearch_path=" + schema, 1, 2, 10);
			OpenWifi::InventoryDB tmpInv(OpenWifi::DBType::pgsql, tmpPool, Poco::Logger::root());
			(void)tmpInv.Create();
			Poco::Data::Session idxSession = tmpPool.get();
			idxSession << "CREATE UNIQUE INDEX IF NOT EXISTS inventory_serial_canonical_unique_idx "
						  "ON inventory (lower(serialnumber))",
				Poco::Data::Keywords::now;
		}

		struct PgGuard {
			std::string conn, schema;
			Poco::AutoPtr<Poco::Channel> origChan;
			~PgGuard() {
				gPauseInFlightDevice = false;
				gPauseTestJobs = false;
				KafkaManager()->KafkaEnabled_ = false;
				JobController()->Stop();
				if (origChan)
					JobController()->Logger().setChannel(origChan);
				StorageService()->Stop();
				StorageService()->Pool().shutdown();
				unsetenv("PGOPTIONS");
				try {
					Poco::Data::Session s("PostgreSQL", conn);
					s << "DROP SCHEMA IF EXISTS " + schema + " CASCADE", Poco::Data::Keywords::now;
				} catch (...) {
				}
			}
		} pgGuard{baseConn, schema, nullptr};

		setenv("PGOPTIONS", ("-csearch_path=" + schema).c_str(), 1);
		gUsePostgresStorage = true;
		JobController()->initialize(app);
		Poco::AutoPtr<CaptureChannel> jobCtrlCap(new CaptureChannel());
		pgGuard.origChan.assign(JobController()->Logger().getChannel(), true);
		Poco::AutoPtr<Poco::SplitterChannel> splitChan(new Poco::SplitterChannel());
		if (pgGuard.origChan)
			splitChan->addChannel(pgGuard.origChan);
		splitChan->addChannel(jobCtrlCap);
		JobController()->Logger().setChannel(splitChan);
		KafkaManager()->KafkaEnabled_ = true;
		Check(StorageService()->Start() == 0, "PostgreSQL StorageService must start");
		Check(JobController()->Start() == 0, "JobController must start");

		ProvObjects::Entity ent;
		ent.info.id = MicroServiceCreateUUID();
		ent.info.name = "pg-ent";
		ent.parent = EntityDB::RootUUID();
		ent.deviceRules.rrm = "inherit";
		Check(StorageService()->EntityDB().CreateRecord(ent), "seed entity");
		auto mkVenue = [&](const std::string &name, const std::string &sub = "") {
			ProvObjects::Venue v;
			v.info.id = MicroServiceCreateUUID();
			v.info.name = name;
			v.entity = ent.info.id;
			v.subscriber = sub;
			v.deviceRules.rrm = "inherit";
			Check(StorageService()->VenueDB().CreateRecord(v), "seed " + name);
			return v.info.id;
		};
		const auto targetSub = MicroServiceCreateUUID();
		const auto venueA = mkVenue("pg-venue-a"), venueB = mkVenue("pg-venue-b"),
				   venueC = mkVenue("pg-venue-c"), subVenueB = mkVenue("pg-sub-venue-b", targetSub);
		ProvObjects::Operator op;
		op.info.id = MicroServiceCreateUUID();
		op.info.name = "pg-sub-op";
		op.entityId = ent.info.id;
		Check(StorageService()->OperatorDB().CreateRecord(op), "seed operator");

		gLimitedUserId = MicroServiceCreateUUID();
		ProvObjects::ManagementPolicy pol;
		pol.info.id = MicroServiceCreateUUID();
		pol.info.name = "va-only";
		pol.entries.push_back(ProvObjects::ManagementPolicyEntry{
			.users = {gLimitedUserId}, .resources = {"entity", "venue", "inventory"},
			.access = {"FULL"}, .policy = "allow"});
		Check(StorageService()->PolicyDB().CreateRecord(pol), "seed policy");
		ProvObjects::ManagementRole role;
		role.info.id = MicroServiceCreateUUID();
		role.info.name = "va-role";
		role.users = {gLimitedUserId};
		role.managementPolicy = pol.info.id;
		role.venue = venueA;
		Check(StorageService()->RolesDB().CreateRecord(role), "seed role");

		auto mkDev = [&](const std::string &sn, const std::string &vId, const std::string &sub = "") {
			ProvObjects::InventoryTag tag;
			tag.info.id = MicroServiceCreateUUID();
			tag.info.name = sn;
			tag.serialNumber = sn;
			tag.venue = vId;
			tag.entity = vId.empty() ? ent.info.id : "";
			tag.subscriber = sub;
			tag.deviceType = "edgecore_eap101";
			tag.devClass = "any";
			auto tx = StorageService()->BeginTransaction();
			Check(StorageService()->InventoryDB().CreateRecord(tx, tag) &&
					  StorageService()->InventoryDB().MovePlacement(tx, {}, tag) && tx.Commit(),
				  "seed dev " + sn);
		};
		const std::string snPending = "aa2200000001", snDone = "aa2200000002",
						  snSub = "aa2200000003", snIdle = "aa2200000005",
						  snEnt = "aa2200000006", snClaim = "aa2200000007";
		mkDev(snPending, venueA);
		mkDev(snDone, venueA);
		mkDev(snSub, venueA, MicroServiceCreateUUID());
		mkDev(snIdle, venueC);
		mkDev(snEnt, "");
		mkDev(snClaim, venueA);

		auto drainKafka = []() {
			auto &q = KafkaManager()->ProducerThr_.Queue_;
			size_t n = 0;
			while (q.size() > 0) {
				Poco::AutoPtr<Poco::Notification> item(q.dequeueNotification());
				if (dynamic_cast<const KafkaMessage *>(item.get()) != nullptr)
					++n;
			}
			return n;
		};
		auto resetSpies = [&]() {
			drainKafka();
			gConfigureCalls = 0;
			gSetOwnerShipCalls = 0;
			gSetSubscriberCalls = 0;
		};
		auto readJobDevicesJson = ReadJobDevicesJson;
		auto setJobTerminalStatus = SetJobTerminalStatus;
		auto expireJobLease = ExpireJobLease;
		auto putInventory = [](const std::string &sn, const nlohmann::json &body,
							   const std::string &token = "pg-root-token",
							   std::string *respBody = nullptr) {
			return InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_PUT, "/api/v1/inventory/" + sn,
				{{"serialnumber", sn}}, body.dump(), respBody, token);
		};
		auto assertUnchanged = [&](const std::string &sn, const std::string &expectedVenue,
								   const std::string &otherVenue, const std::string &jobId,
								   const std::string &expectedJson) {
			ProvObjects::InventoryTag cur;
			Check(StorageService()->InventoryDB().GetRecord("serialNumber", sn, cur) &&
					  cur.venue == expectedVenue, sn + " must stay in source venue");
			ProvObjects::Venue vs, vd;
			Check(StorageService()->VenueDB().GetRecord("id", expectedVenue, vs) &&
					  std::find(vs.devices.begin(), vs.devices.end(), cur.info.id) != vs.devices.end(),
				  "source venue devices list must stay intact");
			Check(StorageService()->VenueDB().GetRecord("id", otherVenue, vd) &&
					  std::find(vd.devices.begin(), vd.devices.end(), cur.info.id) == vd.devices.end(),
				  "destination venue devices list must stay intact");
			Check(readJobDevicesJson(jobId) == expectedJson && drainKafka() == 0 &&
					  gSetOwnerShipCalls == 0 && gConfigureCalls == 0 && gSetSubscriberCalls == 0,
				  "rejected transfer must emit no Kafka/OWGW updates or alter job snapshot");
		};
		auto assertBlockedTransfer = [&](const std::string &sn, const nlohmann::json &body,
										 const std::string &otherVenue, const std::string &jobId,
										 const std::string &expectedJson, const std::string &msg) {
			resetSpies();
			std::string conflictBody;
			Check(putInventory(sn, body, "pg-root-token", &conflictBody) ==
						  Poco::Net::HTTPResponse::HTTP_CONFLICT &&
					  conflictBody.find("1203:") != std::string::npos,
				  msg);
			assertUnchanged(sn, venueA, otherVenue, jobId, expectedJson);
		};
		auto startPausedVenueJob = [&](const std::string &venueId, const std::string &query,
									   bool pauseInFlight) {
			const int prevStarted = gStartedTestJobs.load();
			gPauseTestJobs = true;
			gInFlightDeviceEntered = false;
			gPauseInFlightDevice = pauseInFlight;
			std::string resp;
			Check(InvokeHandler<RESTAPI_venue_handler>(
					  Poco::Net::HTTPRequest::HTTP_PUT, "/api/v1/venue/" + venueId + "?" + query,
					  {{"uuid", venueId}}, "{}", &resp, "pg-root-token") ==
					  Poco::Net::HTTPResponse::HTTP_OK,
				  "start " + query);
			Check(WaitUntil([&]() { return gStartedTestJobs.load() > prevStarted; }),
				  "test job worker must enter run()");
			return nlohmann::json::parse(resp).at("jobId").get<std::string>();
		};
		auto finishPausedVenueJob = [&](const std::string &jobId, const std::string &status) {
			setJobTerminalStatus(jobId, status);
			gPauseInFlightDevice = false;
			gPauseTestJobs = false;
			Check(WaitUntil([&]() { return gActiveTestJobs.load() == 0; }),
				  "test job worker must exit before next iteration");
			gInFlightDeviceEntered = false;
		};

		Check(InvokeHandler<RESTAPI_venue_handler>(Poco::Net::HTTPRequest::HTTP_PUT,
												   "/api/v1/venue/" + venueA + "?rebootAllDevices=true",
												   {{"uuid", venueA}}, "{}", nullptr) ==
				  Poco::Net::HTTPResponse::HTTP_FORBIDDEN,
			  "empty requester id on PostgreSQL must return 403");

		int opIdx = 0;
		for (const auto &opQuery : std::vector<std::string>{
				 "updateAllDevices=true", "rebootAllDevices=true",
				 "upgradeAllDevices=true&revision=TIP-v1.0.0"}) {
			const auto jobId = startPausedVenueJob(venueA, opQuery, true);
			bool valid = false;
			Check(StorageService()->JobsDB().UpdateDeviceStatus(jobId, "owprov-test", 1, snDone,
																  "succeeded", 180, valid) && valid,
				  "mark snDone succeeded");
			const std::string snPost = "aa220000010" + std::to_string(opIdx++);
			mkDev(snPost, venueA);
			const auto snapJson = readJobDevicesJson(jobId);

			Check(WaitUntil([&]() { return gInFlightDeviceEntered.load(); }),
				  "in-flight device operation must start executing");
			assertBlockedTransfer(snPending, {{"venue", venueB}, {"devClass", "any"}}, venueB,
								  jobId, snapJson, "in-flight A->B during " + opQuery);

			Check(putInventory(snPending, {{"venue", venueB}, {"devClass", "any"}},
							   "pg-limited-token") == Poco::Net::HTTPResponse::HTTP_FORBIDDEN,
				  "non-root without destination permission must get 403");
			Check(putInventory(snSub, {{"venue", venueB}, {"devClass", "any"}}) ==
					  Poco::Net::HTTPResponse::HTTP_BAD_REQUEST,
				  "subscriber-assigned device must get 400 StillInUse");

			for (const auto &[sn, body, label] : std::vector<std::tuple<std::string, nlohmann::json, std::string>>{
					 {snPending, {{"venue", venueB}, {"devClass", "any"}}, "pending A->B"},
					 {snDone, {{"venue", venueB}, {"devClass", "any"}}, "succeeded A->B"},
					 {snPost, {{"venue", venueB}, {"devClass", "any"}}, "post-snapshot A->B"},
					 {snPending, {{"entity", ent.info.id}, {"devClass", "any"}}, "A->entity clear"},
					 {snPending, {{"venue", ""}, {"devClass", "any"}}, "explicit venue clear"}}) {
				assertBlockedTransfer(sn, body, venueB, jobId, snapJson, label + " during " + opQuery);
			}

			resetSpies();
			const auto claimBody =
				nlohmann::json{{"name", "claim-blocked"}, {"subscriberId", targetSub},
							   {"serialNumber", snClaim}, {"deviceGroup", "olg"},
							   {"operatorId", op.info.id}, {"deviceType", "edgecore_eap101"}}
					.dump();
			Check(InvokeHandler<RESTAPI_sub_devices_handler>(
					  Poco::Net::HTTPRequest::HTTP_POST, "/api/v1/subscriberDevice/0",
					  {{"uuid", "0"}}, claimBody, nullptr, "pg-root-token") ==
					  Poco::Net::HTTPResponse::HTTP_CONFLICT,
				  "subscriber claim out of venueA during " + opQuery + " must return 409");
			ProvObjects::SubscriberDevice absentSub;
			Check(!StorageService()->SubscriberDeviceDB().GetRecord("serialNumber", snClaim,
																	absentSub),
				  "conflicted subscriber claim must roll back subscriber_devices row");
			assertUnchanged(snClaim, venueA, subVenueB, jobId, snapJson);

			if (opQuery == "rebootAllDevices=true") {
				expireJobLease(jobId);
				assertBlockedTransfer(snPending, {{"venue", venueB}, {"devClass", "any"}}, venueB,
									  jobId, snapJson, "expired running job A->B");
			}
			finishPausedVenueJob(jobId, (opQuery == "rebootAllDevices=true") ? "failed" : "completed");
		}

		// Destination B running job allows C->B, entity->B, same-venue edit, and fails closed on DB error
		mkDev("bb2200000001", venueB);
		const auto bJobId = startPausedVenueJob(venueB, "rebootAllDevices=true", false);
		const auto bSnapBefore = readJobDevicesJson(bJobId);
		for (const auto &[sn, body, label] : std::vector<std::tuple<std::string, nlohmann::json, std::string>>{
				 {snIdle, {{"venue", venueB}, {"devClass", "any"}}, "idle C->running B"},
				 {snEnt, {{"venue", venueB}, {"devClass", "any"}}, "entity->running B"},
				 {std::string("bb2200000001"), {{"name", "same-venue-edit"}, {"devClass", "any"}}, "same-venue edit"}}) {
			Check(putInventory(sn, body) == Poco::Net::HTTPResponse::HTTP_OK, label + " must succeed");
		}
		Check(readJobDevicesJson(bJobId) == bSnapBefore, "entering B must leave B snapshot unchanged");

		{
			Poco::Data::Session s = StorageService()->Pool().get();
			s << "ALTER TABLE jobs RENAME TO jobs_unavailable", Poco::Data::Keywords::now;
			const auto errSt = putInventory(snIdle, {{"venue", venueA}, {"devClass", "any"}});
			s << "ALTER TABLE jobs_unavailable RENAME TO jobs", Poco::Data::Keywords::now;
			ProvObjects::InventoryTag cur;
			Check(errSt == Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR &&
					  StorageService()->InventoryDB().GetRecord("serialNumber", snIdle, cur) &&
					  cur.venue == venueB,
				  "DB error during transfer check must return 500 and leave device in venueB");
		}
		finishPausedVenueJob(bJobId, "completed");
		Check(putInventory(snPending, {{"venue", venueB}, {"devClass", "any"}}) ==
				  Poco::Net::HTTPResponse::HTTP_OK,
			  "transfer A->B must succeed after venueA job completed/failed");

		// F8: Inventory & subscriber-device deletion blocked during running venue job, allowed after completion
		{
			auto isConflict1203 = [](const std::string &body) {
				const auto j = nlohmann::json::parse(body);
				return j.at("ErrorCode") == 409 &&
					   j.at("ErrorDescription").get<std::string>().find("1203:") !=
						   std::string::npos;
			};

			const std::string delJobId = startPausedVenueJob(venueA, "rebootAllDevices=true", false);
			const std::string delSnap = readJobDevicesJson(delJobId);
			resetSpies();
			std::string invDelBody;
			const auto invDelSt = InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_DELETE, "/api/v1/inventory/" + snDone,
				{{"serialnumber", snDone}}, "", &invDelBody, "pg-root-token");
			ProvObjects::InventoryTag curInv;
			Check(invDelSt == Poco::Net::HTTPResponse::HTTP_CONFLICT &&
					  isConflict1203(invDelBody) && drainKafka() == 0 &&
					  readJobDevicesJson(delJobId) == delSnap &&
					  StorageService()->InventoryDB().GetRecord("serialNumber", snDone, curInv) &&
					  curInv.venue == venueA,
				  "inventory DELETE must return 409 and leave device in venueA while venueA job is running");

			finishPausedVenueJob(delJobId, "completed");
			Check(InvokeHandler<RESTAPI_inventory_handler>(
					  Poco::Net::HTTPRequest::HTTP_DELETE, "/api/v1/inventory/" + snDone,
					  {{"serialnumber", snDone}}, "", nullptr, "pg-root-token") ==
					  Poco::Net::HTTPResponse::HTTP_OK,
				  "inventory DELETE must succeed after venueA job completes");
			Check(InvokeHandler<RESTAPI_inventory_handler>(
					  Poco::Net::HTTPRequest::HTTP_POST, "/api/v1/inventory/" + snDone,
					  {{"serialnumber", snDone}},
					  nlohmann::json({{"serialNumber", snDone},
									  {"name", snDone},
									  {"deviceType", "edgecore_eap101"},
									  {"devClass", "any"},
									  {"venue", venueB}})
						  .dump(),
					  nullptr, "pg-root-token") == Poco::Net::HTTPResponse::HTTP_OK &&
					  StorageService()->InventoryDB().GetRecord("serialNumber", snDone, curInv) &&
					  curInv.venue == venueB,
				  "deleted device must be recreatable in venueB after venueA job completes");

			const std::string snSubDel = "aa2200000008";
			std::string subCreateResp;
			Check(InvokeHandler<RESTAPI_sub_devices_handler>(
					  Poco::Net::HTTPRequest::HTTP_POST, "/api/v1/subscriberDevice/0",
					  {{"uuid", "0"}},
					  nlohmann::json({{"serialNumber", snSubDel},
									  {"name", snSubDel},
									  {"deviceType", "edgecore_eap101"},
									  {"subscriberId", targetSub},
									  {"operatorId", op.info.id},
									  {"deviceGroup", "olg"}})
						  .dump(),
					  &subCreateResp, "pg-root-token") == Poco::Net::HTTPResponse::HTTP_OK,
				  "seed subscriber device in subVenueB for F8 delete check");
			const std::string subDelId = nlohmann::json::parse(subCreateResp).at("id").get<std::string>();

			const std::string subJobId = startPausedVenueJob(subVenueB, "rebootAllDevices=true", false);
			resetSpies();
			std::string subDelBody;
			const auto subDelSt = InvokeHandler<RESTAPI_sub_devices_handler>(
				Poco::Net::HTTPRequest::HTTP_DELETE, "/api/v1/subscriberDevice/" + subDelId,
				{{"uuid", subDelId}}, "", &subDelBody, "pg-root-token");
			Check(subDelSt == Poco::Net::HTTPResponse::HTTP_CONFLICT &&
					  isConflict1203(subDelBody) && drainKafka() == 0 &&
					  StorageService()->InventoryDB().GetRecord("serialNumber", snSubDel, curInv) &&
					  curInv.venue == subVenueB,
				  "subscriberDevice DELETE must return 409 and leave device in subVenueB");

			finishPausedVenueJob(subJobId, "completed");
			Check(InvokeHandler<RESTAPI_sub_devices_handler>(
					  Poco::Net::HTTPRequest::HTTP_DELETE, "/api/v1/subscriberDevice/" + subDelId,
					  {{"uuid", subDelId}}, "", nullptr, "pg-root-token") ==
					  Poco::Net::HTTPResponse::HTTP_OK,
				  "subscriberDevice DELETE must succeed after subVenueB job completes");
		}

		auto testJobLeaseHeartbeatSafeguards = [&]() {
			struct Guard {
				~Guard() {
					gPauseInFlightDevice = false;
					gInFlightDeviceEntered = false;
					gPauseTestJobs = false;
					JobController()->Stop();
					gUseRealConfigUpdater = false;
					gTestLeaseDurationStr.reset();
					gTestHeartbeatStr.reset();
					JobController::SetTimingOverridesForTesting(0, 0);
				}
			} guard;
			auto setLeaseExpiry = [&](std::string jid, std::uint64_t ts) {
				Poco::Data::Session s = StorageService()->Pool().get();
				s << "UPDATE jobs SET lease_expires_at = $1 WHERE id = $2",
					Poco::Data::Keywords::use(ts), Poco::Data::Keywords::use(jid),
					Poco::Data::Keywords::now;
			};
			auto readJobFields = [&](std::string jid, std::string &st, std::uint64_t &exp) {
				Poco::Data::Session s = StorageService()->Pool().get();
				s << "SELECT status, lease_expires_at FROM jobs WHERE id = $1",
					Poco::Data::Keywords::into(st), Poco::Data::Keywords::into(exp),
					Poco::Data::Keywords::use(jid), Poco::Data::Keywords::now;
			};

			JobController()->Stop();
			Check(JobController::LeaseDurationSeconds() == 180 &&
					  JobController::HeartbeatIntervalSeconds() == 30,
				  "F6 defaults must remain 180/30 seconds");

			const struct { const char *l, *h; std::uint64_t el, eh; } cases[] = {
				{"", "30", 90, 30},       {"   ", " ", 90, 1},      {"abc", "xyz", 90, 1},
				{"0", "30", 90, 30},      {"-5", "30", 90, 30},    {"3", "30", 90, 30},
				{"89", "30", 90, 30},     {"90", "30", 90, 30},    {"240", "30", 240, 30},
				{"86400", "30", 86400, 30}, {"100000", "30", 86400, 30},
				{"180", "120", 180, 60},  {"90", "60", 90, 30},    {"180", "0", 180, 1},
				{"180", "-10", 180, 1},
			};
			for (const auto &c : cases) {
				gTestLeaseDurationStr = c.l;
				gTestHeartbeatStr = c.h;
				Check(JobController::LeaseDurationSeconds() == c.el &&
						  JobController::HeartbeatIntervalSeconds() == c.eh,
					  "F6 clamping mismatch for lease='" + std::string(c.l) + "' hb='" + c.h + "'");
			}

			gTestLeaseDurationStr = "3";
			gTestHeartbeatStr = "120";
			JobController()->Start();
			JobController()->Stop();
			Check(jobCtrlCap->containsAll({"job.lease.duration", "'3'", "90"}) &&
					  jobCtrlCap->containsAll({"job.heartbeat.interval", "'120'", "30"}),
				  "F6 startup diagnostics must identify low-end offending setting and effective value");
			gTestLeaseDurationStr = "100000";
			gTestHeartbeatStr = "30";
			JobController()->Start();
			JobController()->Stop();
			Check(jobCtrlCap->containsAll({"job.lease.duration", "'100000'", "86400"}),
				  "F6 startup diagnostics must identify upper-bound clamped lease");
			gTestLeaseDurationStr.reset();
			gTestHeartbeatStr.reset();

			ProvObjects::DeviceConfiguration f6Cfg;
			f6Cfg.info.id = MicroServiceCreateUUID();
			f6Cfg.info.name = "f6-cfg";
			f6Cfg.deviceTypes = {"edgecore_eap101"};
			f6Cfg.configuration.push_back(ProvObjects::DeviceConfigurationElement{
				.name = "unit", .description = "f6", .weight = 1,
				.configuration = R"({"unit":{"timezone":"UTC"}})"});
			Check(StorageService()->ConfigurationDB().CreateRecord(f6Cfg),
				  "seed F6 configuration");

			ProvObjects::Venue f6V;
			f6V.info.id = MicroServiceCreateUUID();
			f6V.info.name = "f6-ven";
			f6V.entity = ent.info.id;
			f6V.deviceRules.rrm = "inherit";
			Check(StorageService()->VenueDB().CreateRecord(f6V), "seed F6 venue");
			const std::string snF6 = "ff0600000001";
			ProvObjects::InventoryTag f6Inv;
			f6Inv.info.id = MicroServiceCreateUUID();
			f6Inv.info.name = snF6;
			f6Inv.serialNumber = snF6;
			f6Inv.deviceType = "edgecore_eap101";
			f6Inv.devClass = "any";
			f6Inv.venue = f6V.info.id;
			f6Inv.deviceConfiguration = {f6Cfg.info.id};
			f6Inv.deviceRules.rrm = "inherit";
			Check(StorageService()->InventoryDB().CreateRecord(f6Inv), "seed F6 device");

			gUseRealConfigUpdater = true;
			JobController()->SetJobFactory(CreateTestJob);
			JobController::SetTimingOverridesForTesting(6, 4);
			Check(JobController()->Start() == 0, "start JobController for F6 heartbeat test");

			gConfigureCalls.store(0);
			gInFlightDeviceEntered.store(false);
			gPauseInFlightDevice.store(true);
			std::string venueBody;
			Check(InvokeHandler<RESTAPI_venue_handler>(
					  Poco::Net::HTTPRequest::HTTP_PUT,
					  "/api/v1/venue/" + f6V.info.id + "?updateAllDevices=true",
					  {{"uuid", f6V.info.id}, {"updateAllDevices", "true"}}, "{}",
					  &venueBody, "pg-root-token") == Poco::Net::HTTPResponse::HTTP_OK,
				  "F6 enqueue real VenueConfigUpdater job");
			const std::string job1 = nlohmann::json::parse(venueBody).at("jobId").get<std::string>();
			Check(WaitUntil([&]() { return gInFlightDeviceEntered.load(); }),
				  "F6 GW Configure must block in flight");

			std::string j1Status;
			std::uint64_t initialExpiry = 0, renewedExpiry = 0;
			readJobFields(job1, j1Status, initialExpiry);
			Check(WaitUntil([&]() { return Utils::Now() + 3 >= initialExpiry; },
							std::chrono::milliseconds(5000)),
				  "wait into delayed-renewal margin");
			readJobFields(job1, j1Status, renewedExpiry);
			std::vector<DurableJobRecord> claimed, exhausted;
			Check(j1Status == "running" && renewedExpiry == initialExpiry &&
					  StorageService()->JobsDB().ClaimExpiredJobs("owprov-replica-2", 6, 10, claimed) &&
					  claimed.empty() && gConfigureCalls.load() == 1,
				  "F6 replica-2 must not reclaim during delayed-renewal interval (no row lock)");

			Check(WaitUntil([&]() {
					  readJobFields(job1, j1Status, renewedExpiry);
					  return renewedExpiry > initialExpiry;
				  }, std::chrono::milliseconds(6000)) &&
					  WaitUntil([&]() { return Utils::Now() > initialExpiry; },
								std::chrono::milliseconds(8000)) &&
					  StorageService()->JobsDB().ClaimExpiredJobs("owprov-replica-2", 6, 10, claimed) &&
					  claimed.empty() && gConfigureCalls.load() == 1,
				  "F6 heartbeat must renew lease and keep blocking replica-2 beyond original expiry");

			gPauseInFlightDevice.store(false);
			Check(WaitUntil([&]() {
					  readJobFields(job1, j1Status, renewedExpiry);
					  return j1Status == "completed";
				  }) && gConfigureCalls.load() == 1,
				  "F6 in-flight job1 must complete with only one Configure command");

			JobController()->Stop();
			gUseRealConfigUpdater = false;
			const std::string job2 = MicroServiceCreateUUID();
			std::vector<std::string> sns2{snF6};
			DurableJobRecord created2;
			std::string j2Status;
			std::uint64_t j2Exp = 0;
			bool ownership = false;
			Check(StorageService()->JobsDB().CreateVenueJob(
					  job2, "venue_config_update", f6V.info.id, std::nullopt, "pg-root",
					  "owprov-replica-1", 3, 2, sns2, created2) == CreateJobStatus::Created,
				  "seed F6 fast-recovery job2");
			setLeaseExpiry(job2, Utils::Now() - 1);
			Check(StorageService()->JobsDB().ClaimExpiredJobs("owprov-replica-2", 3, 10, claimed) &&
					  claimed.size() == 1 && claimed[0].id == job2 &&
					  claimed[0].attempt_count == 2 && claimed[0].lease_generation == 2 &&
					  StorageService()->JobsDB().UpdateDeviceStatus(
						  job2, "owprov-replica-1", 1, snF6, "succeeded", 3, ownership) &&
					  !ownership,
				  "F6 reclaim increments generation and rejects stale replica-1 write");
			setLeaseExpiry(job2, Utils::Now() - 1);
			Check(StorageService()->JobsDB().FailJobsWithExhaustedAttempts(exhausted) &&
					  std::any_of(exhausted.begin(), exhausted.end(),
								  [&](const DurableJobRecord &r) { return r.id == job2; }),
				  "F6 bounded attempt exhaustion marks expired job2 failed");
			readJobFields(job2, j2Status, j2Exp);
			Check(j2Status == "failed", "F6 job2 status must be failed");
		};

		auto testJobScanAndAttemptConfigSafeguards = [&]() {
			struct Guard {
				~Guard() {
					gPauseInFlightDevice = false;
					gInFlightDeviceEntered = false;
					gPauseTestJobs = false;
					JobController()->Stop();
					gUseRealConfigUpdater = false;
					gTestScanIntervalStr.reset();
					gTestMaxAttemptsStr.reset();
					JobController::SetTimingOverridesForTesting(0, 0);
				}
			} guard;
			auto readJobRow = [&](std::string jid, std::string &st, std::string &owner,
								  std::uint32_t &att, std::uint32_t &maxAtt, std::uint64_t &gen) {
				Poco::Data::Session s = StorageService()->Pool().get();
				s << "SELECT status, owner_instance, attempt_count, max_attempts, lease_generation "
					 "FROM jobs WHERE id = $1",
					Poco::Data::Keywords::into(st), Poco::Data::Keywords::into(owner),
					Poco::Data::Keywords::into(att), Poco::Data::Keywords::into(maxAtt),
					Poco::Data::Keywords::into(gen), Poco::Data::Keywords::use(jid),
					Poco::Data::Keywords::now;
			};

			JobController()->Stop();
			gTestScanIntervalStr.reset();
			gTestMaxAttemptsStr.reset();
			Check(JobController::ScanIntervalSeconds() == 30 && JobController::MaxAttempts() == 3,
				  "F8 missing settings must retain 30s scan interval and 3 attempts");

			const struct { const char *v; std::uint64_t exp; } scanCases[] = {
				{"", 30},    {"   ", 30}, {"abc", 30},   {"0", 30},
				{"-1", 30},  {"-5", 30},  {"1", 1},      {"15", 15},
				{"86400", 86400}, {"86401", 30},
				{"9223372036854775808", 30}, {"99999999999999999999", 30},
			};
			for (const auto &c : scanCases) {
				gTestScanIntervalStr = c.v;
				Check(JobController::ScanIntervalSeconds() == c.exp,
					  "F8 scan interval mismatch for '" + std::string(c.v) + "'");
			}
			const struct { const char *v; std::uint32_t exp; } attemptCases[] = {
				{"", 3},     {"   ", 3},  {"abc", 3},    {"0", 3},
				{"-1", 3},   {"1", 1},    {"5", 5},      {"100", 100},
				{"101", 3},  {"2147483648", 3}, {"4294967296", 3},
				{"9223372036854775808", 3}, {"99999999999999999999", 3},
			};
			for (const auto &c : attemptCases) {
				gTestMaxAttemptsStr = c.v;
				Check(JobController::MaxAttempts() == c.exp,
					  "F8 max attempts mismatch for '" + std::string(c.v) + "'");
			}

			gTestScanIntervalStr = "-1";
			gTestMaxAttemptsStr = "4294967296";
			JobController()->Start();
			JobController()->Stop();
			Check(jobCtrlCap->containsAll({"job.scan.interval", "'-1'", "30"}) &&
					  jobCtrlCap->containsAll({"job.max.attempts", "'4294967296'", "3"}),
				  "F8 diagnostics must identify invalid key, supplied value, and fallback");

			ProvObjects::DeviceConfiguration f8Cfg;
			f8Cfg.info.id = MicroServiceCreateUUID();
			f8Cfg.info.name = "f8-cfg";
			f8Cfg.deviceTypes = {"edgecore_eap101"};
			f8Cfg.configuration.push_back(ProvObjects::DeviceConfigurationElement{
				.name = "unit", .description = "f8", .weight = 1,
				.configuration = R"({"unit":{"timezone":"UTC"}})"});
			Check(StorageService()->ConfigurationDB().CreateRecord(f8Cfg), "seed F8 config");
			ProvObjects::Venue f8V;
			f8V.info.id = MicroServiceCreateUUID();
			f8V.info.name = "f8-ven";
			f8V.entity = ent.info.id;
			f8V.deviceRules.rrm = "inherit";
			Check(StorageService()->VenueDB().CreateRecord(f8V), "seed F8 venue");
			const std::string snDone = "ff0800000001", snPend = "ff0800000002";
			for (const auto &sn : {snDone, snPend}) {
				ProvObjects::InventoryTag inv;
				inv.info.id = MicroServiceCreateUUID();
				inv.info.name = sn;
				inv.serialNumber = sn;
				inv.deviceType = "edgecore_eap101";
				inv.devClass = "any";
				inv.venue = f8V.info.id;
				inv.deviceConfiguration = {f8Cfg.info.id};
				inv.deviceRules.rrm = "inherit";
				Check(StorageService()->InventoryDB().CreateRecord(inv), "seed F8 device " + sn);
			}

			// Invalid scan interval (-1) falls back to 30s -> controller scan loop still reclaims and processes only pending
			gTestMaxAttemptsStr.reset();
			gTestScanIntervalStr = "-1";
			const std::string jobAc4 = MicroServiceCreateUUID();
			std::vector<std::string> ac4Sns;
			DurableJobRecord ac4Created;
			bool ownership = false;
			Check(StorageService()->JobsDB().CreateVenueJob(
					  jobAc4, "venue_config_update", f8V.info.id, std::nullopt, "pg-root",
					  "crashed-replica-old", 60, JobController::MaxAttempts(), ac4Sns, ac4Created) ==
					  CreateJobStatus::Created &&
					  StorageService()->JobsDB().UpdateDeviceStatus(
						  jobAc4, "crashed-replica-old", 1, snDone, "succeeded", 60, ownership) &&
					  ownership,
				  "seed F8 AC4 partially completed job");
			ExpireJobLease(jobAc4);

			gConfigureCalls.store(0);
			gPauseInFlightDevice.store(false);
			gUseRealConfigUpdater = true;
			JobController()->SetJobFactory(CreateTestJob);
			JobController::SetTimingOverridesForTesting(3, 1);
			Check(JobController()->Start() == 0, "start JobController with invalid scan interval");
			std::string st, owner;
			std::uint32_t att = 0, maxAtt = 0;
			std::uint64_t gen = 0;
			Check(WaitUntil([&]() {
					  readJobRow(jobAc4, st, owner, att, maxAtt, gen);
					  return st == "completed";
				  }, std::chrono::milliseconds(5000)) &&
					  owner == "owprov-test" && att == 2 && gen == 2 &&
					  gConfigureCalls.load() == 1 &&
					  nlohmann::json::parse(ReadJobDevicesJson(jobAc4)).at(snDone) == "succeeded",
				  "F8 invalid scan interval must reclaim via scan loop and process only pending");
			JobController()->Stop();

			// Persisted effective max_attempts=1: exhaustion marks failed with no extra dispatch and releases venue
			gTestMaxAttemptsStr = "1";
			gTestScanIntervalStr = "1";
			gUseRealConfigUpdater = false;
			gPauseTestJobs.store(true);
			gStartedTestJobs.store(0);
			Check(JobController()->Start() == 0, "start JobController with max_attempts=1");
			std::string ac5Body;
			Check(InvokeHandler<RESTAPI_venue_handler>(
					  Poco::Net::HTTPRequest::HTTP_PUT,
					  "/api/v1/venue/" + f8V.info.id + "?updateAllDevices=true",
					  {{"uuid", f8V.info.id}, {"updateAllDevices", "true"}}, "{}",
					  &ac5Body, "pg-root-token") == Poco::Net::HTTPResponse::HTTP_OK,
				  "enqueue F8 AC5 job");
			const std::string jobAc5 = nlohmann::json::parse(ac5Body).at("jobId").get<std::string>();
			readJobRow(jobAc5, st, owner, att, maxAtt, gen);
			Check(maxAtt == 1, "F8 effective max_attempts=1 must persist for new job");
			Check(WaitUntil([&]() { return gStartedTestJobs.load() >= 1; }),
				  "F8 AC5 initial attempt must start before simulated crash");
			JobController()->Stop();
			gPauseTestJobs.store(false);
			const int startsBeforeExhaustion = gStartedTestJobs.load();
			ExpireJobLease(jobAc5);

			gUseRealConfigUpdater = true;
			gConfigureCalls.store(0);
			Check(JobController()->Start() == 0, "restart JobController to scan exhausted job");
			Check(WaitUntil([&]() {
					  readJobRow(jobAc5, st, owner, att, maxAtt, gen);
					  return st == "failed";
				  }, std::chrono::milliseconds(5000)) &&
					  gStartedTestJobs.load() == startsBeforeExhaustion &&
					  gConfigureCalls.load() == 0,
				  "F8 exhaustion scan must fail job without another dispatch");

			Check(InvokeHandler<RESTAPI_inventory_handler>(
					  Poco::Net::HTTPRequest::HTTP_PUT, "/api/v1/inventory/" + snDone,
					  {{"serialnumber", snDone}},
					  nlohmann::json({{"serialNumber", snDone}, {"venue", venueB}, {"devClass", "any"}}).dump(),
					  nullptr, "pg-root-token") == Poco::Net::HTTPResponse::HTTP_OK,
				  "F8 exhausted job must release venue for outbound transfer");
			JobController()->Stop();
			gTestMaxAttemptsStr = "4294967296";
			Check(JobController()->Start() == 0, "restart JobController with invalid max_attempts");
			std::string nextAc5Body;
			Check(InvokeHandler<RESTAPI_venue_handler>(
					  Poco::Net::HTTPRequest::HTTP_PUT,
					  "/api/v1/venue/" + f8V.info.id + "?updateAllDevices=true",
					  {{"uuid", f8V.info.id}, {"updateAllDevices", "true"}}, "{}",
					  &nextAc5Body, "pg-root-token") == Poco::Net::HTTPResponse::HTTP_OK,
				  "F8 exhausted job must release venue for a new job");
			const std::string nextJobAc5 = nlohmann::json::parse(nextAc5Body).at("jobId").get<std::string>();
			Check(WaitUntil([&]() {
					  readJobRow(nextJobAc5, st, owner, att, maxAtt, gen);
					  return st == "completed";
				  }, std::chrono::milliseconds(5000)) &&
					  maxAtt == 3,
				  "F8 follow-up job on released venue must persist fallback max_attempts=3 and complete");
		};

		TestVenueUpgradeRuleLookupFailurePostgres(*jobCtrlCap);
		testJobLeaseHeartbeatSafeguards();
		testJobScanAndAttemptConfigSafeguards();
		std::cout << "[DeviceTypeCacheIntegration_test] PostgreSQL venue transfer locking handler tests passed.\n";
	}

} // namespace

int main() {
	gTestDataDir = "/tmp/owprov_device_type_cache_test_" + std::to_string(getpid());
	std::filesystem::create_directories(gTestDataDir);

	MockFmsState fmsState;
	Poco::Net::ServerSocket socket(Poco::Net::SocketAddress("127.0.0.1", 0));
	const auto port = socket.address().port();
	gMockFmsEndpoint = "http://127.0.0.1:" + std::to_string(port);
	Poco::Net::HTTPServer fmsServer(new MockFmsHandlerFactory(fmsState), socket,
									new Poco::Net::HTTPServerParams);
	fmsServer.start();

	class TestApp : public Poco::Util::Application {};
	TestApp app;
	StorageService()->initialize(app);
	AutoDiscovery()->initialize(app);
	Signup()->initialize(app);
	DeviceTypeCache()->initialize(app);

	Check(StorageService()->Start() == 0, "StorageService must start with SQLite");
	Check(DeviceTypeCache()->Start() == 0, "DeviceTypeCache must start");

	int result = EXIT_SUCCESS;
	try {
		TestKafkaFirmwareEventRefreshesAndMergesDeviceSets(fmsState);
		TestFirmwareDeleteEventRemovesDeletedTypes(fmsState);
		TestFailedRefreshPreservesCacheAndRetries(fmsState);
		TestRestEndpointsAcceptDiscoveredAndRejectUnknownTypes(fmsState);
		TestRecordLookupStatuses();
	} catch (const std::exception &error) {
		std::cerr << "TEST FAILURE: " << error.what() << '\n';
		result = EXIT_FAILURE;
	}

	DeviceTypeCache()->Stop();
	StorageService()->Stop();
	fmsServer.stop();
	if (result == EXIT_SUCCESS) {
		try {
			TestVenueJobTransferLockingPostgres(app);
		} catch (const std::exception &error) {
			std::cerr << "POSTGRES TEST FAILURE: " << error.what() << '\n';
			result = EXIT_FAILURE;
		}
	}
	std::filesystem::remove_all(gTestDataDir);
	if (result == EXIT_SUCCESS) {
		std::cout << "DeviceTypeCacheIntegration_test passed.\n";
	}
	return result;
}
