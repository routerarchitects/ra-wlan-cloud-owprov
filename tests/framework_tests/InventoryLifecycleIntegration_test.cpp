// SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
// Copyright (c) 2025 Infernet Systems Pvt Ltd

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Poco/AutoPtr.h"
#include "Poco/JSON/Object.h"
#include "Poco/JSON/Parser.h"
#include "Poco/Logger.h"
#include "Poco/Net/HTTPServerParams.h"
#include "Poco/Net/HTTPServerRequest.h"
#include "Poco/Net/HTTPServerResponse.h"
#include "Poco/Net/SocketAddress.h"
#include "Poco/ThreadPool.h"
#include "Poco/Util/Application.h"
#include "Poco/UUIDGenerator.h"
#include "nlohmann/json.hpp"

#define private public
#define protected public
#include "framework/KafkaManager.h"
#include "framework/EventBusManager.h"
#undef private
#undef protected

#include "AutoDiscovery.h"
#include "DeviceTypeCache.h"
#include "Kafka_ProvUpdater.h"
#include "RESTAPI/RESTAPI_inventory_handler.h"
#include "RESTAPI/RESTAPI_sub_devices_handler.h"
#include "SerialNumberCache.h"
#include "Signup.h"
#include "StorageService.h"
#include "framework/AppServiceRegistry.h"
#include "framework/AuthClient.h"
#include "framework/ConfigurationValidator.h"
#include "framework/OpenAPIRequests.h"
#include "framework/RESTAPI_GenericServerAccounting.h"
#include "sdks/SDK_analytics.h"
#include "sdks/SDK_gw.h"
#include "sdks/SDK_sec.h"

namespace {
	std::string gTestDataDir;
	std::atomic<uint64_t> gUuidSeq{1};
} // namespace

namespace OpenWifi {

	const std::string &MicroServiceDataDirectory() { return gTestDataDir; }

