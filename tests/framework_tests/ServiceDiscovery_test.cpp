//
//	License type: BSD 3-Clause License
//	License copy: https://github.com/Telecominfraproject/wlan-cloud-ucentralgw/blob/master/LICENSE
//

#include <algorithm>
#include <any>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "fmt/core.h"
#include "nlohmann/json.hpp"
#include "cppkafka/cppkafka.h"

#include "Poco/DateTimeFormatter.h"
#include "Poco/JSON/Object.h"
#include "Poco/JSON/Parser.h"
#include "Poco/Logger.h"
#include "Poco/Net/HTTPRequestHandler.h"
#include "Poco/Net/HTTPServerResponse.h"
#include "framework/KafkaTopics.h"
#include "framework/OpenAPIRequests.h"
#include "framework/OpenWifiTypes.h"
#include "framework/RESTAPI_GenericServerAccounting.h"
#include "framework/RESTAPI_Handler.h"
#include "framework/utils.h"
#include "framework/ServiceRegistry.h"
#include "RESTObjects/RESTAPI_SecurityObjects.h"

#define private public
#define protected public
#include "framework/MicroService.h"
#include "framework/KafkaManager.h"
#undef private
#undef protected
#include "framework/OpenWifiTypes.h"
#include "framework/RESTAPI_GenericServerAccounting.h"
#include "framework/RESTAPI_Handler.h"
#include "framework/utils.h"
#include "RESTObjects/RESTAPI_SecurityObjects.h"
#include "Poco/Net/ServerSocket.h"
#include "Poco/Net/StreamSocket.h"
#include "Poco/Net/SocketAddress.h"

#define TEST_ASSERT(cond, msg)                                                                   \
	do {                                                                                         \
		if (!(cond)) {                                                                           \
			std::cerr << "TEST FAILURE [" << __FILE__ << ":" << __LINE__ << "]: " << msg        \
					  << std::endl;                                                              \
			std::exit(1);                                                                        \
		}                                                                                        \
	} while (0)

namespace OpenWifi {

	// Stubs for daemon and REST subsystem hooks that are referenced by MicroService
	// but unused in service discovery unit tests.
	void DaemonPostInitialization([[maybe_unused]] Poco::Util::Application &app) {}

	Poco::Net::HTTPRequestHandler *RESTAPI_IntRouter(
		[[maybe_unused]] const std::string &Path,
		[[maybe_unused]] RESTAPIHandler::BindingMap &Bindings,
		[[maybe_unused]] Poco::Logger &L,
		[[maybe_unused]] RESTAPI_GenericServerAccounting &S,
		[[maybe_unused]] uint64_t Id) {
		return nullptr;
	}

	Poco::Net::HTTPRequestHandler *RESTAPI_ExtRouter(
		[[maybe_unused]] const std::string &Path,
		[[maybe_unused]] RESTAPIHandler::BindingMap &Bindings,
		[[maybe_unused]] Poco::Logger &L,
		[[maybe_unused]] RESTAPI_GenericServerAccounting &S,
		[[maybe_unused]] uint64_t Id) {
		return nullptr;
	}

	Poco::Net::HTTPServerResponse::HTTPStatus
	OpenAPIRequestGet::Do([[maybe_unused]] Poco::JSON::Object::Ptr &ResponseObject,
						  [[maybe_unused]] const std::string &BearerToken) {
		return Poco::Net::HTTPServerResponse::HTTP_OK;
	}

	namespace SecurityObjects {
		bool WebToken::from_json([[maybe_unused]] const Poco::JSON::Object::Ptr &obj) {
			return true;
		}
		bool UserInfo::from_json([[maybe_unused]] const Poco::JSON::Object::Ptr &obj) {
			return true;
		}
		void UserInfoAndPolicy::to_json([[maybe_unused]] Poco::JSON::Object &obj) const {}
		bool UserInfoAndPolicy::from_json([[maybe_unused]] const Poco::JSON::Object::Ptr &obj) {
			return true;
		}
	} // namespace SecurityObjects

	// Lightweight in-process RESP Redis fixture for exercising production
	// ServiceRegistry::LoadAll and MicroService::BootstrapFromRedisSnapshot
	class MockRedisServer {
	  public:
		explicit MockRedisServer(const std::vector<Types::MicroServiceMeta> &Entries = {})
			: Running_(true), Socket_(Poco::Net::SocketAddress("127.0.0.1", 0)) {
			for (const auto &meta : Entries) {
				auto key = ServiceRegistry::MakeKey(meta.Type, meta.InstanceId);
				Store_[key] = ServiceRegistry::Serialize(meta);
			}
			Port_ = Socket_.address().port();
			Socket_.setReceiveTimeout(Poco::Timespan(100 * 1000));
			Worker_ = std::thread([this]() { Run(); });
		}

		~MockRedisServer() {
			Stop();
		}

		void Stop() {
			if (Running_.exchange(false)) {
				try {
					Socket_.close();
				} catch (...) {}
				if (Worker_.joinable()) {
					Worker_.join();
				}
			}
		}

		[[nodiscard]] uint16_t Port() const { return Port_; }

		void Set(const std::string &key, const std::string &val) {
			std::lock_guard G(Mutex_);
			Store_[key] = val;
		}

		void SetMeta(const Types::MicroServiceMeta &meta) {
			std::lock_guard G(Mutex_);
			Store_[ServiceRegistry::MakeKey(meta.Type, meta.InstanceId)] = ServiceRegistry::Serialize(meta);
		}

		int LastSetTTL(const std::string &key = "") {
			std::lock_guard G(Mutex_);
			if (!key.empty()) {
				auto it = TTLs_.find(key);
				return (it != TTLs_.end()) ? it->second : -1;
			}
			return LastTTL_;
		}

		void FailOnGet(bool fail, const std::string &errMsg = "ERR mock redis GET failure") {
			std::lock_guard G(Mutex_);
			FailOnGet_ = fail;
			GetErrMsg_ = errMsg;
		}

		void FailOnGetAfter(int count, const std::string &errMsg = "ERR mock redis GET failure after count") {
			std::lock_guard G(Mutex_);
			FailOnGetAfterCount_ = count;
			GetCount_ = 0;
			GetErrMsg_ = errMsg;
		}

		void SetMalformedScan(bool malformed) {
			std::lock_guard G(Mutex_);
			MalformedScan_ = malformed;
		}

		void SetScanPageSize(int pageSize) {
			std::lock_guard G(Mutex_);
			ScanPageSize_ = pageSize;
		}

		void SetEmptyIntermediateScanPage(bool enable) {
			std::lock_guard G(Mutex_);
			EmptyIntermediatePage_ = enable;
		}

		void SetHookOnScan(std::function<void(const std::string &cursor)> hook) {
			std::lock_guard G(Mutex_);
			ScanHook_ = hook;
		}

		void SetHookOnGet(std::function<void(const std::string &key)> hook) {
			std::lock_guard G(Mutex_);
			GetHook_ = hook;
		}

		int ScanRequestCount() {
			std::lock_guard G(Mutex_);
			return ScanRequestCount_;
		}

	  private:
		std::atomic_bool Running_;
		Poco::Net::ServerSocket Socket_;
		uint16_t Port_ = 0;
		std::mutex Mutex_;
		std::map<std::string, std::string> Store_;
		int LastTTL_ = -1;
		std::map<std::string, int> TTLs_;
		bool FailOnGet_ = false;
		int FailOnGetAfterCount_ = -1;
		int GetCount_ = 0;
		bool MalformedScan_ = false;
		int ScanPageSize_ = 0;
		bool EmptyIntermediatePage_ = false;
		int ScanRequestCount_ = 0;
		std::function<void(const std::string &cursor)> ScanHook_;
		std::function<void(const std::string &key)> GetHook_;
		std::string GetErrMsg_ = "ERR mock redis GET failure";
		std::thread Worker_;

		static bool SendAll(Poco::Net::StreamSocket &sock, const std::string &data) {
			int total = 0;
			int len = static_cast<int>(data.size());
			while (total < len) {
				int n = sock.sendBytes(data.data() + total, len - total);
				if (n <= 0) return false;
				total += n;
			}
			return true;
		}

		static bool ParseOneCommand(std::string &buffer, std::vector<std::string> &args) {
			if (buffer.empty()) return false;
			if (buffer[0] != '*') return false;
			auto pos = buffer.find("\r\n");
			if (pos == std::string::npos) return false;
			int numArgs = 0;
			try {
				numArgs = std::stoi(buffer.substr(1, pos - 1));
			} catch (...) {
				return false;
			}
			std::size_t cur = pos + 2;
			std::vector<std::string> parsed;
			for (int i = 0; i < numArgs; ++i) {
				if (cur >= buffer.size() || buffer[cur] != '$') return false;
				auto nextCrlf = buffer.find("\r\n", cur);
				if (nextCrlf == std::string::npos) return false;
				int len = 0;
				try {
					len = std::stoi(buffer.substr(cur + 1, nextCrlf - cur - 1));
				} catch (...) {
					return false;
				}
				cur = nextCrlf + 2;
				if (cur + len + 2 > buffer.size()) return false;
				parsed.push_back(buffer.substr(cur, len));
				cur += len + 2;
			}
			buffer.erase(0, cur);
			args = std::move(parsed);
			return true;
		}

		void Run() {
			while (Running_) {
				try {
					if (!Socket_.poll(Poco::Timespan(50 * 1000), Poco::Net::Socket::SELECT_READ)) {
						continue;
					}
					Poco::Net::StreamSocket client = Socket_.acceptConnection();
					client.setReceiveTimeout(Poco::Timespan(500 * 1000));
					client.setSendTimeout(Poco::Timespan(500 * 1000));

					std::string buffer;
					char readBuf[4096];

					while (Running_) {
						try {
							if (!client.poll(Poco::Timespan(50 * 1000), Poco::Net::Socket::SELECT_READ)) {
								continue;
							}
							int n = client.receiveBytes(readBuf, sizeof(readBuf));
							if (n <= 0) break;
							buffer.append(readBuf, n);

							std::vector<std::string> args;
							while (ParseOneCommand(buffer, args)) {
								if (args.empty()) continue;
								std::string cmd = Poco::toUpper(args[0]);
								if (cmd == "SCAN") {
									std::lock_guard G(Mutex_);
									ScanRequestCount_++;
									std::string inCursor = (args.size() > 1) ? args[1] : "0";
									if (ScanHook_) {
										ScanHook_(inCursor);
									}
									if (MalformedScan_) {
										// Malformed reply: only 1 element instead of [cursor, [keys]]
										std::string resp = "*1\r\n$1\r\n0\r\n";
										if (!SendAll(client, resp)) break;
										continue;
									}
									if (EmptyIntermediatePage_ && inCursor == "0") {
										// Intermediate empty page with non-zero cursor "42" and 0 keys
										std::string resp = "*2\r\n$2\r\n42\r\n*0\r\n";
										if (!SendAll(client, resp)) break;
										continue;
									}
									std::vector<std::string> keys;
									for (const auto &[k, _] : Store_) {
										keys.push_back(k);
									}
									if (ScanPageSize_ > 0) {
										int curIndex = 0;
										if (inCursor != "0" && inCursor != "42") {
											try { curIndex = std::stoi(inCursor); } catch (...) {}
										}
										int endIndex = std::min(curIndex + ScanPageSize_, static_cast<int>(keys.size()));
										std::string nextCursor = (endIndex >= static_cast<int>(keys.size())) ? "0" : std::to_string(endIndex);
										int batchCount = endIndex - curIndex;

										std::string resp = "*2\r\n$" + std::to_string(nextCursor.size()) + "\r\n" + nextCursor + "\r\n*" + std::to_string(batchCount) + "\r\n";
										for (int idx = curIndex; idx < endIndex; ++idx) {
											resp += "$" + std::to_string(keys[idx].size()) + "\r\n" + keys[idx] + "\r\n";
										}
										if (!SendAll(client, resp)) break;
										continue;
									}
									std::string resp = "*2\r\n$1\r\n0\r\n*" + std::to_string(keys.size()) + "\r\n";
									for (const auto &k : keys) {
										resp += "$" + std::to_string(k.size()) + "\r\n" + k + "\r\n";
									}
									if (!SendAll(client, resp)) break;
								} else if (cmd == "GET") {
									std::lock_guard G(Mutex_);
									std::string key = (args.size() > 1) ? args[1] : "";
									if (GetHook_) {
										GetHook_(key);
									}
									if (FailOnGet_ || (FailOnGetAfterCount_ >= 0 && GetCount_++ >= FailOnGetAfterCount_)) {
										std::string resp = "-" + GetErrMsg_ + "\r\n";
										if (!SendAll(client, resp)) break;
										continue;
									}
									auto it = Store_.find(key);
									if (it != Store_.end()) {
										std::string resp = "$" + std::to_string(it->second.size()) + "\r\n" + it->second + "\r\n";
										if (!SendAll(client, resp)) break;
									} else {
										std::string resp = "$-1\r\n";
										if (!SendAll(client, resp)) break;
									}
								} else if (cmd == "SET") {
									std::lock_guard G(Mutex_);
									if (args.size() > 2) {
										Store_[args[1]] = args[2];
									}
									if (args.size() >= 5 && Poco::toUpper(args[3]) == "EX") {
										try {
											int ttlVal = std::stoi(args[4]);
											TTLs_[args[1]] = ttlVal;
											LastTTL_ = ttlVal;
										} catch (...) {}
									}
									std::string resp = "+OK\r\n";
									if (!SendAll(client, resp)) break;
								} else if (cmd == "DEL") {
									std::lock_guard G(Mutex_);
									if (args.size() > 1) {
										Store_.erase(args[1]);
									}
									std::string resp = ":1\r\n";
									if (!SendAll(client, resp)) break;
								} else {
									// AUTH, SELECT, PING, etc.
									std::string resp = "+OK\r\n";
									if (!SendAll(client, resp)) break;
								}
							}
						} catch (...) {
							break;
						}
					}
				} catch (...) {
					// Socket closed or accept timeout
				}
			}
		}
	};

	// Test harness class exposing protected/internal state for verification
	class TestMicroService : public MicroService {
	  public:
		TestMicroService(const std::string &AppName = "owprov")
			: MicroService("owprov.properties", "OWPROV_ROOT", "OWPROV_CONFIG", AppName, 10, {}) {
			InitializeInstanceIdentity("owprov-1");
		}

		Types::MicroServiceInstanceMap GetServiceInstances(const std::string &Type) {
			std::lock_guard G(InfraMutex_);
			auto it = Services_.find(Poco::toLower(Type));
			return (it != Services_.end()) ? it->second : Types::MicroServiceInstanceMap{};
		}

		Types::MicroServiceTypeMap GetServiceRegistry() {
			std::lock_guard G(InfraMutex_);
			return Services_;
		}

		void SetInstanceLastUpdateForTest(const std::string &Type, const std::string &InstId, uint64_t ts) {
			std::lock_guard G(InfraMutex_);
			auto it = Services_.find(Poco::toLower(Type));
			if (it != Services_.end()) {
				auto itInst = it->second.find(InstId);
				if (itInst != it->second.end()) {
					itInst->second.LastUpdate = ts;
				}
			}
		}

		void SetConfig(const std::string &Key, const std::string &Val) {
			config().setString(Key, Val);
		}

		void SetConfigInt(const std::string &Key, int Val) {
			config().setInt(Key, Val);
		}

		void SetConfigBool(const std::string &Key, bool Val) {
			config().setBool(Key, Val);
		}

		void RemoveConfig(const std::string &Key) {
			config().remove(Key);
			if (config().hasProperty(Key)) {
				throw std::runtime_error("Failed to remove test config: " + Key);
			}
		}

		void SetBootstrapInProgress(bool inProgress) {
			std::unique_lock G(InfraMutex_);
			BootstrapInProgress_ = inProgress;
			if (inProgress) {
				DepartedDuringBootstrap_.clear();
			}
		}

		bool IsBootstrapInProgress() {
			std::unique_lock G(InfraMutex_);
			return BootstrapInProgress_;
		}

		std::unordered_set<std::string> GetDepartedDuringBootstrap() {
			std::unique_lock G(InfraMutex_);
			return DepartedDuringBootstrap_;
		}
	};

} // namespace OpenWifi

using namespace OpenWifi;

// Helper to construct a JSON service_events payload
static std::string MakePayload(const std::string &event,
                               const std::string &id,
                               const std::string &type,
                               const std::string &privateEndpoint,
                               const std::string &publicEndpoint,
                               const std::string &key = "test-key-hash",
                               const std::string &version = "1.0.0") {
	Poco::JSON::Object obj;
	obj.set(KafkaTopics::ServiceEvents::Fields::EVENT, event);
	obj.set(KafkaTopics::ServiceEvents::Fields::ID, id);
	obj.set("instanceId", id);
	obj.set(KafkaTopics::ServiceEvents::Fields::TYPE, type);
	obj.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, privateEndpoint);
	obj.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, publicEndpoint);
	obj.set(KafkaTopics::ServiceEvents::Fields::KEY, key);
	obj.set(KafkaTopics::ServiceEvents::Fields::VRSN, version);
	std::stringstream ss;
	Poco::JSON::Stringifier::stringify(obj, ss);
	return ss.str();
}

