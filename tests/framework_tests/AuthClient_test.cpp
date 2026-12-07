#include <atomic>
#include <cstdlib>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "Poco/JSON/Parser.h"
#include "Poco/Logger.h"
#include "Poco/Net/HTTPResponse.h"
#include "Poco/Net/NetException.h"
#include "Poco/Net/SocketAddress.h"
#include "Poco/Net/StreamSocket.h"
#ifdef USE_POCO_REDIS
#include "Poco/Redis/Array.h"
#include "Poco/Redis/Client.h"
#endif

#include "fmt/format.h"
#include "framework/AuthClient.h"
#include "framework/MicroServiceFuncs.h"
#include "framework/OpenAPIRequests.h"
#include "framework/RedisCache.h"
#include "framework/SubSystemServer.h"
#include "framework/utils.h"

namespace {

#define TEST_ASSERT(cond, msg)                                                                     \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "TEST FAILURE [" << __FILE__ << ":" << __LINE__ << "]: " << (msg)         \
                      << std::endl;                                                                \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

struct MockConfigStore {
    std::mutex mtx;
    std::map<std::string, std::string> strings;
    std::map<std::string, bool> bools;
    std::map<std::string, std::uint64_t> ints;
} g_Config;

struct MockOwsecState {
    std::mutex mtx;
    std::atomic<int> callCount{0};
    std::vector<std::string> calledEndpoints;
    Poco::Net::HTTPServerResponse::HTTPStatus defaultStatus =
        Poco::Net::HTTPResponse::HTTP_NOT_FOUND;
    std::string defaultBody;
    std::map<std::string, std::pair<Poco::Net::HTTPServerResponse::HTTPStatus, std::string>>
        responsesByEndpoint;

    void Reset(Poco::Net::HTTPServerResponse::HTTPStatus status =
                   Poco::Net::HTTPResponse::HTTP_NOT_FOUND,
               const std::string &body = "") {
        std::lock_guard<std::mutex> lk(mtx);
        callCount.store(0);
        calledEndpoints.clear();
        responsesByEndpoint.clear();
        defaultStatus = status;
        defaultBody = body;
    }

    void SetEndpoint(const std::string &endpoint, Poco::Net::HTTPServerResponse::HTTPStatus status,
                     const std::string &body) {
        std::lock_guard<std::mutex> lk(mtx);
        responsesByEndpoint[endpoint] = {status, body};
    }
} g_MockOwsec;

void ConfigureTestRedis(bool enabled, int port, int authCacheTtlSec, int cacheTtlSec = 30) {
    std::lock_guard<std::mutex> lk(g_Config.mtx);
    g_Config.bools["openwifi.redis.enable"] = enabled;
    g_Config.strings["openwifi.redis.host"] = "127.0.0.1";
    g_Config.strings["openwifi.redis.password"] = "";
    g_Config.ints["openwifi.redis.port"] = static_cast<std::uint64_t>(port);
    g_Config.ints["openwifi.redis.db"] = 15;
    g_Config.ints["openwifi.redis.timeout"] = 1000;
    g_Config.ints["openwifi.redis.cache.ttl"] = static_cast<std::uint64_t>(cacheTtlSec);
    g_Config.ints["openwifi.redis.auth-cache.ttl"] = static_cast<std::uint64_t>(authCacheTtlSec);
}

} // namespace