	std::string MicroServiceConfigGetString(const std::string &Key,
											const std::string &DefaultValue) {
		if (Key == "storage.type")
			return "sqlite";
		if (Key == "storage.type.sqlite.db")
			return "inventory_lifecycle_test.db";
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
	Types::MicroServiceMetaVec MicroServiceGetServices(const std::string &) { return {}; }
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

	// External SDK boundaries (no real owgw / owsec / owanalytics over network).
	namespace SDK {
		namespace GW::Device {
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

	Poco::Net::HTTPServerResponse::HTTPStatus
	OpenAPIRequestGet::Do(Poco::JSON::Object::Ptr &, const std::string &) {
		return Poco::Net::HTTPServerResponse::HTTP_SERVICE_UNAVAILABLE;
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

	void ClearKafkaQueue() {
		auto &queue = KafkaManager()->ProducerThr_.Queue_;
		while (queue.size() > 0) {
			Poco::AutoPtr<Poco::Notification> n(queue.dequeueNotification());
		}
	}

	struct CapturedEvent {
		std::string topic;
		std::string key;
		Poco::JSON::Object::Ptr payload;
	};

	std::vector<CapturedEvent> DrainLifecycleEvents() {
		std::vector<CapturedEvent> out;
		auto &queue = KafkaManager()->ProducerThr_.Queue_;
		while (queue.size() > 0) {
			Poco::AutoPtr<Poco::Notification> notification(queue.dequeueNotification());
			const auto *message = dynamic_cast<const KafkaMessage *>(notification.get());
			Check(message != nullptr, "producer notification must be KafkaMessage");
			if (message->Topic() != KafkaTopics::DEVICE_LIFECYCLE) {
				continue;
			}
			Poco::JSON::Parser parser;
			const auto envelope =
				parser.parse(message->Payload()).extract<Poco::JSON::Object::Ptr>();
			Check(envelope && envelope->getObject("payload"),
				  "lifecycle message must have envelope payload");
			out.push_back(CapturedEvent{message->Topic(), message->Key(),
										envelope->getObject("payload")});
		}
		return out;
	}

	CapturedEvent TakeSingleLifecycleEvent(const std::string &expectedEvent,
										   const std::string &expectedKey) {
		auto events = DrainLifecycleEvents();
		Check(events.size() == 1,
			  "expected exactly 1 device_lifecycle event, got " + std::to_string(events.size()));
		const auto &ev = events[0];
		Check(ev.key == expectedKey, "expected Kafka key '" + expectedKey + "', got '" + ev.key + "'");
		Check(ev.payload->getValue<std::string>("event") == expectedEvent,
			  "expected event '" + expectedEvent + "', got '" +
				  ev.payload->getValue<std::string>("event") + "'");
		Check(ev.payload->getValue<std::string>("serialNumber") == expectedKey,
			  "payload serialNumber must match key");
		Check(ev.payload->has("deviceType"), "payload must include deviceType");
		Check(ev.payload->has("platform"), "payload must include platform");
		return ev;
	}

	std::string MakeConnectPayload(const std::string &serial, const std::string &compatible,
								   const std::string *platform = nullptr) {
		Poco::JSON::Object root;
		Poco::JSON::Object payload;
		Poco::JSON::Object capabilities;
		payload.set("serialNumber", serial);
		payload.set("connectionIp", serial + "@192.0.2.10:15002");
		payload.set("firmware", "v1.0.0");
		payload.set("locale", "en");
		capabilities.set("compatible", compatible);
		if (platform != nullptr) {
			capabilities.set("platform", *platform);
		}
		payload.set("capabilities", capabilities);
		root.set("payload", payload);
		std::ostringstream os;
		root.stringify(os);
		return os.str();
	}

	std::string MakePingPayload(const std::string &serial, const std::string &compatible) {
		Poco::JSON::Object root;
		Poco::JSON::Object payload;
		Poco::JSON::Object ping;
		ping.set("serialNumber", serial);
		ping.set("connectionIp", serial + "@192.0.2.10:15002");
		ping.set("firmware", "v1.0.0");
		ping.set("compatible", compatible);
		ping.set("locale", "en");
		payload.set("ping", ping);
		root.set("payload", payload);
		std::ostringstream os;
		root.stringify(os);
		return os.str();
	}

	void TestAutoDiscoveryExtractsAndPreservesPlatform() {
		ClearKafkaQueue();

		// 1. Connect with recognized lowercase platform "switch" -> "SWITCH"
		{
			const std::string serial = "aa0000000001";
			const std::string platform = "switch";
			const auto outcome = AutoDiscovery()->ConnectionReceived(
				serial, MakeConnectPayload(serial, "edgecore_ecs4100", &platform));
			Check(outcome == Types::KafkaHandlerOutcome::Success,
				  "connect with switch platform must succeed");

			ProvObjects::InventoryTag saved;
			Check(StorageService()->InventoryDB().GetRecord("serialNumber", serial, saved),
				  "switch device must be saved");
			Check(saved.platform == "SWITCH",
				  "switch platform must normalize to SWITCH, got '" + saved.platform + "'");
			Check(saved.deviceType == "edgecore_ecs4100", "deviceType must persist");

			const auto ev = TakeSingleLifecycleEvent("device_added", serial);
			Check(ev.payload->getValue<std::string>("platform") == "SWITCH",
				  "device_added must emit SWITCH");
			Check(ev.payload->getValue<std::string>("deviceType") == "edgecore_ecs4100",
				  "device_added must emit deviceType");
		}

		// 2. Connect with mixed-case/whitespace platform " Olg " -> "OLG"
		{
			const std::string serial = "aa0000000002";
			const std::string platform = " Olg ";
			const auto outcome = AutoDiscovery()->ConnectionReceived(
				serial, MakeConnectPayload(serial, "edgecore_olg1", &platform));
			Check(outcome == Types::KafkaHandlerOutcome::Success,
				  "connect with olg platform must succeed");

			ProvObjects::InventoryTag saved;
			Check(StorageService()->InventoryDB().GetRecord("serialNumber", serial, saved),
				  "olg device must be saved");
			Check(saved.platform == "OLG",
				  "olg platform must normalize to OLG, got '" + saved.platform + "'");

			const auto ev = TakeSingleLifecycleEvent("device_added", serial);
			Check(ev.payload->getValue<std::string>("platform") == "OLG",
				  "device_added must emit OLG");
		}

		// 3. Connect with unrecognized platform "ath79" -> empty ""
		{
			const std::string serial = "aa0000000003";
			const std::string platform = "ath79";
			const auto outcome = AutoDiscovery()->ConnectionReceived(
				serial, MakeConnectPayload(serial, "linksys_ea8300", &platform));
			Check(outcome == Types::KafkaHandlerOutcome::Success,
				  "connect with unrecognized platform must succeed");

			ProvObjects::InventoryTag saved;
			Check(StorageService()->InventoryDB().GetRecord("serialNumber", serial, saved),
				  "unrecognized-platform device must be saved");
			Check(saved.platform.empty(),
				  "unrecognized platform must stay empty, got '" + saved.platform + "'");

			const auto ev = TakeSingleLifecycleEvent("device_added", serial);
			Check(ev.payload->getValue<std::string>("platform").empty(),
				  "device_added must emit empty platform for unrecognized platform");
		}

		// 4. Connect with absent capabilities.platform -> empty ""
		{
			const std::string serial = "aa0000000004";
			const auto outcome = AutoDiscovery()->ConnectionReceived(
				serial, MakeConnectPayload(serial, "edgecore_eap101", nullptr));
			Check(outcome == Types::KafkaHandlerOutcome::Success,
				  "connect without capabilities.platform must succeed");

			ProvObjects::InventoryTag saved;
			Check(StorageService()->InventoryDB().GetRecord("serialNumber", serial, saved),
				  "absent-platform device must be saved");
			Check(saved.platform.empty(),
				  "absent platform must stay empty, got '" + saved.platform + "'");

			const auto ev = TakeSingleLifecycleEvent("device_added", serial);
			Check(ev.payload->getValue<std::string>("platform").empty(),
				  "device_added must emit empty platform when capabilities.platform absent");
		}

		// 5. Ping for unknown device -> empty ""
		{
			const std::string serial = "aa0000000005";
			const auto outcome = AutoDiscovery()->ConnectionReceived(
				serial, MakePingPayload(serial, "edgecore_eap101"));
			Check(outcome == Types::KafkaHandlerOutcome::Success,
				  "ping for unknown device must succeed");

			ProvObjects::InventoryTag saved;
			Check(StorageService()->InventoryDB().GetRecord("serialNumber", serial, saved),
				  "ping device must be saved");
			Check(saved.platform.empty(),
				  "ping-created device must have empty platform, got '" + saved.platform + "'");

			const auto ev = TakeSingleLifecycleEvent("device_added", serial);
			Check(ev.payload->getValue<std::string>("platform").empty(),
				  "ping device_added must emit empty platform");
		}

		// 6. Existing device: ping/missing-platform connect must NOT clobber SWITCH,
		//    and recognized platform/deviceType change emits device_venue_updated.
		{
			const std::string serial = "aa0000000001";
			Check(AutoDiscovery()->ConnectionReceived(
					  serial, MakePingPayload(serial, "edgecore_ecs4100")) ==
					  Types::KafkaHandlerOutcome::Success,
				  "ping on existing device must succeed");
			ProvObjects::InventoryTag afterPing;
			Check(StorageService()->InventoryDB().GetRecord("serialNumber", serial, afterPing),
				  "existing switch device must still exist");
			Check(afterPing.platform == "SWITCH",
				  "ping must not overwrite SWITCH platform");
			Check(DrainLifecycleEvents().empty(),
				  "no-op ping must not emit lifecycle event");
			Check(AutoDiscovery()->ConnectionReceived(
					  serial, MakeConnectPayload(serial, "edgecore_ecs4100")) ==
					  Types::KafkaHandlerOutcome::Success,
				  "connect without platform on existing device must succeed");
			ProvObjects::InventoryTag afterConnect;
			Check(StorageService()->InventoryDB().GetRecord("serialNumber", serial, afterConnect) &&
					  afterConnect.platform == "SWITCH" && DrainLifecycleEvents().empty(),
				  "connect without platform must preserve the known platform");

			const std::string newPlatform = "ap";
			Check(AutoDiscovery()->ConnectionReceived(
					  serial, MakeConnectPayload(serial, "edgecore_eap102", &newPlatform)) ==
					  Types::KafkaHandlerOutcome::Success,
				  "connect updating deviceType and platform must succeed");
			ProvObjects::InventoryTag updated;
			Check(StorageService()->InventoryDB().GetRecord("serialNumber", serial, updated),
				  "updated device must exist");
			Check(updated.deviceType == "edgecore_eap102", "deviceType must update");
			Check(updated.platform == "AP", "platform must update to AP");

			const auto ev = TakeSingleLifecycleEvent("device_venue_updated", serial);
			Check(ev.payload->getValue<std::string>("deviceType") == "edgecore_eap102",
				  "update event must carry new deviceType");
			Check(ev.payload->getValue<std::string>("platform") == "AP",
				  "update event must carry new platform");
		}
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

	std::string CreateEntityFixture(const std::string &name) {
		ProvObjects::Entity entity;
		entity.info.id = MicroServiceCreateUUID();
		entity.info.name = name;
		entity.info.created = entity.info.modified = Utils::Now();
		entity.parent = EntityDB::RootUUID();
		entity.deviceRules.rrm = "inherit";
		Check(StorageService()->EntityDB().CreateRecord(entity), "must create entity fixture");
		return entity.info.id;
	}

	std::string CreateVenueFixture(const std::string &name,
													const std::string &entityId,
													const std::string &subscriberId = "") {
		ProvObjects::Venue venue;
		venue.info.id = MicroServiceCreateUUID();
		venue.info.name = name;
		venue.info.created = venue.info.modified = Utils::Now();
		venue.entity = entityId;
		venue.subscriber = subscriberId;
		venue.deviceRules.rrm = "inherit";
		Check(StorageService()->VenueDB().CreateRecord(venue), "must create venue fixture");
		return venue.info.id;
	}

	void TestInventoryRestLifecycleEvents() {
		ClearKafkaQueue();

		const std::string entityA = CreateEntityFixture("rest-entity-a");
		const std::string entityB = CreateEntityFixture("rest-entity-b");
		const std::string serial = "bb0000000001";
		const std::string sub1 = MicroServiceCreateUUID();

		// 1. POST /api/v1/inventory/{serial} without platform -> empty platform preserved
		{
			const std::string body =
				nlohmann::json{{"serialNumber", serial},
							   {"name", "rest-dev"},
							   {"deviceType", "edgecore_eap101"},
							   {"entity", entityA},
							   {"devClass", "any"}}
					.dump();
			const auto status = InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_POST, "/api/v1/inventory/" + serial,
				{{"serialnumber", serial}}, body);
			Check(status == Poco::Net::HTTPServerResponse::HTTP_OK,
				  "inventory POST must return 200");
			ProvObjects::InventoryTag saved;
			Check(StorageService()->InventoryDB().GetRecord("serialNumber", serial, saved),
				  "POSTed inventory must exist");
			Check(saved.platform.empty(),
				  "POST without platform must preserve empty platform");
			const auto ev = TakeSingleLifecycleEvent("device_added", serial);
			Check(ev.payload->getValue<std::string>("entityId") == entityA,
				  "POST device_added must report entityA");
			Check(ev.payload->getValue<std::string>("platform").empty(),
				  "POST device_added must emit empty platform");
		}

		// 2. Entity-only PUT /api/v1/inventory/{serial}
		{
			const std::string body =
				nlohmann::json{{"entity", entityB}, {"devClass", "any"}}.dump();
			const auto status = InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_PUT, "/api/v1/inventory/" + serial,
				{{"serialnumber", serial}}, body);
			Check(status == Poco::Net::HTTPServerResponse::HTTP_OK,
				  "entity-only PUT must return 200");
			const auto ev = TakeSingleLifecycleEvent("device_venue_updated", serial);
			Check(ev.payload->getValue<std::string>("entityId") == entityB,
				  "entity-only PUT must emit entityB");
			Check(ev.payload->getValue<std::string>("venueId").empty(),
				  "entity-only PUT must keep venueId empty");
			Check(ev.payload->getValue<std::string>("previousVenueId").empty(),
				  "entity-only PUT must have empty previousVenueId");
		}

		// 3. deviceType-only PUT /api/v1/inventory/{serial}
		{
			const std::string body =
				nlohmann::json{{"deviceType", "edgecore_ecs4100"}, {"devClass", "any"}}.dump();
			const auto status = InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_PUT, "/api/v1/inventory/" + serial,
				{{"serialnumber", serial}}, body);
			Check(status == Poco::Net::HTTPServerResponse::HTTP_OK,
				  "deviceType PUT must return 200");
			const auto ev = TakeSingleLifecycleEvent("device_venue_updated", serial);
			Check(ev.payload->getValue<std::string>("deviceType") == "edgecore_ecs4100",
				  "deviceType PUT must emit updated deviceType");
			Check(ev.payload->getValue<std::string>("platform").empty(),
				  "deviceType PUT must emit current empty platform");
		}

		// 4. platform-only PUT /api/v1/inventory/{serial}
		{
			const std::string body =
				nlohmann::json{{"platform", "switch"}, {"devClass", "any"}}.dump();
			const auto status = InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_PUT, "/api/v1/inventory/" + serial,
				{{"serialnumber", serial}}, body);
			Check(status == Poco::Net::HTTPServerResponse::HTTP_OK,
				  "platform PUT must return 200");
			const auto ev = TakeSingleLifecycleEvent("device_venue_updated", serial);
			Check(ev.payload->getValue<std::string>("platform") == "SWITCH",
				  "platform PUT must emit SWITCH");
			Check(ev.payload->getValue<std::string>("deviceType") == "edgecore_ecs4100",
				  "platform PUT must emit current deviceType");
		}

		// 5. subscriber PUT /api/v1/inventory/{serial}
		{
			const std::string body =
				nlohmann::json{{"subscriber", sub1}, {"devClass", "any"}}.dump();
			const auto status = InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_PUT, "/api/v1/inventory/" + serial,
				{{"serialnumber", serial}}, body);
			Check(status == Poco::Net::HTTPServerResponse::HTTP_OK,
				  "subscriber PUT must return 200");
			const auto ev = TakeSingleLifecycleEvent("device_venue_updated", serial);
			Check(ev.payload->getValue<std::string>("subscriberId") == sub1,
				  "subscriber PUT must emit subscriberId");
			Check(ev.payload->getValue<std::string>("platform") == "SWITCH",
				  "subscriber PUT must include platform");
		}

		// 6. ?removeSubscriber=<id> PUT /api/v1/inventory/{serial}?removeSubscriber=<id>
		{
			ProvObjects::InventoryTag beforeRemove;
			Check(StorageService()->InventoryDB().GetRecord("serialNumber", serial, beforeRemove),
				  "device must exist before removeSubscriber");
			beforeRemove.info.modified = 1;
			Check(StorageService()->InventoryDB().UpdateRecord("id", beforeRemove.info.id, beforeRemove),
				  "must set old modified timestamp");

			const auto status = InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_PUT,
				"/api/v1/inventory/" + serial + "?removeSubscriber=" + sub1,
				{{"serialnumber", serial}}, "");
			Check(status == Poco::Net::HTTPServerResponse::HTTP_OK,
				  "removeSubscriber PUT must return 200");
			ProvObjects::InventoryTag afterRemove;
			Check(StorageService()->InventoryDB().GetRecord("serialNumber", serial, afterRemove),
				  "device must exist after removeSubscriber");
			Check(afterRemove.subscriber.empty(), "removeSubscriber must clear subscriber");
			Check(afterRemove.info.modified > 1, "removeSubscriber must update modified timestamp");

			const auto ev = TakeSingleLifecycleEvent("device_venue_updated", serial);
			Check(ev.payload->getValue<std::string>("subscriberId").empty(),
				  "removeSubscriber event must have empty subscriberId");
			Check(ev.payload->getValue<std::string>("entityId") == entityB,
				  "removeSubscriber event must preserve the device's entity");
			Check(ev.payload->getValue<std::string>("platform") == "SWITCH",
				  "removeSubscriber event must include platform");
		}