// Test 1: Two instances sharing the same private endpoint register independently
//         and GetServices("owgw") returns exactly 1 deduplicated logical endpoint.
static void test_multi_instance_same_endpoint_registration() {
	TestMicroService svc;

	std::string instA = "owgw-1-11111111-1111-4111-8111-111111111111";
	std::string instB = "owgw-2-22222222-2222-4222-8222-222222222222";
	std::string sharedEndpoint = "https://owgw-internal:17004";

	svc.BusMessageReceived("service_events",
		MakePayload("join", instA, "owgw", sharedEndpoint, "https://owgw.example.com:16004"));
	svc.BusMessageReceived("service_events",
		MakePayload("join", instB, "owgw", sharedEndpoint, "https://owgw.example.com:16004"));

	// Registry must track both instances
	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 2, "Registry must contain 2 instances for owgw");
	TEST_ASSERT(instances.find(instA) != instances.end(), "Instance A must be present in registry");
	TEST_ASSERT(instances.find(instB) != instances.end(), "Instance B must be present in registry");

	// But client endpoint resolution must deduplicate: return exactly 1 logical route
	auto endpoints = svc.GetServices("owgw");
	TEST_ASSERT(endpoints.size() == 1, "GetServices(owgw) must return exactly 1 deduplicated endpoint");
	TEST_ASSERT(endpoints[0].PrivateEndPoint == sharedEndpoint, "Resolved endpoint matches shared private URI");

	std::cout << "  PASS: test_multi_instance_same_endpoint_registration" << std::endl;
}

// Test 2: Idempotent JOIN and KEEP_ALIVE updates do not inflate replica count
static void test_idempotent_join_and_keepalive() {
	TestMicroService svc;

	std::string instA = "owgw-1-11111111-1111-4111-8111-111111111111";
	std::string sharedEndpoint = "https://owgw-internal:17004";

	// Repeated JOIN
	svc.BusMessageReceived("service_events",
		MakePayload("join", instA, "owgw", sharedEndpoint, "https://owgw.example.com:16004"));
	svc.BusMessageReceived("service_events",
		MakePayload("join", instA, "owgw", sharedEndpoint, "https://owgw.example.com:16004"));

	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 1, "Duplicate JOIN must not create duplicate entries");

	// KEEP_ALIVE updates timestamp idempotently
	svc.BusMessageReceived("service_events",
		MakePayload("keep-alive", instA, "owgw", sharedEndpoint, "https://owgw.example.com:16004"));

	instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 1, "KEEP_ALIVE must preserve single instance entry");

	std::cout << "  PASS: test_idempotent_join_and_keepalive" << std::endl;
}

// Test 3: Independent LEAVE does NOT drop the shared service endpoint while another replica remains
static void test_independent_leave_preserves_routing() {
	TestMicroService svc;

	std::string instA = "owgw-1-11111111-1111-4111-8111-111111111111";
	std::string instB = "owgw-2-22222222-2222-4222-8222-222222222222";
	std::string sharedEndpoint = "https://owgw-internal:17004";

	svc.BusMessageReceived("service_events",
		MakePayload("join", instA, "owgw", sharedEndpoint, "https://owgw.example.com:16004"));
	svc.BusMessageReceived("service_events",
		MakePayload("join", instB, "owgw", sharedEndpoint, "https://owgw.example.com:16004"));

	// Instance A leaves (graceful restart)
	svc.BusMessageReceived("service_events",
		MakePayload("leave", instA, "owgw", sharedEndpoint, "https://owgw.example.com:16004"));

	// Instance A is removed, but Instance B remains
	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 1, "One instance must remain registered");
	TEST_ASSERT(instances.find(instA) == instances.end(), "Instance A must be erased");
	TEST_ASSERT(instances.find(instB) != instances.end(), "Instance B must still be present");

	// Critical check: Service routing is NOT dropped!
	auto endpoints = svc.GetServices("owgw");
	TEST_ASSERT(endpoints.size() == 1, "GetServices(owgw) must still return the active route");
	TEST_ASSERT(endpoints[0].PrivateEndPoint == sharedEndpoint, "Routable private URI preserved");

	std::cout << "  PASS: test_independent_leave_preserves_routing" << std::endl;
}

// Test 4: All instances leaving cleanly removes the logical route
static void test_all_instances_leave_removes_route() {
	TestMicroService svc;

	std::string instA = "owsec-1-aaaaaaaa-1111-4111-8111-111111111111";
	std::string endpoint = "https://owsec-internal:16001";

	svc.BusMessageReceived("service_events",
		MakePayload("join", instA, "owsec", endpoint, "https://owsec.example.com:16001"));

	TEST_ASSERT(!svc.GetServices("owsec").empty(), "owsec must be routable after JOIN");

	// Instance A leaves
	svc.BusMessageReceived("service_events",
		MakePayload("leave", instA, "owsec", endpoint, "https://owsec.example.com:16001"));

	TEST_ASSERT(svc.GetServiceInstances("owsec").empty(), "No instances remain for owsec");
	TEST_ASSERT(svc.GetServices("owsec").empty(), "Logical route for owsec must be removed when all instances leave");

	std::cout << "  PASS: test_all_instances_leave_removes_route" << std::endl;
}

// Test 5: Rolling restart overlap: old and replacement instances run concurrently
static void test_rolling_restart_overlap() {
	TestMicroService svc;

	std::string oldInst = "owprov-1-aaaaaaaa-0000-4000-8000-000000000001";
	std::string newInst = "owprov-1-bbbbbbbb-0000-4000-8000-000000000002";
	std::string sharedEndpoint = "https://owprov-internal:17005";

	// Old container is running
	svc.BusMessageReceived("service_events",
		MakePayload("join", oldInst, "owprov", sharedEndpoint, "https://owprov.example.com:16005"));

	// Replacement container starts up before old container finishes draining
	svc.BusMessageReceived("service_events",
		MakePayload("join", newInst, "owprov", sharedEndpoint, "https://owprov.example.com:16005"));

	// Both coexist during overlap
	TEST_ASSERT(svc.GetServiceInstances("owprov").size() == 2, "Both replicas present during rolling restart overlap");
	TEST_ASSERT(svc.GetServices("owprov").size() == 1, "Logical route remains single load-balanced endpoint");

	// Old container terminates and sends LEAVE
	svc.BusMessageReceived("service_events",
		MakePayload("leave", oldInst, "owprov", sharedEndpoint, "https://owprov.example.com:16005"));

	// New container continues serving without gap
	auto instances = svc.GetServiceInstances("owprov");
	TEST_ASSERT(instances.size() == 1, "Only new replica remains");
	TEST_ASSERT(instances.find(newInst) != instances.end(), "New replica is the active instance");
	TEST_ASSERT(svc.GetServices("owprov").size() == 1, "Route never blinked during rolling restart");

	std::cout << "  PASS: test_rolling_restart_overlap" << std::endl;
}

// Test 6: Self-event detection ignores our own broadcast
static void test_self_event_ignored() {
	TestMicroService svc;

	std::string myId = svc.InstanceId();
	std::string endpoint = "https://owprov-internal:17005";

	// Self-broadcast with matching instance ID
	svc.BusMessageReceived("service_events",
		MakePayload("join", myId, "owprov", endpoint, "https://owprov.example.com:16005"));

	// Should NOT be added to Services_ (ignored as self-event)
	auto instances = svc.GetServiceInstances("owprov");
	TEST_ASSERT(instances.find(myId) == instances.end(), "Self-broadcast must be ignored");

	std::cout << "  PASS: test_self_event_ignored" << std::endl;
}

// Test 7: Legacy peer compatibility (numeric ID in service_events)
static void test_legacy_peer_compatibility() {
	TestMicroService svc;

	// Legacy service emitting numeric id: 123
	Poco::JSON::Object obj;
	obj.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	obj.set(KafkaTopics::ServiceEvents::Fields::ID, (uint64_t)123);
	obj.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owsec");
	obj.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, "https://owsec-internal:16001");
	obj.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owsec.example.com:16001");
	obj.set(KafkaTopics::ServiceEvents::Fields::KEY, "legacy-key");
	obj.set(KafkaTopics::ServiceEvents::Fields::VRSN, "0.9.0");
	std::stringstream ss;
	Poco::JSON::Stringifier::stringify(obj, ss);

	svc.BusMessageReceived("service_events", ss.str());

	auto instances = svc.GetServiceInstances("owsec");
	TEST_ASSERT(instances.size() == 1, "Legacy service must be registered");
	TEST_ASSERT(instances.find("123@https://owsec-internal:16001") != instances.end(), "Legacy numeric ID and endpoint parsed as fallback instance key");

	auto routes = svc.GetServices("owsec");
	TEST_ASSERT(routes.size() == 1, "Legacy service endpoint is discoverable");
	TEST_ASSERT(routes[0].PrivateEndPoint == "https://owsec-internal:16001", "Private endpoint matches");

	std::cout << "  PASS: test_legacy_peer_compatibility" << std::endl;
}

// Test 8: GetPrivateEndPointServiceKey looks up metadata across the two-level map
static void test_get_private_endpoint_service_key() {
	TestMicroService svc;

	std::string inst = "owfms-1-11111111-2222-3333-4444-555555555555";
	std::string endpoint = "https://owfms-internal:16004";
	std::string accessKey = "secret-access-key-hash";

	svc.BusMessageReceived("service_events",
		MakePayload("join", inst, "owfms", endpoint, "https://owfms.example.com:16004", accessKey));

	auto optMeta = svc.GetPrivateEndPointServiceKey(endpoint);
	TEST_ASSERT(optMeta.has_value(), "Metadata must be found for private endpoint");
	TEST_ASSERT(optMeta->AccessKey == accessKey, "Access key matches");
	TEST_ASSERT(optMeta->Type == "owfms", "Type matches");

	auto missing = svc.GetPrivateEndPointServiceKey("https://nonexistent:9999");
	TEST_ASSERT(!missing.has_value(), "Missing endpoint returns nullopt");

	std::cout << "  PASS: test_get_private_endpoint_service_key" << std::endl;
}

// Test 9: MakeSystemEventMessage publishes numeric ID for legacy peers and instanceId for multi-instance peers
static void test_make_system_event_message_canonical_identity() {
	TestMicroService svc;

	std::string joinMsg = svc.MakeSystemEventMessage("join");
	Poco::JSON::Parser parser;
	auto obj = parser.parse(joinMsg).extract<Poco::JSON::Object::Ptr>();

	TEST_ASSERT(obj->has(KafkaTopics::ServiceEvents::Fields::ID), "Message must have id field");
	TEST_ASSERT(obj->get(KafkaTopics::ServiceEvents::Fields::ID).isInteger(), "id field must carry numeric ID for legacy peer microservices");

	TEST_ASSERT(obj->has("instanceId"), "Message must have instanceId field");
	std::string instVal = obj->get("instanceId").toString();
	TEST_ASSERT(instVal == svc.InstanceId(), "instanceId field must carry canonical runtime incarnation ID");
	TEST_ASSERT(instVal.rfind("owprov-1-", 0) == 0, "instanceId is slot-prefixed composite identity");

	// Self-event check using the exact message produced by MakeSystemEventMessage
	svc.BusMessageReceived("service_events", joinMsg);
	auto instances = svc.GetServiceInstances("owprov");
	TEST_ASSERT(instances.find(svc.InstanceId()) == instances.end(),
		"MicroService must suppress its own MakeSystemEventMessage broadcast");

	std::cout << "  PASS: test_make_system_event_message_canonical_identity" << std::endl;
}

// Test 10: Partial KEEP_ALIVE preserves valid credentials; incomplete new registration is rejected
static void test_partial_keepalive_preserves_credentials() {
	TestMicroService svc;

	std::string inst = "owsec-1-auth-test";
	std::string endpoint = "https://owsec-internal:16001";
	std::string validKey = "secret-token-hash-xyz";

	// 1. Initial valid JOIN
	svc.BusMessageReceived("service_events",
		MakePayload("join", inst, "owsec", endpoint, "https://owsec.example.com:16001", validKey, "1.2.3"));

	auto instances = svc.GetServiceInstances("owsec");
	TEST_ASSERT(instances.size() == 1, "owsec registered");
	TEST_ASSERT(instances[inst].AccessKey == validKey, "Initial AccessKey saved");
	TEST_ASSERT(instances[inst].PublicEndPoint == "https://owsec.example.com:16001", "Initial PublicEndPoint saved");

	// 2. Subsequent partial KEEP_ALIVE missing KEY and PUBLIC
	Poco::JSON::Object partialKA;
	partialKA.set(KafkaTopics::ServiceEvents::Fields::EVENT, "keep-alive");
	partialKA.set(KafkaTopics::ServiceEvents::Fields::ID, inst);
	partialKA.set("instanceId", inst);
	partialKA.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owsec");
	partialKA.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, endpoint);
	std::stringstream ss;
	Poco::JSON::Stringifier::stringify(partialKA, ss);

	svc.BusMessageReceived("service_events", ss.str());

	// Critical check: AccessKey, PublicEndPoint, Version must NOT be cleared by partial KEEP_ALIVE
	instances = svc.GetServiceInstances("owsec");
	TEST_ASSERT(instances[inst].AccessKey == validKey, "AccessKey preserved across partial KEEP_ALIVE");
	TEST_ASSERT(instances[inst].PublicEndPoint == "https://owsec.example.com:16001", "PublicEndPoint preserved");
	TEST_ASSERT(instances[inst].Version == "1.2.3", "Version preserved");

	auto routes = svc.GetServices("owsec");
	TEST_ASSERT(routes.size() == 1, "GetServices returns route");
	TEST_ASSERT(routes[0].AccessKey == validKey, "Resolved endpoint retains valid AccessKey for REST clients");

	// 3. New registration with missing credentials must be rejected
	Poco::JSON::Object badNewJoin;
	badNewJoin.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	badNewJoin.set(KafkaTopics::ServiceEvents::Fields::ID, "unseen-bad-inst");
	badNewJoin.set("instanceId", "unseen-bad-inst");
	badNewJoin.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owfms");
	badNewJoin.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, "https://owfms-internal:16004");
	// missing KEY and PUBLIC
	std::stringstream ssBad;
	Poco::JSON::Stringifier::stringify(badNewJoin, ssBad);

	svc.BusMessageReceived("service_events", ssBad.str());
	TEST_ASSERT(svc.GetServiceInstances("owfms").empty(), "Incomplete new registration rejected without valid credentials");

	std::cout << "  PASS: test_partial_keepalive_preserves_credentials" << std::endl;
}

// Test 11: Empty or missing instance ID in LEAVE/JOIN is rejected without affecting shared endpoints
static void test_empty_instance_id_rejected_preserves_replicas() {
	TestMicroService svc;

	std::string instA = "owgw-1-11111111-1111-4111-8111-111111111111";
	std::string instB = "owgw-2-22222222-2222-4222-8222-222222222222";
	std::string sharedEndpoint = "https://owgw-internal:17004";

	svc.BusMessageReceived("service_events",
		MakePayload("join", instA, "owgw", sharedEndpoint, "https://owgw.example.com:16004"));
	svc.BusMessageReceived("service_events",
		MakePayload("join", instB, "owgw", sharedEndpoint, "https://owgw.example.com:16004"));

	TEST_ASSERT(svc.GetServiceInstances("owgw").size() == 2, "Both instances initially registered");

	// Malformed LEAVE event with empty instanceId and empty id
	Poco::JSON::Object badLeave;
	badLeave.set(KafkaTopics::ServiceEvents::Fields::EVENT, "leave");
	badLeave.set(KafkaTopics::ServiceEvents::Fields::ID, "");
	badLeave.set("instanceId", "");
	badLeave.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	badLeave.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, sharedEndpoint);
	badLeave.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw.example.com:16004");
	badLeave.set(KafkaTopics::ServiceEvents::Fields::KEY, "key");
	badLeave.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ss;
	Poco::JSON::Stringifier::stringify(badLeave, ss);

	svc.BusMessageReceived("service_events", ss.str());

	// CRITICAL: Empty instanceId must NOT wipe out instances sharing the private endpoint!
	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 2, "Malformed LEAVE with empty instanceId must be rejected; replicas preserved");
	TEST_ASSERT(instances.find(instA) != instances.end(), "Instance A remains active");
	TEST_ASSERT(instances.find(instB) != instances.end(), "Instance B remains active");
	TEST_ASSERT(svc.GetServices("owgw").size() == 1, "Logical route still intact");

	// Malformed JOIN event with empty instanceId
	Poco::JSON::Object badJoin;
	badJoin.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	badJoin.set(KafkaTopics::ServiceEvents::Fields::ID, "");
	badJoin.set("instanceId", "");
	badJoin.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owsec");
	badJoin.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, "https://owsec-internal:16001");
	badJoin.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owsec.example.com:16001");
	badJoin.set(KafkaTopics::ServiceEvents::Fields::KEY, "key");
	badJoin.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ss2;
	Poco::JSON::Stringifier::stringify(badJoin, ss2);

	svc.BusMessageReceived("service_events", ss2.str());
	TEST_ASSERT(svc.GetServiceInstances("owsec").empty(), "Malformed JOIN with empty instanceId must be rejected");

	std::cout << "  PASS: test_empty_instance_id_rejected_preserves_replicas" << std::endl;
}