namespace OpenWifi {

std::string MicroServiceConfigGetString(const std::string &Key, const std::string &DefaultValue) {
    std::lock_guard<std::mutex> lk(g_Config.mtx);
    auto it = g_Config.strings.find(Key);
    return it != g_Config.strings.end() ? it->second : DefaultValue;
}

bool MicroServiceConfigGetBool(const std::string &Key, bool DefaultValue) {
    std::lock_guard<std::mutex> lk(g_Config.mtx);
    auto it = g_Config.bools.find(Key);
    return it != g_Config.bools.end() ? it->second : DefaultValue;
}

std::uint64_t MicroServiceConfigGetInt(const std::string &Key, std::uint64_t DefaultValue) {
    std::lock_guard<std::mutex> lk(g_Config.mtx);
    auto it = g_Config.ints.find(Key);
    return it != g_Config.ints.end() ? it->second : DefaultValue;
}

SubSystemServer::SubSystemServer(const std::string &Name, const std::string &LoggingPrefix,
                                 const std::string &SubSystemConfigPrefix)
    : Logger_(std::make_unique<LoggerWrapper>(Poco::Logger::get(Name))), Name_(Name),
      LoggerPrefix_(LoggingPrefix), SubSystemConfigPrefix_(SubSystemConfigPrefix) {}

void SubSystemServer::initialize([[maybe_unused]] Poco::Util::Application &self) {}

namespace Utils {
std::string SanitizeToken(const std::string &Token) {
    if (Token.size() >= 8) {
        return Token.substr(0, 4) + "****" + Token.substr(Token.size() - 4);
    }
    return "****";
}
} // namespace Utils

Poco::Net::HTTPServerResponse::HTTPStatus
OpenAPIRequestGet::Do(Poco::JSON::Object::Ptr &ResponseObject,
                      [[maybe_unused]] const std::string &BearerToken) {
    g_MockOwsec.callCount.fetch_add(1);
    Poco::Net::HTTPServerResponse::HTTPStatus status;
    std::string body;
    {
        std::lock_guard<std::mutex> lk(g_MockOwsec.mtx);
        g_MockOwsec.calledEndpoints.push_back(EndPoint_);
        auto it = g_MockOwsec.responsesByEndpoint.find(EndPoint_);
        if (it != g_MockOwsec.responsesByEndpoint.end()) {
            status = it->second.first;
            body = it->second.second;
        } else {
            status = g_MockOwsec.defaultStatus;
            body = g_MockOwsec.defaultBody;
        }
    }
    if (!body.empty()) {
        Poco::JSON::Parser parser;
        ResponseObject = parser.parse(body).extract<Poco::JSON::Object::Ptr>();
    }
    return status;
}

} // namespace OpenWifi

using namespace OpenWifi;

namespace {

constexpr int TEST_REDIS_DB = 15;

std::string MakeTokenAuthJson(const std::string &email, uint64_t created, uint64_t expiresIn,
                              const std::string &rawSecret = "secret-tok") {
    return fmt::format(
        R"({{"tokenInfo":{{"access_token":"{}","refresh_token":"refresh-{}","token_type":"Bearer","expires_in":{},"created":{},"username":"{}"}},"userInfo":{{"id":"user-123","email":"{}","name":"Test User","userRole":"admin"}}}})",
        rawSecret, rawSecret, expiresIn, created, email, email);
}

std::string MakeApiKeyAuthJson(const std::string &email, uint64_t expiresOn) {
    return fmt::format(
        R"({{"tokenInfo":{{"access_token":"api-secret","token_type":"ApiKey","expires_in":3600,"created":1000,"username":"{}"}},"userInfo":{{"id":"user-api-1","email":"{}","name":"API User","userRole":"admin"}},"expiresOn":{}}})",
        email, email, expiresOn);
}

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
        sock.setReceiveTimeout(Poco::Timespan(500 * 1000LL));
        char buf[64]{};
        int n = sock.receiveBytes(buf, sizeof(buf) - 1);
        return n > 0 && std::string(buf, n).find("PONG") != std::string::npos;
    } catch (...) {
        return false;
    }
}

int DetectRedisPort() {
    if (const char *envPort = std::getenv("TEST_REDIS_PORT")) {
        int port = std::atoi(envPort);
        if (port > 0 && TryPingRedis(port)) return port;
        if (IsStrictRedisMode()) {
            std::cerr << "FATAL: REQUIRE_REDIS_TESTS=1 but Redis is unreachable on TEST_REDIS_PORT="
                      << envPort << std::endl;
            std::exit(1);
        }
        return 0;
    }
    for (int port : {16379, 6379}) {
        if (TryPingRedis(port)) return port;
    }
    if (IsStrictRedisMode()) {
        std::cerr << "FATAL: REQUIRE_REDIS_TESTS=1 but Redis is unreachable on 16379/6379"
                  << std::endl;
        std::exit(1);
    }
    return 0;
}