		// 7. DELETE /api/v1/inventory/{serial}
		{
			const auto status = InvokeHandler<RESTAPI_inventory_handler>(
				Poco::Net::HTTPRequest::HTTP_DELETE, "/api/v1/inventory/" + serial,
				{{"serialnumber", serial}}, "");
			Check(status == Poco::Net::HTTPServerResponse::HTTP_OK,
				  "inventory DELETE must return 200");
			const auto ev = TakeSingleLifecycleEvent("device_deleted", serial);
			Check(ev.payload->getValue<std::string>("platform") == "SWITCH",
				  "DELETE event must include platform");
		}
	}

	void TestSubscriberDeviceLifecycleEvents() {
		const std::string serial = "cc0000000001";
		const auto subscriber = MicroServiceCreateUUID();
		const auto entity = CreateEntityFixture("subscriber-entity");
		const auto venue = CreateVenueFixture("subscriber-venue", entity, subscriber);
		ProvObjects::Operator provisioner;
		provisioner.info.id = MicroServiceCreateUUID();
		provisioner.info.name = "subscriber-operator";
		provisioner.entityId = entity;
		Check(StorageService()->OperatorDB().CreateRecord(provisioner),
			  "must create subscriber operator fixture");
		const std::string collection = "/api/v1/subscriberDevice/";
		const auto discovered = MakeConnectPayload(serial, "edgecore_olg1");
		Check(AutoDiscovery()->ConnectionReceived(serial, discovered) ==
				  Types::KafkaHandlerOutcome::Success,
			  "discovery before subscriber claim must succeed");
		TakeSingleLifecycleEvent("device_added", serial);

		auto body = nlohmann::json{{"name", "subscriber-device"}, {"subscriberId", subscriber},
			{"serialNumber", serial}, {"deviceGroup", "olg"}, {"operatorId", provisioner.info.id},
			{"deviceType", "edgecore_olg1"}};
		std::string response;
		const auto created = InvokeHandler<RESTAPI_sub_devices_handler>(
			Poco::Net::HTTPRequest::HTTP_POST, collection + "0", {{"uuid", "0"}}, body.dump(),
			&response);
		Check(created == Poco::Net::HTTPServerResponse::HTTP_OK,
			  "claiming existing inventory through subscriber POST must succeed: " + response);
		const auto id = nlohmann::json::parse(response).at("id").get<std::string>();
		const auto claimed = TakeSingleLifecycleEvent("device_venue_updated", serial);
		Check(claimed.payload->getValue<std::string>("subscriberId") == subscriber &&
				  claimed.payload->getValue<std::string>("entityId") == entity &&
				  claimed.payload->getValue<std::string>("venueId") == venue,
			  "claim event must carry the new subscriber and placement");

		body["deviceType"] = "edgecore_olg2";
		const auto updated = InvokeHandler<RESTAPI_sub_devices_handler>(
			Poco::Net::HTTPRequest::HTTP_PUT, collection + id, {{"uuid", id}}, body.dump(),
			&response);
		Check(updated == Poco::Net::HTTPServerResponse::HTTP_OK,
			  "subscriber deviceType PUT must succeed: " + response);
		const auto sameVenue = TakeSingleLifecycleEvent("device_venue_updated", serial);
		Check(sameVenue.payload->getValue<std::string>("deviceType") == "edgecore_olg2" &&
				  sameVenue.payload->getValue<std::string>("previousVenueId") == venue &&
				  sameVenue.payload->getValue<std::string>("platform").empty(),
			  "same-venue subscriber edit must report the new deviceType and current platform");

		const auto deleted = InvokeHandler<RESTAPI_sub_devices_handler>(
			Poco::Net::HTTPRequest::HTTP_DELETE, collection + id, {{"uuid", id}}, "", &response);
		Check(deleted == Poco::Net::HTTPServerResponse::HTTP_OK,
			  "subscriber device DELETE must succeed: " + response);
		TakeSingleLifecycleEvent("device_deleted", serial);

		const auto createdFresh = InvokeHandler<RESTAPI_sub_devices_handler>(
			Poco::Net::HTTPRequest::HTTP_POST, collection + "0", {{"uuid", "0"}}, body.dump(),
			&response);
		Check(createdFresh == Poco::Net::HTTPServerResponse::HTTP_OK,
			  "subscriber POST without existing inventory must succeed: " + response);
		const auto added = TakeSingleLifecycleEvent("device_added", serial);
		Check(added.payload->getValue<std::string>("platform").empty(),
			  "subscriber POST without a known platform must preserve empty platform");
	}

	void TestSignupCompletionEmitsLifecycleEvent() {
		const std::string serial = "dd0000000001";
		const std::string platform = "olg";
		Check(AutoDiscovery()->ConnectionReceived(
				  serial, MakeConnectPayload(serial, "edgecore_olg1", &platform)) ==
				  Types::KafkaHandlerOutcome::Success,
			  "discovery before signup must succeed");
		TakeSingleLifecycleEvent("device_added", serial);
		auto &signups = StorageService()->SignupDB();
		ProvObjects::SignupEntry signup;
		signup.info.id = MicroServiceCreateUUID();
		signup.userId = MicroServiceCreateUUID();
		signup.macAddress = serial;
		signup.submitted = Utils::Now();
		signup.statusCode = ProvObjects::SignupWaitingForDevice;
		Check(signups.CreateRecord(signup), "must create pending signup fixture");

		Check(Signup()->Start() == 0, "signup worker must start");
		ProvObjects::SignupEntry saved;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline) {
			if (signups.GetRecord("id", signup.info.id, saved) &&
				saved.statusCode == ProvObjects::SignupSuccess) {
				break;
			}
			Poco::Thread::sleep(50);
		}
		Signup()->Stop();
		Check(saved.statusCode == ProvObjects::SignupSuccess, "signup must complete");
		const auto event = TakeSingleLifecycleEvent("device_venue_updated", serial);
		Check(event.payload->getValue<std::string>("subscriberId") == signup.userId &&
				  event.payload->getValue<std::string>("deviceType") == "edgecore_olg1" &&
				  event.payload->getValue<std::string>("platform") == "OLG",
			  "signup completion must report the attached subscriber and hardware");
	}

	void TestExpiredSignupEmitsLifecycleEvent() {
		const std::string serial = "dd0000000002";
		auto &signups = StorageService()->SignupDB();
		ProvObjects::SignupEntry signup;
		signup.info.id = MicroServiceCreateUUID();
		signup.userId = MicroServiceCreateUUID();
		signup.serialNumber = serial;
		signup.submitted = Utils::Now() - Signup()->GracePeriod() - 1;
		signup.statusCode = ProvObjects::SignupWaitingForDevice;
		Check(signups.CreateRecord(signup), "must create expired signup fixture");

		ProvObjects::InventoryTag claimed;
		claimed.info.id = MicroServiceCreateUUID();
		claimed.info.modified = signup.submitted;
		claimed.serialNumber = serial;
		claimed.subscriber = signup.userId;
		claimed.deviceType = "edgecore_eap101";
		claimed.devClass = "subscriber";
		claimed.state = nlohmann::json{{"method", "signup"}, {"signupUUID", signup.info.id}}.dump();
		Check(StorageService()->InventoryDB().CreateRecord(claimed), "must create claimed inventory");

		signups.RemoveIncompleteSignups();
		ProvObjects::SignupEntry saved;
		Check(signups.GetRecord("id", signup.info.id, saved) &&
				  saved.statusCode == ProvObjects::SignupTimedOut,
			  "expired signup must be marked timed out");
		const auto released = TakeSingleLifecycleEvent("device_venue_updated", serial);
		Check(released.payload->getValue<std::string>("subscriberId").empty() &&
				  released.payload->getValue<std::string>("deviceType") == "edgecore_eap101" &&
				  released.payload->getValue<std::string>("platform").empty(),
			  "signup expiry must report the released subscriber and preserved hardware");
		signups.RemoveIncompleteSignups();
		Check(DrainLifecycleEvents().empty(), "retrying signup expiry must not emit a duplicate");
	}

	void TestStartupInventoryRepairEmitsLifecycleEvent() {
		auto *storage = StorageService();
		ProvObjects::InventoryTag broken;
		broken.info.id = MicroServiceCreateUUID();
		broken.info.modified = 1;
		broken.serialNumber = "ee0000000001";
		broken.venue = MicroServiceCreateUUID();
		broken.entity = MicroServiceCreateUUID();
		broken.deviceType = "edgecore_ecs4100";
		broken.platform = "SWITCH";
		Check(storage->InventoryDB().CreateRecord(broken), "must create inventory with missing placement");

		storage->Stop();
		Check(storage->Start() == 0, "storage must restart and repair inventory");
		const auto repaired = TakeSingleLifecycleEvent("device_venue_updated", broken.serialNumber);
		Check(repaired.payload->getValue<std::string>("entityId").empty() &&
				  repaired.payload->getValue<std::string>("venueId").empty() &&
				  repaired.payload->getValue<std::string>("previousVenueId") == broken.venue &&
				  repaired.payload->getValue<std::string>("deviceType") == "edgecore_ecs4100" &&
				  repaired.payload->getValue<std::string>("platform") == "SWITCH",
			  "startup repair must report the corrected placement and preserved hardware");
		ProvObjects::InventoryTag saved;
		Check(storage->InventoryDB().GetRecord("id", broken.info.id, saved) &&
				  saved.venue.empty() && saved.entity.empty() && saved.info.modified > 1,
			  "startup repair must persist corrected placement and advance modified");
	}

} // namespace

