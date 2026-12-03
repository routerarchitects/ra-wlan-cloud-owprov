/*
 * SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
 * Copyright (c) 2025 Infernet Systems Pvt Ltd
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Poco/JSON/Array.h"
#include "Poco/JSON/Object.h"
#include "Poco/JSON/Parser.h"
#include "Poco/Net/SocketAddress.h"
#include "Poco/Net/StreamSocket.h"
#include "fmt/format.h"

#ifdef USE_POCO_REDIS
#include "Poco/Redis/Array.h"
#include "Poco/Redis/Client.h"
#include "Poco/Redis/Type.h"
#endif

#include "framework/OpenAPIRequests.h"
#include "framework/SubSystemServer.h"
#include "DeviceTypeCache.h"

#define TEST_ASSERT(cond, msg)                                                                   \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            std::cerr << "TEST FAILURE [" << __FILE__ << ":" << __LINE__ << "]: " << msg        \
                      << std::endl;                                                              \
            std::exit(1);                                                                        \
        }                                                                                        \
    } while (0)

namespace OpenWifi {

static std::map<std::string, std::string> g_TestConfig;

std::string MicroServiceConfigGetString(const std::string &Key, const std::string &DefaultValue) {
    auto it = g_TestConfig.find(Key);
    return it != g_TestConfig.end() ? it->second : DefaultValue;
}

uint64_t MicroServiceConfigGetInt(const std::string &Key, uint64_t DefaultValue) {
    auto it = g_TestConfig.find(Key);
    if (it != g_TestConfig.end()) {
        try { return std::stoull(it->second); } catch (...) {}
    }
    return DefaultValue;
}

bool MicroServiceConfigGetBool(const std::string &Key, bool DefaultValue) {
    auto it = g_TestConfig.find(Key);
    if (it == g_TestConfig.end()) return DefaultValue;
    return it->second == "true" || it->second == "1";
}

SubSystemServer::SubSystemServer(const std::string &Name, const std::string &LoggingPrefix,
                                 const std::string &SubSystemConfigPrefix)
    : Name_(Name), LoggerPrefix_(LoggingPrefix), SubSystemConfigPrefix_(SubSystemConfigPrefix) {
    Logger_ = std::make_unique<LoggerWrapper>(
        Poco::Logger::create(LoggerPrefix_, Poco::Logger::root().getChannel(), Poco::Logger::root().getLevel()));
}

void SubSystemServer::initialize([[maybe_unused]] Poco::Util::Application &self) {}

struct MockOwfmsState {
    std::mutex mtx;
    Poco::Net::HTTPServerResponse::HTTPStatus status = Poco::Net::HTTPResponse::HTTP_OK;
    std::string body = R"({"deviceTypes":["asus_rt-ax53u","EdgeCore_EAP101"]})";
    int delayMs = 0;
    std::atomic<int> callCount{0};
    std::function<void()> onRequest;

    void Reset(Poco::Net::HTTPServerResponse::HTTPStatus s = Poco::Net::HTTPResponse::HTTP_OK,
               std::string b = R"({"deviceTypes":["asus_rt-ax53u","EdgeCore_EAP101"]})",
               int dMs = 0) {
        std::lock_guard<std::mutex> lk(mtx);
        status = s;
        body = std::move(b);
        delayMs = dMs;
        callCount.store(0);
        onRequest = nullptr;
    }
};

static MockOwfmsState g_MockOwfms;

Poco::Net::HTTPServerResponse::HTTPStatus
OpenAPIRequestGet::Do(Poco::JSON::Object::Ptr &ResponseObject, [[maybe_unused]] const std::string &BearerToken) {
    g_MockOwfms.callCount.fetch_add(1);
    Poco::Net::HTTPServerResponse::HTTPStatus status;
    std::string body;
    int delayMs;
    std::function<void()> hook;
    {
        std::lock_guard<std::mutex> lk(g_MockOwfms.mtx);
        status = g_MockOwfms.status;
        body = g_MockOwfms.body;
        delayMs = g_MockOwfms.delayMs;
        hook = g_MockOwfms.onRequest;
    }
    if (hook) hook();
    if (delayMs > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    }
    if (status == Poco::Net::HTTPResponse::HTTP_OK && !body.empty()) {
        Poco::JSON::Parser parser;
        ResponseObject = parser.parse(body).extract<Poco::JSON::Object::Ptr>();
    }
    return status;
}

} // namespace OpenWifi

using namespace OpenWifi;

namespace {

struct MockRestHandler {
    bool badRequestCalled = false;
    bool serviceUnavailableCalled = false;
    int badRequestErrNum = 0;
    std::string serviceUnavailableExtra;

    void BadRequest(const RESTAPI::Errors::msg &E, [[maybe_unused]] const std::string &Extra = "") {
        badRequestCalled = true;
        badRequestErrNum = static_cast<int>(E.err_num);
    }

    void ServiceUnavailable([[maybe_unused]] const RESTAPI::Errors::msg &E, const std::string &Extra = "") {
        serviceUnavailableCalled = true;
        serviceUnavailableExtra = Extra;
    }
};

std::string GetTestRedisHost() {
    if (const char *envHost = std::getenv("TEST_REDIS_HOST")) {
        if (*envHost) return envHost;
    }
    return "127.0.0.1";
}

bool IsStrictRedisMode() {
    if (const char *envStrict = std::getenv("REQUIRE_REDIS_TESTS")) {
        std::string s(envStrict);
        return (s == "1" || s == "true" || s == "TRUE" || s == "yes");
    }
    return false;
}

bool TryPingRedis(int port) {
    try {
        Poco::Net::StreamSocket sock;
        sock.connect(Poco::Net::SocketAddress(GetTestRedisHost(), port), Poco::Timespan(500 * 1000LL));
        sock.sendBytes("*1\r\n$4\r\nPING\r\n", 14);
        char buf[64]{};
        sock.setReceiveTimeout(Poco::Timespan(500 * 1000LL));
        int n = sock.receiveBytes(buf, sizeof(buf) - 1);
        return n > 0 && std::string(buf, n).find("PONG") != std::string::npos;
    } catch (...) {
        return false;
    }
}

int DetectRedisPort() {
    if (const char *envPort = std::getenv("TEST_REDIS_PORT")) {
        int p = std::atoi(envPort);
        if (p > 0 && TryPingRedis(p)) return p;
    }
    if (IsStrictRedisMode()) {
        std::cerr << "FATAL: REQUIRE_REDIS_TESTS=1 is set, but TEST_REDIS_PORT is not set or Redis is unreachable." << std::endl;
        std::exit(1);
    }
    return 0;
}

static constexpr int TEST_REDIS_DB = 15;

void ConfigureTestRedis(bool enabled, int port) {
    g_TestConfig.clear();
    g_TestConfig["openwifi.redis.enable"] = enabled ? "true" : "false";
    g_TestConfig["openwifi.redis.host"] = GetTestRedisHost();
    g_TestConfig["openwifi.redis.port"] = std::to_string(port);
    g_TestConfig["openwifi.redis.db"] = std::to_string(TEST_REDIS_DB);
    g_TestConfig["openwifi.redis.timeout"] = "2000";
}

#ifdef USE_POCO_REDIS
void SelectTestDb(Poco::Redis::Client &client) {
    Poco::Redis::Array sel;
    sel << "SELECT" << std::to_string(TEST_REDIS_DB);
    client.execute<std::string>(sel);
}

void CleanupDeviceTypeKeys(int port) {
    Poco::Redis::Client client(GetTestRedisHost(), port);
    SelectTestDb(client);
    Poco::Redis::Array cmd;
    cmd << "DEL" << DeviceTypeCache::REDIS_KEY << DeviceTypeCache::REDIS_LOCK_KEY;
    client.execute<Poco::Int64>(cmd);
}

int64_t GetRedisGetCommandCount(int port) {
    Poco::Redis::Client client(GetTestRedisHost(), port);
    SelectTestDb(client);
    Poco::Redis::Array cmd;
    cmd << "INFO" << "commandstats";
    auto reply = client.execute<Poco::Redis::BulkString>(cmd);
    if (reply.isNull()) return 0;
    const std::string &info = reply.value();
    const std::string needle = "cmdstat_get:calls=";
    auto pos = info.find(needle);
    if (pos == std::string::npos) return 0;
    pos += needle.size();
    auto end = info.find(',', pos);
    return std::stoll(info.substr(pos, end - pos));
}
#endif

void test_wildcard_empty_and_validation_result_mapping() {
    std::cout << "[Test] test_wildcard_empty_and_validation_result_mapping..." << std::endl;
    ConfigureTestRedis(false, 6379);
    g_MockOwfms.Reset(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR, "");
    DeviceTypeCache()->Start();

    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("") == ValidationResult::Invalid,
                "Empty deviceType must return Invalid");
    TEST_ASSERT(DeviceTypeCache()->AreAcceptableDeviceTypes({}) == ValidationResult::Invalid,
                "Empty deviceTypes list must return Invalid");
    TEST_ASSERT(DeviceTypeCache()->AreAcceptableDeviceTypes({"*"}, true) == ValidationResult::Valid,
                "Wildcard '*' with WildCardAllowed=true must return Valid without Redis/OWFMS");
    TEST_ASSERT(DeviceTypeCache()->AreAcceptableDeviceTypes({"*"}, false) == ValidationResult::Unavailable,
                "Wildcard '*' with WildCardAllowed=false must require lookup and return Unavailable");

    {
        MockRestHandler h;
        TEST_ASSERT(ValidateDeviceTypeResult(h, ValidationResult::Valid), "Valid must return true");
        TEST_ASSERT(!h.badRequestCalled && !h.serviceUnavailableCalled, "Valid must not send error");
    }
    {
        MockRestHandler h;
        TEST_ASSERT(!ValidateDeviceTypeResult(h, ValidationResult::Invalid), "Invalid must return false");
        TEST_ASSERT(h.badRequestCalled && h.badRequestErrNum == 1010, "Invalid must map to BadRequest(1010)");
        TEST_ASSERT(!h.serviceUnavailableCalled, "Invalid must not call ServiceUnavailable");
    }
    {
        MockRestHandler h;
        TEST_ASSERT(!ValidateDeviceTypeResult(h, ValidationResult::Unavailable), "Unavailable must return false");
        TEST_ASSERT(h.serviceUnavailableCalled, "Unavailable must call ServiceUnavailable (503)");
        TEST_ASSERT(!h.badRequestCalled, "Unavailable must not call BadRequest");
    }

    DeviceTypeCache()->Stop();
    std::cout << "  PASS: test_wildcard_empty_and_validation_result_mapping" << std::endl;
}

void test_redis_disabled_direct_owfms_fallback() {
    std::cout << "[Test] test_redis_disabled_direct_owfms_fallback..." << std::endl;
    ConfigureTestRedis(false, 6379);
    g_MockOwfms.Reset(Poco::Net::HTTPResponse::HTTP_OK, R"({"deviceTypes":["asus_rt-ax53u","EdgeCore_EAP101"]})");
    DeviceTypeCache()->Start();

    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("asus_rt-ax53u") == ValidationResult::Valid,
                "Direct OWFMS fallback must accept valid deviceType");
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("Asus_RT-AX53U") == ValidationResult::Invalid,
                "Case-sensitive matching must reject wrong-case deviceType");
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("unknown_ap") == ValidationResult::Invalid,
                "Unknown deviceType must return Invalid");
    TEST_ASSERT(g_MockOwfms.callCount.load() == 3,
                "Disabled Redis must call OWFMS directly per lookup without local authoritative cache");

    g_MockOwfms.Reset(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR, "");
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("asus_rt-ax53u") == ValidationResult::Unavailable,
                "OWFMS failure when Redis disabled must return Unavailable, not Invalid");

    DeviceTypeCache()->Stop();
    std::cout << "  PASS: test_redis_disabled_direct_owfms_fallback" << std::endl;
}

#ifdef USE_POCO_REDIS
void test_shared_snapshot_multi_client_case_wildcard_and_single_read(int redisPort) {
    std::cout << "[Test] test_shared_snapshot_multi_client_case_wildcard_and_single_read..." << std::endl;
    CleanupDeviceTypeKeys(redisPort);
    ConfigureTestRedis(true, redisPort);
    g_MockOwfms.Reset(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR, "");
    DeviceTypeCache()->Start();

    // Independent second client (simulating Replica 2) publishes shared snapshot directly
    RedisCache replica2(MakeRedisCacheConfig(), Poco::Logger::get("replica2"));
    const std::string lockKey = DeviceTypeCache::REDIS_LOCK_KEY;
    const std::string snapKey = DeviceTypeCache::REDIS_KEY;
    TEST_ASSERT(replica2.AcquireLock(lockKey, "rep2-tok", 30000) == RedisCache::LockResult::Acquired,
                "Replica 2 must acquire lock");
    const std::string payload = fmt::format(
        R"({{"deviceTypes":["Asus_RT-AX53U","EdgeCore_EAP101","GL-MT3000"],"lastSuccessfulRefresh":{}}})",
        Utils::Now());
    TEST_ASSERT(replica2.PublishIfLockOwned(lockKey, "rep2-tok", snapKey, payload),
                "Replica 2 must publish shared snapshot");
    TEST_ASSERT(replica2.ReleaseLockIfOwned(lockKey, "rep2-tok"), "Replica 2 must release lock");

    // Replica 1 (DeviceTypeCache) validates against Replica 2's shared snapshot with 0 OWFMS calls
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("Asus_RT-AX53U") == ValidationResult::Valid,
                "Shared snapshot entry must be Valid");
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("asus_rt-ax53u") == ValidationResult::Invalid,
                "Case-sensitive check must reject mismatched case");
    TEST_ASSERT(DeviceTypeCache()->AreAcceptableDeviceTypes({"*", "EdgeCore_EAP101"}, true) == ValidationResult::Valid,
                "Wildcard + valid deviceType must be Valid");
    TEST_ASSERT(DeviceTypeCache()->AreAcceptableDeviceTypes({"Asus_RT-AX53U", "nonexistent"}, true) == ValidationResult::Invalid,
                "List with unknown type must be Invalid");

    // Multi-device-type validation must read the shared Redis snapshot exactly once
    const int64_t getsBefore = GetRedisGetCommandCount(redisPort);
    TEST_ASSERT(DeviceTypeCache()->AreAcceptableDeviceTypes({"Asus_RT-AX53U", "EdgeCore_EAP101", "GL-MT3000"}, true) ==
                    ValidationResult::Valid,
                "Multi-device validation must succeed");
    const int64_t getsAfter = GetRedisGetCommandCount(redisPort);
    TEST_ASSERT((getsAfter - getsBefore) == 1,
                fmt::format("AreAcceptableDeviceTypes must read Redis once (GET delta={})", getsAfter - getsBefore));
    TEST_ASSERT(g_MockOwfms.callCount.load() == 0, "OWFMS must not be called when shared snapshot exists");

    DeviceTypeCache()->Stop();
    std::cout << "  PASS: test_shared_snapshot_multi_client_case_wildcard_and_single_read" << std::endl;
}

void test_concurrent_refresh_and_fresh_snapshot_skip(int redisPort) {
    std::cout << "[Test] test_concurrent_refresh_and_fresh_snapshot_skip..." << std::endl;
    CleanupDeviceTypeKeys(redisPort);
    ConfigureTestRedis(true, redisPort);
    g_MockOwfms.Reset(Poco::Net::HTTPResponse::HTTP_OK,
                      R"({"deviceTypes":["concurrent_ap_1","concurrent_ap_2"]})", 0);

    std::mutex syncMtx;
    std::condition_variable syncCv;
    std::atomic<int> enteredCount{0};
    bool firstEnteredOwfms = false;
    bool releaseFirstOwfms = false;
    {
        std::lock_guard<std::mutex> lk(g_MockOwfms.mtx);
        g_MockOwfms.onRequest = [&]() {
            if (enteredCount.fetch_add(1) != 0) {
                return; // Only block the first request so broken locking fails fast instead of hanging
            }
            std::unique_lock<std::mutex> ul(syncMtx);
            firstEnteredOwfms = true;
            syncCv.notify_all();
            syncCv.wait(ul, [&]() { return releaseFirstOwfms; });
        };
    }

    DeviceTypeCache()->Start();

    Poco::Timer dummyTimer(0, 0);
    std::thread firstThread([&]() { DeviceTypeCache()->onTimer(dummyTimer); });

    // Wait deterministically until the first thread holds the lease and is blocked inside OWFMS
    {
        std::unique_lock<std::mutex> ul(syncMtx);
        TEST_ASSERT(syncCv.wait_for(ul, std::chrono::seconds(5), [&]() { return firstEnteredOwfms; }),
                    "First refresh thread must enter OWFMS");
    }

    // Competing refresh attempts while the first OWFMS call is still in progress
    std::vector<std::thread> contenders;
    for (int i = 0; i < 3; ++i) {
        contenders.emplace_back([&]() { DeviceTypeCache()->onTimer(dummyTimer); });
    }
    for (auto &t : contenders) t.join();

    // Release the first OWFMS call and wait for it to finish publishing
    {
        std::lock_guard<std::mutex> lk(syncMtx);
        releaseFirstOwfms = true;
        syncCv.notify_all();
    }
    firstThread.join();

    TEST_ASSERT(g_MockOwfms.callCount.load() == 1,
                fmt::format("Concurrent refresh must call OWFMS exactly once (got {})", g_MockOwfms.callCount.load()));
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("concurrent_ap_1") == ValidationResult::Valid,
                "Snapshot must be populated after coordinated refresh");

    // Sequential timer refresh within 1 hour must re-check lastSuccessfulRefresh and skip OWFMS
    DeviceTypeCache()->onTimer(dummyTimer);
    TEST_ASSERT(g_MockOwfms.callCount.load() == 1,
                "Fresh snapshot must prevent sequential duplicate OWFMS refresh");

    DeviceTypeCache()->Stop();
    std::cout << "  PASS: test_concurrent_refresh_and_fresh_snapshot_skip" << std::endl;
}

void test_bootstrap_contention_returns_unavailable_without_owfms(int redisPort) {
    std::cout << "[Test] test_bootstrap_contention_returns_unavailable_without_owfms..." << std::endl;
    CleanupDeviceTypeKeys(redisPort);
    ConfigureTestRedis(true, redisPort);
    g_MockOwfms.Reset(Poco::Net::HTTPResponse::HTTP_OK, R"({"deviceTypes":["asus_rt-ax53u"]})");
    DeviceTypeCache()->Start();

    // Replica A acquires the refresh lease while no snapshot exists yet
    RedisCache replicaA(MakeRedisCacheConfig(), Poco::Logger::get("replicaA"));
    TEST_ASSERT(replicaA.AcquireLock(DeviceTypeCache::REDIS_LOCK_KEY, "repA-tok", 30000) ==
                    RedisCache::LockResult::Acquired,
                "Replica A must acquire refresh lease");

    // Replica B attempts validation -> must return Unavailable and must NOT call OWFMS
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("asus_rt-ax53u") == ValidationResult::Unavailable,
                "Bootstrap contention when lease is held and no snapshot exists must return Unavailable");
    TEST_ASSERT(g_MockOwfms.callCount.load() == 0,
                "Replica B must not call OWFMS while Replica A holds refresh lease");

    TEST_ASSERT(replicaA.ReleaseLockIfOwned(DeviceTypeCache::REDIS_LOCK_KEY, "repA-tok"),
                "Replica A must release refresh lease");

    DeviceTypeCache()->Stop();
    std::cout << "  PASS: test_bootstrap_contention_returns_unavailable_without_owfms" << std::endl;
}

void test_owfms_failure_and_malformed_preserve_valid_snapshot(int redisPort) {
    std::cout << "[Test] test_owfms_failure_and_malformed_preserve_valid_snapshot..." << std::endl;
    CleanupDeviceTypeKeys(redisPort);
    ConfigureTestRedis(true, redisPort);
    DeviceTypeCache()->Start();

    // Seed a valid but stale snapshot (2 hours old)
    RedisCache seeder(MakeRedisCacheConfig(), Poco::Logger::get("seeder"));
    TEST_ASSERT(seeder.AcquireLock(DeviceTypeCache::REDIS_LOCK_KEY, "seed-tok", 30000) == RedisCache::LockResult::Acquired,
                "Seeder must acquire lock");
    const int64_t twoHoursAgo = static_cast<int64_t>(Utils::Now()) - 7200;
    const std::string stalePayload = fmt::format(
        R"({{"deviceTypes":["preserved_ap"],"lastSuccessfulRefresh":{}}})", twoHoursAgo);
    TEST_ASSERT(seeder.PublishIfLockOwned(DeviceTypeCache::REDIS_LOCK_KEY, "seed-tok",
                                          DeviceTypeCache::REDIS_KEY, stalePayload),
                "Seeder must publish snapshot");
    TEST_ASSERT(seeder.ReleaseLockIfOwned(DeviceTypeCache::REDIS_LOCK_KEY, "seed-tok"), "Seeder must release lock");

    Poco::Timer dummyTimer(0, 0);

    // 1. OWFMS returns 500 -> existing valid snapshot preserved
    g_MockOwfms.Reset(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR, "");
    DeviceTypeCache()->onTimer(dummyTimer);
    TEST_ASSERT(g_MockOwfms.callCount.load() == 1, "Stale snapshot must attempt OWFMS refresh");
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("preserved_ap") == ValidationResult::Valid,
                "OWFMS 500 must preserve last valid Redis snapshot");

    // 2. OWFMS returns 200 with malformed deviceTypes -> existing valid snapshot preserved
    g_MockOwfms.Reset(Poco::Net::HTTPResponse::HTTP_OK, R"({"unexpected":[123]})");
    DeviceTypeCache()->onTimer(dummyTimer);
    TEST_ASSERT(g_MockOwfms.callCount.load() == 1, "Stale snapshot must attempt OWFMS refresh");
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("preserved_ap") == ValidationResult::Valid,
                "Malformed OWFMS 200 must preserve last valid Redis snapshot");

    DeviceTypeCache()->Stop();
    std::cout << "  PASS: test_owfms_failure_and_malformed_preserve_valid_snapshot" << std::endl;
}

void test_timer_poll_refreshes_promptly_after_freshness_threshold(int redisPort) {
    std::cout << "[Test] test_timer_poll_refreshes_promptly_after_freshness_threshold..." << std::endl;
    TEST_ASSERT(DeviceTypeCache::TIMER_POLL_INTERVAL_MS == 60 * 1000,
                "Periodic timer poll interval must be 60 seconds");
    TEST_ASSERT(DeviceTypeCache::REFRESH_INTERVAL_SEC == 3600,
                "Freshness threshold must remain 3600 seconds");

    CleanupDeviceTypeKeys(redisPort);
    ConfigureTestRedis(true, redisPort);
    DeviceTypeCache()->Start();

    // Seed safely below the 3600s freshness threshold (3595s old) to avoid second-boundary flakiness.
    RedisCache seeder(MakeRedisCacheConfig(), Poco::Logger::get("threshold-seeder"));
    TEST_ASSERT(seeder.AcquireLock(DeviceTypeCache::REDIS_LOCK_KEY, "seed-tok", 30000) ==
                    RedisCache::LockResult::Acquired,
                "Seeder must acquire lock");
    const int64_t justUnderThreshold =
        static_cast<int64_t>(Utils::Now()) - (DeviceTypeCache::REFRESH_INTERVAL_SEC - 5);
    const std::string seedPayload = fmt::format(
        R"({{"deviceTypes":["just_under_ap"],"lastSuccessfulRefresh":{}}})", justUnderThreshold);
    TEST_ASSERT(seeder.PublishIfLockOwned(DeviceTypeCache::REDIS_LOCK_KEY, "seed-tok",
                                          DeviceTypeCache::REDIS_KEY, seedPayload),
                "Seeder must publish snapshot");
    TEST_ASSERT(seeder.ReleaseLockIfOwned(DeviceTypeCache::REDIS_LOCK_KEY, "seed-tok"),
                "Seeder must release lock");

    g_MockOwfms.Reset(Poco::Net::HTTPResponse::HTTP_OK, R"({"deviceTypes":["refreshed_ap"]})");
    Poco::Timer dummyTimer(0, 0);

    // Poll 1: snapshot is ~3595s old (< 3600s) -> skipped without calling OWFMS
    DeviceTypeCache()->onTimer(dummyTimer);
    TEST_ASSERT(g_MockOwfms.callCount.load() == 0,
                "Poll below freshness threshold must skip OWFMS");
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("just_under_ap") == ValidationResult::Valid,
                "Existing snapshot must remain active while still fresh");

    // Allow enough margin to cross the 3600s freshness threshold, then poll again.
    std::this_thread::sleep_for(std::chrono::seconds(6));
    DeviceTypeCache()->onTimer(dummyTimer);
    TEST_ASSERT(g_MockOwfms.callCount.load() == 1,
                "Next eligible poll after crossing threshold must refresh from OWFMS");
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("refreshed_ap") == ValidationResult::Valid,
                "Snapshot must be updated after threshold refresh");

    DeviceTypeCache()->Stop();
    std::cout << "  PASS: test_timer_poll_refreshes_promptly_after_freshness_threshold" << std::endl;
}

void test_lease_loss_cannot_publish_or_use_private_data(int redisPort) {
    std::cout << "[Test] test_lease_loss_cannot_publish_or_use_private_data..." << std::endl;
    CleanupDeviceTypeKeys(redisPort);
    ConfigureTestRedis(true, redisPort);
    DeviceTypeCache()->Start();

    RedisCache competitor(MakeRedisCacheConfig(), Poco::Logger::get("competitor"));
    g_MockOwfms.Reset(Poco::Net::HTTPResponse::HTTP_OK, R"({"deviceTypes":["private_stale_ap"]})");
    {
        std::lock_guard<std::mutex> lk(g_MockOwfms.mtx);
        g_MockOwfms.onRequest = [&]() {
            // Simulate lease expiration & takeover by another replica while OWFMS fetch is in flight
            Poco::Redis::Client rawClient(GetTestRedisHost(), redisPort);
            SelectTestDb(rawClient);
            Poco::Redis::Array cmd;
            cmd << "SET" << DeviceTypeCache::REDIS_LOCK_KEY << "competitor-token" << "PX" << "30000";
            rawClient.execute<std::string>(cmd);
        };
    }

    // Must not publish to Redis, must not validate using private fetched data, and must not delete competitor's lock
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("private_stale_ap") == ValidationResult::Unavailable,
                "Refresher that lost lease ownership while Redis is healthy must return Unavailable");
    TEST_ASSERT(!competitor.GetRaw(DeviceTypeCache::REDIS_KEY).has_value(),
                "Refresher that lost lease ownership must not overwrite shared Redis snapshot");
    auto lockVal = competitor.GetRaw(DeviceTypeCache::REDIS_LOCK_KEY);
    TEST_ASSERT(lockVal.has_value() && *lockVal == "competitor-token",
                "Lost lease owner must not release competitor's lock");

    DeviceTypeCache()->Stop();
    CleanupDeviceTypeKeys(redisPort);
    std::cout << "  PASS: test_lease_loss_cannot_publish_or_use_private_data" << std::endl;
}

void test_redis_unavailable_fallback_when_port_unreachable() {
    std::cout << "[Test] test_redis_unavailable_fallback_when_port_unreachable..." << std::endl;
    ConfigureTestRedis(true, 1); // Unreachable port
    g_MockOwfms.Reset(Poco::Net::HTTPResponse::HTTP_OK, R"({"deviceTypes":["fallback_ap"]})");
    DeviceTypeCache()->Start();

    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("fallback_ap") == ValidationResult::Valid,
                "Unreachable Redis with OWFMS healthy must fall back to OWFMS (Valid)");
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("bad_ap") == ValidationResult::Invalid,
                "Unreachable Redis with OWFMS healthy must fall back to OWFMS (Invalid)");

    g_MockOwfms.Reset(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR, "");
    TEST_ASSERT(DeviceTypeCache()->IsAcceptableDeviceType("fallback_ap") == ValidationResult::Unavailable,
                "Unreachable Redis + failing OWFMS must return Unavailable");

    DeviceTypeCache()->Stop();
    std::cout << "  PASS: test_redis_unavailable_fallback_when_port_unreachable" << std::endl;
}
#endif

} // namespace

int main() {
    std::cout << "=== Running DeviceTypeCache Tests ===" << std::endl;

    test_wildcard_empty_and_validation_result_mapping();
    test_redis_disabled_direct_owfms_fallback();

    int redisPort = DetectRedisPort();
    if (redisPort == 0) {
        std::cout << "Notice: TEST_REDIS_PORT is not set or Redis is unreachable." << std::endl;
        std::cout << "Live Redis DeviceTypeCache integration tests skipped." << std::endl;
    } else {
        std::cout << "Live Redis server detected on " << GetTestRedisHost() << ":" << redisPort
                  << " (DB " << TEST_REDIS_DB << ")" << std::endl;
#ifdef USE_POCO_REDIS
        test_shared_snapshot_multi_client_case_wildcard_and_single_read(redisPort);
        test_concurrent_refresh_and_fresh_snapshot_skip(redisPort);
        test_bootstrap_contention_returns_unavailable_without_owfms(redisPort);
        test_owfms_failure_and_malformed_preserve_valid_snapshot(redisPort);
        test_timer_poll_refreshes_promptly_after_freshness_threshold(redisPort);
        test_lease_loss_cannot_publish_or_use_private_data(redisPort);
        test_redis_unavailable_fallback_when_port_unreachable();
        CleanupDeviceTypeKeys(redisPort);
#endif
    }

    std::cout << "=== All DeviceTypeCache Tests PASSED! ===" << std::endl;
    return 0;
}
