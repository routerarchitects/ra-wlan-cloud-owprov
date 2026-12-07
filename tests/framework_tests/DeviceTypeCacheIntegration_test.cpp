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
#include "framework/EventBusManager.h"
#include "framework/KafkaManager.h"
#undef private
#undef protected

#include "AutoDiscovery.h"
#include "RESTAPI/RESTAPI_configurations_handler.h"
#include "RESTAPI/RESTAPI_inventory_handler.h"
#include "RESTAPI/RESTAPI_entity_handler.h"
#include "RESTAPI/RESTAPI_venue_handler.h"
#include "UI_Prov_WebSocketNotifications.h"
#include "sdks/SDK_fms.h"
#include "SerialNumberCache.h"
#include "Signup.h"
#include "StorageService.h"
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
} // namespace

namespace OpenWifi {

	const std::string &MicroServiceDataDirectory() { return gTestDataDir; }

	std::string MicroServiceConfigGetString(const std::string &Key,
											const std::string &DefaultValue) {
		if (Key == "storage.type")
			return "sqlite";
		if (Key == "storage.type.sqlite.db")
			return "device_type_cache_test.db";
		return DefaultValue;
	}

	bool MicroServiceConfigGetBool(const std::string &, bool DefaultValue) { return DefaultValue; }

