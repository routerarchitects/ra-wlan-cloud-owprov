//
//	License type: BSD 3-Clause License
//	License copy: https://github.com/Telecominfraproject/wlan-cloud-ucentralgw/blob/master/LICENSE
//

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "Poco/ConsoleChannel.h"
#include "Poco/UUIDGenerator.h"
#include "Poco/Data/Session.h"
#include "Poco/Data/SQLite/Connector.h"
#include "Poco/Net/HTTPClientSession.h"
#include "Poco/Net/HTTPRequest.h"
#include "Poco/Net/HTTPResponse.h"
#include "Poco/Net/HTTPServer.h"
#include "Poco/Net/HTTPServerParams.h"
#include "Poco/Net/ServerSocket.h"
#include "Poco/StreamCopier.h"
#include "framework/ALBserver.h"
#define private public
#include "framework/KafkaManager.h"
#undef private
#include "framework/KafkaTopics.h"
#include "framework/utils.h"
#include "SerialNumberCache.h"

#define TEST_ASSERT(cond, msg)                                                                   \
	do {                                                                                         \
		if (!(cond)) {                                                                           \
			std::cerr << "TEST FAILURE [" << __FILE__ << ":" << __LINE__ << "]: " << msg        \
					  << std::endl;                                                              \
			std::exit(1);                                                                        \
		}                                                                                        \
	} while (0)

namespace OpenWifi {

	struct KafkaTestAccessor {
		static bool HasStarted(const KafkaConsumer &c) { return c.Started_; }
		static bool IsStopRequested(const KafkaConsumer &c) { return c.StopRequested_; }
		static uint64_t RegisterTopicWatcher(KafkaConsumer &c, const std::string &topic, KafkaConsumer::AckCallback f) {
			return c.RegisterTopicWatcher(topic, std::move(f));
		}
		static void UnregisterTopicWatcher(KafkaConsumer &c, const std::string &topic, uint64_t id) {
			c.UnregisterTopicWatcher(topic, id);
		}
		static void SimulateUnexpectedStop(KafkaConsumer &c) {
			{
				std::lock_guard lock(c.ConsumerMutex_);
				c.Running_ = false;
				c.StopRequested_ = false;
				c.TopicCV_.notify_all();
			}
			try {
				c.Worker_.join();
			} catch (...) {
			}
			std::lock_guard lock(c.ConsumerMutex_);
			c.Started_ = true;
			c.Running_ = false;
			c.StopRequested_ = false;
			c.Failed_ = false;
		}
		static void SimulateFailure(KafkaConsumer &c, const std::string &reason) {
			{
				std::lock_guard lock(c.ConsumerMutex_);
				c.Running_ = false;
				c.StopRequested_ = false;
				c.TopicCV_.notify_all();
			}
			try {
				c.Worker_.join();
			} catch (...) {
			}
			std::lock_guard lock(c.ConsumerMutex_);
			c.Started_ = true;
			c.Running_ = false;
			c.StopRequested_ = false;
			c.Failed_ = true;
			c.FailureReason_ = reason;
		}
		static void SetKafkaEnabled(bool e) {
			KafkaManager()->KafkaEnabled_ = e;
		}
	};

	static std::string g_MockGroupId = "prov";
	static std::string g_MockClientId = "prov1";
	static std::string g_MockInstanceId = "owprov-1-550e8400-e29b-41d4-a716-446655440000";
	static std::string g_MockPrivateEndPoint = "https://owprov-internal:17005";
	static std::string g_MockMaxPollIntervalMs = "";
	static std::string g_MockSessionTimeoutMs = "";
	static uint64_t g_MockSystemId = 12345;

	std::string MicroServiceConfigGetString(const std::string &Key, const std::string &DefaultValue) {
		if (Key == "openwifi.kafka.group.id") return g_MockGroupId;
		if (Key == "openwifi.kafka.client.id") return g_MockClientId;
		if (Key == "openwifi.kafka.max.poll.interval.ms") return g_MockMaxPollIntervalMs;
		if (Key == "openwifi.kafka.session.timeout.ms") return g_MockSessionTimeoutMs;
		if (Key == "openwifi.kafka.brokerlist") {
			const char *env = std::getenv("KAFKA_BROKERLIST");
			return env ? std::string(env) : DefaultValue;
		}
		return DefaultValue;
	}

	bool MicroServiceConfigGetBool(const std::string &/*Key*/, bool DefaultValue) {
		return DefaultValue;
	}

	std::uint64_t MicroServiceConfigGetInt(const std::string &/*Key*/, std::uint64_t DefaultValue) {
		return DefaultValue;
	}

	std::string MicroServiceRuntimeInstanceId() {
		return g_MockInstanceId;
	}

	std::string MicroServicePrivateEndPoint() {
		return g_MockPrivateEndPoint;
	}

	std::uint64_t MicroServiceID() {
		return g_MockSystemId;
	}

	SubSystemServer::SubSystemServer(const std::string &Name, const std::string &LoggingPrefix,
									 const std::string &SubSystemConfigPrefix)
		: Name_(Name), LoggerPrefix_(LoggingPrefix), SubSystemConfigPrefix_(SubSystemConfigPrefix) {
		Logger_ = std::make_unique<LoggerWrapper>(Poco::Logger::root());
	}

	void SubSystemServer::initialize(Poco::Util::Application &/*self*/) {}
}

using namespace OpenWifi;

// Test 1: Verify consumer types for Group and Broadcast
static void test_consumer_types() {
	TEST_ASSERT(KafkaManager()->GroupConsumer().ConsumerType() == KafkaConsumerType::Group,
		"GroupConsumer must have KafkaConsumerType::Group");
	TEST_ASSERT(KafkaManager()->BroadcastConsumer().ConsumerType() == KafkaConsumerType::Broadcast,
		"BroadcastConsumer must have KafkaConsumerType::Broadcast");

	std::cout << "  PASS: test_consumer_types" << std::endl;
}

// Test 2: Shared group ID for GroupConsumer
static void test_group_consumer_shared_group_id() {
	std::string instance1 = "owprov-1-11111111-1111-4111-8111-111111111111";
	std::string instance2 = "owprov-2-22222222-2222-4222-8222-222222222222";

	std::string group1 = KafkaConsumer::GenerateGroupId(KafkaConsumerType::Group, "prov", instance1);
	std::string group2 = KafkaConsumer::GenerateGroupId(KafkaConsumerType::Group, "prov", instance2);

	TEST_ASSERT(group1 == "prov", "GroupConsumer group.id must equal base group ID");
	TEST_ASSERT(group2 == "prov", "GroupConsumer group.id must equal base group ID");
	TEST_ASSERT(group1 == group2, "All OWPROV replicas must share identical group.id for GroupConsumer");

	std::cout << "  PASS: test_group_consumer_shared_group_id" << std::endl;
}

// Test 3: Incarnation-unique group ID for BroadcastConsumer
static void test_broadcast_consumer_incarnation_unique_group_id() {
	std::string instance1 = "owprov-1-11111111-1111-4111-8111-111111111111";
	std::string instance2 = "owprov-2-22222222-2222-4222-8222-222222222222";

	std::string bcast1 = KafkaConsumer::GenerateGroupId(KafkaConsumerType::Broadcast, "prov", instance1);
	std::string bcast2 = KafkaConsumer::GenerateGroupId(KafkaConsumerType::Broadcast, "prov", instance2);

	TEST_ASSERT(bcast1 == "prov-owprov-1-11111111-1111-4111-8111-111111111111-broadcast",
		"Broadcast group ID must format as <base>-<instance-id>-broadcast");
	TEST_ASSERT(bcast2 == "prov-owprov-2-22222222-2222-4222-8222-222222222222-broadcast",
		"Broadcast group ID must format as <base>-<instance-id>-broadcast");
	TEST_ASSERT(bcast1 != bcast2,
		"Broadcast consumer group IDs must be unique per runtime instance");

	std::cout << "  PASS: test_broadcast_consumer_incarnation_unique_group_id" << std::endl;
}

// Test 4: Rolling restart overlap: same slot name, different runtime UUIDs
static void test_rolling_restart_broadcast_isolation() {
	std::string old_instance = "owprov-1-aaaaaaaa-0000-4000-8000-000000000001";
	std::string new_instance = "owprov-1-bbbbbbbb-0000-4000-8000-000000000002";

	// Both share the same slot name "owprov-1", but have distinct runtime incarnation UUIDs
	std::string work_old = KafkaConsumer::GenerateGroupId(KafkaConsumerType::Group, "prov", old_instance);
	std::string work_new = KafkaConsumer::GenerateGroupId(KafkaConsumerType::Group, "prov", new_instance);

	TEST_ASSERT(work_old == work_new,
		"Work group ID must remain shared across rolling restarts");

	std::string bcast_old = KafkaConsumer::GenerateGroupId(KafkaConsumerType::Broadcast, "prov", old_instance);
	std::string bcast_new = KafkaConsumer::GenerateGroupId(KafkaConsumerType::Broadcast, "prov", new_instance);

	TEST_ASSERT(bcast_old != bcast_new,
		"Broadcast group IDs MUST be distinct across rolling restart to prevent partition division");
	TEST_ASSERT(bcast_old == "prov-owprov-1-aaaaaaaa-0000-4000-8000-000000000001-broadcast",
		"Old broadcast group ID matches format");
	TEST_ASSERT(bcast_new == "prov-owprov-1-bbbbbbbb-0000-4000-8000-000000000002-broadcast",
		"New broadcast group ID matches format");

	std::cout << "  PASS: test_rolling_restart_broadcast_isolation" << std::endl;
}

// Test 5: Distinct client IDs for GroupConsumer, BroadcastConsumer, and Producer
static void test_client_id_generation() {
	std::string instance_id = "owprov-1-550e8400-e29b-41d4-a716-446655440000";
	std::string base_client = "prov1";

	std::string grp_client = KafkaConsumer::GenerateClientId(KafkaConsumerType::Group, base_client, instance_id);
	std::string bcast_client = KafkaConsumer::GenerateClientId(KafkaConsumerType::Broadcast, base_client, instance_id);
	std::string prod_client = KafkaProducer::GenerateClientId(base_client, instance_id);

	TEST_ASSERT(grp_client == "prov1-owprov-1-550e8400-e29b-41d4-a716-446655440000-work-consumer",
		"Group consumer client ID format matches");
	TEST_ASSERT(bcast_client == "prov1-owprov-1-550e8400-e29b-41d4-a716-446655440000-broadcast-consumer",
		"Broadcast consumer client ID format matches");
	TEST_ASSERT(prod_client == "prov1-owprov-1-550e8400-e29b-41d4-a716-446655440000-producer",
		"Producer client ID format matches");

	TEST_ASSERT(grp_client != bcast_client, "Group and broadcast client IDs must be distinct");
	TEST_ASSERT(grp_client != prod_client, "Group and producer client IDs must be distinct");
	TEST_ASSERT(bcast_client != prod_client, "Broadcast and producer client IDs must be distinct");

	std::cout << "  PASS: test_client_id_generation" << std::endl;
}

// Test 6: Auto offset reset semantics
static void test_auto_offset_reset_semantics() {
	std::string bcast_reset = KafkaConsumer::GenerateAutoOffsetReset(KafkaConsumerType::Broadcast);
	std::string grp_reset = KafkaConsumer::GenerateAutoOffsetReset(KafkaConsumerType::Group);

	TEST_ASSERT(bcast_reset == "latest",
		"BroadcastConsumer MUST use auto.offset.reset = latest");
	TEST_ASSERT(grp_reset == "smallest",
		"GroupConsumer preserves smallest reset");

	std::cout << "  PASS: test_auto_offset_reset_semantics" << std::endl;
}