// Test 12: UUID string in ID field does not cause exceptions during parsing
static void test_uuid_id_and_numeric_id_no_exceptions() {
	TestMicroService svc;

	// Message with UUID string in both id and instanceId
	std::string uuidInst = "owanalytics-1-33333333-4444-5555-6666-777777777777";
	Poco::JSON::Object obj;
	obj.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	obj.set(KafkaTopics::ServiceEvents::Fields::ID, uuidInst);
	obj.set("instanceId", uuidInst);
	obj.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owanalytics");
	obj.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, "https://owanalytics-internal:16005");
	obj.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owanalytics.example.com:16005");
	obj.set(KafkaTopics::ServiceEvents::Fields::KEY, "key");
	obj.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ss;
	Poco::JSON::Stringifier::stringify(obj, ss);

	// Must process without throwing any exceptions
	bool threw = false;
	try {
		svc.BusMessageReceived("service_events", ss.str());
	} catch (...) {
		threw = true;
	}
	TEST_ASSERT(!threw, "BusMessageReceived must not throw on UUID string in id field");

	auto instances = svc.GetServiceInstances("owanalytics");
	TEST_ASSERT(instances.size() == 1, "Instance registered from UUID message");
	TEST_ASSERT(instances.find(uuidInst) != instances.end(), "Instance matches UUID key");

	std::cout << "  PASS: test_uuid_id_and_numeric_id_no_exceptions" << std::endl;
}

// Test 13: Stale instances older than 120s are pruned during normal event processing
static void test_zombie_sweep_pruning() {
	TestMicroService svc;

	std::string instActive = "owfms-1-active";
	std::string instStale = "owfms-2-stale";
	std::string endpoint = "https://owfms-internal:16004";

	svc.BusMessageReceived("service_events",
		MakePayload("join", instActive, "owfms", endpoint, "https://owfms.example.com:16004"));
	svc.BusMessageReceived("service_events",
		MakePayload("join", instStale, "owfms", endpoint, "https://owfms.example.com:16004"));

	TEST_ASSERT(svc.GetServiceInstances("owfms").size() == 2, "2 instances registered");

	// Mark instStale as updated 130 seconds ago
	svc.SetInstanceLastUpdateForTest("owfms", instStale, Utils::Now() - 130);

	// Event-driven stale cleanup executes on received event and prunes stale instance
	svc.BusMessageReceived("service_events",
		MakePayload("keep-alive", instActive, "owfms", endpoint, "https://owfms.example.com:16004"));

	auto instancesFms = svc.GetServiceInstances("owfms");
	TEST_ASSERT(instancesFms.size() == 1, "Stale instance pruned after 120s timeout");
	TEST_ASSERT(instancesFms.find(instActive) != instancesFms.end(), "Active instance retained");
	TEST_ASSERT(!svc.GetServices("owfms").empty(), "Route active for surviving instance");

	// Self-event also triggers stale cleanup
	std::string instStale2 = "owfms-3-stale";
	svc.BusMessageReceived("service_events",
		MakePayload("join", instStale2, "owfms", endpoint, "https://owfms.example.com:16004"));
	TEST_ASSERT(svc.GetServiceInstances("owfms").size() == 2, "instActive and instStale2 registered");
	svc.SetInstanceLastUpdateForTest("owfms", instStale2, Utils::Now() - 130);

	std::string selfMsg = svc.MakeSystemEventMessage("keep-alive");
	svc.BusMessageReceived("service_events", selfMsg);
	TEST_ASSERT(svc.GetServiceInstances("owfms").size() == 1, "Self-event triggers stale cleanup; instStale2 pruned");

	std::cout << "  PASS: test_zombie_sweep_pruning" << std::endl;
}

// Test 14: Empty endpoint fields are rejected without creating empty registry groups
static void test_empty_endpoint_fields_rejected_no_empty_group() {
	TestMicroService svc;

	// 1. JOIN with empty private endpoint
	Poco::JSON::Object badPrivate;
	badPrivate.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	badPrivate.set(KafkaTopics::ServiceEvents::Fields::ID, "bad-inst-1");
	badPrivate.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owsubsystem1");
	badPrivate.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, "");
	badPrivate.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owsubsystem1.example.com:16001");
	badPrivate.set(KafkaTopics::ServiceEvents::Fields::KEY, "valid-key");
	badPrivate.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ss1;
	Poco::JSON::Stringifier::stringify(badPrivate, ss1);

	svc.BusMessageReceived("service_events", ss1.str());

	// Verify rejected and NO empty group created in Services_
	auto reg = svc.GetServiceRegistry();
	TEST_ASSERT(reg.find("owsubsystem1") == reg.end(), "Empty private endpoint must be rejected; no empty group created");
	TEST_ASSERT(svc.GetServices("owsubsystem1").empty(), "No routes for rejected service");

	// 2. JOIN with invalid public endpoint URI
	Poco::JSON::Object badPublic;
	badPublic.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	badPublic.set(KafkaTopics::ServiceEvents::Fields::ID, "bad-inst-3");
	badPublic.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owsubsystem3");
	badPublic.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, "https://owsubsystem3-internal:16003");
	badPublic.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "");
	badPublic.set(KafkaTopics::ServiceEvents::Fields::KEY, "valid-key");
	badPublic.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ss3;
	Poco::JSON::Stringifier::stringify(badPublic, ss3);

	svc.BusMessageReceived("service_events", ss3.str());

	reg = svc.GetServiceRegistry();
	TEST_ASSERT(reg.find("owsubsystem3") == reg.end(), "Empty public endpoint must be rejected; no empty group created");

	std::cout << "  PASS: test_empty_endpoint_fields_rejected_no_empty_group" << std::endl;
}

// Test 15: Clean LEAVE removal and re-join lifecycle
static void test_leave_and_rejoin_lifecycle() {
	TestMicroService svc;

	std::string instA = "owsec-1-test-A";
	std::string instB = "owsec-1-test-B";
	std::string endpoint = "https://owsec-internal:16001";
	std::string validKey = "secret-token-hash-xyz";

	// 1. JOIN UUID-A -> registered
	svc.BusMessageReceived("service_events",
		MakePayload("join", instA, "owsec", endpoint, "https://owsec.example.com:16001", validKey, "1.0.0"));

	TEST_ASSERT(svc.GetServiceInstances("owsec").size() == 1, "owsec registered after JOIN");
	TEST_ASSERT(!svc.GetServices("owsec").empty(), "Route discoverable after JOIN");

	// 2. LEAVE UUID-A -> removed
	svc.BusMessageReceived("service_events",
		MakePayload("leave", instA, "owsec", endpoint, "https://owsec.example.com:16001"));

	TEST_ASSERT(svc.GetServiceInstances("owsec").empty(), "owsec instance removed after LEAVE");
	TEST_ASSERT(svc.GetServices("owsec").empty(), "Route removed after LEAVE");

	// 3. New process incarnation UUID-B joins -> registered cleanly
	svc.BusMessageReceived("service_events",
		MakePayload("join", instB, "owsec", endpoint, "https://owsec.example.com:16001", validKey, "1.0.0"));

	auto instancesSec = svc.GetServiceInstances("owsec");
	TEST_ASSERT(instancesSec.size() == 1, "New process incarnation UUID-B registered");
	TEST_ASSERT(instancesSec.find(instB) != instancesSec.end(), "UUID-B is active");

	std::cout << "  PASS: test_leave_and_rejoin_lifecycle" << std::endl;
}

// Test 16: Logical endpoint resolution performs deduplicated lookup across registered replicas
static void test_logical_endpoints_efficient_lookup() {
	TestMicroService svc;

	std::string sharedEndpoint = "https://owgw-internal:17004";
	std::string sharedKey = "shared-owgw-key";

	// Register 100 replicas sharing the same private endpoint
	for (int i = 1; i <= 100; ++i) {
		std::string instId = fmt::format("owgw-{}-replica-uuid-{}", i, i);
		svc.BusMessageReceived("service_events",
			MakePayload("join", instId, "owgw", sharedEndpoint, "https://owgw.example.com:16004", sharedKey));
	}

	TEST_ASSERT(svc.GetServiceInstances("owgw").size() == 100, "100 replicas tracked in registry");

	// Logical resolution returns exactly 1 deduplicated route
	auto routes = svc.GetServices("owgw");
	TEST_ASSERT(routes.size() == 1, "Exactly 1 deduplicated logical endpoint returned");
	TEST_ASSERT(routes[0].PrivateEndPoint == sharedEndpoint, "Endpoint URI matches shared private URI");
	TEST_ASSERT(routes[0].AccessKey == sharedKey, "Access key matches shared key");

	// Private endpoint key lookup finds key across service types
	auto optKey = svc.GetPrivateEndPointServiceKey(sharedEndpoint);
	TEST_ASSERT(optKey.has_value(), "Private endpoint key found");
	TEST_ASSERT(optKey->AccessKey == sharedKey, "Key matches in registry");

	// Leave 99 replicas -> 1 remains, route still intact
	for (int i = 1; i <= 99; ++i) {
		std::string instId = fmt::format("owgw-{}-replica-uuid-{}", i, i);
		svc.BusMessageReceived("service_events",
			MakePayload("leave", instId, "owgw", sharedEndpoint, "https://owgw.example.com:16004"));
	}
	TEST_ASSERT(svc.GetServiceInstances("owgw").size() == 1, "1 replica remains in registry");
	TEST_ASSERT(svc.GetServices("owgw").size() == 1, "Route still alive while 1 replica remains");

	// Leave last replica -> route drops
	svc.BusMessageReceived("service_events",
		MakePayload("leave", "owgw-100-replica-uuid-100", "owgw", sharedEndpoint, "https://owgw.example.com:16004"));

	TEST_ASSERT(svc.GetServiceInstances("owgw").empty(), "No replicas remain");
	TEST_ASSERT(svc.GetServices("owgw").empty(), "Logical route removed when all replicas have left");
	TEST_ASSERT(!svc.GetPrivateEndPointServiceKey(sharedEndpoint).has_value(), "Private endpoint key removed");

	// Representative endpoint resolution across distinct service types
	std::string epGw = "https://owgw-internal:17004";
	std::string epSec = "https://owsec-internal:16001";
	svc.BusMessageReceived("service_events",
		MakePayload("join", "owgw-rep-1", "owgw", epGw, "https://owgw.example.com:16004", "key-gw"));
	svc.BusMessageReceived("service_events",
		MakePayload("join", "owsec-rep-1", "owsec", epSec, "https://owsec.example.com:16001", "key-sec"));

	auto routesGw = svc.GetServices("owgw");
	TEST_ASSERT(routesGw.size() == 1, "GetServices(owgw) returns 1 representative instance in O(1)");
	TEST_ASSERT(routesGw[0].PrivateEndPoint == epGw, "Matches OWGW endpoint");

	auto allRoutes = svc.GetServices();
	TEST_ASSERT(allRoutes.size() == 2, "GetServices() returns 1 representative instance per service type");

	auto keyGw = svc.GetPrivateEndPointServiceKey(epGw);
	TEST_ASSERT(keyGw.has_value() && keyGw->AccessKey == "key-gw", "OWGW endpoint key found");
	auto keySec = svc.GetPrivateEndPointServiceKey(epSec);
	TEST_ASSERT(keySec.has_value() && keySec->AccessKey == "key-sec", "OWSEC endpoint key found");

	svc.BusMessageReceived("service_events",
		MakePayload("leave", "owgw-rep-1", "owgw", epGw, "https://owgw.example.com:16004"));
	svc.BusMessageReceived("service_events",
		MakePayload("leave", "owsec-rep-1", "owsec", epSec, "https://owsec.example.com:16001"));

	std::cout << "  PASS: test_logical_endpoints_efficient_lookup" << std::endl;
}

// Test 17: Peer discovery consumer preserves shared endpoint route on replica departure
static void test_peer_discovery_consumer_preserves_shared_route_on_replica_leave() {
	// Simulate an upgraded peer service (e.g. OWGW / OWSEC) observing multiple OWPROV replicas
	TestMicroService peerConsumer("owgw");

	std::string provReplicaA = "owprov-1-aaaaaaaa-1111-4111-8111-111111111111";
	std::string provReplicaB = "owprov-2-bbbbbbbb-2222-4222-8222-222222222222";
	std::string sharedProvEndpoint = "https://owprov-internal:17005";
	std::string sharedProvKey = "owprov-shared-key-hash";

	// Both OWPROV replicas join
	peerConsumer.BusMessageReceived("service_events",
		MakePayload("join", provReplicaA, "owprov", sharedProvEndpoint, "https://owprov.example.com:16005", sharedProvKey));
	peerConsumer.BusMessageReceived("service_events",
		MakePayload("join", provReplicaB, "owprov", sharedProvEndpoint, "https://owprov.example.com:16005", sharedProvKey));

	TEST_ASSERT(peerConsumer.GetServiceInstances("owprov").size() == 2, "Peer consumer tracks both OWPROV replicas");
	TEST_ASSERT(peerConsumer.GetServices("owprov").size() == 1, "Peer consumer routes to single shared load-balanced endpoint");

	// OWPROV Replica A shuts down and emits LEAVE
	peerConsumer.BusMessageReceived("service_events",
		MakePayload("leave", provReplicaA, "owprov", sharedProvEndpoint, "https://owprov.example.com:16005"));

	// Verification: Upgraded peer consumer does NOT unregister the shared route!
	TEST_ASSERT(peerConsumer.GetServiceInstances("owprov").size() == 1, "Replica B remains in peer registry");
	TEST_ASSERT(peerConsumer.GetServices("owprov").size() == 1, "Peer consumer preserves shared route while Replica B is active");
	TEST_ASSERT(peerConsumer.GetServices("owprov")[0].PrivateEndPoint == sharedProvEndpoint, "Shared endpoint remains routable");

	// OWPROV Replica B shuts down and emits LEAVE
	peerConsumer.BusMessageReceived("service_events",
		MakePayload("leave", provReplicaB, "owprov", sharedProvEndpoint, "https://owprov.example.com:16005"));

	// Only when the last replica leaves is the route removed
	TEST_ASSERT(peerConsumer.GetServiceInstances("owprov").empty(), "No replicas remain in peer registry");
	TEST_ASSERT(peerConsumer.GetServices("owprov").empty(), "Route dropped once all replicas departed");

	std::cout << "  PASS: test_peer_discovery_consumer_preserves_shared_route_on_replica_leave" << std::endl;
}

// Test 18: Self-event detection uses instanceId and does not collide on identical default numeric ID
static void test_self_event_detection_uses_instance_identity() {
	TestMicroService svc; // Initialized with InstanceId "owprov-1", numeric ID = svc.ID()

	// 1. Peer instance "owprov-2" has a different instanceId, but identical numeric ID (svc.ID())
	// Must NOT be ignored because instanceId is present and distinct!
	Poco::JSON::Object peerMsg;
	peerMsg.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	peerMsg.set(KafkaTopics::ServiceEvents::Fields::ID, svc.ID()); // Same numeric ID as svc (ID_ = svc.ID())
	peerMsg.set("instanceId", "owprov-2"); // Different instance ID
	peerMsg.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owprov");
	peerMsg.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, "https://owprov-internal:17005");
	peerMsg.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owprov.example.com:16005");
	peerMsg.set(KafkaTopics::ServiceEvents::Fields::KEY, "valid-key");
	peerMsg.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssPeer;
	Poco::JSON::Stringifier::stringify(peerMsg, ssPeer);

	svc.BusMessageReceived("service_events", ssPeer.str());
	TEST_ASSERT(svc.GetServiceInstances("owprov").size() == 1, "Peer with different UUID registered, not ignored despite colliding numeric ID");

	// 2. Self event with matching instance identity must be ignored
	Poco::JSON::Object selfMsg;
	selfMsg.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	selfMsg.set(KafkaTopics::ServiceEvents::Fields::ID, svc.ID());
	selfMsg.set("instanceId", svc.InstanceId()); // Matches svc.InstanceId()
	selfMsg.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owprov");
	selfMsg.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, "https://owprov-internal:17005");
	selfMsg.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owprov.example.com:16005");
	selfMsg.set(KafkaTopics::ServiceEvents::Fields::KEY, "valid-key");
	selfMsg.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssSelf;
	Poco::JSON::Stringifier::stringify(selfMsg, ssSelf);

	svc.BusMessageReceived("service_events", ssSelf.str());
	auto instMapAfterSelf = svc.GetServiceInstances("owprov");
	TEST_ASSERT(instMapAfterSelf.find(svc.InstanceId()) == instMapAfterSelf.end(),
		"Self-broadcast with matching UUID ignored");

	// 3. Legacy peer event with numeric ID colliding with ID_ = svc.ID() and same type "owprov"
	// must NOT be dropped as self-event, because it lacks the process's unique runtime instanceId UUID.
	Poco::JSON::Object legacyMsg;
	legacyMsg.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	legacyMsg.set(KafkaTopics::ServiceEvents::Fields::ID, svc.ID()); // Same numeric ID as svc
	legacyMsg.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owprov");
	legacyMsg.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, "https://owprov-legacy:17005");
	legacyMsg.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owprov-legacy.example.com:16005");
	legacyMsg.set(KafkaTopics::ServiceEvents::Fields::KEY, "valid-key");
	legacyMsg.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssLegacy;
	Poco::JSON::Stringifier::stringify(legacyMsg, ssLegacy);

	svc.BusMessageReceived("service_events", ssLegacy.str());
	auto instMapAfterLegacy = svc.GetServiceInstances("owprov");
	std::string expectedLegacyKey = fmt::format("{}@https://owprov-legacy:17005", svc.ID());
	TEST_ASSERT(instMapAfterLegacy.find(expectedLegacyKey) != instMapAfterLegacy.end(),
		"Legacy peer event with colliding numeric ID and same type must be registered, not dropped as self");

	std::cout << "  PASS: test_self_event_detection_uses_instance_identity" << std::endl;
}