int main() {
	gTestDataDir = "/tmp/owprov_lifecycle_integration_test_" + std::to_string(getpid());
	std::filesystem::create_directories(gTestDataDir);
	{
		std::ofstream reg(gTestDataDir + "/registry.json");
		reg << R"({"deviceTypes":["edgecore_eap101","edgecore_ecs4100","edgecore_olg1"]})";
	}

	class TestApp : public Poco::Util::Application {};
	TestApp app;
	StorageService()->initialize(app);
	SerialNumberCache()->initialize(app);
	AutoDiscovery()->initialize(app);
	Signup()->initialize(app);
	DeviceTypeCache()->initialize(app);

	KafkaManager()->KafkaEnabled_ = true;
	Check(StorageService()->Start() == 0, "StorageService must start with SQLite");
	Check(SerialNumberCache()->Start() == 0, "SerialNumberCache must start");
	Check(DeviceTypeCache()->Start() == 0, "DeviceTypeCache must start");

	int result = EXIT_SUCCESS;
	try {
		TestAutoDiscoveryExtractsAndPreservesPlatform();
		TestInventoryRestLifecycleEvents();
		TestSubscriberDeviceLifecycleEvents();
		TestSignupCompletionEmitsLifecycleEvent();
		TestExpiredSignupEmitsLifecycleEvent();
		TestStartupInventoryRepairEmitsLifecycleEvent();
	} catch (const std::exception &error) {
		std::cerr << "TEST FAILURE: " << error.what() << '\n';
		result = EXIT_FAILURE;
	}

	KafkaManager()->KafkaEnabled_ = false;
	DeviceTypeCache()->Stop();
	SerialNumberCache()->Stop();
	StorageService()->Stop();
	std::filesystem::remove_all(gTestDataDir);
	if (result == EXIT_SUCCESS) {
		std::cout << "InventoryLifecycleIntegration_test passed.\n";
	}
	return result;
}