#ifdef USE_POCO_REDIS
void CleanupAuthKeys(int redisPort, const std::vector<std::string> &credentials) {
    try {
        Poco::Redis::Client rc(GetTestRedisHost(), redisPort);
        Poco::Redis::Array sel;
        sel << "SELECT" << std::to_string(TEST_REDIS_DB);
        rc.execute<std::string>(sel);

        Poco::Redis::Array delCmd;
        delCmd << "DEL";
        for (const auto &cred : credentials) {
            delCmd << AuthClient::MakeTokenCacheKey(cred) << AuthClient::MakeApiKeyCacheKey(cred);
        }
        rc.execute<Poco::Int64>(delCmd);
    } catch (...) {}
}

int64_t GetRedisKeyTtl(int redisPort, const std::string &key) {
    Poco::Redis::Client rc(GetTestRedisHost(), redisPort);
    Poco::Redis::Array sel;
    sel << "SELECT" << std::to_string(TEST_REDIS_DB);
    rc.execute<std::string>(sel);
    Poco::Redis::Array ttlCmd;
    ttlCmd << "TTL" << key;
    return rc.execute<Poco::Int64>(ttlCmd);
}
#endif

void test_key_hashing_and_config_ttl() {
    std::cout << "[Test] test_key_hashing_and_config_ttl..." << std::endl;

    TEST_ASSERT(AuthClient::MakeTokenCacheKey("").empty(), "Empty token key must be empty");
    TEST_ASSERT(AuthClient::MakeApiKeyCacheKey("").empty(), "Empty API key must be empty");

    const std::string rawTok = "raw-bearer-secret-999";
    const std::string rawKey = "raw-apikey-secret-888";
    const std::string tokKey1 = AuthClient::MakeTokenCacheKey(rawTok);
    const std::string tokKey2 = AuthClient::MakeTokenCacheKey(rawTok);
    const std::string apiKey = AuthClient::MakeApiKeyCacheKey(rawKey);

    TEST_ASSERT(tokKey1 == tokKey2, "Token cache key must be deterministic");
    TEST_ASSERT(tokKey1.rfind("auth-cache:token:", 0) == 0, "Token key prefix must match");
    TEST_ASSERT(apiKey.rfind("auth-cache:apikey:", 0) == 0, "API key prefix must match");
    TEST_ASSERT(tokKey1.find(rawTok) == std::string::npos, "Raw token must not appear in key");
    TEST_ASSERT(apiKey.find(rawKey) == std::string::npos, "Raw API key must not appear in key");

    // Independent auth-cache TTL (not clamped to 10-60s)
    ConfigureTestRedis(true, 6379, 900, 15);
    auto cfg = MakeRedisCacheConfig();
    TEST_ASSERT(cfg.cacheTtlSec == 15, "Application cache TTL remains 15");
    TEST_ASSERT(cfg.authCacheTtlSec == 900, "Auth cache TTL must remain independent (900s)");

    // Invalid <= 0 falls back to 300s
    ConfigureTestRedis(true, 6379, 0, 30);
    TEST_ASSERT(MakeRedisCacheConfig().authCacheTtlSec == 300,
                "Non-positive auth-cache TTL must fall back to 300s");

    // Exact expiry boundary (<=)
    const uint64_t now = Utils::Now();
    SecurityObjects::WebToken wt;
    wt.created_ = now - 60;
    wt.expires_in_ = 60;
    TEST_ASSERT(AuthClient::IsTokenExpired(wt), "Token at exact expiry boundary must be expired");
    wt.expires_in_ = 61;
    TEST_ASSERT(!AuthClient::IsTokenExpired(wt), "Token with 1s remaining must not be expired");

    // Empty credentials set Contacted = true locally
    SecurityObjects::UserInfoAndPolicy info;
    bool expired = true, contacted = false, suspended = false;
    TEST_ASSERT(!AuthClient()->IsAuthorized("", info, 1, expired, contacted, false),
                "Empty token rejected");
    TEST_ASSERT(!expired && contacted, "Empty token must set Contacted=true");
    contacted = false;
    TEST_ASSERT(!AuthClient()->IsValidApiKey("", info, 2, expired, contacted, suspended),
                "Empty API key rejected");
    TEST_ASSERT(!expired && contacted, "Empty API key must set Contacted=true");

    std::cout << "  PASS: test_key_hashing_and_config_ttl" << std::endl;
}