// Test 19: Legacy peer services vs Upgraded peer services migration behavior
// Verifies Section 12.4 requirement: legacy peers keying by PrivateEndPoint drop routes on replica LEAVE,
// requiring peer services to be upgraded to instance-aware discovery prior to multi-replica scaling.
static void test_legacy_peer_vs_upgraded_peer_migration_behavior() {
	std::string sharedEndpoint = "https://owprov-internal:17005";
	std::string sharedKey = "shared-prov-key";
	std::string replicaA = "owprov-1-replica-A";
	std::string replicaB = "owprov-2-replica-B";

	// 1. Upgraded peer consumer (tracks Services_[Type][InstanceId])
	TestMicroService upgradedPeer("owgw");

	upgradedPeer.BusMessageReceived("service_events",
		MakePayload("join", replicaA, "owprov", sharedEndpoint, "https://owprov.example.com:16005", sharedKey));
	upgradedPeer.BusMessageReceived("service_events",
		MakePayload("join", replicaB, "owprov", sharedEndpoint, "https://owprov.example.com:16005", sharedKey));

	TEST_ASSERT(upgradedPeer.GetServiceInstances("owprov").size() == 2, "Upgraded peer tracks both replicas");
	TEST_ASSERT(upgradedPeer.GetServices("owprov").size() == 1, "Upgraded peer routes to shared endpoint");

	// Replica A leaves
	upgradedPeer.BusMessageReceived("service_events",
		MakePayload("leave", replicaA, "owprov", sharedEndpoint, "https://owprov.example.com:16005"));

	// Upgraded peer preserves shared route
	TEST_ASSERT(upgradedPeer.GetServiceInstances("owprov").size() == 1, "Upgraded peer retains Replica B");
	TEST_ASSERT(!upgradedPeer.GetServices("owprov").empty(), "Upgraded peer preserves shared route while Replica B lives");

	// 2. Legacy peer consumer simulation (mimics pre-Phase 3 MicroService.cpp keyed by PrivateEndPoint)
	struct LegacyPeerSimulator {
		std::map<std::string, Types::MicroServiceMeta> Services; // PrivateEndPoint -> Meta

		void HandleEvent(const std::string &event, const std::string &privateEndpoint, const std::string &type) {
			if (event == "leave") {
				// Legacy behavior: unregisters the entire shared private endpoint!
				Services.erase(privateEndpoint);
			} else if (event == "join" || event == "keep-alive") {
				Services[privateEndpoint] = Types::MicroServiceMeta{
					.InstanceId = "",
					.Id = 0,
					.Type = type,
					.PrivateEndPoint = privateEndpoint,
					.PublicEndPoint = "https://" + type + ".example.com",
					.AccessKey = "legacy-key",
					.Version = "1.0.0",
					.LastUpdate = Utils::Now()
				};
			}
		}
	} legacyPeer;

	// Both replicas join
	legacyPeer.HandleEvent("join", sharedEndpoint, "owprov");
	TEST_ASSERT(legacyPeer.Services.find(sharedEndpoint) != legacyPeer.Services.end(), "Legacy peer registers shared endpoint");

	// Replica A leaves: in legacy peer, this drops the shared endpoint even though Replica B is running!
	legacyPeer.HandleEvent("leave", sharedEndpoint, "owprov");
	TEST_ASSERT(legacyPeer.Services.find(sharedEndpoint) == legacyPeer.Services.end(),
		"Legacy peer unregisters shared endpoint on replica LEAVE (demonstrates migration prerequisite)");

	std::cout << "  PASS: test_legacy_peer_vs_upgraded_peer_migration_behavior" << std::endl;
}

// Test 20: Distinct private endpoints of the same service type are both discovered and resolvable
static void test_distinct_endpoints_same_service_type() {
	TestMicroService svc;

	std::string instEast1 = "owgw-east-1";
	std::string instEast2 = "owgw-east-2";
	std::string instWest1 = "owgw-west-1";

	std::string epEast = "https://owgw-east-internal:17004";
	std::string epWest = "https://owgw-west-internal:17004";
	std::string keyEast = "key-east-region";
	std::string keyWest = "key-west-region";

	// Register 2 replicas in East region sharing epEast, and 1 replica in West region with epWest
	svc.BusMessageReceived("service_events",
		MakePayload("join", instEast1, "owgw", epEast, "https://owgw-east.example.com:16004", keyEast));
	svc.BusMessageReceived("service_events",
		MakePayload("join", instEast2, "owgw", epEast, "https://owgw-east.example.com:16004", keyEast));
	svc.BusMessageReceived("service_events",
		MakePayload("join", instWest1, "owgw", epWest, "https://owgw-west.example.com:16004", keyWest));

	// All 3 instances tracked
	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 3, "All 3 instances tracked in registry");

	// GetServices("owgw") deduplicates shared epEast while preserving distinct epWest -> returns 2 endpoints
	auto routes = svc.GetServices("owgw");
	TEST_ASSERT(routes.size() == 2, "GetServices(owgw) must return both distinct endpoints");

	std::set<std::string> endpoints;
	for (const auto &r : routes) {
		endpoints.insert(r.PrivateEndPoint);
	}
	TEST_ASSERT(endpoints.count(epEast) == 1, "East endpoint is returned");
	TEST_ASSERT(endpoints.count(epWest) == 1, "West endpoint is returned");

	// Both endpoints resolvable via GetPrivateEndPointServiceKey
	auto metaEast = svc.GetPrivateEndPointServiceKey(epEast);
	TEST_ASSERT(metaEast.has_value(), "epEast resolvable");
	TEST_ASSERT(metaEast->AccessKey == keyEast, "East access key matches");

	auto metaWest = svc.GetPrivateEndPointServiceKey(epWest);
	TEST_ASSERT(metaWest.has_value(), "epWest resolvable");
	TEST_ASSERT(metaWest->AccessKey == keyWest, "West access key matches");

	// Replica East 1 leaves -> East 2 and West 1 still active, so both endpoints still returned
	svc.BusMessageReceived("service_events",
		MakePayload("leave", instEast1, "owgw", epEast, "https://owgw-east.example.com:16004"));

	routes = svc.GetServices("owgw");
	TEST_ASSERT(routes.size() == 2, "Both endpoints still active after 1 of 2 East replicas leaves");

	// Replica East 2 leaves -> only West endpoint remains
	svc.BusMessageReceived("service_events",
		MakePayload("leave", instEast2, "owgw", epEast, "https://owgw-east.example.com:16004"));

	routes = svc.GetServices("owgw");
	TEST_ASSERT(routes.size() == 1, "Only West endpoint remains after all East replicas leave");
	TEST_ASSERT(routes[0].PrivateEndPoint == epWest, "Remaining endpoint is West");
	TEST_ASSERT(!svc.GetPrivateEndPointServiceKey(epEast).has_value(), "epEast no longer resolvable");

	std::cout << "  PASS: test_distinct_endpoints_same_service_type" << std::endl;
}

// Test 21: Backward clock adjustment does NOT mark healthy instances as stale
static void test_backward_clock_adjustment_safety() {
	TestMicroService svc;

	std::string instNormal = "owsec-1-normal";
	std::string instFuture = "owsec-2-future";
	std::string instStale = "owsec-3-stale";
	std::string endpoint = "https://owsec-internal:16001";

	svc.BusMessageReceived("service_events",
		MakePayload("join", instNormal, "owsec", endpoint, "https://owsec.example.com:16001"));
	svc.BusMessageReceived("service_events",
		MakePayload("join", instFuture, "owsec", endpoint, "https://owsec.example.com:16001"));
	svc.BusMessageReceived("service_events",
		MakePayload("join", instStale, "owsec", endpoint, "https://owsec.example.com:16001"));

	TEST_ASSERT(svc.GetServiceInstances("owsec").size() == 3, "3 instances initially registered");

	auto now = Utils::Now();
	// instNormal: updated now
	svc.SetInstanceLastUpdateForTest("owsec", instNormal, now);
	// instFuture: updated with timestamp in the future relative to `now` (simulates clock moved backward)
	svc.SetInstanceLastUpdateForTest("owsec", instFuture, now + 60);
	// instStale: updated 150s ago (genuinely stale)
	svc.SetInstanceLastUpdateForTest("owsec", instStale, now - 150);

	// Receive event: stale cleanup executes immediately on the received event
	svc.BusMessageReceived("service_events",
		MakePayload("keep-alive", instNormal, "owsec", endpoint, "https://owsec.example.com:16001"));

	// Crucial assertion:
	// instStale must be pruned (>120s old)
	// instNormal must be preserved (healthy)
	// instFuture must be preserved (now < LastUpdate does NOT underflow into >120)
	auto instances = svc.GetServiceInstances("owsec");
	TEST_ASSERT(instances.size() == 2, "Only genuinely stale instance pruned; healthy instances preserved under backward clock");
	TEST_ASSERT(instances.find(instNormal) != instances.end(), "instNormal preserved");
	TEST_ASSERT(instances.find(instFuture) != instances.end(), "instFuture preserved despite now < LastUpdate");
	TEST_ASSERT(instances.find(instStale) == instances.end(), "instStale pruned");

	std::cout << "  PASS: test_backward_clock_adjustment_safety" << std::endl;
}

// Test 22: GetServices() preserves distinct service types even if they share the same private endpoint.
// Note: Distinct service types sharing an endpoint is unsupported in production topology; this test verifies in-memory type-partitioned map isolation.
static void test_get_services_preserves_distinct_types_sharing_endpoint() {
	TestMicroService svc;

	std::string sharedIngress = "https://shared-ingress.internal:8443";
	std::string gwInst1 = "owgw-1";
	std::string gwInst2 = "owgw-2";
	std::string secInst1 = "owsec-1";
	std::string secInst2 = "owsec-2";

	// 2 replicas of owgw sharing sharedIngress
	svc.BusMessageReceived("service_events",
		MakePayload("join", gwInst1, "owgw", sharedIngress, "https://owgw.example.com:16004", "key-gw"));
	svc.BusMessageReceived("service_events",
		MakePayload("join", gwInst2, "owgw", sharedIngress, "https://owgw.example.com:16004", "key-gw"));

	// 2 replicas of owsec sharing the same sharedIngress
	svc.BusMessageReceived("service_events",
		MakePayload("join", secInst1, "owsec", sharedIngress, "https://owsec.example.com:16001", "key-sec"));
	svc.BusMessageReceived("service_events",
		MakePayload("join", secInst2, "owsec", sharedIngress, "https://owsec.example.com:16001", "key-sec"));

	// GetServices("owgw") and GetServices("owsec") both return 1 deduplicated route
	TEST_ASSERT(svc.GetServices("owgw").size() == 1, "owgw returns 1 deduplicated route");
	TEST_ASSERT(svc.GetServices("owsec").size() == 1, "owsec returns 1 deduplicated route");

	// Critical check: Unfiltered GetServices() must return 2 entries (one for owgw and one for owsec),
	// NOT collapse them into 1 just because they share the same PrivateEndPoint!
	auto allServices = svc.GetServices();
	TEST_ASSERT(allServices.size() == 2, "GetServices() must return 2 services, one for each distinct type");

	std::set<std::string> returnedTypes;
	for (const auto &s : allServices) {
		returnedTypes.insert(s.Type);
	}
	TEST_ASSERT(returnedTypes.count("owgw") == 1, "owgw is present in GetServices()");
	TEST_ASSERT(returnedTypes.count("owsec") == 1, "owsec is present in GetServices()");

	std::cout << "  PASS: test_get_services_preserves_distinct_types_sharing_endpoint" << std::endl;
}

// Test 23: Malformed events are rejected without bypassing stale-instance cleanup
static void test_malformed_event_does_not_bypass_stale_cleanup() {
	TestMicroService svc;

	std::string instActive = "owgw-active";
	std::string instStale = "owgw-stale";
	std::string endpoint = "https://owgw-internal:17004";

	svc.BusMessageReceived("service_events",
		MakePayload("join", instActive, "owgw", endpoint, "https://owgw.example.com:16004"));
	svc.BusMessageReceived("service_events",
		MakePayload("join", instStale, "owgw", endpoint, "https://owgw.example.com:16004"));

	TEST_ASSERT(svc.GetServiceInstances("owgw").size() == 2, "2 instances registered");

	// Mark instStale as expired (>120s old)
	svc.SetInstanceLastUpdateForTest("owgw", instStale, Utils::Now() - 130);

	// Receive a malformed event with empty instanceId and empty id
	Poco::JSON::Object badMsg;
	badMsg.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	badMsg.set(KafkaTopics::ServiceEvents::Fields::ID, "");
	badMsg.set("instanceId", "");
	badMsg.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	badMsg.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, endpoint);
	badMsg.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw.example.com:16004");
	badMsg.set(KafkaTopics::ServiceEvents::Fields::KEY, "key");
	badMsg.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ss;
	Poco::JSON::Stringifier::stringify(badMsg, ss);

	svc.BusMessageReceived("service_events", ss.str());

	// Verify that the malformed event was rejected AND the stale instance was pruned by downstream cleanup!
	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 1, "Malformed event rejected and stale instance pruned");
	TEST_ASSERT(instances.find(instActive) != instances.end(), "Active instance retained");
	TEST_ASSERT(instances.find(instStale) == instances.end(), "Stale instance pruned despite malformed event");

	std::cout << "  PASS: test_malformed_event_does_not_bypass_stale_cleanup" << std::endl;
}

// Test 24: Legacy peers with same numeric ID but distinct endpoints are preserved independently
static void test_legacy_peers_distinct_endpoints_same_numeric_id() {
	TestMicroService svc;

	std::string epEast = "https://owgw-east:17004";
	std::string epWest = "https://owgw-west:17004";

	// Peer East emits legacy JOIN (id = 10, no instanceId)
	Poco::JSON::Object msgEast;
	msgEast.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	msgEast.set(KafkaTopics::ServiceEvents::Fields::ID, (uint64_t)10);
	msgEast.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	msgEast.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, epEast);
	msgEast.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw-east.example.com:16004");
	msgEast.set(KafkaTopics::ServiceEvents::Fields::KEY, "east-key");
	msgEast.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssEast;
	Poco::JSON::Stringifier::stringify(msgEast, ssEast);
	svc.BusMessageReceived("service_events", ssEast.str());

	// Peer West emits legacy JOIN (same id = 10, no instanceId, different endpoint)
	Poco::JSON::Object msgWest;
	msgWest.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	msgWest.set(KafkaTopics::ServiceEvents::Fields::ID, (uint64_t)10);
	msgWest.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	msgWest.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, epWest);
	msgWest.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw-west.example.com:16004");
	msgWest.set(KafkaTopics::ServiceEvents::Fields::KEY, "west-key");
	msgWest.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssWest;
	Poco::JSON::Stringifier::stringify(msgWest, ssWest);
	svc.BusMessageReceived("service_events", ssWest.str());

	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 2, "Both legacy instances registered despite sharing numeric ID 10");
	TEST_ASSERT(instances.find("10@" + epEast) != instances.end(), "East legacy instance registered");
	TEST_ASSERT(instances.find("10@" + epWest) != instances.end(), "West legacy instance registered");

	auto routes = svc.GetServices("owgw");
	TEST_ASSERT(routes.size() == 2, "Both distinct private endpoints available in GetServices");

	// Peer East sends LEAVE
	Poco::JSON::Object leaveEast;
	leaveEast.set(KafkaTopics::ServiceEvents::Fields::EVENT, "leave");
	leaveEast.set(KafkaTopics::ServiceEvents::Fields::ID, (uint64_t)10);
	leaveEast.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	leaveEast.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, epEast);
	leaveEast.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw-east.example.com:16004");
	leaveEast.set(KafkaTopics::ServiceEvents::Fields::KEY, "east-key");
	leaveEast.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssLeaveEast;
	Poco::JSON::Stringifier::stringify(leaveEast, ssLeaveEast);
	svc.BusMessageReceived("service_events", ssLeaveEast.str());

	instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 1, "Only East legacy instance removed on LEAVE");
	TEST_ASSERT(instances.find("10@" + epWest) != instances.end(), "West legacy instance retained");

	routes = svc.GetServices("owgw");
	TEST_ASSERT(routes.size() == 1, "West route preserved in GetServices");
	TEST_ASSERT(routes[0].PrivateEndPoint == epWest, "Remaining route is West endpoint");

	std::cout << "  PASS: test_legacy_peers_distinct_endpoints_same_numeric_id" << std::endl;
}

