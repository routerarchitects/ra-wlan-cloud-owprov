// SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
// Copyright (c) 2025 Infernet Systems Pvt Ltd
// Portions copyright (c) Telecom Infra Project (TIP), BSD-3-Clause
//
// Created by stephane bourque on 2022-02-23.
//

#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "framework/AppServiceRegistry.h"
#include "framework/KafkaManager.h"
#include "framework/KafkaTopics.h"
#include "framework/MicroServiceNames.h"
#include "framework/OpenAPIRequests.h"
#include "framework/SubSystemServer.h"

#include "Poco/JSON/Parser.h"
#include "Poco/Timer.h"

namespace OpenWifi {

	class DeviceTypeCache : public SubSystemServer {
	  public:
		inline static auto instance() {
			static auto instance_ = new DeviceTypeCache;
			return instance_;
		}

		inline int Start() final {
			InitializeCache();

			{
				std::lock_guard<std::mutex> lock(RefreshMutex_);
				Stopping_ = false;
				RefreshRequested_ = false;
			}
			RefreshThread_ = std::thread([this]() { RefreshLoop(); });

			if (FirmwareEventsWatcherId_ == 0) {
				Types::TopicNotifyFunction onFirmwareEvent =
					[this](const std::string &, const std::string &Payload) {
						std::string CatalogVersion;
						try {
							Poco::JSON::Parser Parser;
							auto Parsed = Parser.parse(Payload);
							if (Parsed.type() == typeid(Poco::JSON::Object::Ptr)) {
								auto Obj = Parsed.extract<Poco::JSON::Object::Ptr>();
								if (Obj && Obj->has("catalogVersion") &&
									Obj->get("catalogVersion").isString()) {
									CatalogVersion = Obj->get("catalogVersion").toString();
								}
							}
						} catch (...) {
						}
						RequestRefresh(CatalogVersion);
					};
				FirmwareEventsWatcherId_ = KafkaManager()->RegisterTopicWatcher(
					KafkaTopics::FIRMWARE_EVENTS, onFirmwareEvent, KafkaConsumerType::Broadcast);
			}

			TimerCallback_ = std::make_unique<Poco::TimerCallback<DeviceTypeCache>>(
				*this, &DeviceTypeCache::onTimer);
			Timer_.setStartInterval(60 * 1000);				// first run in 60 seconds
			Timer_.setPeriodicInterval(1 * 60 * 60 * 1000); // 1 hour fallback
			Timer_.start(*TimerCallback_);
			return 0;
		}

		inline void Stop() final {
			Timer_.stop();
			if (FirmwareEventsWatcherId_ != 0) {
				KafkaManager()->UnregisterTopicWatcher(
					KafkaTopics::FIRMWARE_EVENTS, FirmwareEventsWatcherId_,
					KafkaConsumerType::Broadcast);
				FirmwareEventsWatcherId_ = 0;
			}
			{
				std::lock_guard<std::mutex> lock(RefreshMutex_);
				Stopping_ = true;
			}
			RefreshCV_.notify_all();
			if (RefreshThread_.joinable()) {
				RefreshThread_.join();
			}
		}

		inline void onTimer([[maybe_unused]] Poco::Timer &timer) { RequestRefresh(); }

		inline void RequestRefresh(const std::string &CatalogVersion = "") {
			{
				std::lock_guard<std::mutex> lock(RefreshMutex_);
				RefreshRequested_ = true;
				if (!CatalogVersion.empty()) {
					PendingCatalogVersion_ = CatalogVersion;
				}
			}
			RefreshCV_.notify_one();
		}

		inline bool IsAcceptableDeviceType(const std::string &D) const {
			std::lock_guard<std::mutex> G(CacheMutex_);
			return (DeviceTypes_.find(D) != DeviceTypes_.end());
		}

		inline bool AreAcceptableDeviceTypes(const Types::StringVec &S,
											 bool WildCardAllowed = true) const {
			std::lock_guard<std::mutex> G(CacheMutex_);
			for (const auto &i : S) {
				if (WildCardAllowed && i == "*") {
					// We allow wildcards
				} else if (DeviceTypes_.find(i) == DeviceTypes_.end()) {
					return false;
				}
			}
			return true;
		}

	  private:
		Poco::Timer Timer_;
		mutable std::mutex CacheMutex_;
		std::set<std::string> DeviceTypes_;
		std::unique_ptr<Poco::TimerCallback<DeviceTypeCache>> TimerCallback_;
		std::uint64_t FirmwareEventsWatcherId_ = 0;
		std::mutex RefreshMutex_;
		std::condition_variable RefreshCV_;
		bool Stopping_ = false;
		bool RefreshRequested_ = false;
		std::string PendingCatalogVersion_;
		std::thread RefreshThread_;