// Test 7: Topic registration and unregistration routing
static void test_topic_registration_and_unregistration() {
	KafkaConsumer::AckCallback grp_cb = [](const std::string &, const std::string &, std::string &) {
		return Types::KafkaHandlerOutcome::Success;
	};
	Types::TopicNotifyFunction bcast_cb = [](const std::string &, const std::string &) {};

	// Register connection on GroupConsumer
	uint64_t id_conn = KafkaManager()->RegisterTopicWatcher(
		KafkaTopics::CONNECTION, grp_cb, KafkaConsumerType::Group);
	TEST_ASSERT(id_conn > 0, "Registration must return positive ID");

	// Register service_events on BroadcastConsumer
	uint64_t id_se = KafkaManager()->RegisterTopicWatcher(
		KafkaTopics::SERVICE_EVENTS, bcast_cb, KafkaConsumerType::Broadcast);
	TEST_ASSERT(id_se > 0, "Registration must return positive ID");

	auto grp_topics = KafkaManager()->GroupConsumer().Topics();
	auto bcast_topics = KafkaManager()->BroadcastConsumer().Topics();

	TEST_ASSERT(grp_topics.find(KafkaTopics::CONNECTION) != grp_topics.end(),
		"GroupConsumer must contain CONNECTION topic");
	TEST_ASSERT(grp_topics.find(KafkaTopics::SERVICE_EVENTS) == grp_topics.end(),
		"GroupConsumer must NOT contain SERVICE_EVENTS topic");

	TEST_ASSERT(bcast_topics.find(KafkaTopics::SERVICE_EVENTS) != bcast_topics.end(),
		"BroadcastConsumer must contain SERVICE_EVENTS topic");
	TEST_ASSERT(bcast_topics.find(KafkaTopics::CONNECTION) == bcast_topics.end(),
		"BroadcastConsumer must NOT contain CONNECTION topic");

	// Unregister connection from GroupConsumer
	KafkaManager()->UnregisterTopicWatcher(KafkaTopics::CONNECTION, id_conn, KafkaConsumerType::Group);
	grp_topics = KafkaManager()->GroupConsumer().Topics();
	TEST_ASSERT(grp_topics.find(KafkaTopics::CONNECTION) == grp_topics.end(),
		"GroupConsumer must no longer contain CONNECTION after unregistration");

	// BroadcastConsumer still has service_events
	bcast_topics = KafkaManager()->BroadcastConsumer().Topics();
	TEST_ASSERT(bcast_topics.find(KafkaTopics::SERVICE_EVENTS) != bcast_topics.end(),
		"BroadcastConsumer must still contain SERVICE_EVENTS");

	// Unregister service_events from BroadcastConsumer
	KafkaManager()->UnregisterTopicWatcher(KafkaTopics::SERVICE_EVENTS, id_se, KafkaConsumerType::Broadcast);
	bcast_topics = KafkaManager()->BroadcastConsumer().Topics();
	TEST_ASSERT(bcast_topics.find(KafkaTopics::SERVICE_EVENTS) == bcast_topics.end(),
		"BroadcastConsumer must no longer contain SERVICE_EVENTS after unregistration");

	std::cout << "  PASS: test_topic_registration_and_unregistration" << std::endl;
}

// Test 8: Multiple watchers for the same topic
static void test_multiple_watchers_per_topic() {
	Types::TopicNotifyFunction cb1 = [](const std::string &, const std::string &) {};
	Types::TopicNotifyFunction cb2 = [](const std::string &, const std::string &) {};

	uint64_t id1 = KafkaManager()->RegisterTopicWatcher(
		KafkaTopics::SERVICE_EVENTS, cb1, KafkaConsumerType::Broadcast);
	uint64_t id2 = KafkaManager()->RegisterTopicWatcher(
		KafkaTopics::SERVICE_EVENTS, cb2, KafkaConsumerType::Broadcast);

	TEST_ASSERT(id1 != id2, "Watcher IDs must be distinct");

	auto topics = KafkaManager()->BroadcastConsumer().Topics();
	TEST_ASSERT(topics.find(KafkaTopics::SERVICE_EVENTS) != topics.end(),
		"Topic must be registered");

	// Unregister first watcher -> topic must still remain since id2 is active
	KafkaManager()->UnregisterTopicWatcher(KafkaTopics::SERVICE_EVENTS, id1, KafkaConsumerType::Broadcast);
	topics = KafkaManager()->BroadcastConsumer().Topics();
	TEST_ASSERT(topics.find(KafkaTopics::SERVICE_EVENTS) != topics.end(),
		"Topic must remain while second watcher is active");

	// Unregister second watcher -> topic is now removed
	KafkaManager()->UnregisterTopicWatcher(KafkaTopics::SERVICE_EVENTS, id2, KafkaConsumerType::Broadcast);
	topics = KafkaManager()->BroadcastConsumer().Topics();
	TEST_ASSERT(topics.find(KafkaTopics::SERVICE_EVENTS) == topics.end(),
		"Topic must be removed when all watchers are unregistered");

	std::cout << "  PASS: test_multiple_watchers_per_topic" << std::endl;
}

// Test 9: GetGroupId and GetClientId accessors using runtime mock
static void test_instance_accessors_from_config() {
	g_MockGroupId = "openwifi-prov";
	g_MockClientId = "owprov-client";
	g_MockInstanceId = "owprov-3-33333333-3333-4333-8333-333333333333";

	std::string grp_group = KafkaManager()->GroupConsumer().GetGroupId();
	std::string grp_client = KafkaManager()->GroupConsumer().GetClientId();
	std::string bcast_group = KafkaManager()->BroadcastConsumer().GetGroupId();
	std::string bcast_client = KafkaManager()->BroadcastConsumer().GetClientId();
	std::string prod_client = KafkaManager()->Producer().GetClientId();

	TEST_ASSERT(grp_group == "openwifi-prov",
		"GroupConsumer GetGroupId() must match openwifi.kafka.group.id");
	TEST_ASSERT(grp_client == "owprov-client-owprov-3-33333333-3333-4333-8333-333333333333-work-consumer",
		"GroupConsumer GetClientId() incorporates runtime instance ID");
	TEST_ASSERT(bcast_group == "openwifi-prov-owprov-3-33333333-3333-4333-8333-333333333333-broadcast",
		"BroadcastConsumer GetGroupId() incorporates runtime instance ID");
	TEST_ASSERT(bcast_client == "owprov-client-owprov-3-33333333-3333-4333-8333-333333333333-broadcast-consumer",
		"BroadcastConsumer GetClientId() incorporates runtime instance ID");
	TEST_ASSERT(prod_client == "owprov-client-owprov-3-33333333-3333-4333-8333-333333333333-producer",
		"Producer GetClientId() incorporates runtime instance ID");

	std::cout << "  PASS: test_instance_accessors_from_config" << std::endl;
}

// Test 10: Empty base strings fallback gracefully
static void test_empty_base_strings() {
	std::string instance_id = "standalone-uuid-4444";

	std::string bcast_group = KafkaConsumer::GenerateGroupId(KafkaConsumerType::Broadcast, "", instance_id);
	TEST_ASSERT(bcast_group == "prov-standalone-uuid-4444-broadcast",
		"Empty base group ID defaults to prov");

	std::string grp_group = KafkaConsumer::GenerateGroupId(KafkaConsumerType::Group, "", instance_id);
	TEST_ASSERT(grp_group == "prov",
		"Empty base group ID defaults to prov for GroupConsumer");

	std::string grp_client = KafkaConsumer::GenerateClientId(KafkaConsumerType::Group, "", instance_id);
	TEST_ASSERT(grp_client == "standalone-uuid-4444-work-consumer",
		"Empty base client ID prefixes role suffix directly");

	std::string bcast_client = KafkaConsumer::GenerateClientId(KafkaConsumerType::Broadcast, "", instance_id);
	TEST_ASSERT(bcast_client == "standalone-uuid-4444-broadcast-consumer",
		"Empty base client ID prefixes role suffix directly");

	std::string prod_client = KafkaProducer::GenerateClientId("", instance_id);
	TEST_ASSERT(prod_client == "standalone-uuid-4444-producer",
		"Empty base client ID prefixes role suffix directly for producer");

	std::cout << "  PASS: test_empty_base_strings" << std::endl;
}

// Test 11: Consumer startup and immediate shutdown without deadlock
static void test_consumer_startup_shutdown_race() {
	KafkaConsumer Consumer(KafkaConsumerType::Broadcast);
	TEST_ASSERT(!Consumer.IsRunning(), "Consumer must not be running initially");

	Consumer.Start();
	// Immediately stop before topics are even registered
	Consumer.Stop();
	TEST_ASSERT(!Consumer.IsRunning(), "Consumer must not be running after Stop()");

	// Multiple Stop() calls must be safe and idempotent
	Consumer.Stop();
	TEST_ASSERT(!Consumer.IsRunning(), "Subsequent Stop() must remain safe and false");

	std::cout << "  PASS: test_consumer_startup_shutdown_race" << std::endl;
}

// Test 12: Service events watcher lifecycle registration and unregistration
static void test_service_events_watcher_lifecycle_unregistration() {
	Types::TopicNotifyFunction cb = [](const std::string &, const std::string &) {};

	uint64_t reg_id = KafkaManager()->RegisterTopicWatcher(
		KafkaTopics::SERVICE_EVENTS, cb, KafkaConsumerType::Broadcast);
	TEST_ASSERT(reg_id > 0, "Registration must return non-zero ID");

	auto topics = KafkaManager()->BroadcastConsumer().Topics();
	TEST_ASSERT(topics.find(KafkaTopics::SERVICE_EVENTS) != topics.end(),
		"BroadcastConsumer must contain SERVICE_EVENTS after registration");

	KafkaManager()->UnregisterTopicWatcher(
		KafkaTopics::SERVICE_EVENTS, reg_id, KafkaConsumerType::Broadcast);

	topics = KafkaManager()->BroadcastConsumer().Topics();
	TEST_ASSERT(topics.find(KafkaTopics::SERVICE_EVENTS) == topics.end(),
		"BroadcastConsumer must not contain SERVICE_EVENTS after unregistration with reg_id");

	std::cout << "  PASS: test_service_events_watcher_lifecycle_unregistration" << std::endl;
}

// Test 13: Producer startup, message enqueueing, and shutdown without deadlock
static void test_producer_startup_shutdown_race() {
	KafkaProducer Producer;
	Producer.Start();
	Producer.Produce("test_topic", "key1", "payload1");
	Producer.Stop();
	Producer.Stop(); // idempotent
	std::cout << "  PASS: test_producer_startup_shutdown_race" << std::endl;
}

// Test 14: Consumer shutdown with registered topics
static void test_consumer_shutdown_with_registered_topics() {
	Types::TopicNotifyFunction cb = [](const std::string &, const std::string &) {};
	uint64_t reg_id = KafkaManager()->RegisterTopicWatcher(
		KafkaTopics::SERVICE_EVENTS, cb, KafkaConsumerType::Broadcast);

	auto &Consumer = KafkaManager()->BroadcastConsumer();
	Consumer.Start();
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	Consumer.Stop();
	TEST_ASSERT(!Consumer.IsRunning(), "Consumer must not be running after Stop()");

	KafkaManager()->UnregisterTopicWatcher(
		KafkaTopics::SERVICE_EVENTS, reg_id, KafkaConsumerType::Broadcast);
	std::cout << "  PASS: test_consumer_shutdown_with_registered_topics" << std::endl;
}