// Test 25: Canonical spec §12.4 string UUID in id field without instanceId field lifecycle
static void test_uuid_in_id_field_lifecycle() {
	TestMicroService svc;

	std::string uuidA = "f47ac10b-58cc-4372-a567-0e02b2c3d479";
	std::string uuidB = "8c91a320-9883-49d6-b251-178696b957e8";
	std::string endpointA = "https://owgw-node-a.internal:17004";
	std::string endpointB = "https://owgw-node-b.internal:17004";

	// 1. JOIN for instance A with UUID in id and NO instanceId field
	Poco::JSON::Object joinA;
	joinA.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	joinA.set(KafkaTopics::ServiceEvents::Fields::ID, uuidA);
	joinA.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	joinA.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, endpointA);
	joinA.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw.example.com:17004");
	joinA.set(KafkaTopics::ServiceEvents::Fields::KEY, "key-uuid-a");
	joinA.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssJoinA;
	Poco::JSON::Stringifier::stringify(joinA, ssJoinA);
	svc.BusMessageReceived("service_events", ssJoinA.str());

	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 1, "Instance A registered");
	// Crucial: The instance key must be the exact UUID string, NOT uuidA@endpoint
	TEST_ASSERT(instances.find(uuidA) != instances.end(), "Instance A registered under canonical UUID directly");
	TEST_ASSERT(instances[uuidA].InstanceId == uuidA, "Stored InstanceId equals canonical UUID");
	TEST_ASSERT(instances[uuidA].Id == 0, "Non-numeric UUID maps numeric Id to 0");
	TEST_ASSERT(instances.find(uuidA + "@" + endpointA) == instances.end(), "Must NOT append @PrivateEndPoint for string UUID");

	// 2. JOIN for instance B with UUID in id and NO instanceId field
	Poco::JSON::Object joinB;
	joinB.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	joinB.set(KafkaTopics::ServiceEvents::Fields::ID, uuidB);
	joinB.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	joinB.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, endpointB);
	joinB.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw.example.com:17004");
	joinB.set(KafkaTopics::ServiceEvents::Fields::KEY, "key-uuid-b");
	joinB.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssJoinB;
	Poco::JSON::Stringifier::stringify(joinB, ssJoinB);
	svc.BusMessageReceived("service_events", ssJoinB.str());

	instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 2, "Both UUID instances registered");
	TEST_ASSERT(instances.find(uuidA) != instances.end(), "Instance A still present");
	TEST_ASSERT(instances.find(uuidB) != instances.end(), "Instance B registered under canonical UUID directly");

	auto routes = svc.GetServices("owgw");
	TEST_ASSERT(routes.size() == 2, "Both endpoints routed");

	// 3. KEEP_ALIVE for instance A with UUID in id and NO instanceId field
	uint64_t oldTimeA = Utils::Now() - 30;
	uint64_t originalTimeB = instances[uuidB].LastUpdate;
	svc.SetInstanceLastUpdateForTest("owgw", uuidA, oldTimeA);

	Poco::JSON::Object kaA;
	kaA.set(KafkaTopics::ServiceEvents::Fields::EVENT, "keep-alive");
	kaA.set(KafkaTopics::ServiceEvents::Fields::ID, uuidA);
	kaA.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	kaA.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, endpointA);
	kaA.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw.example.com:17004");
	kaA.set(KafkaTopics::ServiceEvents::Fields::KEY, "key-uuid-a");
	kaA.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssKaA;
	Poco::JSON::Stringifier::stringify(kaA, ssKaA);
	svc.BusMessageReceived("service_events", ssKaA.str());

	instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 2, "Instances preserved across KEEP_ALIVE");
	TEST_ASSERT(instances.find(uuidA) != instances.end(), "Instance A remains registered");
	TEST_ASSERT(instances[uuidA].LastUpdate > oldTimeA, "LastUpdate refreshed");
	TEST_ASSERT(instances[uuidB].LastUpdate == originalTimeB, "Instance B LastUpdate unaffected");

	// 4. LEAVE for instance A with UUID in id and NO instanceId field (even if private endpoint changed)
	Poco::JSON::Object leaveA;
	leaveA.set(KafkaTopics::ServiceEvents::Fields::EVENT, "leave");
	leaveA.set(KafkaTopics::ServiceEvents::Fields::ID, uuidA);
	leaveA.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	leaveA.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, "https://owgw-node-a-changed.internal:17004");
	leaveA.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw.example.com:17004");
	leaveA.set(KafkaTopics::ServiceEvents::Fields::KEY, "key-uuid-a");
	leaveA.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssLeaveA;
	Poco::JSON::Stringifier::stringify(leaveA, ssLeaveA);
	svc.BusMessageReceived("service_events", ssLeaveA.str());

	instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 1, "Instance A removed on LEAVE despite changed endpoint");
	TEST_ASSERT(instances.find(uuidA) == instances.end(), "Instance A cleanly deleted from registry");
	TEST_ASSERT(instances.find(uuidB) != instances.end(), "Instance B preserved when instance A leaves");

	routes = svc.GetServices("owgw");
	TEST_ASSERT(routes.size() == 1, "Only instance B route remains");
	TEST_ASSERT(routes[0].PrivateEndPoint == endpointB, "Instance B endpoint is routed");

	// 5. LEAVE for instance B
	Poco::JSON::Object leaveB;
	leaveB.set(KafkaTopics::ServiceEvents::Fields::EVENT, "leave");
	leaveB.set(KafkaTopics::ServiceEvents::Fields::ID, uuidB);
	leaveB.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	leaveB.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, endpointB);
	leaveB.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw.example.com:17004");
	leaveB.set(KafkaTopics::ServiceEvents::Fields::KEY, "key-uuid-b");
	leaveB.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssLeaveB;
	Poco::JSON::Stringifier::stringify(leaveB, ssLeaveB);
	svc.BusMessageReceived("service_events", ssLeaveB.str());

	instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.empty(), "All instances removed after instance B leaves");
	routes = svc.GetServices("owgw");
	TEST_ASSERT(routes.empty(), "No routes remain");

	std::cout << "  PASS: test_uuid_in_id_field_lifecycle" << std::endl;
}

// Test 26: Production wire format (numeric id + separate UUID instanceId) full JOIN -> KEEP_ALIVE -> LEAVE lifecycle
static void test_production_dual_identity_wire_format_lifecycle() {
	TestMicroService svc;

	uint64_t sharedNumericId = 1787837847084271463ULL;
	std::string instA = "owgw-1-c1f7b9f3-80b6-45ef-89a1-cb90453531b2";
	std::string instB = "owgw-2-d2e8ca04-91c7-46fa-92b2-dc01564642c3";
	std::string sharedEndpoint = "https://owgw-internal:17004";
	std::string sharedKey = "shared-owgw-prod-key";

	// 1. Replica A JOINs with numeric id and separate UUID instanceId
	Poco::JSON::Object joinA;
	joinA.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	joinA.set(KafkaTopics::ServiceEvents::Fields::ID, sharedNumericId);
	joinA.set("instanceId", instA);
	joinA.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	joinA.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, sharedEndpoint);
	joinA.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw.example.com:17004");
	joinA.set(KafkaTopics::ServiceEvents::Fields::KEY, sharedKey);
	joinA.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssJoinA;
	Poco::JSON::Stringifier::stringify(joinA, ssJoinA);
	svc.BusMessageReceived("service_events", ssJoinA.str());

	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 1, "Replica A registered");
	TEST_ASSERT(instances.find(instA) != instances.end(), "Replica A keyed by canonical instanceId");
	TEST_ASSERT(instances[instA].InstanceId == instA, "InstanceId preserved");
	TEST_ASSERT(instances[instA].Id == sharedNumericId, "Numeric ID preserved in metadata");

	// 2. Replica B JOINs with SAME numeric id and distinct UUID instanceId, sharing endpoint & key
	Poco::JSON::Object joinB;
	joinB.set(KafkaTopics::ServiceEvents::Fields::EVENT, "join");
	joinB.set(KafkaTopics::ServiceEvents::Fields::ID, sharedNumericId);
	joinB.set("instanceId", instB);
	joinB.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	joinB.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, sharedEndpoint);
	joinB.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw.example.com:17004");
	joinB.set(KafkaTopics::ServiceEvents::Fields::KEY, sharedKey);
	joinB.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssJoinB;
	Poco::JSON::Stringifier::stringify(joinB, ssJoinB);
	svc.BusMessageReceived("service_events", ssJoinB.str());

	instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 2, "Both replicas registered despite identical numeric ID");
	TEST_ASSERT(instances.find(instA) != instances.end(), "Replica A preserved");
	TEST_ASSERT(instances.find(instB) != instances.end(), "Replica B registered");
	TEST_ASSERT(instances[instB].Id == sharedNumericId, "Numeric ID preserved for Replica B");

	auto routes = svc.GetServices("owgw");
	TEST_ASSERT(routes.size() == 1, "Deduplicated route available for shared endpoint");
	TEST_ASSERT(routes[0].AccessKey == sharedKey, "Access key matches shared production key");

	// 3. KEEP_ALIVE for Replica A (backdate timestamp to verify refresh while Replica B remains unaffected)
	uint64_t oldTimeA = Utils::Now() - 30;
	uint64_t originalTimeB = instances.at(instB).LastUpdate;
	svc.SetInstanceLastUpdateForTest("owgw", instA, oldTimeA);

	Poco::JSON::Object kaA;
	kaA.set(KafkaTopics::ServiceEvents::Fields::EVENT, "keep-alive");
	kaA.set(KafkaTopics::ServiceEvents::Fields::ID, sharedNumericId);
	kaA.set("instanceId", instA);
	kaA.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	kaA.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, sharedEndpoint);
	kaA.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw.example.com:17004");
	kaA.set(KafkaTopics::ServiceEvents::Fields::KEY, sharedKey);
	kaA.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssKaA;
	Poco::JSON::Stringifier::stringify(kaA, ssKaA);
	svc.BusMessageReceived("service_events", ssKaA.str());

	instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 2, "Both replicas active after KEEP_ALIVE");
	TEST_ASSERT(instances.at(instA).LastUpdate > oldTimeA, "Replica A LastUpdate refreshed");
	TEST_ASSERT(instances.at(instB).LastUpdate == originalTimeB, "Replica B LastUpdate unaffected");

	// 4. LEAVE for Replica A -> only Replica A removed, Replica B preserved, route preserved
	Poco::JSON::Object leaveA;
	leaveA.set(KafkaTopics::ServiceEvents::Fields::EVENT, "leave");
	leaveA.set(KafkaTopics::ServiceEvents::Fields::ID, sharedNumericId);
	leaveA.set("instanceId", instA);
	leaveA.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	leaveA.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, sharedEndpoint);
	leaveA.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw.example.com:17004");
	leaveA.set(KafkaTopics::ServiceEvents::Fields::KEY, sharedKey);
	leaveA.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssLeaveA;
	Poco::JSON::Stringifier::stringify(leaveA, ssLeaveA);
	svc.BusMessageReceived("service_events", ssLeaveA.str());

	instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 1, "Only Replica A removed on LEAVE");
	TEST_ASSERT(instances.find(instA) == instances.end(), "Replica A no longer in registry");
	TEST_ASSERT(instances.find(instB) != instances.end(), "Replica B remains active");

	routes = svc.GetServices("owgw");
	TEST_ASSERT(routes.size() == 1, "Shared route preserved by surviving Replica B");

	// 5. LEAVE for Replica B -> registry and routes cleanly cleared
	Poco::JSON::Object leaveB;
	leaveB.set(KafkaTopics::ServiceEvents::Fields::EVENT, "leave");
	leaveB.set(KafkaTopics::ServiceEvents::Fields::ID, sharedNumericId);
	leaveB.set("instanceId", instB);
	leaveB.set(KafkaTopics::ServiceEvents::Fields::TYPE, "owgw");
	leaveB.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, sharedEndpoint);
	leaveB.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, "https://owgw.example.com:17004");
	leaveB.set(KafkaTopics::ServiceEvents::Fields::KEY, sharedKey);
	leaveB.set(KafkaTopics::ServiceEvents::Fields::VRSN, "1.0.0");
	std::stringstream ssLeaveB;
	Poco::JSON::Stringifier::stringify(leaveB, ssLeaveB);
	svc.BusMessageReceived("service_events", ssLeaveB.str());

	instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.empty(), "Registry empty after all replicas leave");
	routes = svc.GetServices("owgw");
	TEST_ASSERT(routes.empty(), "All routes removed");

	std::cout << "  PASS: test_production_dual_identity_wire_format_lifecycle" << std::endl;
}

// Test 27: Redis service-registry key generation and parsing helpers
static void test_redis_service_registry_key_helpers() {
	// Standard canonical format: service-registry:{service_type}:{instance_id}
	auto key = ServiceRegistry::MakeKey("owprov", "owprov-1-uuid-1234");
	TEST_ASSERT(key == "service-registry:owprov:owprov-1-uuid-1234", "MakeKey produces expected format");

	// Key generation normalizes service type to lowercase
	auto keyUpper = ServiceRegistry::MakeKey("OWGW", "owgw-inst-A");
	TEST_ASSERT(keyUpper == "service-registry:owgw:owgw-inst-A", "MakeKey normalizes uppercase type to lowercase");

	// Parsing valid key
	auto parsed = ServiceRegistry::ParseKey("service-registry:owsec:owsec-rep-1");
	TEST_ASSERT(parsed.has_value(), "ParseKey succeeds for valid key");
	TEST_ASSERT(parsed->first == "owsec", "Parsed service type is owsec");
	TEST_ASSERT(parsed->second == "owsec-rep-1", "Parsed instance ID is owsec-rep-1");

	// Parsing valid key with uppercase type normalizes to lowercase
	auto parsedUpper = ServiceRegistry::ParseKey("service-registry:OWFMS:owfms-rep-2");
	TEST_ASSERT(parsedUpper.has_value(), "ParseKey succeeds for uppercase type");
	TEST_ASSERT(parsedUpper->first == "owfms", "Parsed service type normalized to lowercase");

	// Invalid prefix
	auto badPrefix = ServiceRegistry::ParseKey("other-prefix:owprov:inst-1");
	TEST_ASSERT(!badPrefix.has_value(), "ParseKey rejects wrong prefix");

	// Missing colon separator
	auto noColon = ServiceRegistry::ParseKey("service-registry:owprov");
	TEST_ASSERT(!noColon.has_value(), "ParseKey rejects key without instance separator");

	// Empty instance ID
	auto emptyId = ServiceRegistry::ParseKey("service-registry:owprov:");
	TEST_ASSERT(!emptyId.has_value(), "ParseKey rejects empty instance ID");

	// Empty service type
	auto emptyType = ServiceRegistry::ParseKey("service-registry::inst-1");
	TEST_ASSERT(!emptyType.has_value(), "ParseKey rejects empty service type");

	// Empty string
	auto emptyStr = ServiceRegistry::ParseKey("");
	TEST_ASSERT(!emptyStr.has_value(), "ParseKey rejects empty string");

	std::cout << "  PASS: test_redis_service_registry_key_helpers" << std::endl;
}