		inline DeviceTypeCache() noexcept
			: SubSystemServer("DeviceTypes", "DEV-TYPES", "devicetypes") {}

		inline void RefreshLoop() {
			constexpr auto InitialDelay = std::chrono::milliseconds(250);
			constexpr unsigned MaxRetries = 3;
			std::unique_lock<std::mutex> lock(RefreshMutex_);
			while (!Stopping_) {
				RefreshCV_.wait(lock, [this]() { return Stopping_ || RefreshRequested_; });
				for (unsigned Attempt = 0; !Stopping_; ++Attempt) {
					RefreshRequested_ = false;
					const std::string RequestedVersion = std::move(PendingCatalogVersion_);
					PendingCatalogVersion_.clear();
					lock.unlock();
					const bool Updated = UpdateDeviceTypes(RequestedVersion);
					lock.lock();
					if (Updated || Attempt == MaxRetries) {
						break;
					}
					if (!RequestedVersion.empty() && PendingCatalogVersion_.empty()) {
						PendingCatalogVersion_ = RequestedVersion;
					}
					// Coalesce incoming notifications into the retry without bypassing the delay.
					RefreshCV_.wait_for(lock, InitialDelay * (1u << Attempt),
										[this]() { return Stopping_; });
				}
			}
		}

		inline void InitializeCache() {
			std::vector<std::string> DeviceTypes;
			AppServiceRegistry().Get("deviceTypes", DeviceTypes);

			std::lock_guard<std::mutex> G(CacheMutex_);
			for (const auto &s : DeviceTypes) {
				if (!s.empty()) {
					DeviceTypes_.insert(s);
				}
			}
		}

		inline static bool AppendStringArray(const Poco::JSON::Array::Ptr &Array,
											 std::set<std::string> &Out) {
			if (!Array) {
				return false;
			}
			for (const auto &i : *Array) {
				if (!i.isString()) {
					return false;
				}
				auto Value = i.toString();
				if (!Value.empty()) {
					Out.insert(std::move(Value));
				}
			}
			return true;
		}

		inline bool FetchDeviceSet(std::set<std::string> &Out,
								   const std::string &CatalogVersion = "") {
			try {
				Types::StringPairVec QueryData;
				QueryData.emplace_back("deviceSet", "true");
				if (!CatalogVersion.empty()) {
					QueryData.emplace_back("catalogVersion", CatalogVersion);
				}
				OpenAPIRequestGet Req(uSERVICE_FIRMWARE, "/api/v1/firmwares", QueryData, 10000);

				auto Response = Poco::makeShared<Poco::JSON::Object>();
				auto StatusCode = Req.Do(Response);
				if (StatusCode == Poco::Net::HTTPResponse::HTTP_OK && Response &&
					Response->isArray("deviceTypes")) {
					if (!AppendStringArray(Response->getArray("deviceTypes"), Out)) {
						poco_warning(Logger(), "FMS deviceTypes array contains a non-string value");
						return false;
					}
					if (Response->has("missingDeviceSet")) {
						if (!Response->isObject("missingDeviceSet")) {
							poco_warning(Logger(), "FMS missingDeviceSet field is not an object");
							return false;
						}
						auto MissingObj = Response->getObject("missingDeviceSet");
						if (!MissingObj || !MissingObj->isArray("deviceTypes") ||
							!AppendStringArray(MissingObj->getArray("deviceTypes"), Out)) {
							poco_warning(Logger(),
										 "FMS missingDeviceSet.deviceTypes is invalid");
							return false;
						}
					}
					return true;
				}
				poco_warning(Logger(), Poco::format("FMS deviceSet=true query returned status %d",
													static_cast<int>(StatusCode)));
			} catch (const Poco::Exception &E) {
				Logger().log(E);
			}
			return false;
		}

		inline bool UpdateDeviceTypes(const std::string &CatalogVersion = "") {
			std::set<std::string> MergedTypes;
			if (!FetchDeviceSet(MergedTypes, CatalogVersion)) {
				return false;
			}

			std::vector<std::string> PersistedTypes;
			{
				std::lock_guard<std::mutex> G(CacheMutex_);
				DeviceTypes_ = std::move(MergedTypes);
				PersistedTypes.assign(DeviceTypes_.begin(), DeviceTypes_.end());
			}
			AppServiceRegistry().Set("deviceTypes", PersistedTypes);
			return true;
		}
	};

	inline auto DeviceTypeCache() { return DeviceTypeCache::instance(); }

} // namespace OpenWifi
