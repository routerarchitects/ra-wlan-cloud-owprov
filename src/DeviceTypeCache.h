//
// Created by stephane bourque on 2022-02-23.
//

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>

#include "Poco/JSON/Array.h"
#include "Poco/JSON/Object.h"
#include "Poco/JSON/Parser.h"
#include "Poco/JSON/Stringifier.h"
#include "Poco/Timer.h"
#include "Poco/UUIDGenerator.h"
#include "fmt/format.h"

#include "framework/MicroServiceNames.h"
#include "framework/OpenAPIRequests.h"
#include "framework/RedisCache.h"
#include "framework/SubSystemServer.h"
#include "framework/ow_constants.h"
#include "framework/utils.h"

namespace OpenWifi {

	enum class ValidationResult {
		Valid,
		Invalid,
		Unavailable
	};
	
	class DeviceTypeCache : public SubSystemServer {
	  public:
		static constexpr const char *REDIS_KEY = "owprov:device-types";
		static constexpr const char *REDIS_LOCK_KEY = "owprov:device-types:refresh-lock";
		static constexpr int LOCK_TTL_MS = 30000;
		static constexpr int TIMER_POLL_INTERVAL_MS = 60 * 1000;
		static constexpr int64_t REFRESH_INTERVAL_SEC = 3600;

		inline static auto instance() {
			static auto instance_ = new DeviceTypeCache;
			return instance_;
		}

		inline int Start() final {
			Redis_ = std::make_unique<RedisCache>(MakeRedisCacheConfig(), Logger());
			Running_.store(true, std::memory_order_release);
			TimerCallback_ = std::make_unique<Poco::TimerCallback<DeviceTypeCache>>(*this, &DeviceTypeCache::onTimer);
			Timer_.setStartInterval(TIMER_POLL_INTERVAL_MS);	   // first run in 60 seconds
			Timer_.setPeriodicInterval(TIMER_POLL_INTERVAL_MS); // poll freshness every 60 seconds
			Timer_.start(*TimerCallback_);
			return 0;
		}

		inline void Stop() final {
			Running_.store(false, std::memory_order_release);
			Timer_.stop();
		}

		inline void onTimer([[maybe_unused]] Poco::Timer &timer) {
			if (Running_.load(std::memory_order_acquire))
				UpdateDeviceTypes();
		}

		inline ValidationResult IsAcceptableDeviceType(const std::string &D) {
			if (D.empty()) return ValidationResult::Invalid;
			auto types = LoadDeviceTypes();
			if (!types) return ValidationResult::Unavailable;
			return (types->find(D) != types->end()) ? ValidationResult::Valid : ValidationResult::Invalid;
		}

		inline ValidationResult AreAcceptableDeviceTypes(const Types::StringVec &S, bool WildCardAllowed = true) {
			if (S.empty()) return ValidationResult::Invalid;
			const bool needsLookup = std::any_of(S.begin(), S.end(), [&](const std::string &dt) {
				return !(WildCardAllowed && dt == "*");
			});
			if (!needsLookup) return ValidationResult::Valid;

			auto types = LoadDeviceTypes();
			if (!types) return ValidationResult::Unavailable;

			for (const auto &i : S) {
				if (WildCardAllowed && i == "*") continue;
				if (types->find(i) == types->end()) return ValidationResult::Invalid;
			}
			return ValidationResult::Valid;
		}

	  private:
		struct Snapshot {
			std::set<std::string> deviceTypes;
			int64_t lastSuccessfulRefresh = 0;
		};

		std::atomic_bool Running_{false};
		std::unique_ptr<RedisCache> Redis_;
		Poco::Timer Timer_;
		std::unique_ptr<Poco::TimerCallback<DeviceTypeCache>> TimerCallback_;

		inline DeviceTypeCache() noexcept
			: SubSystemServer("DeviceTypes", "DEV-TYPES", "devicetypes") {}

		inline static bool ParseArray(const Poco::JSON::Array::Ptr &arr, std::set<std::string> &out) {
			if (!arr) return false;
			out.clear();
			for (const auto &elem : *arr) {
				if (elem.isEmpty() || !elem.isString()) return false;
				std::string val = elem.extract<std::string>();
				if (val.empty()) return false;
				out.insert(std::move(val));
			}
			return true;
		}

		inline static std::string SerializeSnapshot(const std::set<std::string> &types, int64_t refreshedAt) {
			Poco::JSON::Object obj;
			Poco::JSON::Array arr;
			for (const auto &dt : types) arr.add(dt);
			obj.set("deviceTypes", arr);
			obj.set("lastSuccessfulRefresh", refreshedAt);
			std::ostringstream oss;
			Poco::JSON::Stringifier::stringify(obj, oss);
			return oss.str();
		}

		inline static std::optional<Snapshot> ParseSnapshot(const std::string &raw) {
			try {
				Poco::JSON::Parser parser;
				auto obj = parser.parse(raw).extract<Poco::JSON::Object::Ptr>();
				if (!obj || !obj->isArray("deviceTypes") || !obj->has("lastSuccessfulRefresh")) {
					return std::nullopt;
				}
				const auto &tsVar = obj->get("lastSuccessfulRefresh");
				if (tsVar.isEmpty() || !tsVar.isInteger()) {
					return std::nullopt;
				}
				Snapshot snap;
				snap.lastSuccessfulRefresh = tsVar.convert<int64_t>();
				if (!ParseArray(obj->getArray("deviceTypes"), snap.deviceTypes)) {
					return std::nullopt;
				}
				return snap;
			} catch (...) {
				return std::nullopt;
			}
		}