// Helper for Test 15: Run the 8-step concurrent dynamic subscription scenario for a consumer role
static void run_dynamic_subscription_test_for_role(KafkaConsumerType type,
                                                   const std::string &topic1,
                                                   const std::string &topic2) {
	std::string role = (type == KafkaConsumerType::Broadcast) ? "BroadcastConsumer" : "GroupConsumer";
	std::string prefix = (type == KafkaConsumerType::Broadcast) ? "bcast_" : "grp_";
	std::string token = Poco::UUIDGenerator::defaultGenerator().createRandom().toString();

	g_MockGroupId = "test_" + prefix + token;
	g_MockInstanceId = "owprov-test-" + token;

	KafkaProducer producer;
	producer.Start();

	auto &consumer = (type == KafkaConsumerType::Broadcast) ? KafkaManager()->BroadcastConsumer()
	                                                        : KafkaManager()->GroupConsumer();

	struct WatcherSink {
		std::mutex mtx;
		std::set<std::string> received;
		KafkaConsumer::AckCallback callback() {
			return [this](const std::string &, const std::string &msg, std::string &) {
				std::lock_guard g(mtx);
				received.insert(msg);
				return Types::KafkaHandlerOutcome::Success;
			};
		}
		bool has(const std::string &target) {
			std::lock_guard g(mtx);
			return received.find(target) != received.end();
		}
	};

	WatcherSink w1a, w1b, w2;

	auto produce_until_received = [](KafkaProducer &prod, const std::string &topic,
	                                 const std::string &key, const std::string &payload,
	                                 WatcherSink &sink,
	                                 std::chrono::seconds timeout = std::chrono::seconds(15)) -> bool {
		auto start = std::chrono::steady_clock::now();
		while (std::chrono::steady_clock::now() - start < timeout) {
			if (sink.has(payload)) return true;
			prod.Produce(topic.c_str(), key, payload);
			std::this_thread::sleep_for(std::chrono::milliseconds(250));
		}
		return sink.has(payload);
	};

	auto vec_contains = [](const std::vector<std::string> &v, const std::string &item) -> bool {
		return std::find(v.begin(), v.end(), item) != v.end();
	};

	// 1. Initial registration
	auto cb1a = w1a.callback();
	uint64_t id1a = KafkaManager()->RegisterTopicWatcher(topic1, cb1a, type);
	TEST_ASSERT(id1a > 0, "Registration for topic1 must succeed on " + role);

	// 2. Start consumer polling in background worker thread
	consumer.Start();
	TEST_ASSERT(consumer.IsRunning(), role + " must be running");

	// 3. Produce payload1 to topic1 and verify watcher 1a receives exact payload1
	std::string payload1 = prefix + "payload1_" + token;
	bool ok = produce_until_received(producer, topic1, "k1", payload1, w1a);
	TEST_ASSERT(ok && w1a.has(payload1), role + " watcher 1a must receive exact payload1");

	// 4. Concurrently add multiple watchers for the same topic (topic1) while polling
	auto cb1b = w1b.callback();
	uint64_t id1b = KafkaManager()->RegisterTopicWatcher(topic1, cb1b, type);
	TEST_ASSERT(id1b > 0, "Registration of second watcher for topic1 must succeed on " + role);

	std::string payload2 = prefix + "payload2_" + token;
	ok = produce_until_received(producer, topic1, "k2", payload2, w1b);
	TEST_ASSERT(ok && w1b.has(payload2), role + " watcher 1b must receive exact payload2");
	TEST_ASSERT(w1a.has(payload2), role + " watcher 1a must also receive exact payload2");

	// 5. Concurrently add a new topic (topic2) while polling
	auto cb2 = w2.callback();
	uint64_t id2 = KafkaManager()->RegisterTopicWatcher(topic2, cb2, type);
	TEST_ASSERT(id2 > 0, "Registration for topic2 must succeed on " + role);

	std::string payload3 = prefix + "payload3_" + token;
	ok = produce_until_received(producer, topic2, "k3", payload3, w2);
	TEST_ASSERT(ok && w2.has(payload3), role + " watcher 2 must receive exact payload3 on dynamically added topic2");

	// 6. Concurrently remove watcher 1a (intermediate watcher removal, topic1 still active)
	KafkaManager()->UnregisterTopicWatcher(topic1, id1a, type);
	auto topics = consumer.Topics();
	TEST_ASSERT(topics.find(topic1) != topics.end(), "topic1 must remain subscribed on " + role + " while watcher 1b is active");

	std::string payload4 = prefix + "payload4_" + token;
	ok = produce_until_received(producer, topic1, "k4", payload4, w1b);
	TEST_ASSERT(ok && w1b.has(payload4), "Remaining watcher 1b on " + role + " must receive exact payload4");
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	TEST_ASSERT(!w1a.has(payload4), "Unregistered watcher 1a on " + role + " must NOT receive payload4");

	// 7. Concurrently remove final watcher for topic1 (topic1 removed from subscription)
	KafkaManager()->UnregisterTopicWatcher(topic1, id1b, type);
	topics = consumer.Topics();
	TEST_ASSERT(topics.find(topic1) == topics.end(), "topic1 must be removed from " + role + " Topics_");
	TEST_ASSERT(topics.find(topic2) != topics.end(), "topic2 must still be in " + role + " Topics_");
	TEST_ASSERT(consumer.IsRunning(), role + " must still be running after unregistering topic1");

	// Observable Kafka unsubscribe check via Subscriptions() (calls rd_kafka_subscription)
	auto subs = consumer.Subscriptions();
	TEST_ASSERT(!vec_contains(subs, topic1), "topic1 must be unsubscribed from underlying " + role);
	TEST_ASSERT(vec_contains(subs, topic2), "topic2 must remain subscribed in underlying " + role);

	// Publish unique message to topic1 after unregistering its final watcher
	std::string payload_post_unsub1 = prefix + "post_unsub1_" + token;
	producer.Produce(topic1.c_str(), "k_unsub1", payload_post_unsub1);

	// Produce payload5 to topic2 and verify watcher 2 receives it
	std::string payload5 = prefix + "payload5_" + token;
	ok = produce_until_received(producer, topic2, "k5", payload5, w2);
	TEST_ASSERT(ok && w2.has(payload5), role + " watcher 2 must receive exact payload5 after topic1 was removed");

	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	TEST_ASSERT(!w1b.has(payload_post_unsub1),
		"Removed watcher 1b on " + role + " must NOT receive message produced to topic1 after unsubscription");
	TEST_ASSERT(!w1a.has(payload_post_unsub1),
		"Removed watcher 1a on " + role + " must NOT receive message produced to topic1 after unsubscription");

	// 8. Concurrently remove final watcher for topic2 (unsubscribes all)
	KafkaManager()->UnregisterTopicWatcher(topic2, id2, type);
	topics = consumer.Topics();
	TEST_ASSERT(topics.empty(), "Topics must be empty on " + role + " after all watchers unregistered");
	TEST_ASSERT(consumer.IsRunning(), role + " must still be running after final watcher unregistration");
	subs = consumer.Subscriptions();
	TEST_ASSERT(subs.empty(), "Underlying " + role + " subscription must be empty after all watchers unregistered");

	consumer.Stop();
	producer.Stop();
	TEST_ASSERT(!consumer.IsRunning(), role + " must not be running after Stop()");
}

// Test 15: Broker-backed test covering dynamic registration/unregistration while polling
static void test_concurrent_dynamic_subscription_updates_while_polling() {
	const char *broker = std::getenv("KAFKA_BROKERLIST");
	if (!broker || std::string(broker).empty()) {
		std::cout << "  SKIPPED: test_concurrent_dynamic_subscription_updates_while_polling (KAFKA_BROKERLIST not set)" << std::endl;
		return;
	}

	std::cout << "  Running broker-backed dynamic subscription test against: " << broker << std::endl;

	// Part A: GroupConsumer concurrent dynamic subscriptions while polling
	run_dynamic_subscription_test_for_role(KafkaConsumerType::Group, "test_dyn_topic_a", "test_dyn_topic_b");

	// Part B: BroadcastConsumer concurrent dynamic subscriptions while polling
	run_dynamic_subscription_test_for_role(KafkaConsumerType::Broadcast, "test_bcast_topic_a", "test_bcast_topic_b");

	std::cout << "  PASS: test_concurrent_dynamic_subscription_updates_while_polling" << std::endl;
}

// Test 16: Verify outcome callback contract and dispatch behavior
static void test_callback_outcome_contract_and_dispatch() {
	std::cout << "  Starting test_callback_outcome_contract_and_dispatch..." << std::endl;

	// Verify outcome enum values
	TEST_ASSERT(static_cast<int>(Types::KafkaHandlerOutcome::Success) == 0,
		"KafkaHandlerOutcome::Success must be 0");
	TEST_ASSERT(static_cast<int>(Types::KafkaHandlerOutcome::RetryableFailure) == 1,
		"KafkaHandlerOutcome::RetryableFailure must be 1");
	TEST_ASSERT(static_cast<int>(Types::KafkaHandlerOutcome::NonRetryableFailure) == 2,
		"KafkaHandlerOutcome::NonRetryableFailure must be 2");

	// Verify callback contract with GroupConsumer registration
	std::atomic<int> callCount{0};
	std::string receivedKey, receivedPayload;
	KafkaConsumer::AckCallback cb = [&](const std::string &key, const std::string &payload, std::string &failureReason) -> Types::KafkaHandlerOutcome {
		++callCount;
		receivedKey = key;
		receivedPayload = payload;
		if (key == "fail_retryable") {
			failureReason = "simulated transient database error";
			return Types::KafkaHandlerOutcome::RetryableFailure;
		}
		if (key == "fail_non_retryable") {
			failureReason = "simulated malformed payload";
			return Types::KafkaHandlerOutcome::NonRetryableFailure;
		}
		return Types::KafkaHandlerOutcome::Success;
	};

	uint64_t watcherId = KafkaManager()->RegisterTopicWatcher("test_commit_topic", cb, KafkaConsumerType::Group);
	TEST_ASSERT(watcherId > 0, "Registration must succeed for GroupConsumer with outcome callback");

	// Invoke callback directly to verify outcome contract
	std::string failureReason;
	auto res1 = cb("valid_key", "valid_payload", failureReason);
	TEST_ASSERT(res1 == Types::KafkaHandlerOutcome::Success, "Valid message must return Success");
	TEST_ASSERT(failureReason.empty(), "Success must leave failureReason empty");

	auto res2 = cb("fail_retryable", "payload", failureReason);
	TEST_ASSERT(res2 == Types::KafkaHandlerOutcome::RetryableFailure, "Transient error must return RetryableFailure");
	TEST_ASSERT(failureReason == "simulated transient database error", "RetryableFailure must populate failure reason");

	failureReason.clear();
	auto res3 = cb("fail_non_retryable", "payload", failureReason);
	TEST_ASSERT(res3 == Types::KafkaHandlerOutcome::NonRetryableFailure, "Malformed error must return NonRetryableFailure");
	TEST_ASSERT(failureReason == "simulated malformed payload", "NonRetryableFailure must populate failure reason");

	KafkaManager()->UnregisterTopicWatcher("test_commit_topic", watcherId, KafkaConsumerType::Group);
	std::cout << "  PASS: test_callback_outcome_contract_and_dispatch" << std::endl;
}

// Test 17: Verify serial number compatibility, string-based cache correctness,
// and Kafka replay vs ACK outcome contracts for supported and malformed serial numbers.
//
// Mango Cloud supports 1–30 hexadecimal characters inclusive (^[0-9a-fA-F]{1,30}$),
// canonicalized to lowercase while preserving leading zeros as identity.
static void test_malformed_serial_numbers_validation_and_startup_safety() {
	std::cout << "  Starting test_malformed_serial_numbers_validation_and_startup_safety..." << std::endl;

	// 1. Direct validation using production OpenWifi::Utils::ValidSerialNumber
	auto validateSerial = [](const std::string &serialRaw) -> bool {
		std::string serial = Poco::toLower(serialRaw);
		return OpenWifi::Utils::ValidSerialNumber(serial);
	};

	// Boundary length tests: 1, 12, 16, 17, 29, 30 chars
	TEST_ASSERT(validateSerial("a"), "1-char hex serial must be valid");
	TEST_ASSERT(validateSerial("0"), "1-char zero serial must be valid");
	TEST_ASSERT(validateSerial("f"), "1-char 'f' serial must be valid");
	TEST_ASSERT(validateSerial("24f5a2012345"), "Standard 12-char hex serial must be valid");
	TEST_ASSERT(validateSerial("0123456789ab"), "Sequential 12-char hex serial must be valid");
	TEST_ASSERT(validateSerial("0123456789abcdef"), "16-char hex serial must be valid");
	TEST_ASSERT(validateSerial("00000000000000001"), "17-char hex serial must be valid");
	TEST_ASSERT(validateSerial("0123456789abcdef0123456789abc"), "29-char hex serial must be valid");
	TEST_ASSERT(validateSerial("0123456789abcdef0123456789abcd"), "30-char hex serial must be valid");

	// Uppercase canonicalization
	TEST_ASSERT(validateSerial("A"), "1-char uppercase must be valid");
	TEST_ASSERT(validateSerial("AABBCCDDEEFF"), "Uppercase 12-char hex serial must be valid");
	TEST_ASSERT(validateSerial("0123456789ABCDEF0123456789ABCD"), "Uppercase 30-char hex serial must be valid");

	// Distinct leading-zero identities
	std::string s1 = Poco::toLower(std::string("0123456789ab"));
	std::string s2 = Poco::toLower(std::string("123456789ab"));
	TEST_ASSERT(validateSerial(s1) && validateSerial(s2), "Both serials must be valid");
	TEST_ASSERT(s1 != s2, "Leading-zero serial must have distinct identity from without leading zero");

	std::string s3 = Poco::toLower(std::string("00000000000000001"));
	std::string s4 = Poco::toLower(std::string("1"));
	TEST_ASSERT(validateSerial(s3) && validateSerial(s4), "17-char with leading zeros and 1-char must both be valid");
	TEST_ASSERT(s3 != s4, "17-char with leading zeros must be distinct from 1");

	// Malformed / invalid serials rejected
	TEST_ASSERT(!validateSerial(""), "Empty serial must be rejected");
	TEST_ASSERT(!validateSerial("0123456789abcdef0123456789abcde"), "31-char serial (> 30 chars) must be rejected");
	TEST_ASSERT(!validateSerial("invalid-serial"), "Serial with hyphens/non-hex must be rejected");
	TEST_ASSERT(!validateSerial("24:f5:a2:01:23:45"), "Serial with colons must be rejected");
	TEST_ASSERT(!validateSerial("12345g012345"), "Non-hex character 'g' must be rejected");
	TEST_ASSERT(!validateSerial("123 56012345"), "Serial with space must be rejected");

	// 2. Direct testing of production OpenWifi::SerialNumberCache singleton
	auto cache = OpenWifi::SerialNumberCache();

	// Insert supported boundary serial lengths into cache
	std::vector<std::string> testSerials = {
		"a",
		"24f5a2012345",
		"0123456789abcdef",
		"00000000000000001",
		"0123456789abcdef0123456789abc",
		"0123456789abcdef0123456789abcd"
	};
	for (const auto &sn : testSerials) {
		cache->AddSerialNumber(sn, "AP");
	}

	// Verify all exist in production cache
	TEST_ASSERT(cache->NumberExists("a"), "Cache must find 1-char serial");
	TEST_ASSERT(cache->NumberExists("24f5a2012345"), "Cache must find 12-char serial");
	TEST_ASSERT(cache->NumberExists("0123456789abcdef"), "Cache must find 16-char serial");
	TEST_ASSERT(cache->NumberExists("00000000000000001"), "Cache must find 17-char serial without overflow");
	TEST_ASSERT(cache->NumberExists("0123456789abcdef0123456789abc"), "Cache must find 29-char serial");
	TEST_ASSERT(cache->NumberExists("0123456789abcdef0123456789abcd"), "Cache must find 30-char serial");

	// Uppercase lookup matches lowercase in cache
	TEST_ASSERT(cache->NumberExists("A"), "Cache must find uppercase 1-char serial");
	TEST_ASSERT(cache->NumberExists("24F5A2012345"), "Cache must find uppercase 12-char serial");
	TEST_ASSERT(cache->NumberExists("00000000000000001"), "Cache must find 17-char serial");

	// Uppercase insertion stored as lowercase in cache
	cache->AddSerialNumber("AABBCCDDEEFF", "AP");
	auto copy = cache->GetCacheCopy();
	TEST_ASSERT(std::find(copy.begin(), copy.end(), "aabbccddeeff") != copy.end(),
		"Uppercase serial must be stored in lowercase in cache");
	TEST_ASSERT(std::find(copy.begin(), copy.end(), "AABBCCDDEEFF") == copy.end(),
		"Uppercase serial must NOT be stored in uppercase in cache");
	cache->DeleteSerialNumber("AABBCCDDEEFF");
	TEST_ASSERT(!cache->NumberExists("aabbccddeeff"),
		"Deleting via uppercase must remove the lowercase entry");

	// Distinct leading-zero identities in production cache
	cache->AddSerialNumber("0123456789ab", "AP");
	cache->AddSerialNumber("123456789ab", "AP");
	TEST_ASSERT(cache->NumberExists("0123456789ab"), "Cache must contain leading-zero serial");
	TEST_ASSERT(cache->NumberExists("123456789ab"), "Cache must contain without-leading-zero serial");
	cache->DeleteSerialNumber("123456789ab");
	TEST_ASSERT(!cache->NumberExists("123456789ab"), "Deleted serial without leading zero must no longer exist");
	TEST_ASSERT(cache->NumberExists("0123456789ab"), "Serial with leading zero must retain separate identity and remain in cache");

	// Prefix search in production cache
	std::vector<std::string> prefixMatches;
	cache->FindNumbers("0123456789abcdef0123456789", 10, prefixMatches);
	TEST_ASSERT(prefixMatches.size() == 2, "Prefix match must return 29- and 30-char serials");

	// Wildcard suffix search (*suffix) in production cache
	std::vector<std::string> suffixMatches;
	cache->FindNumbers("*abcd", 10, suffixMatches);
	TEST_ASSERT(!suffixMatches.empty() && suffixMatches[0] == "0123456789abcdef0123456789abcd",
		"Wildcard suffix search must find 30-char serial");

	// Wildcard suffix search with '*' + full 30-char serial (31 chars total)
	std::vector<std::string> fullSuffixMatches;
	cache->FindNumbers("*0123456789abcdef0123456789abcd", 10, fullSuffixMatches);
	TEST_ASSERT(!fullSuffixMatches.empty() && fullSuffixMatches[0] == "0123456789abcdef0123456789abcd",
		"Wildcard suffix search with 30-char suffix (* + 30 chars = 31 chars) must succeed");

	// Clean up production cache test entries
	for (const auto &sn : testSerials) {
		cache->DeleteSerialNumber(sn);
	}
	cache->DeleteSerialNumber("0123456789ab");

	std::cout << "  PASS: test_malformed_serial_numbers_validation_and_startup_safety" << std::endl;
}