// Test 28: Redis serialization and deserialization of MicroServiceMeta
static void test_redis_service_registry_serialization_deserialization() {
	Types::MicroServiceMeta meta;
	meta.InstanceId = "owprov-inst-uuid-1234";
	meta.Id = 42; // Numeric legacy ID
	meta.Type = "OWPROV";
	meta.PrivateEndPoint = "https://owprov-internal:17005";
	meta.PublicEndPoint = "https://owprov.example.com:16005";
	meta.AccessKey = "access-key-hash-xyz";
	meta.Version = "2.5.0";
	meta.LastUpdate = Utils::Now();

	// Serialize
	auto jsonStr = ServiceRegistry::Serialize(meta);
	TEST_ASSERT(!jsonStr.empty(), "Serialize produces non-empty JSON");

	// Deserialize
	auto restored = ServiceRegistry::Deserialize(jsonStr);
	TEST_ASSERT(restored.has_value(), "Deserialize succeeds");
	TEST_ASSERT(restored->InstanceId == "owprov-inst-uuid-1234", "InstanceId preserved");
	TEST_ASSERT(restored->Type == "owprov", "Type normalized to lowercase");
	TEST_ASSERT(restored->PrivateEndPoint == "https://owprov-internal:17005", "PrivateEndPoint preserved");
	TEST_ASSERT(restored->PublicEndPoint == "https://owprov.example.com:16005", "PublicEndPoint preserved");
	TEST_ASSERT(restored->AccessKey == "access-key-hash-xyz", "AccessKey preserved");
	TEST_ASSERT(restored->Version == "2.5.0", "Version preserved");
	TEST_ASSERT(restored->LastUpdate == meta.LastUpdate, "LastUpdate timestamp preserved");

	// Deserialization with missing required fields
	Poco::JSON::Object missingId;
	missingId.set("type", "owgw");
	missingId.set("privateEndPoint", "https://owgw:17004");
	std::ostringstream ss1;
	Poco::JSON::Stringifier::stringify(missingId, ss1);
	auto bad1 = ServiceRegistry::Deserialize(ss1.str());
	TEST_ASSERT(!bad1.has_value(), "Deserialize rejects entry without instanceId");

	Poco::JSON::Object missingType;
	missingType.set("instanceId", "inst-1");
	missingType.set("privateEndPoint", "https://owgw:17004");
	std::ostringstream ss2;
	Poco::JSON::Stringifier::stringify(missingType, ss2);
	auto bad2 = ServiceRegistry::Deserialize(ss2.str());
	TEST_ASSERT(!bad2.has_value(), "Deserialize rejects entry without type");

	Poco::JSON::Object missingPrivate;
	missingPrivate.set("instanceId", "inst-1");
	missingPrivate.set("type", "owgw");
	missingPrivate.set("publicEndPoint", "https://owgw:16004");
	missingPrivate.set("accessKey", "key123");
	missingPrivate.set("lastUpdate", 123456);
	std::ostringstream ss3;
	Poco::JSON::Stringifier::stringify(missingPrivate, ss3);
	auto bad3 = ServiceRegistry::Deserialize(ss3.str());
	TEST_ASSERT(!bad3.has_value(), "Deserialize rejects entry without privateEndPoint");

	// Missing publicEndPoint
	Poco::JSON::Object missingPublic;
	missingPublic.set("instanceId", "inst-1");
	missingPublic.set("type", "owgw");
	missingPublic.set("privateEndPoint", "https://owgw:17004");
	missingPublic.set("accessKey", "key123");
	missingPublic.set("lastUpdate", 123456);
	std::ostringstream ss4;
	Poco::JSON::Stringifier::stringify(missingPublic, ss4);
	auto bad4 = ServiceRegistry::Deserialize(ss4.str());
	TEST_ASSERT(!bad4.has_value(), "Deserialize rejects entry without publicEndPoint");

	// Missing accessKey
	Poco::JSON::Object missingKey;
	missingKey.set("instanceId", "inst-1");
	missingKey.set("type", "owgw");
	missingKey.set("privateEndPoint", "https://owgw:17004");
	missingKey.set("publicEndPoint", "https://owgw:16004");
	missingKey.set("lastUpdate", 123456);
	std::ostringstream ss5;
	Poco::JSON::Stringifier::stringify(missingKey, ss5);
	auto bad5 = ServiceRegistry::Deserialize(ss5.str());
	TEST_ASSERT(!bad5.has_value(), "Deserialize rejects entry without accessKey");

	// Negative lastUpdate
	Poco::JSON::Object negativeTs;
	negativeTs.set("instanceId", "inst-1");
	negativeTs.set("type", "owgw");
	negativeTs.set("privateEndPoint", "https://owgw:17004");
	negativeTs.set("publicEndPoint", "https://owgw:16004");
	negativeTs.set("accessKey", "key123");
	negativeTs.set("lastUpdate", -1);
	std::ostringstream ss6;
	Poco::JSON::Stringifier::stringify(negativeTs, ss6);
	auto bad6 = ServiceRegistry::Deserialize(ss6.str());
	TEST_ASSERT(!bad6.has_value(), "Deserialize rejects entry with negative lastUpdate");

	// Empty or malformed input
	TEST_ASSERT(!ServiceRegistry::Deserialize("").has_value(), "Deserialize rejects empty string");
	TEST_ASSERT(!ServiceRegistry::Deserialize("{malformed-json").has_value(), "Deserialize rejects malformed JSON");

	// Strict JSON field type validation:
	// 1. Numeric privateEndPoint
	TEST_ASSERT(!ServiceRegistry::Deserialize("{\"instanceId\":\"inst-1\",\"type\":\"owgw\",\"privateEndPoint\":17004,\"publicEndPoint\":\"https://pub\",\"accessKey\":\"key\",\"lastUpdate\":123456}").has_value(),
	            "Deserialize rejects numeric privateEndPoint");

	// 2. String lastUpdate
	TEST_ASSERT(!ServiceRegistry::Deserialize("{\"instanceId\":\"inst-1\",\"type\":\"owgw\",\"privateEndPoint\":\"https://priv\",\"publicEndPoint\":\"https://pub\",\"accessKey\":\"key\",\"lastUpdate\":\"123456\"}").has_value(),
	            "Deserialize rejects string lastUpdate");

	// 3. Numeric instanceId
	TEST_ASSERT(!ServiceRegistry::Deserialize("{\"instanceId\":1001,\"type\":\"owgw\",\"privateEndPoint\":\"https://priv\",\"publicEndPoint\":\"https://pub\",\"accessKey\":\"key\",\"lastUpdate\":123456}").has_value(),
	            "Deserialize rejects numeric instanceId");

	// 4. Boolean accessKey
	TEST_ASSERT(!ServiceRegistry::Deserialize("{\"instanceId\":\"inst-1\",\"type\":\"owgw\",\"privateEndPoint\":\"https://priv\",\"publicEndPoint\":\"https://pub\",\"accessKey\":true,\"lastUpdate\":123456}").has_value(),
	            "Deserialize rejects boolean accessKey");

	// 5. Numeric version
	TEST_ASSERT(!ServiceRegistry::Deserialize("{\"instanceId\":\"inst-1\",\"type\":\"owgw\",\"privateEndPoint\":\"https://priv\",\"publicEndPoint\":\"https://pub\",\"accessKey\":\"key\",\"version\":1,\"lastUpdate\":123456}").has_value(),
	            "Deserialize rejects numeric version");

	// 6. Explicit null version
	TEST_ASSERT(!ServiceRegistry::Deserialize("{\"instanceId\":\"inst-1\",\"type\":\"owgw\",\"privateEndPoint\":\"https://priv\",\"publicEndPoint\":\"https://pub\",\"accessKey\":\"key\",\"version\":null,\"lastUpdate\":123456}").has_value(),
	            "Deserialize rejects explicit null version");

	std::cout << "  PASS: test_redis_service_registry_serialization_deserialization" << std::endl;
}

// Test 29: Redis snapshot bootstrap seeds multiple replicas and deduplicates routes
static void test_redis_bootstrap_snapshot_seeding() {
	TestMicroService svc("owprov");
	auto now = Utils::Now();

	// Snapshot contains:
	// - 2 replicas of owgw sharing https://owgw-internal:17004
	// - 1 replica of owsec at https://owsec-internal:16001
	std::vector<Types::MicroServiceMeta> snapshot;
	snapshot.push_back({
		.InstanceId = "owgw-replica-1",
		.Id = 1,
		.Type = "owgw",
		.PrivateEndPoint = "https://owgw-internal:17004",
		.PublicEndPoint = "https://owgw.example.com:16004",
		.AccessKey = "key-gw",
		.Version = "1.0.0",
		.LastUpdate = now - 5
	});
	snapshot.push_back({
		.InstanceId = "owgw-replica-2",
		.Id = 2,
		.Type = "owgw",
		.PrivateEndPoint = "https://owgw-internal:17004",
		.PublicEndPoint = "https://owgw.example.com:16004",
		.AccessKey = "key-gw",
		.Version = "1.0.0",
		.LastUpdate = now - 3
	});
	snapshot.push_back({
		.InstanceId = "owsec-replica-1",
		.Id = 10,
		.Type = "owsec",
		.PrivateEndPoint = "https://owsec-internal:16001",
		.PublicEndPoint = "https://owsec.example.com:16001",
		.AccessKey = "key-sec",
		.Version = "1.1.0",
		.LastUpdate = now - 1
	});

	MockRedisServer mockRedis(snapshot);
	svc.SetConfig("openwifi.redis.host", "127.0.0.1");
	svc.SetConfigInt("openwifi.redis.port", mockRedis.Port());

	svc.BootstrapFromRedisSnapshot();

	// Verify instances seeded
	auto gwInstances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(gwInstances.size() == 2, "2 owgw replicas seeded from snapshot");
	TEST_ASSERT(gwInstances.find("owgw-replica-1") != gwInstances.end(), "Replica 1 present");
	TEST_ASSERT(gwInstances.find("owgw-replica-2") != gwInstances.end(), "Replica 2 present");

	// Verify logical endpoint deduplication
	auto gwRoutes = svc.GetServices("owgw");
	TEST_ASSERT(gwRoutes.size() == 1, "Logical route deduplicated to 1 endpoint");
	TEST_ASSERT(gwRoutes[0].PrivateEndPoint == "https://owgw-internal:17004", "owgw route correct");

	auto secInstances = svc.GetServiceInstances("owsec");
	TEST_ASSERT(secInstances.size() == 1, "1 owsec replica seeded");
	auto secRoutes = svc.GetServices("owsec");
	TEST_ASSERT(secRoutes.size() == 1, "owsec route present");
	TEST_ASSERT(secRoutes[0].PrivateEndPoint == "https://owsec-internal:16001", "owsec route correct");

	std::cout << "  PASS: test_redis_bootstrap_snapshot_seeding" << std::endl;
}

// Test 30: Clock skew tolerance and invalid snapshot entries during bootstrap
// Remote timestamps with clock skew (e.g. >120s behind or in the future) are accepted
// because Redis TTL enforces freshness; entries are assigned local timestamp 'now'.
// Only entries with invalid timestamp (0) are ignored.
static void test_redis_bootstrap_clock_skew_tolerance_and_invalid_ignored() {
	TestMicroService svc("owprov");
	auto now = Utils::Now();

	std::vector<Types::MicroServiceMeta> snapshot;
	// Entry from peer with synchronized clock (5s ago)
	snapshot.push_back({
		.InstanceId = "owgw-sync",
		.Id = 1,
		.Type = "owgw",
		.PrivateEndPoint = "https://owgw-internal:17004",
		.PublicEndPoint = "https://owgw.example.com:16004",
		.AccessKey = "key-sync",
		.Version = "1.0.0",
		.LastUpdate = now - 5
	});
	// Entry from peer whose clock is skewed 150s behind (would exceed 120s if compared against local clock)
	// Must be accepted because it exists unexpired in Redis!
	snapshot.push_back({
		.InstanceId = "owgw-skewed-behind",
		.Id = 2,
		.Type = "owgw",
		.PrivateEndPoint = "https://owgw-internal:17004",
		.PublicEndPoint = "https://owgw.example.com:16004",
		.AccessKey = "key-skewed",
		.Version = "1.0.0",
		.LastUpdate = now - 150
	});
	// Invalid entry with 0 timestamp
	snapshot.push_back({
		.InstanceId = "owgw-zero-ts",
		.Id = 3,
		.Type = "owgw",
		.PrivateEndPoint = "https://owgw-internal:17004",
		.PublicEndPoint = "https://owgw.example.com:16004",
		.AccessKey = "key-zero",
		.Version = "1.0.0",
		.LastUpdate = 0
	});

	MockRedisServer mockRedis(snapshot);
	svc.SetConfig("openwifi.redis.host", "127.0.0.1");
	svc.SetConfigInt("openwifi.redis.port", mockRedis.Port());

	auto before = Utils::Now();
	svc.BootstrapFromRedisSnapshot();
	auto after = Utils::Now();

	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 2, "Both sync and skewed entries seeded, zero-ts ignored");
	TEST_ASSERT(instances.find("owgw-sync") != instances.end(), "Sync entry present");
	TEST_ASSERT(instances.find("owgw-skewed-behind") != instances.end(), "Skewed entry accepted");
	TEST_ASSERT(instances.find("owgw-zero-ts") == instances.end(), "Zero-ts entry ignored");

	// Verify that seeded entry was assigned local 'now' timestamp, not the remote skewed timestamp
	TEST_ASSERT(instances["owgw-skewed-behind"].LastUpdate >= before &&
	            instances["owgw-skewed-behind"].LastUpdate <= after,
	            "Assigned local 'now' timestamp for local cleanup");

	std::cout << "  PASS: test_redis_bootstrap_clock_skew_tolerance_and_invalid_ignored" << std::endl;
}

// Test 31: Concurrent Kafka LEAVE during bootstrap prevents stale snapshot resurrection
static void test_redis_bootstrap_race_concurrent_kafka_leave_prevents_resurrection() {
	TestMicroService svc("owprov");
	auto now = Utils::Now();

	// 1. Start bootstrap phase
	svc.SetBootstrapInProgress(true);
	TEST_ASSERT(svc.IsBootstrapInProgress(), "Bootstrap in progress flag set");

	// 2. While bootstrap is running, a Kafka LEAVE message arrives for "owgw-departing-1"
	auto leavePayload = MakePayload("leave", "owgw-departing-1", "owgw",
	                                "https://owgw-internal:17004", "https://owgw.example.com:16004");
	svc.BusMessageReceived("service_events", leavePayload);

	// Verify tombstone was recorded in DepartedDuringBootstrap_
	auto tombstones = svc.GetDepartedDuringBootstrap();
	TEST_ASSERT(tombstones.count("owgw-departing-1") == 1, "Departing instance recorded in tombstone set");

	// 3. The delayed Redis snapshot arrives containing the departing instance AND a healthy instance
	std::vector<Types::MicroServiceMeta> snapshot;
	snapshot.push_back({
		.InstanceId = "owgw-departing-1",
		.Id = 1,
		.Type = "owgw",
		.PrivateEndPoint = "https://owgw-internal:17004",
		.PublicEndPoint = "https://owgw.example.com:16004",
		.AccessKey = "key-gw",
		.Version = "1.0.0",
		.LastUpdate = now - 2
	});
	snapshot.push_back({
		.InstanceId = "owgw-surviving-2",
		.Id = 2,
		.Type = "owgw",
		.PrivateEndPoint = "https://owgw-internal:17004",
		.PublicEndPoint = "https://owgw.example.com:16004",
		.AccessKey = "key-gw",
		.Version = "1.0.0",
		.LastUpdate = now - 1
	});

	MockRedisServer mockRedis(snapshot);
	svc.SetConfig("openwifi.redis.host", "127.0.0.1");
	svc.SetConfigInt("openwifi.redis.port", mockRedis.Port());

	// Apply snapshot merge using production BootstrapFromRedisSnapshot
	svc.BootstrapFromRedisSnapshot();

	// 4. Verify departing instance was NOT resurrected, but surviving instance was added
	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.find("owgw-departing-1") == instances.end(), "Departed instance NOT resurrected by snapshot");
	TEST_ASSERT(instances.find("owgw-surviving-2") != instances.end(), "Surviving instance present");
	TEST_ASSERT(instances.size() == 1, "Only surviving instance in registry");

	// Verify bootstrap state is cleaned up
	TEST_ASSERT(!svc.IsBootstrapInProgress(), "Bootstrap in progress reset to false");
	TEST_ASSERT(svc.GetDepartedDuringBootstrap().empty(), "Tombstone set cleared");

	std::cout << "  PASS: test_redis_bootstrap_race_concurrent_kafka_leave_prevents_resurrection" << std::endl;
}

// Test 32: Newer Kafka events arriving during bootstrap are not overwritten by older snapshot
static void test_redis_bootstrap_race_newer_kafka_event_preserved() {
	TestMicroService svc("owprov");
	auto now = Utils::Now();

	// 1. Live Kafka JOIN arrives before snapshot completes: LastUpdate = now, Version = 2.0.0
	auto joinPayload = MakePayload("join", "owgw-inst-1", "owgw",
	                               "https://owgw-internal:17004", "https://owgw.example.com:16004",
	                               "live-key", "2.0.0");
	svc.BusMessageReceived("service_events", joinPayload);

	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 1, "Instance registered via Kafka");
	auto kafkaTs = instances["owgw-inst-1"].LastUpdate;
	TEST_ASSERT(instances["owgw-inst-1"].Version == "2.0.0", "Version 2.0.0 from Kafka");

	// 2. Snapshot has entry for the same instance with a FUTURE timestamp (clock skew):
	// Even if snapshot has LastUpdate = now + 50, live Kafka state MUST NOT be overwritten!
	std::vector<Types::MicroServiceMeta> snapshot;
	snapshot.push_back({
		.InstanceId = "owgw-inst-1",
		.Id = 1,
		.Type = "owgw",
		.PrivateEndPoint = "https://owgw-internal:17004",
		.PublicEndPoint = "https://owgw.example.com:16004",
		.AccessKey = "old-key",
		.Version = "1.0.0",
		.LastUpdate = now + 50
	});

	MockRedisServer mockRedis(snapshot);
	svc.SetConfig("openwifi.redis.host", "127.0.0.1");
	svc.SetConfigInt("openwifi.redis.port", mockRedis.Port());

	svc.BootstrapFromRedisSnapshot();

	// 3. Verify snapshot did NOT overwrite live Kafka data despite clock skew
	instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances["owgw-inst-1"].Version == "2.0.0", "Newer version preserved from Kafka");
	TEST_ASSERT(instances["owgw-inst-1"].LastUpdate == kafkaTs, "Live Kafka timestamp preserved");
	TEST_ASSERT(instances["owgw-inst-1"].AccessKey == "live-key", "Live access key preserved");

	std::cout << "  PASS: test_redis_bootstrap_race_newer_kafka_event_preserved" << std::endl;
}