void test_redis_disabled_fallback_and_subscriber_dedup() {
    std::cout << "[Test] test_redis_disabled_fallback_and_subscriber_dedup..." << std::endl;
    ConfigureTestRedis(false, 6379, 300);
    AuthClient()->Start();

    const uint64_t now = Utils::Now();
    SecurityObjects::UserInfoAndPolicy info;
    bool expired = false, contacted = false;

    // 1. Direct OWSEC call succeeds when Redis disabled
    g_MockOwsec.Reset();
    g_MockOwsec.SetEndpoint("/api/v1/validateToken", Poco::Net::HTTPResponse::HTTP_OK,
                            MakeTokenAuthJson("user@example.com", now, 600, "tok-1"));
    TEST_ASSERT(AuthClient()->IsAuthorized("tok-1", info, 1, expired, contacted, false),
                "Normal token must succeed via OWSEC");
    TEST_ASSERT(contacted && !expired && info.userinfo.email == "user@example.com",
                "UserInfo matches OWSEC response");
    TEST_ASSERT(info.webtoken.access_token_ == "tok-1", "access_token_ present on OWSEC miss");
    TEST_ASSERT(g_MockOwsec.callCount.load() == 1, "Single OWSEC call for normal token");

    // 2. Sub == true calls validateSubToken only once when it fails (no duplicate call)
    g_MockOwsec.Reset(Poco::Net::HTTPResponse::HTTP_UNAUTHORIZED, "");
    TEST_ASSERT(!AuthClient()->IsAuthorized("sub-tok-fail", info, 2, expired, contacted, true),
                "Invalid subscriber token must fail");
    TEST_ASSERT(g_MockOwsec.callCount.load() == 1,
                "Sub == true must NOT call validateSubToken twice");

    // 3. Unreachable OWSEC on validateToken skips validateSubToken
    g_MockOwsec.Reset(Poco::Net::HTTPResponse::HTTP_GATEWAY_TIMEOUT, "");
    TEST_ASSERT(!AuthClient()->IsAuthorized("tok-unreachable", info, 3, expired, contacted, false),
                "Unreachable OWSEC must return false");
    TEST_ASSERT(!contacted && g_MockOwsec.callCount.load() == 1,
                "Must not invoke validateSubToken when validateToken timed out");

    // 4. Authoritative miss on validateToken falls back once to validateSubToken
    g_MockOwsec.Reset(Poco::Net::HTTPResponse::HTTP_NOT_FOUND, "");
    g_MockOwsec.SetEndpoint("/api/v1/validateSubToken", Poco::Net::HTTPResponse::HTTP_OK,
                            MakeTokenAuthJson("sub@example.com", now, 600, "sub-tok-2"));
    TEST_ASSERT(AuthClient()->IsAuthorized("sub-tok-2", info, 4, expired, contacted, false),
                "Subscriber fallback must succeed");
    TEST_ASSERT(info.userinfo.email == "sub@example.com" && g_MockOwsec.callCount.load() == 2,
                "validateToken + 1 validateSubToken fallback");

    AuthClient()->Stop();
    std::cout << "  PASS: test_redis_disabled_fallback_and_subscriber_dedup" << std::endl;
}