		inline std::optional<Snapshot> ReadSnapshotFromRedis(bool LogMalformed = true) {
			if (!Redis_) return std::nullopt;
			auto raw = Redis_->GetRaw(REDIS_KEY);
			if (!raw) return std::nullopt;
			auto snap = ParseSnapshot(*raw);
			if (!snap && LogMalformed) {
				poco_warning(Logger(), "DeviceTypeCache: Malformed Redis snapshot.");
			}
			return snap;
		}

		inline static bool IsSnapshotFresh(const Snapshot &snap, int64_t nowSec) {
			return snap.lastSuccessfulRefresh > 0 &&
				   (nowSec - snap.lastSuccessfulRefresh) < REFRESH_INTERVAL_SEC;
		}

		inline std::optional<std::set<std::string>> FetchFromOwfms() {
			try {
				Types::StringPairVec QueryData{{"deviceSet", "true"}};
				OpenAPIRequestGet Req(uSERVICE_FIRMWARE, "/api/v1/firmwares", QueryData, 10000);
				auto Response = Poco::makeShared<Poco::JSON::Object>();
				auto StatusCode = Req.Do(Response);
				if (StatusCode == Poco::Net::HTTPResponse::HTTP_OK) {
					std::set<std::string> parsed;
					if (Response && Response->isArray("deviceTypes") &&
						ParseArray(Response->getArray("deviceTypes"), parsed)) {
						return parsed;
					}
					poco_warning(Logger(), "DeviceTypeCache: OWFMS returned invalid deviceTypes response.");
				} else {
					poco_warning(Logger(), fmt::format(
						"DeviceTypeCache: OWFMS fetch failed (status={}).", static_cast<int>(StatusCode)));
				}
			} catch (const Poco::Exception &E) {
				Logger().log(E);
			}
			return std::nullopt;
		}

		inline std::optional<std::set<std::string>> RefreshWithLock(bool AllowDirectFallbackOnRedisDown) {
			if (!Redis_) {
				return AllowDirectFallbackOnRedisDown ? FetchFromOwfms() : std::nullopt;
			}
			const std::string token = Poco::UUIDGenerator::defaultGenerator().createRandom().toString();
			const auto lockRes = Redis_->AcquireLock(REDIS_LOCK_KEY, token, LOCK_TTL_MS);
			if (lockRes == RedisCache::LockResult::Unavailable) {
				return AllowDirectFallbackOnRedisDown ? FetchFromOwfms() : std::nullopt;
			}
			if (lockRes == RedisCache::LockResult::Busy) {
				if (AllowDirectFallbackOnRedisDown) {
					if (auto existing = ReadSnapshotFromRedis()) {
						return std::move(existing->deviceTypes);
					}
				}
				return std::nullopt;
			}

			std::optional<std::set<std::string>> result;
			const auto nowSec = static_cast<int64_t>(Utils::Now());
			if (auto existing = ReadSnapshotFromRedis(!AllowDirectFallbackOnRedisDown);
				existing && IsSnapshotFresh(*existing, nowSec)) {
				result = std::move(existing->deviceTypes);
			} else if (auto fetched = FetchFromOwfms()) {
				const auto refreshedAt = static_cast<int64_t>(Utils::Now());
				const std::string payload = SerializeSnapshot(*fetched, refreshedAt);
				if (Redis_->PublishIfLockOwned(REDIS_LOCK_KEY, token, REDIS_KEY, payload)) {
					result = std::move(fetched);
				} else {
					poco_warning(Logger(), "DeviceTypeCache: Failed to publish Redis snapshot (lock lost or Redis error).");
					if (AllowDirectFallbackOnRedisDown) {
						if (auto snap = ReadSnapshotFromRedis(false)) {
							result = std::move(snap->deviceTypes);
						} else if (!Redis_->IsRedisHealthy()) {
							result = std::move(fetched);
						}
					}
				}
			}

			(void)Redis_->ReleaseLockIfOwned(REDIS_LOCK_KEY, token);
			return result;
		}

		inline bool UpdateDeviceTypes() {
			const auto nowSec = static_cast<int64_t>(Utils::Now());
			if (auto existing = ReadSnapshotFromRedis(false);
				existing && IsSnapshotFresh(*existing, nowSec)) {
				return true;
			}
			return RefreshWithLock(false).has_value();
		}

		inline std::optional<std::set<std::string>> LoadDeviceTypes() {
			if (auto snap = ReadSnapshotFromRedis()) {
				return std::move(snap->deviceTypes);
			}
			return RefreshWithLock(true);
		}
	};

	template <typename HandlerT>
	inline bool ValidateDeviceTypeResult(HandlerT &Handler, ValidationResult Res) {
		switch (Res) {
		case ValidationResult::Valid:
			return true;
		case ValidationResult::Invalid:
			Handler.BadRequest(RESTAPI::Errors::InvalidDeviceTypes);
			return false;
		case ValidationResult::Unavailable:
			Handler.ServiceUnavailable(RESTAPI::Errors::InternalError,
									   "Device type validation service unavailable.");
			return false;
		}
		return false;
	}

	inline auto DeviceTypeCache() { return DeviceTypeCache::instance(); }

} // namespace OpenWifi
