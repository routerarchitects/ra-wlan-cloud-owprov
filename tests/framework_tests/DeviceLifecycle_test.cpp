// SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
// Copyright (c) 2025 Infernet Systems Pvt Ltd

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Poco/AutoPtr.h"
#include "Poco/Checksum.h"
#include "Poco/JSON/Parser.h"
#include "Poco/Logger.h"

#define private public
#define protected public
#include "framework/KafkaManager.h"
#include "framework/EventBusManager.h"
#undef private
#undef protected

#include "Kafka_ProvUpdater.h"
#include "Poco/Data/SQLite/Connector.h"
#include "Poco/Data/SessionPool.h"
#include "Poco/Data/Statement.h"
#include "framework/DbTransaction.h"
#include "framework/RetryableTransaction.h"

namespace OpenWifi {

	std::string MicroServiceConfigGetString(const std::string &, const std::string &fallback) {
		return fallback;
	}

	bool MicroServiceConfigGetBool(const std::string &, bool fallback) { return fallback; }
	std::uint64_t MicroServiceConfigGetInt(const std::string &, std::uint64_t fallback) {
		return fallback;
	}

	std::string MicroServiceRuntimeInstanceId() { return "owprov-test"; }
	std::string MicroServicePrivateEndPoint() { return "https://owprov-internal:17005"; }
	std::uint64_t MicroServiceID() { return 12345; }
	std::string MicroServiceCreateUUID() { return "test-uuid"; }
	std::string MicroServiceDataDirectory() { return "/tmp"; }
	void MicroServiceRefreshRedisRegistration() {}
	void MicroServiceDeleteRedisRegistration() {}
	std::uint64_t MicroServiceDaemonBusTimer() { return 50; }
	std::string MicroServiceMakeSystemEventMessage(const char *) { return "{}"; }

	SubSystemServer::SubSystemServer(const std::string &Name, const std::string &LoggingPrefix,
									 const std::string &SubSystemConfigPrefix)
		: Name_(Name), LoggerPrefix_(LoggingPrefix), SubSystemConfigPrefix_(SubSystemConfigPrefix) {
		Logger_ = std::make_unique<LoggerWrapper>(Poco::Logger::root());
	}

	void SubSystemServer::initialize(Poco::Util::Application &) {}
}

using namespace OpenWifi;

namespace {
	constexpr char VenueEntityId[] = "entity-1";

	void Check(bool condition, const char *message) {
		if (!condition) {
			std::cerr << "TEST FAILURE: " << message << '\n';
			std::exit(EXIT_FAILURE);
		}
	}

	Poco::JSON::Object::Ptr TakePayload(const std::string &topic, const std::string &key) {
		auto &queue = KafkaManager()->ProducerThr_.Queue_;
		Check(queue.size() == 1, "exactly one Kafka message must be queued");
		Poco::AutoPtr<Poco::Notification> notification(queue.dequeueNotification());
		const auto *message = dynamic_cast<const KafkaMessage *>(notification.get());
		Check(message != nullptr, "producer notification must contain a Kafka message");
		Check(message->Topic() == topic, "Kafka topic must match the event contract");
		Check(message->Key() == key, "Kafka key must match the event contract");
		Check(message->Partition() == KAFKA_PARTITION_UNASSIGNED,
			  "Kafka must choose the partition from the key");

		Poco::JSON::Parser parser;
		const auto envelope = parser.parse(message->Payload()).extract<Poco::JSON::Object::Ptr>();
		Check(envelope && envelope->getObject("system") && envelope->getObject("payload"),
			  "message must use the system and payload envelope");
		return envelope->getObject("payload");
	}

	ProvObjects::InventoryTag InventoryTag() {
		ProvObjects::InventoryTag tag;
		tag.info.id = "inventory-1";
		tag.serialNumber = "A0B1C2D3E4F5";
		tag.venue = "venue-1";
		tag.deviceType = "test-device";
		tag.platform = "switch";
		tag.subscriber = "subscriber-1";
		return tag;
	}

	void CheckInventoryFields(const Poco::JSON::Object &payload, const ProvObjects::InventoryTag &tag,
							  const std::string &entityId) {
		Check(payload.getValue<std::string>("serialNumber") == "a0b1c2d3e4f5",
			  "payload must contain the lowercase serial number");
		Check(payload.getValue<std::string>("id") == tag.info.id, "payload must contain the inventory ID");
		Check(payload.getValue<std::uint64_t>("timestamp") > 0, "payload must contain a timestamp");
		Check(payload.getValue<std::string>("venueId") == tag.venue, "payload must contain the current venue");
		Check(payload.getValue<std::string>("deviceType") == tag.deviceType, "payload must contain the device type");
		Check(payload.getValue<std::string>("entityId") == entityId, "payload must contain the owning entity ID");
		Check(payload.getValue<std::string>("subscriberId") == tag.subscriber, "payload must contain the subscriber ID");
	}