#ifdef USE_POCO_REDIS
void test_shared_token_cache_hit_miss_ttl_and_revocation(int redisPort) {
    std::cout << "[Test] test_shared_token_cache_hit_miss_ttl_and_revocation..." << std::endl;
    const std::string tok = "shared-bearer-token-abc";
    const std::string subTok = "shared-sub-token-xyz";
    const std::string badTok = "invalid-token-never-cache";
    const std::string shortTok = "short-lived-token-120s";
    const std::string expTok = "already-expired-in-redis";
    CleanupAuthKeys(redisPort, {tok, subTok, badTok, shortTok, expTok});

    ConfigureTestRedis(true, redisPort, 300);
    AuthClient()->Start();

    const uint64_t now = Utils::Now();
    g_MockOwsec.Reset();
    g_MockOwsec.SetEndpoint("/api/v1/validateToken", Poco::Net::HTTPResponse::HTTP_OK,
                            MakeTokenAuthJson("shared@example.com", now, 3600, tok));

    // 1. Miss -> OWSEC -> Redis write (sanitized)
    SecurityObjects::UserInfoAndPolicy info;
    bool expired = false, contacted = false;
    TEST_ASSERT(AuthClient()->IsAuthorized(tok, info, 10, expired, contacted, false),
                "Token validation must succeed on miss");
    TEST_ASSERT(g_MockOwsec.callCount.load() == 1, "OWSEC called once on miss");

    RedisCache replica2(MakeRedisCacheConfig(), Poco::Logger::get("replica2"));
    auto cachedRaw = replica2.GetRaw(AuthClient::MakeTokenCacheKey(tok));
    TEST_ASSERT(cachedRaw.has_value(), "Replica 2 must see cached token in Redis");
    TEST_ASSERT(cachedRaw->find(tok) == std::string::npos &&
                    cachedRaw->find("\"access_token\"") == std::string::npos &&
                    cachedRaw->find("\"refresh_token\"") == std::string::npos,
                "Raw access_token/refresh_token secrets must be omitted from Redis JSON");

    const int64_t ttl = GetRedisKeyTtl(redisPort, AuthClient::MakeTokenCacheKey(tok));
    TEST_ASSERT(ttl > 0 && ttl <= 300, fmt::format("Token TTL bounded by 300s (got {})", ttl));

    // 2. Second-request Redis hit (even while OWSEC is down) + downstream bearer token restored
    g_MockOwsec.Reset(Poco::Net::HTTPResponse::HTTP_GATEWAY_TIMEOUT, "");
    SecurityObjects::UserInfoAndPolicy cachedInfo;
    TEST_ASSERT(AuthClient()->IsAuthorized(tok, cachedInfo, 11, expired, contacted, false),
                "Redis hit must succeed even when OWSEC is unavailable");
    TEST_ASSERT(!expired && cachedInfo.userinfo.email == "shared@example.com", "Cached userInfo matches");
    TEST_ASSERT(cachedInfo.webtoken.access_token_ == tok,
                "Downstream SDK calls require access_token_ restored in memory on Redis hit");
    TEST_ASSERT(g_MockOwsec.callCount.load() == 0, "OWSEC must not be called on Redis hit");

    // 3. TTL bounded by remaining token lifetime (< authCacheTtlSec)
    g_MockOwsec.Reset();
    g_MockOwsec.SetEndpoint("/api/v1/validateToken", Poco::Net::HTTPResponse::HTTP_OK,
                            MakeTokenAuthJson("short@example.com", now, 90, shortTok));
    TEST_ASSERT(AuthClient()->IsAuthorized(shortTok, info, 12, expired, contacted, false),
                "Short-lived token must succeed");
    const int64_t shortTtl = GetRedisKeyTtl(redisPort, AuthClient::MakeTokenCacheKey(shortTok));
    TEST_ASSERT(shortTtl > 0 && shortTtl <= 90,
                fmt::format("TTL must be bounded by remaining lifetime <= 90s (got {})", shortTtl));

    // 4. Expired cached token in Redis -> rejected + deleted
    TEST_ASSERT(replica2.SetRawWithTtl(AuthClient::MakeTokenCacheKey(expTok),
                                       MakeTokenAuthJson("exp@example.com", now - 60, 60, expTok),
                                       60),
                "Seed expired token entry");
    g_MockOwsec.Reset();
    TEST_ASSERT(!AuthClient()->IsAuthorized(expTok, info, 13, expired, contacted, false),
                "Expired cached token must be rejected");
    TEST_ASSERT(expired && !replica2.GetRaw(AuthClient::MakeTokenCacheKey(expTok)).has_value(),
                "Expired cached token must set Expired=true and delete Redis key");
    TEST_ASSERT(g_MockOwsec.callCount.load() == 0, "Expired cached token rejects without OWSEC");

    // 5. Invalid token must NOT be negatively cached
    g_MockOwsec.Reset(Poco::Net::HTTPResponse::HTTP_UNAUTHORIZED, "");
    TEST_ASSERT(!AuthClient()->IsAuthorized(badTok, info, 14, expired, contacted, false),
                "Invalid token must fail");
    TEST_ASSERT(!replica2.GetRaw(AuthClient::MakeTokenCacheKey(badTok)).has_value(),
                "Invalid token must NOT be cached in Redis");

    // 6. RemovedCachedToken deletes shared Redis entry
    AuthClient()->RemovedCachedToken(tok);
    TEST_ASSERT(!replica2.GetRaw(AuthClient::MakeTokenCacheKey(tok)).has_value(),
                "RemovedCachedToken must delete shared token key in Redis");

    // 7. Malformed Redis entry ({corrupt) -> deleted and revalidated via OWSEC
    TEST_ASSERT(replica2.SetRawWithTtl(AuthClient::MakeTokenCacheKey(subTok), "{corrupt", 60),
                "Seed malformed entry");
    g_MockOwsec.Reset();
    g_MockOwsec.SetEndpoint("/api/v1/validateToken", Poco::Net::HTTPResponse::HTTP_OK,
                            MakeTokenAuthJson("recovered@example.com", now, 600, subTok));
    TEST_ASSERT(AuthClient()->IsAuthorized(subTok, info, 15, expired, contacted, false),
                "Malformed Redis entry must recover via OWSEC");
    TEST_ASSERT(info.userinfo.email == "recovered@example.com" &&
                    g_MockOwsec.callCount.load() == 1,
                "OWSEC called once after malformed Redis entry");

    CleanupAuthKeys(redisPort, {tok, subTok, badTok, shortTok, expTok});
    AuthClient()->Stop();
    std::cout << "  PASS: test_shared_token_cache_hit_miss_ttl_and_revocation" << std::endl;
}