// Test 33: Kafka JOIN, KEEP_ALIVE, and LEAVE continue functioning normally after bootstrap
static void test_redis_bootstrap_kafka_events_continue_after_bootstrap() {
	TestMicroService svc("owprov");
	auto now = Utils::Now();

	// 1. Seed registry with owgw-1
	std::vector<Types::MicroServiceMeta> snapshot;
	snapshot.push_back({
		.InstanceId = "owgw-1",
		.Id = 1,
		.Type = "owgw",
		.PrivateEndPoint = "https://owgw-internal:17004",
		.PublicEndPoint = "https://owgw.example.com:16004",
		.AccessKey = "key-gw",
		.Version = "1.0.0",
		.LastUpdate = now - 5
	});
	MockRedisServer mockRedis(snapshot);
	svc.SetConfig("openwifi.redis.host", "127.0.0.1");
	svc.SetConfigInt("openwifi.redis.port", mockRedis.Port());

	svc.BootstrapFromRedisSnapshot();
	TEST_ASSERT(svc.GetServiceInstances("owgw").size() == 1, "Seeded with 1 replica");

	// 2. Kafka JOIN adds owgw-2 sharing the same endpoint
	auto join2 = MakePayload("join", "owgw-2", "owgw",
	                         "https://owgw-internal:17004", "https://owgw.example.com:16004",
	                         "key-gw", "1.0.0");
	svc.BusMessageReceived("service_events", join2);
	TEST_ASSERT(svc.GetServiceInstances("owgw").size() == 2, "Kafka JOIN added second replica");
	TEST_ASSERT(svc.GetServices("owgw").size() == 1, "Shared route preserved");

	// 3. Kafka KEEP_ALIVE refreshes owgw-1
	auto keepalive1 = MakePayload("keep-alive", "owgw-1", "owgw",
	                              "https://owgw-internal:17004", "https://owgw.example.com:16004",
	                              "key-gw", "1.0.0");
	svc.BusMessageReceived("service_events", keepalive1);
	TEST_ASSERT(svc.GetServiceInstances("owgw")["owgw-1"].LastUpdate >= now - 1, "Timestamp refreshed");

	// 4. Kafka LEAVE removes owgw-1; owgw-2 keeps route alive
	auto leave1 = MakePayload("leave", "owgw-1", "owgw",
	                          "https://owgw-internal:17004", "https://owgw.example.com:16004",
	                          "key-gw", "1.0.0");
	svc.BusMessageReceived("service_events", leave1);
	TEST_ASSERT(svc.GetServiceInstances("owgw").size() == 1, "Only owgw-2 remains");
	TEST_ASSERT(svc.GetServices("owgw").size() == 1, "Route still active via surviving replica");

	// 5. Kafka LEAVE removes owgw-2; route cleanly removed
	auto leave2 = MakePayload("leave", "owgw-2", "owgw",
	                          "https://owgw-internal:17004", "https://owgw.example.com:16004",
	                          "key-gw", "1.0.0");
	svc.BusMessageReceived("service_events", leave2);
	TEST_ASSERT(svc.GetServiceInstances("owgw").empty(), "Registry empty");
	TEST_ASSERT(svc.GetServices("owgw").empty(), "Route cleanly removed");

	std::cout << "  PASS: test_redis_bootstrap_kafka_events_continue_after_bootstrap" << std::endl;
}

// Test 34: Redis lifecycle operations degrade gracefully when Redis is disabled or unconfigured
static void test_redis_lifecycle_methods_graceful_when_disabled_or_unavailable() {
	TestMicroService svc("owprov");

	// In test environment, Redis host is unconfigured or disabled.
	// All operations must be safe no-ops and never throw.
	try {
		svc.BootstrapFromRedisSnapshot();
		svc.RefreshRedisRegistration();
		svc.DeleteRedisRegistration();
	} catch (const std::exception &e) {
		TEST_ASSERT(false, std::string("Redis lifecycle method threw exception: ") + e.what());
	} catch (...) {
		TEST_ASSERT(false, "Redis lifecycle method threw unknown exception");
	}

	// Direct ServiceRegistry calls with unreachable port should log warnings and return false / empty
	bool writeRes = ServiceRegistry::WriteRegistration("127.0.0.1", 59999, "", 0, 50, {
		.InstanceId = "test-inst",
		.Id = 1,
		.Type = "owprov",
		.PrivateEndPoint = "https://localhost:17005",
		.PublicEndPoint = "https://localhost:16005",
		.AccessKey = "testkey",
		.Version = "1.0.0",
		.LastUpdate = Utils::Now()
	}, 60);
	TEST_ASSERT(!writeRes, "WriteRegistration returns false on unreachable Redis");

	bool delRes = ServiceRegistry::DeleteRegistration("127.0.0.1", 59999, "", 0, 50, "owprov", "test-inst");
	TEST_ASSERT(!delRes, "DeleteRegistration returns false on unreachable Redis");

	auto loaded = ServiceRegistry::LoadAll("127.0.0.1", 59999, "", 0, 50);
	TEST_ASSERT(loaded.empty(), "LoadAll returns empty vector on unreachable Redis");

	std::atomic_bool cancelSignal = true;
	auto cancelledLoad = ServiceRegistry::LoadAll("127.0.0.1", 59999, "", 0, 50, &cancelSignal);
	TEST_ASSERT(cancelledLoad.empty(), "LoadAll with CancelSignal returns empty immediately");

	std::cout << "  PASS: test_redis_lifecycle_methods_graceful_when_disabled_or_unavailable" << std::endl;
}

// Test 35: Overlapping rolling restarts produce distinct Redis keys and do not collide
static void test_redis_overlapping_restarts_isolated_keys() {
	std::string oldUuid = "aaaa-1111-uuid";
	std::string newUuid = "bbbb-2222-uuid";

	auto oldKey = ServiceRegistry::MakeKey("owprov", oldUuid);
	auto newKey = ServiceRegistry::MakeKey("owprov", newUuid);

	TEST_ASSERT(oldKey != newKey, "Overlapping replicas produce distinct Redis keys");
	TEST_ASSERT(oldKey == "service-registry:owprov:aaaa-1111-uuid", "Old key format correct");
	TEST_ASSERT(newKey == "service-registry:owprov:bbbb-2222-uuid", "New key format correct");

	auto parsedOld = ServiceRegistry::ParseKey(oldKey);
	auto parsedNew = ServiceRegistry::ParseKey(newKey);
	TEST_ASSERT(parsedOld.has_value() && parsedNew.has_value(), "Both keys parse successfully");
	TEST_ASSERT(parsedOld->second == oldUuid, "Old key instance ID matches");
	TEST_ASSERT(parsedNew->second == newUuid, "New key instance ID matches");

	std::cout << "  PASS: test_redis_overlapping_restarts_isolated_keys" << std::endl;
}

// Test 36: Bootstrap wait loop terminates immediately upon shutdown cancellation signal
static void test_redis_bootstrap_shutdown_cancellation() {
	// 1. Pre-set shutdown signal aborts ScheduleRedisBootstrap immediately without entering wait loop
	{
		TestMicroService svc("owprov");
		svc.BootstrapShutdown_ = true;
		auto start = std::chrono::steady_clock::now();
		svc.ScheduleRedisBootstrap();
		auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - start).count();

		TEST_ASSERT(elapsedMs < 100, "ScheduleRedisBootstrap with BootstrapShutdown_ must return immediately");
		TEST_ASSERT(!svc.BootstrapInProgress_, "BootstrapInProgress_ must be false after cancelled bootstrap");
		TEST_ASSERT(!svc.RedisBootstrapDone_, "RedisBootstrapDone_ must NOT be true when cancelled, preserving ability to bootstrap later");
	}

	// 2. StopSubSystemServers called while a real ScheduleRedisBootstrap() worker is active
	//    in BootstrapThread_ signals BootstrapShutdown_, aborts the 5s Kafka wait loop,
	//    cancels the bootstrap, and joins the thread cleanly without hanging.
	{
		TestMicroService svc("owprov");
		svc.SetConfigBool("openwifi.kafka.enable", true);
		svc.SetConfigInt("openwifi.service.bootstrap.kafka_wait_ms", 5000);

		// Prepare a snapshot in MockRedisServer to verify snapshot load is skipped on cancellation
		std::vector<Types::MicroServiceMeta> snapshot;
		snapshot.push_back({
			.InstanceId = "owgw-cancelled-1",
			.Id = 1,
			.Type = "owgw",
			.PrivateEndPoint = "https://owgw-internal:17004",
			.PublicEndPoint = "https://owgw.example.com:16004",
			.AccessKey = "key-cancel",
			.Version = "1.0.0",
			.LastUpdate = Utils::Now()
		});
		MockRedisServer mockRedis(snapshot);
		svc.SetConfig("openwifi.redis.host", "127.0.0.1");
		svc.SetConfigInt("openwifi.redis.port", mockRedis.Port());

		// Enable Kafka with unassigned broadcast consumer and long wait timeout
		KafkaManager()->KafkaEnabled_ = true;
		KafkaManager()->BroadcastConsumer().Running_ = true;
		KafkaManager()->BroadcastConsumer().Assigned_ = false;

		svc.BootstrapShutdown_ = false;
		svc.BootstrapInProgress_ = false;
		svc.RedisBootstrapDone_ = false;

		auto start = std::chrono::steady_clock::now();

		// Spawn real production bootstrap worker into BootstrapThread_
		svc.BootstrapThread_ = std::thread([&svc]() {
			try {
				svc.ScheduleRedisBootstrap();
			} catch (...) {
			}
		});

		// Wait until ScheduleRedisBootstrap has started and entered the Kafka wait loop
		auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		while (!svc.IsBootstrapInProgress() &&
		       std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		TEST_ASSERT(svc.IsBootstrapInProgress(),
		            "Bootstrap worker must enter in-progress state");

		// Brief pause to ensure the worker is blocked in WaitForPartitionAssignment
		std::this_thread::sleep_for(std::chrono::milliseconds(20));

		// Invoke production shutdown sequence while the real bootstrap worker is active
		svc.StopSubSystemServers();

		auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - start).count();

		// Reset KafkaManager state
		KafkaManager()->KafkaEnabled_ = false;
		KafkaManager()->BroadcastConsumer().Running_ = false;
		KafkaManager()->BroadcastConsumer().Assigned_ = false;

		// Verify production shutdown contract:
		// - BootstrapThread_ must be joined by StopSubSystemServers
		// - In-progress and done flags must be reset
		// - Wait loop must have aborted early (< 1000ms instead of 5000ms timeout)
		// - Snapshot must NOT have been loaded into registry
		TEST_ASSERT(!svc.BootstrapThread_.joinable(),
		            "BootstrapThread_ must be joined by StopSubSystemServers");
		TEST_ASSERT(!svc.IsBootstrapInProgress(),
		            "BootstrapInProgress_ must be reset after StopSubSystemServers");
		TEST_ASSERT(!svc.RedisBootstrapDone_,
		            "RedisBootstrapDone_ must be reset after StopSubSystemServers");
		TEST_ASSERT(elapsedMs < 1000,
		            "StopSubSystemServers must abort 5s wait loop and join cleanly (< 1000ms)");
		TEST_ASSERT(svc.GetServiceInstances("owgw").empty(),
		            "Cancelled bootstrap must not populate service registry from Redis");
	}

	std::cout << "  PASS: test_redis_bootstrap_shutdown_cancellation" << std::endl;
}

// Test 37: Kafka partition assignment timeout does not block bootstrap; proceeds to load Redis
static void test_redis_bootstrap_kafka_timeout_fallback_to_redis() {
	TestMicroService svc("owprov");
	auto now = Utils::Now();

	// 1. Prepare Redis snapshot in MockRedisServer
	std::vector<Types::MicroServiceMeta> snapshot;
	snapshot.push_back({
		.InstanceId = "owgw-fallback-1",
		.Id = 1,
		.Type = "owgw",
		.PrivateEndPoint = "https://owgw-internal:17004",
		.PublicEndPoint = "https://owgw.example.com:16004",
		.AccessKey = "key-fb",
		.Version = "1.0.0",
		.LastUpdate = now - 5
	});

	MockRedisServer mockRedis(snapshot);
	svc.SetConfig("openwifi.redis.host", "127.0.0.1");
	svc.SetConfigInt("openwifi.redis.port", mockRedis.Port());

	// 2. Enable Kafka with unassigned BroadcastConsumer and short wait timeout (100ms)
	svc.SetConfigBool("openwifi.kafka.enable", true);
	svc.SetConfigInt("openwifi.service.bootstrap.kafka_wait_ms", 100);

	KafkaManager()->KafkaEnabled_ = true;
	KafkaManager()->BroadcastConsumer().Running_ = true;
	KafkaManager()->BroadcastConsumer().Assigned_ = false;

	svc.BootstrapShutdown_ = false;
	svc.BootstrapInProgress_ = false;
	svc.RedisBootstrapDone_ = false;

	auto start = std::chrono::steady_clock::now();
	svc.ScheduleRedisBootstrap();
	auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - start).count();

	// Reset KafkaManager state
	KafkaManager()->KafkaEnabled_ = false;
	KafkaManager()->BroadcastConsumer().Running_ = false;
	KafkaManager()->BroadcastConsumer().Assigned_ = false;

	// Must wait approximately 100ms for Kafka partition assignment before timing out and falling back
	TEST_ASSERT(elapsedMs >= 80, "Must wait for Kafka partition assignment timeout (>= 80ms)");
	TEST_ASSERT(elapsedMs < 1000, "ScheduleRedisBootstrap must not block indefinitely (< 1000ms)");
	TEST_ASSERT(!svc.BootstrapInProgress_, "BootstrapInProgress_ must be false after completion");
	TEST_ASSERT(svc.RedisBootstrapDone_, "RedisBootstrapDone_ must be marked true after fallback");

	// Verify snapshot from MockRedisServer was loaded into registry after fallback
	auto instances = svc.GetServiceInstances("owgw");
	TEST_ASSERT(instances.size() == 1, "Snapshot instance loaded into registry after fallback");
	TEST_ASSERT(instances.find("owgw-fallback-1") != instances.end(), "owgw-fallback-1 present");

	std::cout << "  PASS: test_redis_bootstrap_kafka_timeout_fallback_to_redis" << std::endl;
}