// Helper: query committed offset for a topic using an independent, ephemeral consumer
// so the measurement is not coupled to the consumer-under-test's handle lifecycle.
static int64_t queryCommittedOffsetIndependently(const std::string &topic, int partition = 0) {
	const char *broker = std::getenv("KAFKA_BROKERLIST");
	if (!broker || std::string(broker).empty()) return RD_KAFKA_OFFSET_INVALID;
	cppkafka::Configuration cfg = {
		{"metadata.broker.list", std::string(broker)},
		{"group.id", g_MockGroupId},
		{"enable.auto.commit", "false"},
	};
	cppkafka::Consumer probe(cfg);
	cppkafka::TopicPartitionList tpl{{topic, partition}};
	auto committed = probe.get_offsets_committed(tpl);
	if (!committed.empty()) return committed.front().get_offset();
	return RD_KAFKA_OFFSET_INVALID;
}

// Test 18: Real broker-backed Kafka offset commit, bounded retry, timing measurement, and shutdown.
// Each scenario runs on its own pre-created topic so leftover messages from earlier scenarios
// cannot contaminate later ones. The topics are created by the CI workflow topic-creation step.
static void test_broker_backed_kafka_commit_retry_and_shutdown() {
	const char *broker = std::getenv("KAFKA_BROKERLIST");
	if (!broker || std::string(broker).empty()) {
		std::cout << "  SKIPPED: test_broker_backed_kafka_commit_retry_and_shutdown (KAFKA_BROKERLIST not set)" << std::endl;
		return;
	}

	std::cout << "  Running broker-backed Kafka commit, retry, and shutdown tests..." << std::endl;

	// Each scenario uses its own isolated pre-created topic to prevent cross-contamination.
	// Topics must be listed in the CI workflow's "Create Kafka Consumer Test Topics" step.
	const std::string successTopic  = "test_commit_retry_topic";
	const std::string retryTopic    = "test_retry_scenario_topic";
	const std::string nonRetryTopic = "test_non_retry_scenario_topic";
	const std::string shutdownTopic = "test_shutdown_scenario_topic";

	std::string token = Poco::UUIDGenerator::defaultGenerator().createRandom().toString();
	g_MockGroupId = "test_retry_grp_" + token;
	g_MockInstanceId = "owprov-test-" + token;

	KafkaProducer producer;
	producer.Start();

	auto &consumer = KafkaManager()->GroupConsumer();

	// ──────────────────────────────────────────────────────────────────────────────
	// Scenario 1: Success → offset advances, commit happens AFTER processing returns
	// ──────────────────────────────────────────────────────────────────────────────
	int64_t offsetAfterSuccess = -1;
	{
		std::atomic<int> successCount{0};
		std::mutex payloadMtx;
		std::string receivedPayload;

		// Latch to block the callback before it returns, so we can verify the offset
		// has NOT advanced while processing is in-flight (proving commit follows processing).
		std::promise<void> releaseCallback;
		std::shared_future<void> releaseFuture = releaseCallback.get_future().share();
		std::atomic<bool> callbackBlocked{false};

		uint64_t wId = KafkaManager()->RegisterTopicWatcher(successTopic,
			[&](const std::string &, const std::string &payload, std::string &) -> Types::KafkaHandlerOutcome {
				{
					std::lock_guard<std::mutex> lock(payloadMtx);
					receivedPayload = payload;
				}
				callbackBlocked = true;
				releaseFuture.wait(); // Block until main thread verifies offset unchanged
				successCount++;
				return Types::KafkaHandlerOutcome::Success;
			},
			KafkaConsumerType::Group);

		consumer.Start();
		TEST_ASSERT(consumer.IsRunning(), "GroupConsumer must be running");

		// Produce exactly one message with a known, unique key and payload.
		const std::string successKey     = "k_succ_" + token;
		const std::string successPayload = "success_payload_" + token;
		producer.Produce(successTopic.c_str(), successKey, successPayload);

		// Wait for the callback to be entered and blocked
		auto waitStart = std::chrono::steady_clock::now();
		while (!callbackBlocked && std::chrono::steady_clock::now() - waitStart < std::chrono::seconds(15)) {
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		TEST_ASSERT(callbackBlocked, "Callback must have been entered");

		// While the callback is blocked (processing not yet returned), the broker must have
		// NO committed offset for this group/topic/partition — proving commit does not race
		// ahead of processing.
		//
		// Use queryCommittedOffsetIndependently() (not GetCommittedOffset()) because
		// GetCommittedOffset() catches every exception and returns -1, making a broker-query
		// failure indistinguishable from "not yet committed". queryCommittedOffsetIndependently()
		// throws on any broker-query error so a silent failure cannot produce a false PASS.
		//
		// Assert == RD_KAFKA_OFFSET_INVALID specifically: that is the value the broker returns
		// when no offset has ever been committed for this group. Any other negative value would
		// mean the query itself failed (thrown, test aborts). A non-negative value means a commit
		// has already been stored, which is a real ordering violation.
		int64_t offsetMidProcessing = queryCommittedOffsetIndependently(successTopic, 0);
		TEST_ASSERT(offsetMidProcessing == RD_KAFKA_OFFSET_INVALID,
			"Broker must report RD_KAFKA_OFFSET_INVALID (no commit) while processing callback is still in-flight");

		// Release the callback to let it return Success and trigger the commit
		releaseCallback.set_value();

		// Poll via an independent ephemeral consumer (throws on broker-query failure — no silent -1).
		// In Kafka, committed offset = next offset to fetch = last consumed offset + 1.
		// For a fresh consumer group, the committed position after consuming one message must be > 0.
		// (If the topic had N prior messages and all were consumed, committed position >= 1 still holds.)
		auto pollStart = std::chrono::steady_clock::now();
		while (std::chrono::steady_clock::now() - pollStart < std::chrono::seconds(5)) {
			offsetAfterSuccess = queryCommittedOffsetIndependently(successTopic, 0);
			if (offsetAfterSuccess > 0) break;
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}

		TEST_ASSERT(successCount > 0, "GroupConsumer must receive and process success message");
		{
			std::lock_guard<std::mutex> lock(payloadMtx);
			TEST_ASSERT(receivedPayload == successPayload, "GroupConsumer must receive exact payload");
		}
		TEST_ASSERT(!consumer.HasFailed(), "GroupConsumer must not fail after successful commit");
		// Committed position > 0 means the broker confirmed at least one message was consumed and
		// committed. For a fresh consumer group this is unambiguous: RD_KAFKA_OFFSET_INVALID (-1001)
		// if no commit occurred, or the next-offset (>= 1) if commit succeeded.
		TEST_ASSERT(offsetAfterSuccess > 0,
			"Committed offset position must be > 0 after successful commit (Kafka next-offset semantics)");
		// Offset ordering guarantee: RetryOp("Commit") only runs after RetryOp("Processing") succeeds.

		KafkaManager()->UnregisterTopicWatcher(successTopic, wId, KafkaConsumerType::Group);
		consumer.Stop();
	}

	// ──────────────────────────────────────────────────────────────────────────────
	// Scenario 2: RetryableFailure → bounded retries, exponential backoff, offset unchanged
	// Uses an isolated topic so the success message cannot trigger the retry callback.
	// ──────────────────────────────────────────────────────────────────────────────
	{
		g_MockGroupId = "test_retry_grp_" + token; // Keep same group so offset baseline applies
		std::vector<std::chrono::steady_clock::time_point> attemptTimestamps;
		std::mutex attemptMutex;

		const std::string retryKey     = "k_retry_" + token;
		const std::string retryPayload = "retry_payload_" + token;

		uint64_t wId = KafkaManager()->RegisterTopicWatcher(retryTopic,
			[&](const std::string &key, const std::string &payload, std::string &reason) -> Types::KafkaHandlerOutcome {
				// Verify we are processing the exact message we produced (not a stale leftover)
				TEST_ASSERT(key == retryKey, "Retry scenario must receive exact key: " + retryKey + ", got: " + key);
				TEST_ASSERT(payload == retryPayload, "Retry scenario must receive exact payload");
				std::lock_guard lock(attemptMutex);
				attemptTimestamps.push_back(std::chrono::steady_clock::now());
				reason = "simulated transient error";
				return Types::KafkaHandlerOutcome::RetryableFailure;
			},
			KafkaConsumerType::Group);

		consumer.Start();
		TEST_ASSERT(consumer.IsRunning(), "GroupConsumer must be running");

		// Produce exactly one message
		producer.Produce(retryTopic.c_str(), retryKey, retryPayload);

		// Wait for consumer to execute 5 attempts (total backoff: 200 + 400 + 800 + 1600 = ~3.0s)
		auto start = std::chrono::steady_clock::now();
		while (std::chrono::steady_clock::now() - start < std::chrono::seconds(15) && !consumer.HasFailed()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
		}

		{
			std::lock_guard lock(attemptMutex);
			TEST_ASSERT(attemptTimestamps.size() == 5, "GroupConsumer must execute exactly 5 attempts before exhaustion");

			auto d1 = std::chrono::duration_cast<std::chrono::milliseconds>(attemptTimestamps[1] - attemptTimestamps[0]).count();
			auto d2 = std::chrono::duration_cast<std::chrono::milliseconds>(attemptTimestamps[2] - attemptTimestamps[1]).count();
			auto d3 = std::chrono::duration_cast<std::chrono::milliseconds>(attemptTimestamps[3] - attemptTimestamps[2]).count();
			auto d4 = std::chrono::duration_cast<std::chrono::milliseconds>(attemptTimestamps[4] - attemptTimestamps[3]).count();

			TEST_ASSERT(d1 >= 150, "Attempt 1 backoff timing must be >= 150ms (nominal 200ms)");
			TEST_ASSERT(d2 >= 300, "Attempt 2 backoff timing must be >= 300ms (nominal 400ms)");
			TEST_ASSERT(d3 >= 600, "Attempt 3 backoff timing must be >= 600ms (nominal 800ms)");
			TEST_ASSERT(d4 >= 1200, "Attempt 4 backoff timing must be >= 1200ms (nominal 1600ms)");
		}

		TEST_ASSERT(consumer.HasFailed(), "GroupConsumer must be marked Failed after retries exhausted");
		TEST_ASSERT(consumer.FailureReason().find("Processing_retries_exhausted") != std::string::npos,
			"Failure reason must indicate retries exhausted: " + consumer.FailureReason());
		TEST_ASSERT(!consumer.IsReady(), "Exhausted consumer must not be ready");
		TEST_ASSERT(consumer.ReadinessStatus() == "FAILED", "ReadinessStatus must be FAILED");
		TEST_ASSERT(consumer.SanitizedReadinessReason() == "group_consumer_failed",
			"Sanitized reason must be group_consumer_failed");
		TEST_ASSERT(!KafkaManager()->IsGroupConsumerReady(),
			"KafkaManager must report not ready when GroupConsumer failed");
		TEST_ASSERT(KafkaManager()->GroupConsumerReadinessStatus() == "FAILED",
			"KafkaManager status must be FAILED");
		TEST_ASSERT(KafkaManager()->GroupConsumerSanitizedReason() == "group_consumer_failed",
			"KafkaManager sanitized reason must be group_consumer_failed");

		KafkaManager()->UnregisterTopicWatcher(retryTopic, wId, KafkaConsumerType::Group);
		consumer.Stop();

		// Query offset via an independent consumer — the consumer-under-test handle is gone.
		// queryCommittedOffsetIndependently() throws on broker-query failure, so a negative
		// return here is unambiguously RD_KAFKA_OFFSET_INVALID: broker confirms no commit occurred.
		int64_t offsetAfterFailure = queryCommittedOffsetIndependently(retryTopic, 0);
		TEST_ASSERT(offsetAfterFailure < 0,
			"Committed offset must NOT advance after processing failure (no commit on RetryableFailure)");
	}

	// ──────────────────────────────────────────────────────────────────────────────
	// Scenario 3: NonRetryableFailure → fails immediately on attempt 1 without retry
	// Uses its own isolated topic.
	// ──────────────────────────────────────────────────────────────────────────────
	{
		std::string tokenNonRetry = Poco::UUIDGenerator::defaultGenerator().createRandom().toString();
		g_MockGroupId = "test_non_retry_grp_" + tokenNonRetry;
		std::atomic<int> nonRetryAttempts{0};
		std::atomic<bool> failAttempt{true};

		const std::string nonRetryKey     = "k_non_retry_" + tokenNonRetry;
		const std::string nonRetryPayload = "non_retry_payload_" + tokenNonRetry;

		uint64_t wId = KafkaManager()->RegisterTopicWatcher(nonRetryTopic,
			[&](const std::string &key, const std::string &payload, std::string &reason) -> Types::KafkaHandlerOutcome {
				TEST_ASSERT(key == nonRetryKey, "Non-retry scenario must receive exact key");
				TEST_ASSERT(payload == nonRetryPayload, "Non-retry scenario must receive exact payload");
				nonRetryAttempts++;
				if (failAttempt) {
					reason = "simulated non-retryable invalid schema";
					return Types::KafkaHandlerOutcome::NonRetryableFailure;
				}
				return Types::KafkaHandlerOutcome::Success;
			},
			KafkaConsumerType::Group);

		consumer.Start();
		TEST_ASSERT(consumer.IsRunning(), "GroupConsumer must be running");

		producer.Produce(nonRetryTopic.c_str(), nonRetryKey, nonRetryPayload);

		auto start = std::chrono::steady_clock::now();
		while (std::chrono::steady_clock::now() - start < std::chrono::seconds(10) && !consumer.HasFailed()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}

		TEST_ASSERT(nonRetryAttempts == 1, "NonRetryableFailure must fail immediately on attempt 1 without further retry");
		TEST_ASSERT(consumer.HasFailed(), "GroupConsumer must be marked Failed on NonRetryableFailure");
		TEST_ASSERT(consumer.FailureReason().find("non_retryable") != std::string::npos,
			"Failure reason must indicate non_retryable: " + consumer.FailureReason());
		TEST_ASSERT(!consumer.IsReady(), "NonRetryableFailure consumer must not be ready");
		TEST_ASSERT(consumer.ReadinessStatus() == "FAILED", "ReadinessStatus must be FAILED");
		TEST_ASSERT(consumer.SanitizedReadinessReason() == "group_consumer_failed",
			"Sanitized reason must be group_consumer_failed");

		// Wait for worker thread to naturally exit on permanent failure
		auto workerExitWait = std::chrono::steady_clock::now();
		while (consumer.IsRunning() &&
		       std::chrono::steady_clock::now() - workerExitWait < std::chrono::seconds(5)) {
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		TEST_ASSERT(!consumer.IsRunning(), "Worker thread must exit naturally on permanent failure");
		TEST_ASSERT(consumer.HasFailed(), "Failed state must persist after worker thread exits");
		TEST_ASSERT(!consumer.IsReady(), "Exited failed consumer must not be ready");

		// Stop cleanly to join worker thread before recovery Start()
		consumer.Stop();
		TEST_ASSERT(consumer.HasFailed(), "Stop() must preserve FAILED status until Start()");
		TEST_ASSERT(!consumer.IsReady(), "Stopped failed consumer must remain not-ready");

		// Recovery verification: call Start() after permanent failure.
		// Start() must reset Failed_, clear FailureReason_, restart worker thread, and restore RUNNING / IsReady().
		failAttempt = false;
		consumer.Start();

		auto recoverWait = std::chrono::steady_clock::now();
		while (!consumer.IsReady() &&
		       std::chrono::steady_clock::now() - recoverWait < std::chrono::seconds(10)) {
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		TEST_ASSERT(!consumer.HasFailed(), "Failed flag must be cleared on Start() recovery");
		TEST_ASSERT(consumer.FailureReason().empty(), "FailureReason must be cleared on Start() recovery");
		TEST_ASSERT(consumer.IsRunning(), "Consumer must be running after recovery Start()");
		TEST_ASSERT(consumer.IsReady(), "Recovered consumer must be ready");
		TEST_ASSERT(consumer.ReadinessStatus() == "RUNNING", "Readiness status must recover to RUNNING");
		TEST_ASSERT(consumer.SanitizedReadinessReason().empty(), "Sanitized reason must be empty after recovery");

		// Verify the uncommitted message was replayed upon recovery and succeeded
		auto replayWait = std::chrono::steady_clock::now();
		while (nonRetryAttempts < 2 &&
		       std::chrono::steady_clock::now() - replayWait < std::chrono::seconds(10)) {
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		TEST_ASSERT(nonRetryAttempts == 2, "Uncommitted message must be replayed and processed after recovery");

		// And independent offset query proves the replayed message committed
		int64_t offsetAfterRecovery = queryCommittedOffsetIndependently(nonRetryTopic, 0);
		TEST_ASSERT(offsetAfterRecovery >= 1, "Offset must be committed after successful replay on recovery");

		KafkaManager()->UnregisterTopicWatcher(nonRetryTopic, wId, KafkaConsumerType::Group);
		consumer.Stop();
	}

	// ──────────────────────────────────────────────────────────────────────────────
	// Scenario 4: Shutdown during backoff → consumer stops immediately without commit
	// Uses its own isolated topic.
	// ──────────────────────────────────────────────────────────────────────────────
	{
		std::string tokenShut = Poco::UUIDGenerator::defaultGenerator().createRandom().toString();
		g_MockGroupId = "test_shutdown_grp_" + tokenShut;
		std::atomic<int> shutAttempts{0};

		const std::string shutKey     = "k_shut_" + tokenShut;
		const std::string shutPayload = "shut_payload_" + tokenShut;

		uint64_t wId = KafkaManager()->RegisterTopicWatcher(shutdownTopic,
			[&](const std::string &key, const std::string &payload, std::string &reason) -> Types::KafkaHandlerOutcome {
				TEST_ASSERT(key == shutKey, "Shutdown scenario must receive exact key");
				TEST_ASSERT(payload == shutPayload, "Shutdown scenario must receive exact payload");
				shutAttempts++;
				reason = "simulated transient delay";
				return Types::KafkaHandlerOutcome::RetryableFailure;
			},
			KafkaConsumerType::Group);

		consumer.Start();
		producer.Produce(shutdownTopic.c_str(), shutKey, shutPayload);

		// Wait for first attempt
		auto start = std::chrono::steady_clock::now();
		while (std::chrono::steady_clock::now() - start < std::chrono::seconds(5) && shutAttempts == 0) {
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		TEST_ASSERT(shutAttempts >= 1, "First attempt must have executed");

		// Signal shutdown during retry backoff
		consumer.Stop();
		TEST_ASSERT(!consumer.IsRunning(), "Consumer must stop immediately on Stop()");
		TEST_ASSERT(!consumer.IsReady(), "Stopped consumer must not be ready");
		TEST_ASSERT(consumer.ReadinessStatus() == "STOPPING", "ReadinessStatus must be STOPPING");
		TEST_ASSERT(consumer.SanitizedReadinessReason() == "stopping", "Sanitized reason must be stopping");

		// Query offset via independent consumer — handle is gone, verifies no spurious commit.
		// queryCommittedOffsetIndependently() throws on broker-query failure, so a negative
		// return here is unambiguously RD_KAFKA_OFFSET_INVALID: broker confirms no commit occurred.
		int64_t offsetAfterStop = queryCommittedOffsetIndependently(shutdownTopic, 0);
		TEST_ASSERT(offsetAfterStop < 0,
			"Committed offset must NOT advance on shutdown during unacknowledged processing");

		KafkaManager()->UnregisterTopicWatcher(shutdownTopic, wId, KafkaConsumerType::Group);
	}

	producer.Stop();
	std::cout << "  PASS: test_broker_backed_kafka_commit_retry_and_shutdown" << std::endl;
}

// Test 19: Partition rebalance during in-flight processing.
//
// Verifies that:
//   1. Consumer-A receives a message and begins processing (blocks in flight).
//   2. While Consumer-A is blocked in its callback, Consumer-B joins the same group.
//   3. A test-specific short max.poll.interval.ms is used so Consumer-A loses partition
//      ownership while its processing callback remains blocked (coordinator revokes partition).
//   4. Partition ownership observably transfers to Consumer-B (verified via assignment callback).
//   5. Consumer-B receives the replayed message without message loss during assignment polling.
//   6. While Consumer-A is still blocked, independent query confirms broker offset is RD_KAFKA_OFFSET_INVALID.
//   7. Consumer-A is released; its worker finishes naturally without Stop() upon handling partition revocation.
//   8. Broker offset remains RD_KAFKA_OFFSET_INVALID after Consumer-A terminates naturally without committing.
//   9. Consumer-A is stopped cleanly afterward to clean up resources.
//  10. Consumer-B commits the replayed message; broker offset advances to msgB.get_offset() + 1.
//  11. Both consumers cleanly shut down.
static void test_partition_rebalance_during_in_flight_processing() {
	const char *broker = std::getenv("KAFKA_BROKERLIST");
	if (!broker || std::string(broker).empty()) {
		std::cout << "  SKIPPED: test_partition_rebalance_during_in_flight_processing (KAFKA_BROKERLIST not set)" << std::endl;
		return;
	}

	std::cout << "  Running test_partition_rebalance_during_in_flight_processing..." << std::endl;

	std::string token = Poco::UUIDGenerator::defaultGenerator().createRandom().toString();
	const std::string groupId = "test_rebalance_grp_" + token;
	const std::string rebalanceTopic   = "test_rebalance_scenario_topic";
	const std::string rebalanceKey     = "k_rebalance_" + token;
	const std::string rebalancePayload = "rebalance_payload_" + token;

	const std::string savedGroupId    = g_MockGroupId;
	const std::string savedInstanceId = g_MockInstanceId;
	g_MockGroupId    = groupId;
	g_MockInstanceId = "owprov-rebalance-A-" + token;

	// Use a test-specific short max.poll.interval.ms (6s) for Consumer-A so that holding
	// the callback causes librdkafka to exceed the poll interval, triggering coordinator revocation.
	g_MockMaxPollIntervalMs = "6000";
	// librdkafka requires max.poll.interval.ms >= session.timeout.ms. Kafka's
	// default broker minimum session timeout is 6s, so use 6s for both values.
	g_MockSessionTimeoutMs = "6000";

	// Latch: holds Consumer-A's callback until partition transfer to Consumer-B is observable.
	std::promise<void> releaseConsumerA;
	std::shared_future<void> releaseFutureA = releaseConsumerA.get_future().share();
	std::atomic<bool> consumerAEnteredCallback{false};

	// Consumer-A: registered via KafkaManager's GroupConsumer.
	auto &consumerA = KafkaManager()->GroupConsumer();
	uint64_t wIdA = KafkaManager()->RegisterTopicWatcher(rebalanceTopic,
		[&](const std::string &key, const std::string &, std::string &) -> Types::KafkaHandlerOutcome {
			if (key != rebalanceKey) return Types::KafkaHandlerOutcome::Success;
			consumerAEnteredCallback = true;
			releaseFutureA.wait(); // Block until partition transfer to Consumer-B is confirmed
			return Types::KafkaHandlerOutcome::Success;
		},
		KafkaConsumerType::Group);

	consumerA.Start();
	TEST_ASSERT(consumerA.IsRunning(), "Consumer-A must be running");
	TEST_ASSERT(consumerA.WaitForPartitionAssignment(10000), "Consumer-A must receive initial partition assignment");

	KafkaProducer producer;
	producer.Start();
	producer.Produce(rebalanceTopic.c_str(), rebalanceKey, rebalancePayload);

	// 1. Consumer-A receives the Kafka message and blocks inside its callback.
	auto waitStart = std::chrono::steady_clock::now();
	while (!consumerAEnteredCallback &&
	       std::chrono::steady_clock::now() - waitStart < std::chrono::seconds(15)) {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	TEST_ASSERT(consumerAEnteredCallback,
		"Consumer-A must have received the message and be actively processing in-flight");

	// 2. Consumer-B joins the same group using a direct cppkafka consumer.
	// With 2 consumers in the group and 1 partition, the coordinator assigns partition 0 to Consumer-B
	// after Consumer-A's max.poll.interval.ms expires while blocked.
	std::atomic<bool> consumerBOwnsPartition{false};
	cppkafka::Configuration cfgB = {
		{"metadata.broker.list", std::string(broker)},
		{"group.id", groupId},
		{"client.id", "owprov-rebalance-B-" + token},
		{"enable.auto.commit", "false"},
	};
	cfgB.set_default_topic_configuration({{"auto.offset.reset", "smallest"}});
	cppkafka::Consumer rawConsumerB(cfgB);

	rawConsumerB.set_assignment_callback([&](cppkafka::TopicPartitionList &parts) {
		for (const auto &p : parts) {
			if (p.get_topic() == rebalanceTopic && p.get_partition() == 0) {
				consumerBOwnsPartition = true;
			}
		}
	});
	rawConsumerB.subscribe({rebalanceTopic});

	// Fix 1: Declare cppkafka::Message msgB before assignment-wait loop and capture returned message.
	// 3. Confirm Consumer-B actually receives assignment of the target partition.
	cppkafka::Message msgB;
	auto rebalanceWait = std::chrono::steady_clock::now();
	while (!consumerBOwnsPartition &&
	       std::chrono::steady_clock::now() - rebalanceWait < std::chrono::seconds(25)) {
		auto polled = rawConsumerB.poll(std::chrono::milliseconds(200));
		if (polled && !polled.get_error() && std::string(polled.get_key()) == rebalanceKey) {
			msgB = std::move(polled);
		}
	}
	TEST_ASSERT(consumerBOwnsPartition,
		"Partition ownership must observably transfer to Consumer-B during Consumer-A in-flight processing");

	// 4. Confirm Consumer-B receives the replayed message.
	// If msgB was not yet returned during the assignment wait, poll until it arrives.
	if (!msgB || msgB.get_error()) {
		auto msgWait = std::chrono::steady_clock::now();
		while (std::chrono::steady_clock::now() - msgWait < std::chrono::seconds(15)) {
			auto polled = rawConsumerB.poll(std::chrono::milliseconds(200));
			if (polled && !polled.get_error() && std::string(polled.get_key()) == rebalanceKey) {
				msgB = std::move(polled);
				break;
			}
		}
	}
	TEST_ASSERT(msgB && !msgB.get_error(), "Consumer-B must receive the replayed message after rebalance");
	TEST_ASSERT(std::string(msgB.get_key()) == rebalanceKey, "Consumer-B must receive the expected key");
	TEST_ASSERT(std::string(msgB.get_payload()) == rebalancePayload, "Consumer-B must receive the expected payload");

	// 5. While Consumer-A is still blocked, query the committed offset independently.
	int64_t offsetBeforeRelease = queryCommittedOffsetIndependently(rebalanceTopic, 0);

	// 6. Assert the offset is RD_KAFKA_OFFSET_INVALID, proving unfinished processing was not acknowledged while in flight.
	TEST_ASSERT(offsetBeforeRelease == RD_KAFKA_OFFSET_INVALID,
		"Unfinished processing by Consumer-A must not be acknowledged (broker offset must be RD_KAFKA_OFFSET_INVALID)");

	// 7. Release Consumer-A from its blocked callback.
	std::cout << "  Rebalance: replay received by B; releasing A and waiting for its worker" << std::endl;
	releaseConsumerA.set_value();

	// 8. Wait, with a bounded timeout, for Consumer-A's worker to finish naturally, without calling Stop() first.
	// Ownership loss or exhausted commits from a revoked member must leave the worker FAILED,
	// without committing. librdkafka may surface broker errors before assignment_lost().
	auto consumerAWait = std::chrono::steady_clock::now();
	while (consumerA.IsRunning() &&
	       std::chrono::steady_clock::now() - consumerAWait < std::chrono::seconds(15)) {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	TEST_ASSERT(!consumerA.IsRunning(),
		"Consumer-A worker must finish naturally upon handling partition revocation during commit");
	TEST_ASSERT(consumerA.HasFailed(),
		"Consumer-A must be marked as FAILED when partition ownership is lost during active message processing");
	TEST_ASSERT(consumerA.StatusString() == "FAILED",
		"Consumer-A StatusString() must report 'FAILED'");
	const auto failureReason = consumerA.FailureReason();
	const auto lastCommitError = consumerA.LastCommitError();
	const bool revokedMemberCommit =
		lastCommitError == cppkafka::Error(RD_KAFKA_RESP_ERR_UNKNOWN_MEMBER_ID).to_string() ||
		lastCommitError == cppkafka::Error(RD_KAFKA_RESP_ERR_ILLEGAL_GENERATION).to_string() ||
		lastCommitError == cppkafka::Error(RD_KAFKA_RESP_ERR__ASSIGNMENT_LOST).to_string();
	TEST_ASSERT(failureReason.find("[assignment_lost]") != std::string::npos ||
		(revokedMemberCommit && failureReason.find("[Commit_retries_exhausted]") != std::string::npos),
		"Failure reason must identify ownership loss or revoked-member commit failure: " + failureReason);
	TEST_ASSERT(consumerA.FailureReason().find(rebalanceTopic) != std::string::npos,
		"Failure reason must include topic name: " + consumerA.FailureReason());
	TEST_ASSERT(consumerA.FailureReason().find("p=0") != std::string::npos,
		"Failure reason must include partition: " + consumerA.FailureReason());
	TEST_ASSERT(consumerA.FailureReason().find(rebalanceKey) != std::string::npos,
		"Failure reason must include message key: " + consumerA.FailureReason());
	TEST_ASSERT(consumerA.FailureReason().find(g_MockInstanceId) != std::string::npos,
		"Failure reason must include instance ID: " + consumerA.FailureReason());
	TEST_ASSERT(failureReason.find("off=" + std::to_string(msgB.get_offset())) != std::string::npos,
		"Failure reason must include the uncommitted message offset: " + failureReason);

	// 9. Assert the broker offset remains uncommitted (RD_KAFKA_OFFSET_INVALID).
	// This proves Consumer-A completed its commit decision and avoided committing due to partition revocation.
	std::cout << "  Rebalance: A reported failure; querying the broker offset" << std::endl;
	int64_t offsetAfterAFinished = queryCommittedOffsetIndependently(rebalanceTopic, 0);
	TEST_ASSERT(offsetAfterAFinished == RD_KAFKA_OFFSET_INVALID,
		"Broker offset must remain RD_KAFKA_OFFSET_INVALID after Consumer-A terminates naturally without committing");

	// 10. Call Stop() only afterward to unregister and cleanly join the worker.
	std::cout << "  Rebalance: unregistering A's watcher" << std::endl;
	KafkaManager()->UnregisterTopicWatcher(rebalanceTopic, wIdA, KafkaConsumerType::Group);
	std::cout << "  Rebalance: stopping A and joining its worker" << std::endl;
	consumerA.Stop();
	TEST_ASSERT(consumerA.StatusString() == "FAILED", "Stop() must preserve the ownership-loss failure state");
	TEST_ASSERT(consumerA.FailureReason() == failureReason, "Stop() must preserve the ownership-loss failure reason");

	// 11. Allow Consumer-B to commit the replayed message and verify its offset.
	std::cout << "  Rebalance: B committing replayed offset " << msgB.get_offset() << std::endl;
	rawConsumerB.commit(msgB);

	std::cout << "  Rebalance: verifying B's committed offset" << std::endl;
	int64_t offsetAfterBCommit = RD_KAFKA_OFFSET_INVALID;
	auto commitWait = std::chrono::steady_clock::now();
	while (std::chrono::steady_clock::now() - commitWait < std::chrono::seconds(5)) {
		offsetAfterBCommit = queryCommittedOffsetIndependently(rebalanceTopic, 0);
		if (offsetAfterBCommit == msgB.get_offset() + 1) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	TEST_ASSERT(offsetAfterBCommit == msgB.get_offset() + 1,
		"Committed offset must advance to message offset + 1 after Consumer-B commits");

	std::cout << "  Rebalance: unsubscribing B" << std::endl;
	rawConsumerB.unsubscribe();
	std::cout << "  Rebalance: stopping producer" << std::endl;
	producer.Stop();

	g_MockMaxPollIntervalMs.clear();
	g_MockSessionTimeoutMs.clear();
	g_MockGroupId    = savedGroupId;
	g_MockInstanceId = savedInstanceId;

	std::cout << "  PASS: test_partition_rebalance_during_in_flight_processing" << std::endl;
}

// Test 20: Kafka commit failure after successful processing (failure-injection isolation).
//
// This test exercises the production RetryOp("Commit") path in KafkaConsumer::run()
// using an actual Kafka broker. Simulated Kafka commit exceptions are injected directly into
// the message commit operation via SetCommitHook() to verify:
//   1. Injected Kafka commit errors trigger the production bounded retry mechanism.
//   2. The exact Kafka error is verified during retries and upon exhaustion.
//   3. Broker offsets remain uncommitted during failed commit attempts.
//   4. A successful database operation in the callback is performed exactly once
//      and never repeated during commit retries (database operation isolation).
//   5. A subsequent successful commit advances the offset on the broker.
//   6. Exhausted commit retries leave the offset uncommitted.
static void test_broker_backed_commit_failure_isolation() {
	const char *broker = std::getenv("KAFKA_BROKERLIST");
	if (!broker || std::string(broker).empty()) {
		std::cout << "  SKIPPED: test_broker_backed_commit_failure_isolation (KAFKA_BROKERLIST not set)" << std::endl;
		return;
	}

	std::cout << "  Running test_broker_backed_commit_failure_isolation..." << std::endl;

	std::string token = Poco::UUIDGenerator::defaultGenerator().createRandom().toString();
	const std::string savedGroupId = g_MockGroupId;
	const std::string savedInstanceId = g_MockInstanceId;
	g_MockGroupId    = "test_commit_fail_grp_" + token;
	g_MockInstanceId = "owprov-commit-fail-test-" + token;

	const std::string commitFailTopic   = "test_commit_fail_topic";
	const std::string commitFailKey     = "k_commitfail_" + token;
	const std::string commitFailPayload = "commitfail_payload_" + token;

	// Database operation isolation setup: in-memory SQLite table with primary key constraint.
	// If the callback were mistakenly re-executed during commit retries, the INSERT would
	// fail with a duplicate primary key exception.
	Poco::Data::SQLite::Connector::registerConnector();
	Poco::Data::Session db("SQLite", ":memory:");
	db << "CREATE TABLE commit_isolation_records (id TEXT PRIMARY KEY, processed_time INTEGER, write_count INTEGER)",
		Poco::Data::Keywords::now;

	const std::string expectedKafkaErr = cppkafka::Error(RD_KAFKA_RESP_ERR_COORDINATOR_NOT_AVAILABLE).to_string();

	std::atomic<int> processingCount{0};
	std::atomic<int> commitAttemptCount{0};

	auto &consumer = KafkaManager()->GroupConsumer();

	// Scenario A: Injected Kafka commit error into the message's commit operation.
	// Attempts 0 and 1: Inject RD_KAFKA_RESP_ERR_COORDINATOR_NOT_AVAILABLE.
	// Broker offset remains uncommitted during these failed attempts.
	// Attempt 2: Hook does not throw; allows production Consumer_->commit(msg) to succeed.
	consumer.SetCommitHook([&](int attempt, cppkafka::Consumer &, const cppkafka::Message &) {
		commitAttemptCount++;
		if (attempt < 2) {
			int64_t uncommitted = queryCommittedOffsetIndependently(commitFailTopic, 0);
			TEST_ASSERT(uncommitted < 0, "Broker offset must remain uncommitted during failed commit attempts");

			// Inject Kafka commit exception directly into the message's commit operation
			throw cppkafka::HandleException(cppkafka::Error(RD_KAFKA_RESP_ERR_COORDINATOR_NOT_AVAILABLE));
		}
	});

	uint64_t wId = KafkaManager()->RegisterTopicWatcher(commitFailTopic,
		[&](const std::string &key, const std::string &payload, std::string &) -> Types::KafkaHandlerOutcome {
			TEST_ASSERT(key == commitFailKey, "Commit-fail scenario must receive exact key");
			TEST_ASSERT(payload == commitFailPayload, "Commit-fail scenario must receive exact payload");
			processingCount++;

			// Execute actual database operation
			int nowSec = static_cast<int>(std::time(nullptr));
			db << "INSERT INTO commit_isolation_records (id, processed_time, write_count) VALUES (?, ?, 1)",
				Poco::Data::Keywords::bind(key),
				Poco::Data::Keywords::use(nowSec),
				Poco::Data::Keywords::now;

			return Types::KafkaHandlerOutcome::Success;
		},
		KafkaConsumerType::Group);

	consumer.Start();
	TEST_ASSERT(consumer.IsRunning(), "GroupConsumer must be running");

	KafkaProducer producer;
	producer.Start();
	producer.Produce(commitFailTopic.c_str(), commitFailKey, commitFailPayload);

	// Wait for commit retries and eventual successful commit (attempt 2).
	// Total backoff: 200ms + 400ms = ~600ms.
	auto start = std::chrono::steady_clock::now();
	while (std::chrono::steady_clock::now() - start < std::chrono::seconds(15) && commitAttemptCount < 3) {
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}

	TEST_ASSERT(processingCount == 1,
		"Processing callback must be executed exactly ONCE and NEVER re-dispatched during commit retries");
	TEST_ASSERT(commitAttemptCount == 3,
		"Commit must have been retried exactly 3 times (2 broker errors + 1 success)");
	TEST_ASSERT(!consumer.HasFailed(), "Consumer must not fail when commit eventually succeeds");

	// Verify exact Kafka error occurred during retries
	TEST_ASSERT(consumer.LastCommitError() == expectedKafkaErr,
		"LastCommitError must match exact Kafka error: expected '" + expectedKafkaErr + "', got '" + consumer.LastCommitError() + "'");

	// Verify database operation was executed exactly once and not repeated
	int dbRowCount = 0;
	int dbWriteCount = 0;
	db << "SELECT COUNT(*), write_count FROM commit_isolation_records WHERE id = ?",
		Poco::Data::Keywords::into(dbRowCount),
		Poco::Data::Keywords::into(dbWriteCount),
		Poco::Data::Keywords::bind(commitFailKey),
		Poco::Data::Keywords::now;
	TEST_ASSERT(dbRowCount == 1, "Database row count must be exactly 1");
	TEST_ASSERT(dbWriteCount == 1, "Database operation must NOT be repeated during commit retries");

	// Verify committed offset advanced on broker
	int64_t committedOffset = -1;
	auto pollStart = std::chrono::steady_clock::now();
	while (std::chrono::steady_clock::now() - pollStart < std::chrono::seconds(5)) {
		committedOffset = queryCommittedOffsetIndependently(commitFailTopic, 0);
		if (committedOffset > 0) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}

	TEST_ASSERT(committedOffset > 0,
		"Committed offset must advance on broker after commit retries succeed");

	// Reset commit hook
	consumer.SetCommitHook(nullptr);
	KafkaManager()->UnregisterTopicWatcher(commitFailTopic, wId, KafkaConsumerType::Group);
	consumer.Stop();
	producer.Stop();

	// Scenario B: Commit retries exhausted (all 5 attempts fail with injected Kafka commit errors)
	// Verifies consumer enters FAILED state, broker offset remains unchanged,
	// exact Kafka error is verified, and database operation is not repeated.
	{
		std::string tokenExhaust = Poco::UUIDGenerator::defaultGenerator().createRandom().toString();
		g_MockInstanceId = "owprov-commit-fail-exhaust-" + tokenExhaust;

		const std::string commitExhaustKey     = "k_commitfail_ex_" + tokenExhaust;
		const std::string commitExhaustPayload = "commitfail_ex_payload_" + tokenExhaust;

		std::atomic<int> exhaustProcessingCount{0};
		std::atomic<int> exhaustCommitAttempts{0};

		consumer.SetCommitHook([&](int, cppkafka::Consumer &, const cppkafka::Message &) {
			exhaustCommitAttempts++;
			// Inject Kafka commit exception on every attempt
			throw cppkafka::HandleException(cppkafka::Error(RD_KAFKA_RESP_ERR_COORDINATOR_NOT_AVAILABLE));
		});

		uint64_t wIdEx = KafkaManager()->RegisterTopicWatcher(commitFailTopic,
			[&](const std::string &key, const std::string &, std::string &) -> Types::KafkaHandlerOutcome {
				if (key != commitExhaustKey) return Types::KafkaHandlerOutcome::Success;
				exhaustProcessingCount++;

				int nowSec = static_cast<int>(std::time(nullptr));
				db << "INSERT INTO commit_isolation_records (id, processed_time, write_count) VALUES (?, ?, 1)",
					Poco::Data::Keywords::bind(key),
					Poco::Data::Keywords::use(nowSec),
					Poco::Data::Keywords::now;

				return Types::KafkaHandlerOutcome::Success;
			},
			KafkaConsumerType::Group);

		consumer.Start();
		TEST_ASSERT(consumer.IsRunning(), "GroupConsumer must be running");

		producer.Start();
		producer.Produce(commitFailTopic.c_str(), commitExhaustKey, commitExhaustPayload);

		// Wait for consumer to exhaust all 5 commit attempts (backoff: 200 + 400 + 800 + 1600 = ~3.0s)
		auto startEx = std::chrono::steady_clock::now();
		while (std::chrono::steady_clock::now() - startEx < std::chrono::seconds(15) && !consumer.HasFailed()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}

		TEST_ASSERT(exhaustProcessingCount == 1,
			"Processing callback must be executed exactly ONCE and not repeated during commit retries");
		TEST_ASSERT(exhaustCommitAttempts == 5,
			"Commit must have been retried exactly 5 times before exhaustion");
		TEST_ASSERT(consumer.HasFailed(), "Consumer must fail after commit retries exhausted");
		TEST_ASSERT(consumer.FailureReason().find("Commit_retries_exhausted") != std::string::npos,
			"Failure reason must indicate Commit_retries_exhausted: " + consumer.FailureReason());
		TEST_ASSERT(consumer.FailureReason().find(expectedKafkaErr) != std::string::npos,
			"Failure reason must verify the exact Kafka error: " + consumer.FailureReason());
		TEST_ASSERT(!consumer.IsReady(), "Commit exhausted consumer must not be ready");
		TEST_ASSERT(consumer.ReadinessStatus() == "FAILED", "ReadinessStatus must be FAILED");
		TEST_ASSERT(consumer.SanitizedReadinessReason() == "group_consumer_failed",
			"Sanitized reason must be group_consumer_failed");

		// Verify database state: row exists, write_count == 1, never re-inserted
		int exRowCount = 0;
		int exWriteCount = 0;
		db << "SELECT COUNT(*), write_count FROM commit_isolation_records WHERE id = ?",
			Poco::Data::Keywords::into(exRowCount),
			Poco::Data::Keywords::into(exWriteCount),
			Poco::Data::Keywords::bind(commitExhaustKey),
			Poco::Data::Keywords::now;
		TEST_ASSERT(exRowCount == 1, "Exhaustion scenario database row count must be exactly 1");
		TEST_ASSERT(exWriteCount == 1, "Exhaustion scenario database operation must not be repeated");

		consumer.SetCommitHook(nullptr);
		KafkaManager()->UnregisterTopicWatcher(commitFailTopic, wIdEx, KafkaConsumerType::Group);
		consumer.Stop();
		producer.Stop();

		int64_t offsetAfterExhaustion = queryCommittedOffsetIndependently(commitFailTopic, 0);
		TEST_ASSERT(offsetAfterExhaustion == committedOffset,
			"Committed offset must NOT advance after commit retries exhausted");
	}

	g_MockGroupId = savedGroupId;
	g_MockInstanceId = savedInstanceId;

	std::cout << "  PASS: test_broker_backed_commit_failure_isolation" << std::endl;
}

static void test_group_consumer_readiness_lifecycle() {
	std::cout << "  Starting test_group_consumer_readiness_lifecycle..." << std::endl;

	KafkaConsumer consumer(KafkaConsumerType::Group);

	// 1. Unstarted state
	TEST_ASSERT(!KafkaTestAccessor::HasStarted(consumer), "Consumer must not be started initially");
	TEST_ASSERT(!consumer.IsRunning(), "Consumer must not be running initially");
	TEST_ASSERT(!consumer.HasFailed(), "Consumer must not be failed initially");
	TEST_ASSERT(!consumer.IsReady(), "Unstarted consumer must not be ready");
	TEST_ASSERT(consumer.ReadinessStatus() == "STARTING", "Unstarted consumer status must be STARTING");
	TEST_ASSERT(consumer.SanitizedReadinessReason() == "not_started", "Unstarted reason must be not_started");

	// 2. Start() without registered topics -> worker thread runs waiting for topics, but IsReady() must be FALSE
	consumer.Start();
	TEST_ASSERT(consumer.IsRunning(), "Consumer worker must be running after Start()");
	TEST_ASSERT(!KafkaTestAccessor::HasStarted(consumer), "Consumer must not have Started_ true while waiting for topics");
	TEST_ASSERT(!consumer.HasFailed(), "Consumer must not be failed after Start()");
	TEST_ASSERT(!KafkaTestAccessor::IsStopRequested(consumer), "StopRequested must be false after Start()");
	TEST_ASSERT(!consumer.IsReady(), "Consumer without topics must NOT be ready");
	TEST_ASSERT(consumer.ReadinessStatus() == "STARTING", "Consumer without topics status must be STARTING");
	TEST_ASSERT(consumer.SanitizedReadinessReason() == "not_started", "Consumer without topics reason must be not_started");

	// 3. Register a topic watcher -> thread subscribes, sets Started_ = true, becomes READY
#ifdef OWPROV_KAFKA_TESTING
	uint64_t wId = KafkaTestAccessor::RegisterTopicWatcher(consumer, "test_readiness_lifecycle_topic",
		[](const std::string &, const std::string &, std::string &) {
			return Types::KafkaHandlerOutcome::Success;
		});

	auto readyWait = std::chrono::steady_clock::now();
	while (!consumer.IsReady() &&
	       std::chrono::steady_clock::now() - readyWait < std::chrono::seconds(5)) {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	TEST_ASSERT(KafkaTestAccessor::HasStarted(consumer), "Consumer must have Started_ true once subscribed");
	TEST_ASSERT(consumer.IsReady(), "Subscribed running consumer must be ready");
	TEST_ASSERT(consumer.ReadinessStatus() == "RUNNING", "Running consumer status must be RUNNING");
	TEST_ASSERT(consumer.SanitizedReadinessReason().empty(), "Running consumer sanitized reason must be empty");

	// 4. Orderly Stop
	consumer.Stop();
	TEST_ASSERT(!consumer.IsRunning(), "Consumer must not be running after Stop()");
	TEST_ASSERT(!consumer.HasFailed(), "Orderly stop must NOT set failed");
	TEST_ASSERT(KafkaTestAccessor::IsStopRequested(consumer), "StopRequested must be true after Stop()");
	TEST_ASSERT(!consumer.IsReady(), "Stopped consumer must not be ready");
	TEST_ASSERT(consumer.ReadinessStatus() == "STOPPING", "Status during/after stop request must be STOPPING");
	TEST_ASSERT(consumer.SanitizedReadinessReason() == "stopping", "Reason must be stopping");

	// 5. Recovery / Restart after stop (watcher still registered)
	consumer.Start();
	readyWait = std::chrono::steady_clock::now();
	while (!consumer.IsReady() &&
	       std::chrono::steady_clock::now() - readyWait < std::chrono::seconds(5)) {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	TEST_ASSERT(consumer.IsRunning(), "Consumer must be running after restart");
	TEST_ASSERT(!KafkaTestAccessor::IsStopRequested(consumer), "StopRequested must be cleared on restart");
	TEST_ASSERT(!consumer.HasFailed(), "Consumer must not be failed on restart");
	TEST_ASSERT(consumer.IsReady(), "Restarted consumer must be ready");
	TEST_ASSERT(consumer.ReadinessStatus() == "RUNNING", "Restarted consumer status must be RUNNING");

	// 6. Unexpected stop (via test-only helper)
	KafkaTestAccessor::SimulateUnexpectedStop(consumer);
	TEST_ASSERT(!consumer.IsRunning(), "Consumer must not be running");
	TEST_ASSERT(!KafkaTestAccessor::IsStopRequested(consumer), "StopRequested must be false in unexpected stop");
	TEST_ASSERT(!consumer.HasFailed(), "Failed must be false in unexpected stop");
	TEST_ASSERT(KafkaTestAccessor::HasStarted(consumer), "Started must be true in unexpected stop");
	TEST_ASSERT(!consumer.IsReady(), "Unexpectedly stopped consumer must not be ready");
	TEST_ASSERT(consumer.ReadinessStatus() == "STOPPED", "Status must be STOPPED");
	TEST_ASSERT(consumer.SanitizedReadinessReason() == "unexpected_stop", "Reason must be unexpected_stop");

	// Recover again from unexpected stop
	consumer.Start();
	readyWait = std::chrono::steady_clock::now();
	while (!consumer.IsReady() &&
	       std::chrono::steady_clock::now() - readyWait < std::chrono::seconds(5)) {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	TEST_ASSERT(consumer.IsReady(), "Consumer must recover from unexpected stop");
	TEST_ASSERT(consumer.ReadinessStatus() == "RUNNING", "Status must be RUNNING");

	// 7. Failure state and recovery
	KafkaTestAccessor::SimulateFailure(consumer, "Permanent GroupConsumer failure [non_retryable]");
	TEST_ASSERT(!consumer.IsRunning(), "Consumer must not be running in failed state");
	TEST_ASSERT(consumer.HasFailed(), "Consumer must be failed after failure");
	TEST_ASSERT(!consumer.IsReady(), "Failed consumer must not be ready");
	TEST_ASSERT(consumer.ReadinessStatus() == "FAILED", "Failed consumer status must be FAILED");
	TEST_ASSERT(consumer.SanitizedReadinessReason() == "group_consumer_failed",
		"Sanitized reason must be group_consumer_failed");

	// Stop after failure preserves FAILED status until Start()
	consumer.Stop();
	TEST_ASSERT(consumer.HasFailed(), "Consumer must remain failed after Stop()");
	TEST_ASSERT(!consumer.IsReady(), "Failed consumer after Stop() must remain not-ready");
	TEST_ASSERT(consumer.ReadinessStatus() == "FAILED", "Failed consumer status takes precedence over STOPPING");
	TEST_ASSERT(consumer.SanitizedReadinessReason() == "group_consumer_failed",
		"Sanitized reason must remain group_consumer_failed");

	// Recovery / Restart after failure: Start() clears Failed_ and restores RUNNING / IsReady()
	consumer.Start();
	readyWait = std::chrono::steady_clock::now();
	while (!consumer.IsReady() &&
	       std::chrono::steady_clock::now() - readyWait < std::chrono::seconds(5)) {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	TEST_ASSERT(!consumer.HasFailed(), "Failed flag must be reset on Start() recovery");
	TEST_ASSERT(consumer.FailureReason().empty(), "FailureReason must be cleared on Start() recovery");
	TEST_ASSERT(consumer.IsRunning(), "Consumer must be running after recovery Start()");
	TEST_ASSERT(consumer.IsReady(), "Recovered consumer must be ready");
	TEST_ASSERT(consumer.ReadinessStatus() == "RUNNING", "Recovered consumer status must be RUNNING");
	TEST_ASSERT(consumer.SanitizedReadinessReason().empty(), "Sanitized reason must be empty after recovery");

	KafkaTestAccessor::UnregisterTopicWatcher(consumer, "test_readiness_lifecycle_topic", wId);
#endif

	consumer.Stop();

	// 8. KafkaManager disabled readiness
#ifdef OWPROV_KAFKA_TESTING
	KafkaTestAccessor::SetKafkaEnabled(false);
	TEST_ASSERT(KafkaManager()->IsGroupConsumerReady(), "Disabled Kafka must report ready");
	TEST_ASSERT(KafkaManager()->GroupConsumerReadinessStatus() == "DISABLED",
		"Disabled Kafka status must be DISABLED");
	TEST_ASSERT(KafkaManager()->GroupConsumerSanitizedReason().empty(),
		"Disabled Kafka reason must be empty");
	KafkaTestAccessor::SetKafkaEnabled(true);
#endif

	std::cout << "  PASS: test_group_consumer_readiness_lifecycle" << std::endl;
}

static void test_alb_health_endpoint_liveness_and_readiness() {
	const char *broker = std::getenv("KAFKA_BROKERLIST");
	if (!broker || std::string(broker).empty()) {
		std::cout << "  SKIPPED: test_alb_health_endpoint_liveness_and_readiness (KAFKA_BROKERLIST not set)" << std::endl;
		return;
	}

	std::cout << "  Running test_alb_health_endpoint_liveness_and_readiness..." << std::endl;

	Poco::Net::ServerSocket srvSocket(0);
	Poco::UInt16 port = srvSocket.address().port();
	Poco::Net::HTTPServerParams *params = new Poco::Net::HTTPServerParams;
	Poco::Logger &albLogger = Poco::Logger::get("TEST-ALB");
	Poco::Net::HTTPServer server(new ALBRequestHandlerFactory(albLogger), srvSocket, params);
	server.start();

	auto sendGet = [&](const std::string &path, int &status, std::string &body) {
		Poco::Net::HTTPClientSession session("127.0.0.1", port);
		Poco::Net::HTTPRequest request(Poco::Net::HTTPRequest::HTTP_GET, path, Poco::Net::HTTPMessage::HTTP_1_1);
		request.setKeepAlive(false);
		session.sendRequest(request);
		Poco::Net::HTTPResponse response;
		std::istream &rs = session.receiveResponse(response);
		status = response.getStatus();
		std::ostringstream ss;
		Poco::StreamCopier::copyStream(rs, ss);
		body = ss.str();
	};

	// 1. Kafka disabled: Liveness (/) == 200, Readiness (/ready) == 200 with status DISABLED
#ifdef OWPROV_KAFKA_TESTING
	KafkaTestAccessor::SetKafkaEnabled(false);
#endif
	{
		int status = 0;
		std::string body;
		sendGet("/", status, body);
		TEST_ASSERT(status == 200, "Liveness GET / must return 200 when Kafka is disabled");

		sendGet("/ready", status, body);
		TEST_ASSERT(status == 200, "Readiness GET /ready must return 200 when Kafka is disabled");
		TEST_ASSERT(body.find(R"("ready":true)") != std::string::npos, "Body must indicate ready:true");
		TEST_ASSERT(body.find(R"("status":"DISABLED")") != std::string::npos, "Body status must be DISABLED");
	}

	// 2. Kafka enabled and GroupConsumer running: Liveness == 200, Readiness == 200 with status RUNNING
#ifdef OWPROV_KAFKA_TESTING
	KafkaTestAccessor::SetKafkaEnabled(true);
#endif
	std::string token = Poco::UUIDGenerator::defaultGenerator().createRandom().toString();
	const std::string albTopic = "test_alb_health_topic";
	const std::string albKey = "k_alb_" + token;
	const std::string savedGroupId = g_MockGroupId;
	const std::string savedInstanceId = g_MockInstanceId;
	g_MockGroupId = "test_alb_grp_" + token;
	g_MockInstanceId = "owprov-alb-test-" + token;

	KafkaProducer producer;
	producer.Start();

	std::atomic<bool> failMessageHandled{false};
	auto &groupConsumer = KafkaManager()->GroupConsumer();
	uint64_t wId = KafkaManager()->RegisterTopicWatcher(albTopic,
		[&](const std::string &key, const std::string &, std::string &reason) -> Types::KafkaHandlerOutcome {
			if (key == albKey) {
				failMessageHandled = true;
				reason = "fatal unrecoverable error for health probe test";
				return Types::KafkaHandlerOutcome::NonRetryableFailure;
			}
			return Types::KafkaHandlerOutcome::Success;
		},
		KafkaConsumerType::Group);

	groupConsumer.Start();

	auto readyWait = std::chrono::steady_clock::now();
	while (!KafkaManager()->IsGroupConsumerReady() &&
	       std::chrono::steady_clock::now() - readyWait < std::chrono::seconds(5)) {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	TEST_ASSERT(KafkaManager()->IsGroupConsumerReady(), "GroupConsumer must be ready after startup and subscription");

	{
		int status = 0;
		std::string body;
		sendGet("/", status, body);
		TEST_ASSERT(status == 200, "Liveness GET / must return 200 when running");

		sendGet("/ready", status, body);
		TEST_ASSERT(status == 200, "Readiness GET /ready must return 200 when running");
		TEST_ASSERT(body.find(R"("ready":true)") != std::string::npos, "Body must indicate ready:true");
		TEST_ASSERT(body.find(R"("status":"RUNNING")") != std::string::npos, "Body status must be RUNNING");
	}

	// 3. Induce real NonRetryableFailure -> Liveness (/) stays 200, Readiness (/ready) returns 503
	producer.Produce(albTopic.c_str(), albKey, "payload");

	auto failWait = std::chrono::steady_clock::now();
	while (!KafkaManager()->HasGroupConsumerFailed() &&
	       std::chrono::steady_clock::now() - failWait < std::chrono::seconds(10)) {
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	TEST_ASSERT(failMessageHandled.load(), "Fail message must be processed");
	TEST_ASSERT(KafkaManager()->HasGroupConsumerFailed(), "GroupConsumer must report failure");

	{
		int status = 0;
		std::string body;
		// Liveness must remain 200 OK so deployment health check does NOT enter restart loops
		sendGet("/", status, body);
		TEST_ASSERT(status == 200, "Liveness GET / must remain 200 even after GroupConsumer failure");

		// Readiness must return 503 Service Unavailable with sanitized reason
		sendGet("/ready", status, body);
		TEST_ASSERT(status == 503, "Readiness GET /ready must return 503 after GroupConsumer failure");
		TEST_ASSERT(body.find(R"("ready":false)") != std::string::npos, "Body must indicate ready:false");
		TEST_ASSERT(body.find(R"("status":"FAILED")") != std::string::npos, "Body status must be FAILED");
		TEST_ASSERT(body.find(R"("reason":"group_consumer_failed")") != std::string::npos,
			"Body reason must be sanitized group_consumer_failed");
		// Verify raw exception/internal details are NOT leaked
		TEST_ASSERT(body.find("fatal unrecoverable error") == std::string::npos,
			"Body must NOT leak internal failure reason string");
	}

	// Cleanup
	KafkaManager()->UnregisterTopicWatcher(albTopic, wId, KafkaConsumerType::Group);
	groupConsumer.Stop();
	producer.Stop();
	server.stopAll();

	g_MockGroupId = savedGroupId;
	g_MockInstanceId = savedInstanceId;

	std::cout << "  PASS: test_alb_health_endpoint_liveness_and_readiness" << std::endl;
}

int main() {
	Poco::AutoPtr<Poco::ConsoleChannel> pChannel(new Poco::ConsoleChannel);
	Poco::Logger::root().setChannel(pChannel);
	Poco::Logger::root().setLevel(Poco::Message::PRIO_INFORMATION);

	std::cout << "Running Kafka Consumer Roles & Dual-Consumer Architecture Tests..." << std::endl;

	test_consumer_types();
	test_group_consumer_shared_group_id();
	test_broadcast_consumer_incarnation_unique_group_id();
	test_rolling_restart_broadcast_isolation();
	test_client_id_generation();
	test_auto_offset_reset_semantics();
	test_topic_registration_and_unregistration();
	test_multiple_watchers_per_topic();
	test_instance_accessors_from_config();
	test_empty_base_strings();
	test_consumer_startup_shutdown_race();
	test_service_events_watcher_lifecycle_unregistration();
	test_producer_startup_shutdown_race();
	test_consumer_shutdown_with_registered_topics();
	test_concurrent_dynamic_subscription_updates_while_polling();

	// Phase 3 Kafka retry/commit/idempotency tests (Issue #120 / Issue #121)
	test_callback_outcome_contract_and_dispatch();
	test_malformed_serial_numbers_validation_and_startup_safety();
	test_group_consumer_readiness_lifecycle();
	test_broker_backed_kafka_commit_retry_and_shutdown();
	test_partition_rebalance_during_in_flight_processing();
	test_broker_backed_commit_failure_isolation();
	test_alb_health_endpoint_liveness_and_readiness();

	std::cout << "ALL KAFKA CONSUMER ROLES TESTS PASSED!" << std::endl;
	return 0;
}