void test_shared_api_key_cache_and_expiry(int redisPort) {
    std::cout << "[Test] test_shared_api_key_cache_and_expiry..." << std::endl;
    const std::string futureKey = "api-key-future-expiry";
    const std::string permanentKey = "api-key-zero-expiry";
    const std::string expiredKey = "api-key-already-expired";
    const std::string malformedKey = "api-key-malformed-empty";
    CleanupAuthKeys(redisPort, {futureKey, permanentKey, expiredKey, malformedKey});

    ConfigureTestRedis(true, redisPort, 300);
    AuthClient()->Start();

    const uint64_t now = Utils::Now();
    SecurityObjects::UserInfoAndPolicy info;
    bool expired = false, contacted = false, suspended = false;
    RedisCache inspector(MakeRedisCacheConfig(), Poco::Logger::get("api-inspector"));

    // 1. Future expiresOn -> sanitized Redis write + bounded TTL + hit without OWSEC
    g_MockOwsec.Reset();
    g_MockOwsec.SetEndpoint("/api/v1/validateApiKey", Poco::Net::HTTPResponse::HTTP_OK,
                            MakeApiKeyAuthJson("api-future@example.com", now + 120));
    TEST_ASSERT(AuthClient()->IsValidApiKey(futureKey, info, 20, expired, contacted, suspended),
                "Future API key must succeed");
    TEST_ASSERT(g_MockOwsec.callCount.load() == 1, "OWSEC called once on miss");

    auto apiCached = inspector.GetRaw(AuthClient::MakeApiKeyCacheKey(futureKey));
    TEST_ASSERT(apiCached.has_value(), "API key must be cached in Redis");
    TEST_ASSERT(apiCached->find("api-secret") == std::string::npos &&
                    apiCached->find("\"access_token\"") == std::string::npos &&
                    apiCached->find("\"expiresOn\"") != std::string::npos,
                "Cached API key JSON must include expiresOn and omit raw secrets");
    const int64_t futureTtl = GetRedisKeyTtl(redisPort, AuthClient::MakeApiKeyCacheKey(futureKey));
    TEST_ASSERT(futureTtl > 0 && futureTtl <= 120,
                fmt::format("API key TTL must be bounded by expiresOn (got {})", futureTtl));

    g_MockOwsec.Reset(Poco::Net::HTTPResponse::HTTP_GATEWAY_TIMEOUT, "");
    SecurityObjects::UserInfoAndPolicy cachedApiInfo;
    TEST_ASSERT(AuthClient()->IsValidApiKey(futureKey, cachedApiInfo, 21, expired, contacted, suspended),
                "Cached future API key must succeed on Redis hit without calling OWSEC");
    TEST_ASSERT(!expired && cachedApiInfo.userinfo.email == "api-future@example.com",
                "API key info matches");
    TEST_ASSERT(cachedApiInfo.webtoken.access_token_.empty(),
                "API key Redis hit must NOT copy raw API key into bearer access_token_");
    TEST_ASSERT(g_MockOwsec.callCount.load() == 0, "OWSEC not called on API key Redis hit");

    // 2. expiresOn == 0 (non-expiring) -> cached with authCacheTtlSec (300)
    g_MockOwsec.Reset();
    g_MockOwsec.SetEndpoint("/api/v1/validateApiKey", Poco::Net::HTTPResponse::HTTP_OK,
                            MakeApiKeyAuthJson("api-perm@example.com", 0));
    TEST_ASSERT(AuthClient()->IsValidApiKey(permanentKey, info, 22, expired, contacted, suspended),
                "Non-expiring API key must succeed");
    const int64_t permTtl = GetRedisKeyTtl(redisPort, AuthClient::MakeApiKeyCacheKey(permanentKey));
    TEST_ASSERT(permTtl > 0 && permTtl <= 300,
                fmt::format("Non-expiring API key TTL must use authCacheTtlSec (got {})", permTtl));

    // 3. Already-expired API key -> rejected and not cached
    g_MockOwsec.Reset();
    g_MockOwsec.SetEndpoint("/api/v1/validateApiKey", Poco::Net::HTTPResponse::HTTP_OK,
                            MakeApiKeyAuthJson("api-exp@example.com", now - 10));
    TEST_ASSERT(!AuthClient()->IsValidApiKey(expiredKey, info, 23, expired, contacted, suspended),
                "Already-expired API key must be rejected");
    TEST_ASSERT(expired && !inspector.GetRaw(AuthClient::MakeApiKeyCacheKey(expiredKey)).has_value(),
                "Expired API key must set Expired and not be cached");

    // 4. Malformed empty API key JSON (expiresOn == 0) -> rejected on read, revalidated via OWSEC
    TEST_ASSERT(inspector.SetRawWithTtl(AuthClient::MakeApiKeyCacheKey(malformedKey),
                                        R"({"auth":{"tokenInfo":{},"userInfo":{}},"expiresOn":0})",
                                        60),
                "Seed malformed empty API-key payload");
    g_MockOwsec.Reset();
    g_MockOwsec.SetEndpoint("/api/v1/validateApiKey", Poco::Net::HTTPResponse::HTTP_OK,
                            MakeApiKeyAuthJson("api-recovered@example.com", 0));
    TEST_ASSERT(AuthClient()->IsValidApiKey(malformedKey, info, 24, expired, contacted, suspended),
                "Malformed empty API-key cache entry must fall back to OWSEC");
    TEST_ASSERT(info.userinfo.email == "api-recovered@example.com" &&
                    g_MockOwsec.callCount.load() == 1,
                "OWSEC called once after malformed API-key cache entry");

    // 5. RemovedCachedToken deletes API key too
    AuthClient()->RemovedCachedToken(futureKey);
    TEST_ASSERT(!inspector.GetRaw(AuthClient::MakeApiKeyCacheKey(futureKey)).has_value(),
                "RemovedCachedToken must delete API key entry");

    CleanupAuthKeys(redisPort, {futureKey, permanentKey, expiredKey, malformedKey});
    AuthClient()->Stop();
    std::cout << "  PASS: test_shared_api_key_cache_and_expiry" << std::endl;
}