// Test 38: Unreachable Redis does not disrupt Kafka event submission
//
// Verifies the isolation contract required by issue #112:
//   - RefreshRedisRegistration() and DeleteRedisRegistration() degrade gracefully
//     without throwing when Redis is unavailable.
//   - KafkaManager::PostMessage() still submits EVENT_JOIN, EVENT_KEEP_ALIVE, and
//     EVENT_LEAVE to the producer queue even when Redis is unavailable.
//
// Strategy: enable Kafka (so PostMessage gates open) but do NOT start the producer
// worker thread. The Poco::NotificationQueue in KafkaProducer::ProducerThr_ then
// acts as an in-process spy: Produce() enqueues synchronously without any real
// broker connection. We drive the EventBusManager::run() lifecycle sequence inline,
// then drain Queue_ and assert all 3 event submissions arrived.
static void test_redis_failure_isolation_preserves_kafka_events() {
	TestMicroService svc("owprov");
	svc.SetConfig("openwifi.redis.host", "127.0.0.1");
	svc.SetConfigInt("openwifi.redis.port", 59999); // Unreachable port
	svc.SetConfigInt("openwifi.redis.timeout", 50);

	// Enable Kafka so PostMessage routes to ProducerThr_.Produce().
	// Do NOT start the producer worker thread — Queue_ remains as our spy.
	KafkaManager()->KafkaEnabled_ = true;
	KafkaManager()->ProducerThr_.Running_ = false;
	KafkaManager()->ProducerThr_.Queue_.clear();

	// Drive the EventBusManager::run() event lifecycle inline.
	// All three Redis calls degrade gracefully (connection refused, logged only).
	// All three KafkaManager::PostMessage calls must still enqueue to the producer queue.
	//
	//   EventBusManager::run() start:  RefreshRedisRegistration() + PostMessage(EVENT_JOIN)
	//   EventBusManager::run() loop:   RefreshRedisRegistration() + PostMessage(EVENT_KEEP_ALIVE)
	//   EventBusManager::run() exit:   DeleteRedisRegistration()  + PostMessage(EVENT_LEAVE)
	{
		svc.RefreshRedisRegistration();
		auto msg = MicroServiceMakeSystemEventMessage(KafkaTopics::ServiceEvents::EVENT_JOIN);
		KafkaManager()->PostMessage(KafkaTopics::SERVICE_EVENTS,
		                            MicroServicePrivateEndPoint(), msg, false);
	}
	{
		svc.RefreshRedisRegistration();
		auto msg = MicroServiceMakeSystemEventMessage(KafkaTopics::ServiceEvents::EVENT_KEEP_ALIVE);
		KafkaManager()->PostMessage(KafkaTopics::SERVICE_EVENTS,
		                            MicroServicePrivateEndPoint(), msg, false);
	}
	{
		svc.DeleteRedisRegistration();
		auto msg = MicroServiceMakeSystemEventMessage(KafkaTopics::ServiceEvents::EVENT_LEAVE);
		KafkaManager()->PostMessage(KafkaTopics::SERVICE_EVENTS,
		                            MicroServicePrivateEndPoint(), msg, false);
	}

	// Drain the producer queue and collect every submitted notification
	std::vector<std::string> submitted;
	while (KafkaManager()->ProducerThr_.Queue_.size() > 0) {
		Poco::AutoPtr<Poco::Notification> note(
			KafkaManager()->ProducerThr_.Queue_.dequeueNotification());
		if (auto km = dynamic_cast<KafkaMessage *>(note.get())) {
			submitted.push_back(km->Payload());
		}
	}

	// Reset KafkaManager spy state
	KafkaManager()->KafkaEnabled_ = false;
	KafkaManager()->ProducerThr_.Queue_.clear();

	// Assert all 3 Kafka events were actually submitted via PostMessage even though Redis was down
	TEST_ASSERT(submitted.size() == 3,
	            "Exactly 3 Kafka messages must be submitted via PostMessage when Redis is unavailable");

	bool hasJoin = false, hasKeepAlive = false, hasLeave = false;
	for (const auto &payload : submitted) {
		if (payload.find("keep-alive") != std::string::npos) {
			hasKeepAlive = true;
		} else if (payload.find("leave") != std::string::npos) {
			hasLeave = true;
		} else if (payload.find("join") != std::string::npos) {
			hasJoin = true;
		}
	}
	TEST_ASSERT(hasJoin,
	            "EVENT_JOIN submitted via KafkaManager::PostMessage when Redis was unavailable");
	TEST_ASSERT(hasKeepAlive,
	            "EVENT_KEEP_ALIVE submitted via KafkaManager::PostMessage when Redis was unavailable");
	TEST_ASSERT(hasLeave,
	            "EVENT_LEAVE submitted via KafkaManager::PostMessage when Redis was unavailable");

	std::cout << "  PASS: test_redis_failure_isolation_preserves_kafka_events" << std::endl;
}

// Test 39: Service-registry TTL defaults to 60s independently of application cache TTL
static void test_redis_service_registry_ttl_independent_of_cache_ttl() {
	MockRedisServer mockRedis;
	TestMicroService svc("owprov");
	svc.SetConfig("openwifi.redis.host", "127.0.0.1");
	svc.SetConfigInt("openwifi.redis.port", mockRedis.Port());

	std::string key = ServiceRegistry::MakeKey("owprov", svc.InstanceId());

	// Case 1: openwifi.redis.cache.ttl is configured to 300s, but
	// openwifi.redis.service_registry.ttl is absent (missing).
	// RefreshRedisRegistration must use the 60s service-registry default,
	// NOT inherit the 300s application cache TTL.
	svc.SetConfigInt("openwifi.redis.cache.ttl", 300);
	svc.RemoveConfig("openwifi.redis.service_registry.ttl");

	svc.RefreshRedisRegistration();

	TEST_ASSERT(mockRedis.LastSetTTL(key) == 60,
	            "Missing service_registry.ttl must default to 60s, independent of openwifi.redis.cache.ttl");

	// Case 2: When openwifi.redis.service_registry.ttl is explicitly set, it is respected.
	svc.SetConfigInt("openwifi.redis.service_registry.ttl", 120);
	svc.RefreshRedisRegistration();

	TEST_ASSERT(mockRedis.LastSetTTL(key) == 120,
	            "Explicit openwifi.redis.service_registry.ttl (120s) must be respected");

	// Case 3: When openwifi.redis.service_registry.ttl is configured to an unsafe value (< 20s),
	// it falls back to the safe default 60s.
	svc.SetConfigInt("openwifi.redis.service_registry.ttl", 15);
	svc.RefreshRedisRegistration();
	TEST_ASSERT(mockRedis.LastSetTTL(key) == 60,
	            "Unsafe service_registry.ttl (< 20s) must fall back to 60s default");

	std::cout << "  PASS: test_redis_service_registry_ttl_independent_of_cache_ttl" << std::endl;
}

// Test 40: LoadAll distinguishes Redis command failures from invalid snapshot data
static void test_redis_snapshot_distinguishes_redis_failures_from_invalid_data() {
	// Case 1: Redis command failure on GET marks snapshot as incomplete
	{
		std::vector<Types::MicroServiceMeta> snapshot = {
			{
				.InstanceId = "owsec-inst-1",
				.Id = 1,
				.Type = "owsec",
				.PrivateEndPoint = "https://owsec-internal:17001",
				.PublicEndPoint = "https://owsec.example.com:16001",
				.AccessKey = "key1",
				.Version = "1.0.0",
				.LastUpdate = Utils::Now()
			}
		};
		MockRedisServer mockRedis(snapshot);
		mockRedis.FailOnGet(true, "ERR command execution failed");

		bool incomplete = false;
		auto loaded = ServiceRegistry::LoadAll("127.0.0.1", mockRedis.Port(), "", 0, 500, nullptr, &incomplete);

		TEST_ASSERT(incomplete, "LoadAll must set IncompleteSnapshot=true when Redis GET command fails");
		TEST_ASSERT(loaded.empty(), "No entries should be successfully loaded when Redis GET fails");
	}

	// Case 2: Malformed or invalid JSON entries are skipped WITHOUT marking snapshot incomplete
	{
		std::vector<Types::MicroServiceMeta> snapshot = {
			{
				.InstanceId = "owsec-inst-valid",
				.Id = 1,
				.Type = "owsec",
				.PrivateEndPoint = "https://owsec-internal:17001",
				.PublicEndPoint = "https://owsec.example.com:16001",
				.AccessKey = "key-valid",
				.Version = "1.0.0",
				.LastUpdate = Utils::Now()
			}
		};
		MockRedisServer mockRedis(snapshot);

		// Insert a malformed JSON record
		mockRedis.Set("service-registry:owgw:corrupted-inst", "{ not valid json at all }");
		// Insert an incomplete record missing required fields
		mockRedis.Set("service-registry:owfms:incomplete-inst", "{\"instanceId\":\"incomplete-inst\"}");

		bool incomplete = false;
		auto loaded = ServiceRegistry::LoadAll("127.0.0.1", mockRedis.Port(), "", 0, 500, nullptr, &incomplete);

		TEST_ASSERT(!incomplete, "LoadAll must NOT set IncompleteSnapshot=true for invalid or malformed data records");
		TEST_ASSERT(loaded.size() == 1, "LoadAll must successfully load the valid entry while skipping malformed records");
		TEST_ASSERT(loaded[0].InstanceId == "owsec-inst-valid", "Loaded entry must match valid record");
	}

	// Case 3: Network/connect failure also marks snapshot as incomplete
	{
		bool incomplete = false;
		auto loaded = ServiceRegistry::LoadAll("127.0.0.1", 59999, "", 0, 50, nullptr, &incomplete);
		TEST_ASSERT(incomplete, "LoadAll must set IncompleteSnapshot=true on unreachable Redis");
		TEST_ASSERT(loaded.empty(), "LoadAll returns empty on unreachable Redis");
	}

	// Case 4: First GET succeeds, later GET fails -> Result is partial and IncompleteSnapshot == true
	{
		std::vector<Types::MicroServiceMeta> snapshot = {
			{
				.InstanceId = "owsec-inst-first",
				.Id = 1,
				.Type = "owsec",
				.PrivateEndPoint = "https://owsec-internal:17001",
				.PublicEndPoint = "https://owsec.example.com:16001",
				.AccessKey = "key1",
				.Version = "1.0.0",
				.LastUpdate = Utils::Now()
			},
			{
				.InstanceId = "owsec-inst-second",
				.Id = 2,
				.Type = "owsec",
				.PrivateEndPoint = "https://owsec-internal:17002",
				.PublicEndPoint = "https://owsec.example.com:16002",
				.AccessKey = "key2",
				.Version = "1.0.0",
				.LastUpdate = Utils::Now()
			}
		};
		MockRedisServer mockRedis(snapshot);
		// Allow first GET to succeed, fail on second GET
		mockRedis.FailOnGetAfter(1, "ERR redis command failure on second GET");

		bool incomplete = false;
		auto loaded = ServiceRegistry::LoadAll("127.0.0.1", mockRedis.Port(), "", 0, 500, nullptr, &incomplete);

		TEST_ASSERT(incomplete, "LoadAll must set IncompleteSnapshot=true when a later GET fails");
		TEST_ASSERT(loaded.size() == 1, "LoadAll must return partial snapshot containing entries loaded before failure");
		TEST_ASSERT(loaded[0].InstanceId == "owsec-inst-first" || loaded[0].InstanceId == "owsec-inst-second",
		            "Partial entry must be one of the snapshot items");
	}

	// Case 5: Malformed SCAN reply marks snapshot as incomplete
	{
		std::vector<Types::MicroServiceMeta> snapshot = {
			{
				.InstanceId = "owsec-inst-scan",
				.Id = 1,
				.Type = "owsec",
				.PrivateEndPoint = "https://owsec-internal:17001",
				.PublicEndPoint = "https://owsec.example.com:16001",
				.AccessKey = "key1",
				.Version = "1.0.0",
				.LastUpdate = Utils::Now()
			}
		};
		MockRedisServer mockRedis(snapshot);
		mockRedis.SetMalformedScan(true);

		bool incomplete = false;
		auto loaded = ServiceRegistry::LoadAll("127.0.0.1", mockRedis.Port(), "", 0, 500, nullptr, &incomplete);

		TEST_ASSERT(incomplete, "LoadAll must set IncompleteSnapshot=true on malformed SCAN reply");
		TEST_ASSERT(loaded.empty(), "LoadAll must return empty on malformed SCAN reply");
	}

	std::cout << "  PASS: test_redis_snapshot_distinguishes_redis_failures_from_invalid_data" << std::endl;
}

// Test 41: Multi-page SCAN with intermediate pages and cancellation
static void test_redis_snapshot_multipage_scan_and_intermediate_pages() {
	std::vector<Types::MicroServiceMeta> snapshot = {
		{
			.InstanceId = "owgw-page-1",
			.Id = 1,
			.Type = "owgw",
			.PrivateEndPoint = "https://owgw-internal:17004",
			.PublicEndPoint = "https://owgw.example.com:16004",
			.AccessKey = "key1",
			.Version = "1.0.0",
			.LastUpdate = Utils::Now()
		},
		{
			.InstanceId = "owgw-page-2",
			.Id = 2,
			.Type = "owgw",
			.PrivateEndPoint = "https://owgw-internal:17004",
			.PublicEndPoint = "https://owgw.example.com:16004",
			.AccessKey = "key2",
			.Version = "1.0.0",
			.LastUpdate = Utils::Now()
		},
		{
			.InstanceId = "owsec-page-3",
			.Id = 3,
			.Type = "owsec",
			.PrivateEndPoint = "https://owsec-internal:17001",
			.PublicEndPoint = "https://owsec.example.com:16001",
			.AccessKey = "key3",
			.Version = "1.0.0",
			.LastUpdate = Utils::Now()
		}
	};

	// Case 1: Multi-page SCAN traversal across 3 batches (1 key per page)
	{
		MockRedisServer mockRedis(snapshot);
		mockRedis.SetScanPageSize(1); // 1 key per batch, traversing non-zero cursors until 0

		bool incomplete = false;
		auto loaded = ServiceRegistry::LoadAll("127.0.0.1", mockRedis.Port(), "", 0, 500, nullptr, &incomplete);

		TEST_ASSERT(!incomplete, "Multi-page SCAN should complete without marking incomplete");
		TEST_ASSERT(loaded.size() == 3, "Multi-page SCAN must load all 3 entries across pages");
	}

	// Case 2: Intermediate empty SCAN page (cursor != 0 with empty key list)
	{
		MockRedisServer mockRedis(snapshot);
		mockRedis.SetScanPageSize(0);
		mockRedis.SetEmptyIntermediateScanPage(true); // page 1 returns cursor "42" with 0 keys, page 2 returns all keys

		bool incomplete = false;
		auto loaded = ServiceRegistry::LoadAll("127.0.0.1", mockRedis.Port(), "", 0, 500, nullptr, &incomplete);

		TEST_ASSERT(!incomplete, "Empty intermediate page should not mark snapshot incomplete");
		TEST_ASSERT(loaded.size() == 3, "All entries loaded after traversing empty intermediate page");
	}

	// Case 3: Cancellation after processing the first batch refrains from issuing subsequent SCAN requests
	{
		MockRedisServer mockRedis(snapshot);
		mockRedis.SetScanPageSize(1); // 1 key per batch, across 3 batches

		std::atomic_bool cancelSignal = false;
		// Cancel during GET of the first page's entry so cancellation is set
		// after the first page is processed, before the next SCAN request begins.
		mockRedis.SetHookOnGet([&cancelSignal](const std::string &/*key*/) {
			cancelSignal = true;
		});

		bool incomplete = false;
		auto loaded = ServiceRegistry::LoadAll("127.0.0.1", mockRedis.Port(), "", 0, 500, &cancelSignal, &incomplete);

		TEST_ASSERT(loaded.size() == 1, "Only first batch should be loaded when cancellation occurs before second SCAN");
		TEST_ASSERT(mockRedis.ScanRequestCount() == 1, "Loader must refrain from sending subsequent SCAN requests after cancellation");
	}

	std::cout << "  PASS: test_redis_snapshot_multipage_scan_and_intermediate_pages" << std::endl;
}

int main() {
	std::cout << "=== Running Service Discovery Framework Tests ===" << std::endl;

	test_multi_instance_same_endpoint_registration();
	test_idempotent_join_and_keepalive();
	test_independent_leave_preserves_routing();
	test_all_instances_leave_removes_route();
	test_rolling_restart_overlap();
	test_self_event_ignored();
	test_legacy_peer_compatibility();
	test_get_private_endpoint_service_key();
	test_make_system_event_message_canonical_identity();
	test_partial_keepalive_preserves_credentials();
	test_empty_instance_id_rejected_preserves_replicas();
	test_uuid_id_and_numeric_id_no_exceptions();
	test_zombie_sweep_pruning();
	test_empty_endpoint_fields_rejected_no_empty_group();
	test_leave_and_rejoin_lifecycle();
	test_logical_endpoints_efficient_lookup();
	test_peer_discovery_consumer_preserves_shared_route_on_replica_leave();
	test_self_event_detection_uses_instance_identity();
	test_legacy_peer_vs_upgraded_peer_migration_behavior();
	test_distinct_endpoints_same_service_type();
	test_backward_clock_adjustment_safety();
	test_get_services_preserves_distinct_types_sharing_endpoint();
	test_malformed_event_does_not_bypass_stale_cleanup();
	test_legacy_peers_distinct_endpoints_same_numeric_id();
	test_uuid_in_id_field_lifecycle();
	test_production_dual_identity_wire_format_lifecycle();
	test_redis_service_registry_key_helpers();
	test_redis_service_registry_serialization_deserialization();
	test_redis_bootstrap_snapshot_seeding();
	test_redis_bootstrap_clock_skew_tolerance_and_invalid_ignored();
	test_redis_bootstrap_race_concurrent_kafka_leave_prevents_resurrection();
	test_redis_bootstrap_race_newer_kafka_event_preserved();
	test_redis_bootstrap_kafka_events_continue_after_bootstrap();
	test_redis_lifecycle_methods_graceful_when_disabled_or_unavailable();
	test_redis_overlapping_restarts_isolated_keys();
	test_redis_bootstrap_shutdown_cancellation();
	test_redis_bootstrap_kafka_timeout_fallback_to_redis();
	test_redis_failure_isolation_preserves_kafka_events();
	test_redis_service_registry_ttl_independent_of_cache_ttl();
	test_redis_snapshot_distinguishes_redis_failures_from_invalid_data();
	test_redis_snapshot_multipage_scan_and_intermediate_pages();

	std::cout << "=== All Service Discovery Tests PASSED! ===" << std::endl;
	return 0;
}