	void TestDeviceAdded() {
		const auto tag = InventoryTag();
		Check(PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_added, tag, VenueEntityId),
			  "device add must publish");
		const auto payload = TakePayload("device_lifecycle", "a0b1c2d3e4f5");
		Check(payload->getValue<std::string>("event") == "device_added", "event must be device_added");
		CheckInventoryFields(*payload, tag, VenueEntityId);
		Check(payload->getValue<std::string>("platform") == tag.platform, "device add must include its platform");
		Check(!payload->has("previousVenueId"), "device add must omit the previous venue");
	}

	void TestEmptyPlatformPreserved() {
		ProvObjects::InventoryTag defaultTag;
		Check(defaultTag.platform.empty(), "default-constructed InventoryTag platform must be empty");

		auto tag = InventoryTag();
		tag.platform.clear();
		Check(PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_added, tag, VenueEntityId),
			  "device add with an unspecified platform must publish");
		const auto payload = TakePayload("device_lifecycle", "a0b1c2d3e4f5");
		Check(payload->has("platform") && payload->getValue<std::string>("platform").empty(),
			  "device add with unspecified platform must preserve empty platform");
	}

	void TestDeviceDeleted() {
		const auto tag = InventoryTag();
		Check(PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_deleted, tag, VenueEntityId),
			  "device delete must publish");
		const auto payload = TakePayload("device_lifecycle", "a0b1c2d3e4f5");
		Check(payload->getValue<std::string>("event") == "device_deleted", "event must be device_deleted");
		CheckInventoryFields(*payload, tag, VenueEntityId);
		Check(!payload->has("previousVenueId"), "device delete must omit the previous venue");
		Check(payload->has("platform") && payload->getValue<std::string>("platform") == tag.platform,
			  "device delete must include current platform");
	}

	void CheckVenueChange(const std::string &previousVenue, const std::string &venue,
						  const std::string &entity = "", const std::string &platform = "switch") {
		auto tag = InventoryTag();
		tag.venue = venue;
		if (venue.empty()) {
			tag.entity = entity;
		}
		tag.platform = platform;
		tag.subscriber.clear();
		Check(PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_venue_updated, tag, entity, previousVenue),
			  "venue update must publish");
		const auto payload = TakePayload("device_lifecycle", "a0b1c2d3e4f5");
		Check(payload->getValue<std::string>("event") == "device_venue_updated",
			  "event must be device_venue_updated");
		CheckInventoryFields(*payload, tag, entity);
		Check(payload->getValue<std::string>("previousVenueId") == previousVenue,
			  "venue update must carry the previous venue");
		Check(payload->has("platform") && payload->getValue<std::string>("platform") == tag.platform,
			  "update event must include current platform");
	}

	void TestMissingSerialNumber() {
		auto tag = InventoryTag();
		tag.serialNumber.clear();
		Check(!PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_added, tag, VenueEntityId),
			  "an empty serial number must be rejected");
		tag.serialNumber = " \t";
		Check(!PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_added, tag, VenueEntityId),
			  "a whitespace-only serial number must be rejected");
		Check(KafkaManager()->ProducerThr_.Queue_.size() == 0,
			  "a rejected event must stay out of the producer queue");
	}

	void TestVenueWithoutEntity() {
		const auto tag = InventoryTag();
		Check(!PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_added, tag, ""),
			  "a venue-assigned device must have a resolved entity before publishing");
		Check(KafkaManager()->ProducerThr_.Queue_.size() == 0,
			  "an event without venue ownership must stay out of the producer queue");
	}

	void TestVenueProvisioningChange() {
		ProvObjects::Venue venue;
		venue.info.id = "venue-1";
		Check(UpdateKafkaProvisioningObject(ProvisioningOperation::creation, venue), "venue creation must publish");
		const auto payload = TakePayload("provisioning_change", "Venue:venue-1");
		Check(payload->getValue<std::string>("ObjectType") == "Venue", "venue changes must retain object type");
		Check(payload->getValue<std::string>("operation") == "creation", "venue changes must retain operation");
	}

	void InsertInventoryRow(Poco::Data::Session &session, std::string id, std::string serial) {
		using namespace Poco::Data::Keywords;
		session << "INSERT INTO inventory (id, serial) VALUES (?, ?)", use(id), use(serial), now;
	}

	std::string FindInventoryId(Poco::Data::Session &session, std::string serial) {
		using namespace Poco::Data::Keywords;
		std::string id;
		session << "SELECT id FROM inventory WHERE serial = ?", into(id), use(serial), now;
		return id;
	}

	void TestDeviceAddedAfterCommit(Poco::Data::SessionPool &pool, Poco::Logger &logger) {
		auto tag = InventoryTag();
		DbTransaction tx(pool.get(), logger);
		InsertInventoryRow(tx.Session(), tag.info.id, tag.serialNumber);
		tx.AfterCommit([device = tag]() {
			PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_added, device, VenueEntityId);
		});
		const auto committedTag = std::move(tag);

		Check(KafkaManager()->ProducerThr_.Queue_.size() == 0,
			  "a pending inventory write must stay out of the producer queue");
		Check(tx.Commit(), "the inventory transaction must commit");

		const auto payload = TakePayload("device_lifecycle", "a0b1c2d3e4f5");
		Check(payload->getValue<std::string>("event") == "device_added",
			  "a committed inventory creation must publish device_added");
		CheckInventoryFields(*payload, committedTag, VenueEntityId);
		auto session = pool.get();
		Check(FindInventoryId(session, committedTag.serialNumber) == committedTag.info.id,
			  "committed inventory row must be visible");
	}

	void TestDeviceAddedSuppressedOnRollback(Poco::Data::SessionPool &pool, Poco::Logger &logger) {
		auto tag = InventoryTag();
		tag.info.id = "rolled-back";
		tag.serialNumber = "AABBCCDDEE01";
		DbTransaction tx(pool.get(), logger);
		InsertInventoryRow(tx.Session(), tag.info.id, tag.serialNumber);
		tx.AfterCommit([device = tag]() {
			PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_added, device, VenueEntityId);
		});
		tx.MarkFailed("", "simulated inventory operation failure");
		Check(tx.Rollback(), "the failed inventory transaction must roll back");
		Check(KafkaManager()->ProducerThr_.Queue_.size() == 0,
			  "a rolled-back inventory creation must stay out of the producer queue");
		auto session = pool.get();
		Check(FindInventoryId(session, tag.serialNumber).empty(), "rolled-back inventory row must be absent");
	}

	void TestDeviceAddedSuppressedOnConflict(Poco::Data::SessionPool &pool, Poco::Logger &logger) {
		auto tag = InventoryTag();
		tag.info.id = "conflicting";
		tag.serialNumber = "AABBCCDDEE02";
		const std::string winnerId = "winner";
		RetryableTransactionOptions options;
		options.logContext = "device_lifecycle_conflict_test";
		const auto begin = [&]() { return DbTransaction(pool.get(), logger); };

		const auto conflict = RunRetryableTransaction(logger, options, begin, [&](DbTransaction &tx) {
			Check(FindInventoryId(tx.Session(), tag.serialNumber).empty(),
				  "the first pass must see no matching inventory row");
			InsertInventoryRow(tx.Session(), tag.info.id, tag.serialNumber);
			tx.AfterCommit([device = tag]() {
				PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_added, device, VenueEntityId);
			});
			tx.MarkFailed("23505", "simulated concurrent inventory creation");
			return false;
		});
		Check(conflict.status == RetryableTransactionStatus::UniqueViolation &&
				  conflict.lastFailureSqlState == "23505" && conflict.attempts == 1,
			  "the first transaction must return 23505 to the caller");
		Check(KafkaManager()->ProducerThr_.Queue_.size() == 0,
			  "the failed creation pass must stay out of the producer queue");

		{
			auto session = pool.get();
			Check(FindInventoryId(session, tag.serialNumber).empty(), "the conflicting write must roll back");
			InsertInventoryRow(session, winnerId, tag.serialNumber);
		}

		const auto retry = RunRetryableTransaction(logger, options, begin, [&](DbTransaction &tx) {
			Check(FindInventoryId(tx.Session(), tag.serialNumber) == winnerId,
				  "the caller's second pass must find the concurrent winner");
			return true;
		});
		Check(retry.Succeeded(), "the existing-row pass must commit");
		Check(KafkaManager()->ProducerThr_.Queue_.size() == 0,
			  "finding the existing inventory row must stay out of the producer queue");
	}

	void TestTransactionalDeviceAdded() {
		Poco::Data::SQLite::Connector::registerConnector();
		Poco::Data::SessionPool pool("SQLite", ":memory:", 1, 1);
		auto &logger = Poco::Logger::get("DeviceLifecycleTest");
		{
			auto session = pool.get();
			session << "CREATE TABLE inventory (id TEXT PRIMARY KEY, serial TEXT UNIQUE)",
				Poco::Data::Keywords::now;
		}

		TestDeviceAddedAfterCommit(pool, logger);
		TestDeviceAddedSuppressedOnRollback(pool, logger);
		TestDeviceAddedSuppressedOnConflict(pool, logger);
	}
}

int main() {
	KafkaManager()->KafkaEnabled_ = true;
	TestDeviceAdded();
	TestEmptyPlatformPreserved();
	TestDeviceDeleted();
	CheckVenueChange("", "venue-1", VenueEntityId);
	CheckVenueChange("venue-1", "venue-2", "entity-2");
	CheckVenueChange("venue-2", "", "", "");
	CheckVenueChange("venue-2", "", "entity-2");
	TestMissingSerialNumber();
	TestVenueWithoutEntity();
	TestVenueProvisioningChange();
	TestTransactionalDeviceAdded();
	KafkaManager()->KafkaEnabled_ = false;
	return EXIT_SUCCESS;
}