	std::uint64_t MicroServiceConfigGetInt(const std::string &Key, std::uint64_t DefaultValue) {
		if (Key == "storage.type.sqlite.maxsessions")
			return 4;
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
						 std::string &) { return true; }
			bool Configure(RESTAPIHandler *, const std::string &, Poco::JSON::Object::Ptr &,
						   Poco::JSON::Object::Ptr &) {
				return true;
			}
			bool Delete(RESTAPIHandler *, const std::string &) { return true; }
			bool SetVenue(RESTAPIHandler *, const std::string &, const std::string &) {
				return true;
			}
			bool SetSubscriber(RESTAPIHandler *, const std::string &, const std::string &) {
				return true;
			}
			bool SetEntity(RESTAPIHandler *, const std::string &, const std::string &) {
				return true;
			}
			bool SetOwnerShip(RESTAPIHandler *, const std::string &, const std::string &,
							  const std::string &, const std::string &) {
				return true;
			}
		} // namespace GW::Device

		namespace FMS::Firmware {
			bool GetFirmware(const std::string &, const std::string &, FMSObjects::Firmware &) {
				return false;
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

	void RegisterJobTypes() {}

	namespace ProvWebSocketNotifications {
		void VenueFWUpgradeCompletion(const std::string &, VenueFWUpgradeList_t &) {}
		void VenueConfigUpdateCompletion(const std::string &, ConfigUpdateList_t &) {}
		void VenueRebootCompletion(const std::string &, VenueRebootList_t &) {}
	}

	bool AuthClient::IsAuthorized(const std::string &, SecurityObjects::UserInfoAndPolicy &,
								  std::uint64_t, bool &, bool &, bool) {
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
		std::atomic<bool> supportUnifiedCatalog{true};
		std::atomic<bool> failUnifiedCatalog{false};
		std::atomic<bool> failDeviceSet{false};
		std::atomic<bool> failMissingDeviceSet{false};
		std::atomic<int> unifiedCatalogRequests{0};
		std::atomic<int> deviceSetRequests{0};
		std::atomic<int> missingDeviceSetRequests{0};
	};

	class MockFmsRequestHandler : public Poco::Net::HTTPRequestHandler {
	  public:
		explicit MockFmsRequestHandler(MockFmsState &state) : state_(state) {}

		void handleRequest(Poco::Net::HTTPServerRequest &request,
						   Poco::Net::HTTPServerResponse &response) override {
			Poco::URI uri(request.getURI());
			const auto params = uri.getQueryParameters();
			bool hasDeviceSet = false;
			bool hasMissingDeviceSet = false;
			bool hasUnifiedCatalog = false;
			for (const auto &p : params) {
				if (p.first == "deviceSet" && p.second == "true")
					hasDeviceSet = true;
				if (p.first == "missingDeviceSet" && p.second == "true")
					hasMissingDeviceSet = true;
				if (p.first == "deviceTypeCatalog" && p.second == "true")
					hasUnifiedCatalog = true;
			}

			response.setContentType("application/json");
			if ((hasDeviceSet && hasMissingDeviceSet) ||
				(hasUnifiedCatalog && (hasDeviceSet || hasMissingDeviceSet))) {
				response.setStatus(Poco::Net::HTTPResponse::HTTP_BAD_REQUEST);
				auto &out = response.send();
				out << R"({"ErrorCode":400,"ErrorDescription":"mutually exclusive"})";
				return;
			}

			if (hasUnifiedCatalog) {
				state_.unifiedCatalogRequests.fetch_add(1);
				if (!state_.supportUnifiedCatalog.load()) {
					response.setStatus(Poco::Net::HTTPResponse::HTTP_BAD_REQUEST);
					response.send() << R"({"ErrorCode":400,"ErrorDescription":"unsupported"})";
					return;
				}
				if (state_.failUnifiedCatalog.load()) {
					response.setStatus(Poco::Net::HTTPResponse::HTTP_SERVICE_UNAVAILABLE);
					response.send() << "{}";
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
					Poco::JSON::Object entry;
					entry.set("deviceType", t);
					entry.set("platform", "ap");
					entry.set("firmwareAvailable", true);
					arr.add(entry);
				}
				for (const auto &t : missing) {
					Poco::JSON::Object entry;
					entry.set("deviceType", t);
					entry.set("platform", "ap");
					entry.set("firmwareAvailable", false);
					arr.add(entry);
				}
				body.set("deviceTypes", arr);
				response.setStatus(Poco::Net::HTTPResponse::HTTP_OK);
				auto &out = response.send();
				body.stringify(out);
				return;
			}

			std::vector<std::string> types;
			{
				std::lock_guard<std::mutex> lock(state_.mutex);
				if (hasDeviceSet) {
					state_.deviceSetRequests.fetch_add(1);
					types = state_.deviceSetTypes;
				} else if (hasMissingDeviceSet) {
					state_.missingDeviceSetRequests.fetch_add(1);
					types = state_.missingDeviceSetTypes;
				}
			}

			if ((hasDeviceSet && state_.failDeviceSet.load()) ||
				(hasMissingDeviceSet && state_.failMissingDeviceSet.load())) {
				response.setStatus(Poco::Net::HTTPResponse::HTTP_SERVICE_UNAVAILABLE);
				response.send() << "{}";
				return;
			}

			Poco::JSON::Object body;
			Poco::JSON::Array arr;
			for (const auto &t : types) {
				arr.add(t);
			}
			body.set("deviceTypes", arr);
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

		const int beforeUnified = fms.unifiedCatalogRequests.load();

		DispatchFirmwareEvent(R"({"event":"firmware_uploaded","deviceType":"edgecore_eap101"})");

		Check(WaitUntil([&]() {
				  return fms.unifiedCatalogRequests.load() > beforeUnified &&
						 DeviceTypeCache()->IsAcceptableDeviceType("discovered_ap_x1");
			  }),
			  "firmware_events must trigger immediate refresh via unified deviceTypeCatalog");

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

		const int beforeUnified = fms.unifiedCatalogRequests.load();
		DispatchFirmwareEvent(R"({"event":"firmware_deleted","deviceType":"discovered_ap_x1"})");

		Check(WaitUntil([&]() {
				  return fms.unifiedCatalogRequests.load() > beforeUnified &&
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
		auto checkFailure = [&](std::atomic<bool> &failQuery, const std::string &oldCatalogType,
								const std::string &oldDiscoveredType, const std::string &nextType) {
			{
				std::lock_guard<std::mutex> lock(fms.mutex);
				fms.deviceSetTypes = {"replacement_catalog"};
				fms.missingDeviceSetTypes = {nextType};
			}
			failQuery = true;
			const int before = fms.missingDeviceSetRequests.load();
			DispatchFirmwareEvent(R"({"eventType":"discovered_catalog_changed"})");
			Check(WaitUntil([&]() { return fms.missingDeviceSetRequests.load() >= before + 2; }),
				  "failed refresh must retry without a second event");
			Check(DeviceTypeCache()->AreAcceptableDeviceTypes({oldCatalogType, oldDiscoveredType}) &&
					  !DeviceTypeCache()->IsAcceptableDeviceType(nextType),
				  "failed refresh must keep the last complete cache");
			failQuery = false;
			Check(WaitUntil([&]() { return DeviceTypeCache()->IsAcceptableDeviceType(nextType); }),
				  "retry must load the discovered type after FMS recovers");
		};

		fms.supportUnifiedCatalog = false;
		checkFailure(fms.failMissingDeviceSet, "edgecore_eap101", "discovered_sw_y2", "next_discovery");
		checkFailure(fms.failDeviceSet, "replacement_catalog", "next_discovery", "later_discovery");
		fms.supportUnifiedCatalog = true;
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
							  const std::string &body, Poco::Net::HTTPServerResponse &response)
			: body_(body), response_(response), params_(new Poco::Net::HTTPServerParams) {
			setMethod(method);
			setURI(uri);
			set("X-INTERNAL-NAME", "owprov-test");
			set("X-API-KEY", "test-key");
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
				  std::string *responseBody = nullptr) {
		static RESTAPI_GenericServerAccounting accounting;
		static std::atomic<uint64_t> txId{1};
		FakeHTTPServerResponse response;
		FakeHTTPServerRequest request(method, uri, body, response);
		HandlerT handler(bindings, Poco::Logger::root(), accounting, txId.fetch_add(1), true);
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
	SerialNumberCache()->initialize(app);
	AutoDiscovery()->initialize(app);
	Signup()->initialize(app);
	DeviceTypeCache()->initialize(app);

	Check(StorageService()->Start() == 0, "StorageService must start with SQLite");
	Check(SerialNumberCache()->Start() == 0, "SerialNumberCache must start");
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
	SerialNumberCache()->Stop();
	StorageService()->Stop();
	fmsServer.stop();
	std::filesystem::remove_all(gTestDataDir);
	if (result == EXIT_SUCCESS) {
		std::cout << "DeviceTypeCacheIntegration_test passed.\n";
	}
	return result;
}