void test_redis_unavailable_direct_owsec(int redisPort) {
    std::cout << "[Test] test_redis_unavailable_direct_owsec..." << std::endl;
    (void)redisPort;
    ConfigureTestRedis(true, 1, 300); // Unreachable port -> read & write failures
    AuthClient()->Start();

    const uint64_t now = Utils::Now();
    g_MockOwsec.Reset();
    g_MockOwsec.SetEndpoint("/api/v1/validateToken", Poco::Net::HTTPResponse::HTTP_OK,
                            MakeTokenAuthJson("direct@example.com", now, 600, "direct-tok"));

    SecurityObjects::UserInfoAndPolicy info;
    bool expired = false, contacted = false, suspended = false;
    TEST_ASSERT(AuthClient()->IsAuthorized("direct-tok", info, 30, expired, contacted, false),
                "Token validation must still succeed via OWSEC when Redis write/read fails");
    TEST_ASSERT(info.userinfo.email == "direct@example.com" && g_MockOwsec.callCount.load() == 1,
                "OWSEC called directly on Redis failure");

    // Repeat call must still hit OWSEC (no local fallback cache)
    TEST_ASSERT(AuthClient()->IsAuthorized("direct-tok", info, 31, expired, contacted, false),
                "Second call when Redis unreachable must still succeed via OWSEC");
    TEST_ASSERT(g_MockOwsec.callCount.load() == 2,
                "No process-local fallback cache when Redis is unreachable");

    g_MockOwsec.SetEndpoint("/api/v1/validateApiKey", Poco::Net::HTTPResponse::HTTP_OK,
                            MakeApiKeyAuthJson("direct-api@example.com", 0));
    TEST_ASSERT(AuthClient()->IsValidApiKey("direct-key", info, 32, expired, contacted, suspended),
                "API key validation must succeed even when Redis write fails");

    AuthClient()->Stop();
    std::cout << "  PASS: test_redis_unavailable_direct_owsec" << std::endl;
}
#endif

} // namespace

int main() {
    std::cout << "=== Running AuthClient Tests ===" << std::endl;

    test_key_hashing_and_config_ttl();
    test_redis_disabled_fallback_and_subscriber_dedup();

    int redisPort = DetectRedisPort();
    if (redisPort == 0) {
        std::cout << "Notice: TEST_REDIS_PORT is not set or Redis is unreachable." << std::endl;
        std::cout << "Live Redis AuthClient integration tests skipped." << std::endl;
    } else {
        std::cout << "Live Redis server detected on " << GetTestRedisHost() << ":" << redisPort
                  << " (DB " << TEST_REDIS_DB << ")" << std::endl;
#ifdef USE_POCO_REDIS
        test_shared_token_cache_hit_miss_ttl_and_revocation(redisPort);
        test_shared_api_key_cache_and_expiry(redisPort);
        test_redis_unavailable_direct_owsec(redisPort);
#endif
    }

    std::cout << "=== All AuthClient Tests PASSED! ===" << std::endl;
    return 0;
}
