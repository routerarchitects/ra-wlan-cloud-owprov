//
// Created by stephane bourque on 2022-10-25.
//

#pragma once

#include <memory>
#include <mutex>
#include <string>

#include "RESTObjects/RESTAPI_SecurityObjects.h"
#include "framework/RedisCache.h"
#include "framework/SubSystemServer.h"
#include "framework/utils.h"

namespace OpenWifi {

	class AuthClient : public SubSystemServer {

	  public:
		explicit AuthClient() noexcept
			: SubSystemServer("Authentication", "AUTH-CLNT", "authentication") {}

		static auto instance() {
			static auto instance_ = new AuthClient;
			return instance_;
		}

		inline int Start() override {
			auto Client = std::make_shared<RedisCache>(MakeRedisCacheConfig(), Logger());
			std::lock_guard<std::mutex> Lock(RedisMutex_);
			Redis_ = std::move(Client);
			return 0;
		}

		inline void Stop() override {
			poco_information(Logger(), "Stopping...");
			std::shared_ptr<RedisCache> OldRedis;
			{
				std::lock_guard<std::mutex> Lock(RedisMutex_);
				OldRedis = std::move(Redis_);
			}
			OldRedis.reset();
			poco_information(Logger(), "Stopped...");
		}

		[[nodiscard]] inline static std::string MakeTokenCacheKey(const std::string &Token) {
			return Token.empty() ? std::string{} : "auth-cache:token:" + Utils::ComputeHash(Token);
		}

		[[nodiscard]] inline static std::string MakeApiKeyCacheKey(const std::string &ApiKey) {
			return ApiKey.empty() ? std::string{} : "auth-cache:apikey:" + Utils::ComputeHash(ApiKey);
		}

		void RemovedCachedToken(const std::string &Token);

		inline static bool IsTokenExpired(const SecurityObjects::WebToken &T) {
			return ((T.expires_in_ + T.created_) <= Utils::Now());
		}

		bool RetrieveTokenInformation(const std::string &SessionToken,
									  SecurityObjects::UserInfoAndPolicy &UInfo, std::uint64_t TID,
									  bool &Expired, bool &Contacted, bool Sub = false);

		bool RetrieveApiKeyInformation(const std::string &SessionToken,
									   SecurityObjects::UserInfoAndPolicy &UInfo, std::uint64_t TID,
									   bool &Expired, bool &Contacted, bool &Suspended);

		bool IsAuthorized(const std::string &SessionToken,
						  SecurityObjects::UserInfoAndPolicy &UInfo, std::uint64_t TID,
						  bool &Expired, bool &Contacted, bool Sub = false);

		bool IsValidApiKey(const std::string &SessionToken,
						   SecurityObjects::UserInfoAndPolicy &UInfo, std::uint64_t TID,
						   bool &Expired, bool &Contacted, bool &Suspended);

	  private:
		[[nodiscard]] std::shared_ptr<RedisCache> GetRedis() const {
			std::lock_guard<std::mutex> Lock(RedisMutex_);
			return Redis_;
		}

		mutable std::mutex RedisMutex_;
		std::shared_ptr<RedisCache> Redis_;
	};

	inline auto AuthClient() { return AuthClient::instance(); }

} // namespace OpenWifi
