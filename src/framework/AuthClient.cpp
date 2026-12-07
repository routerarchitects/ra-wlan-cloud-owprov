/*
 * SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
 * Copyright (c) 2025 Infernet Systems Pvt Ltd
 * Portions copyright (c) Telecom Infra Project (TIP), BSD-3-Clause
 */

//
// Created by stephane bourque on 2022-10-25.
//

#include <algorithm>
#include <limits>
#include <sstream>

#include "Poco/JSON/Object.h"
#include "Poco/JSON/Parser.h"
#include "Poco/JSON/Stringifier.h"
#include "Poco/Net/HTTPServerResponse.h"

#include "fmt/format.h"
#include "framework/AuthClient.h"
#include "framework/MicroServiceNames.h"
#include "framework/OpenAPIRequests.h"
#include "framework/utils.h"

namespace OpenWifi {
	namespace {
		Poco::JSON::Object::Ptr BuildSanitizedAuthObject(const SecurityObjects::UserInfoAndPolicy &UInfo) {
			auto Obj = Poco::makeShared<Poco::JSON::Object>();
			UInfo.to_json(*Obj);
			if (Obj->isObject("tokenInfo")) {
				const auto &Var = Obj->get("tokenInfo");
				Poco::JSON::Object::Ptr TokenObj;
				if (Var.type() == typeid(Poco::JSON::Object::Ptr)) {
					if (auto Ptr = Var.extract<Poco::JSON::Object::Ptr>()) {
						TokenObj = Poco::makeShared<Poco::JSON::Object>(*Ptr);
					}
				} else if (Var.type() == typeid(Poco::JSON::Object)) {
					TokenObj = Poco::makeShared<Poco::JSON::Object>(Var.extract<Poco::JSON::Object>());
				}
				if (TokenObj) {
					TokenObj->remove("access_token");
					TokenObj->remove("refresh_token");
					Obj->set("tokenInfo", TokenObj);
				}
			}
			return Obj;
		}

		std::string StringifyJson(const Poco::JSON::Object &Obj) {
			std::ostringstream oss;
			Poco::JSON::Stringifier::stringify(Obj, oss);
			return oss.str();
		}

		std::string SerializeTokenEntry(const SecurityObjects::UserInfoAndPolicy &UInfo) {
			return StringifyJson(*BuildSanitizedAuthObject(UInfo));
		}

		bool ParseUInt64Field(const Poco::JSON::Object::Ptr &Obj, const char *Field,
							  std::uint64_t &Out, bool RequirePositive = false) {
			if (!Obj || !Obj->has(Field)) {
				return false;
			}
			const auto &Var = Obj->get(Field);
			if (Var.isEmpty() || !Var.isInteger() || Var.isString()) {
				return false;
			}
			const auto Val = Var.convert<std::int64_t>();
			if (Val < 0 || (RequirePositive && Val == 0)) {
				return false;
			}
			Out = static_cast<std::uint64_t>(Val);
			return true;
		}

		bool ParseAuthObjects(const Poco::JSON::Object::Ptr &Obj,
							  SecurityObjects::UserInfoAndPolicy &UInfo) {
			if (!Obj || !Obj->isObject("tokenInfo") || !Obj->isObject("userInfo")) {
				return false;
			}
			auto TokenObj = Obj->getObject("tokenInfo");
			auto UserObj = Obj->getObject("userInfo");
			if (!TokenObj || !UserObj) {
				return false;
			}
			SecurityObjects::UserInfoAndPolicy Parsed;
			if (!Parsed.webtoken.from_json(TokenObj) || !Parsed.userinfo.from_json(UserObj)) {
				return false;
			}
			UInfo = std::move(Parsed);
			return true;
		}

		bool DeserializeTokenObject(const Poco::JSON::Object::Ptr &Obj,
									SecurityObjects::UserInfoAndPolicy &UInfo,
									bool RequireTokenExpiry) {
			SecurityObjects::UserInfoAndPolicy Parsed;
			if (!ParseAuthObjects(Obj, Parsed)) {
				return false;
			}
			if (RequireTokenExpiry) {
				auto TokenObj = Obj->getObject("tokenInfo");
				std::uint64_t Tmp = 0;
				if (!ParseUInt64Field(TokenObj, "created", Tmp, true) ||
					!ParseUInt64Field(TokenObj, "expires_in", Tmp, true)) {
					return false;
				}
			}
			if (Parsed.userinfo.id.empty() || Parsed.userinfo.email.empty() ||
				Parsed.userinfo.userRole == SecurityObjects::UNKNOWN) {
				return false;
			}
			UInfo = std::move(Parsed);
			return true;
		}

		bool DeserializeTokenEntry(const std::string &Raw,
								   SecurityObjects::UserInfoAndPolicy &UInfo) {
			try {
				Poco::JSON::Parser Parser;
				auto Obj = Parser.parse(Raw).extract<Poco::JSON::Object::Ptr>();
				return DeserializeTokenObject(Obj, UInfo, true);
			} catch (...) {
				return false;
			}
		}

		std::string SerializeApiKeyEntry(const SecurityObjects::UserInfoAndPolicy &UInfo,
										 std::uint64_t ExpiresOn) {
			Poco::JSON::Object Root;
			Root.set("auth", BuildSanitizedAuthObject(UInfo));
			Root.set("expiresOn", ExpiresOn);
			return StringifyJson(Root);
		}

		bool DeserializeApiKeyEntry(const std::string &Raw,
									SecurityObjects::UserInfoAndPolicy &UInfo,
									std::uint64_t &ExpiresOn) {
			try {
				Poco::JSON::Parser Parser;
				auto Root = Parser.parse(Raw).extract<Poco::JSON::Object::Ptr>();
				return Root && Root->isObject("auth") &&
					   ParseUInt64Field(Root, "expiresOn", ExpiresOn) &&
					   DeserializeTokenObject(Root->getObject("auth"), UInfo, false);
			} catch (...) {
				return false;
			}
		}

		template <typename Fn>
		void CacheAuthEntry(Poco::Logger &Log, const std::shared_ptr<RedisCache> &Redis,
							const std::string &CacheKey, const char *Kind,
							const std::string &SessionToken, std::uint64_t RemainingSec,
							Fn &&MakePayload) {
			if (!Redis || SessionToken.empty() || RemainingSec == 0) {
				return;
			}
			try {
				const int ConfiguredTtl = Redis->Config().authCacheTtlSec;
				const std::uint64_t AuthTtl =
					ConfiguredTtl > 0 ? static_cast<std::uint64_t>(ConfiguredTtl) : 300ULL;
				const int Ttl = static_cast<int>(std::min<std::uint64_t>(
					std::min(RemainingSec, AuthTtl),
					static_cast<std::uint64_t>(std::numeric_limits<int>::max())));
				if (Ttl > 0 && !Redis->SetRawWithTtl(CacheKey, MakePayload(), Ttl)) {
					poco_debug(Log, fmt::format("AuthClient: Failed to write cached {}={} to Redis.",
												Kind, Utils::SanitizeToken(SessionToken)));
				}
			} catch (...) {
				poco_warning(Log, fmt::format("AuthClient: Failed to cache validated {}={} in Redis.",
											  Kind, Utils::SanitizeToken(SessionToken)));
			}
		}
	} // namespace

	void AuthClient::RemovedCachedToken(const std::string &Token) {
		auto Redis = GetRedis();
		if (!Redis || Token.empty()) {
			return;
		}
		const std::string Sanitized = Utils::SanitizeToken(Token);
		if (!Redis->DeleteRaw(MakeTokenCacheKey(Token))) {
			poco_warning(Logger(),
						 fmt::format("AuthClient: Failed to delete cached token={} from Redis; "
									 "revoked entry may remain until TTL expiry.",
									 Sanitized));
		}
		if (!Redis->DeleteRaw(MakeApiKeyCacheKey(Token))) {
			poco_warning(Logger(),
						 fmt::format("AuthClient: Failed to delete cached API key={} from Redis; "
									 "revoked entry may remain until TTL expiry.",
									 Sanitized));
		}
	}

	bool AuthClient::RetrieveTokenInformation(const std::string &SessionToken,
											  SecurityObjects::UserInfoAndPolicy &UInfo,
											  std::uint64_t TID, bool &Expired, bool &Contacted,
											  bool Sub) {
		try {
			Types::StringPairVec QueryData;
			QueryData.push_back(std::make_pair("token", SessionToken));
			std::string AlternateURIForLogging = fmt::format(
				"{}?token={}", Sub ? "/api/v1/validateSubToken" : "/api/v1/validateToken",
				Utils::SanitizeToken(SessionToken));
			OpenAPIRequestGet Req(uSERVICE_SECURITY,
								  Sub ? "/api/v1/validateSubToken" : "/api/v1/validateToken",
								  QueryData, 10000, AlternateURIForLogging);
			Poco::JSON::Object::Ptr Response;

			auto StatusCode = Req.Do(Response);
			if (StatusCode == Poco::Net::HTTPServerResponse::HTTP_GATEWAY_TIMEOUT) {
				Contacted = false;
				return false;
			}

			Contacted = true;
			if (StatusCode == Poco::Net::HTTPServerResponse::HTTP_OK) {
				if (ParseAuthObjects(Response, UInfo)) {
					if (IsTokenExpired(UInfo.webtoken)) {
						Expired = true;
						return false;
					}
					Expired = false;
					const std::uint64_t Now = Utils::Now();
					const std::uint64_t TokenExpiry = UInfo.webtoken.created_ + UInfo.webtoken.expires_in_;
					if (TokenExpiry > Now) {
						CacheAuthEntry(Logger(), GetRedis(), MakeTokenCacheKey(SessionToken), "token",
									   SessionToken, TokenExpiry - Now,
									   [&]() { return SerializeTokenEntry(UInfo); });
					}
					return true;
				} else {
					return false;
				}
			}
		} catch (...) {
			poco_error(Logger(), fmt::format("Failed to retrieve token={} for TID={}",
											 Utils::SanitizeToken(SessionToken), TID));
		}
		Expired = false;
		return false;
	}

	bool AuthClient::IsAuthorized(const std::string &SessionToken,
								  SecurityObjects::UserInfoAndPolicy &UInfo, std::uint64_t TID,
								  bool &Expired, bool &Contacted, bool Sub) {
		if (SessionToken.empty()) {
			Expired = false;
			Contacted = true;
			return false;
		}

		if (auto Redis = GetRedis()) {
			const std::string CacheKey = MakeTokenCacheKey(SessionToken);
			if (auto Raw = Redis->GetRaw(CacheKey)) {
				if (DeserializeTokenEntry(*Raw, UInfo)) {
					if (IsTokenExpired(UInfo.webtoken)) {
						Expired = true;
						(void)Redis->DeleteRaw(CacheKey);
						return false;
					}
					UInfo.webtoken.access_token_ = SessionToken;
					Expired = false;
					return true;
				}
				poco_warning(Logger(), fmt::format("AuthClient: Malformed Redis token entry for key '{}'; deleting and revalidating.", CacheKey));
				(void)Redis->DeleteRaw(CacheKey);
			}
		}

		if (Sub) {
			return RetrieveTokenInformation(SessionToken, UInfo, TID, Expired, Contacted, true);
		}
		if (RetrieveTokenInformation(SessionToken, UInfo, TID, Expired, Contacted, false)) {
			return true;
		}
		if (!Contacted || Expired) {
			return false;
		}

		/*
		 * Try validating as a subscriber token only when OWSEC was reachable and
		 * did not reject the token as expired.
		 */
		return RetrieveTokenInformation(SessionToken, UInfo, TID, Expired, Contacted, true);
	}

	bool AuthClient::RetrieveApiKeyInformation(const std::string &SessionToken,
											   SecurityObjects::UserInfoAndPolicy &UInfo,
											   std::uint64_t TID, bool &Expired, bool &Contacted,
											   [[maybe_unused]] bool &Suspended) {
		try {
			Types::StringPairVec QueryData;
			QueryData.push_back(std::make_pair("apikey", SessionToken));
			std::string AlternateURIForLogging =
				fmt::format("/api/v1/validateApiKey?apiKey={}", Utils::SanitizeToken(SessionToken));
			OpenAPIRequestGet Req(uSERVICE_SECURITY, "/api/v1/validateApiKey", QueryData, 10000,
								  AlternateURIForLogging);
			Poco::JSON::Object::Ptr Response;

			auto StatusCode = Req.Do(Response);
			if (StatusCode == Poco::Net::HTTPServerResponse::HTTP_GATEWAY_TIMEOUT) {
				Contacted = false;
				return false;
			}

			Contacted = true;
			if (StatusCode == Poco::Net::HTTPServerResponse::HTTP_OK) {
				std::uint64_t ExpiresOn = 0;
				if (ParseAuthObjects(Response, UInfo) &&
					ParseUInt64Field(Response, "expiresOn", ExpiresOn)) {
					const std::uint64_t Now = Utils::Now();
					if (ExpiresOn != 0 && ExpiresOn <= Now) {
						Expired = true;
						return false;
					}
					Expired = false;
					const std::uint64_t Remaining =
						(ExpiresOn == 0) ? std::numeric_limits<std::uint64_t>::max()
										 : (ExpiresOn - Now);
					CacheAuthEntry(Logger(), GetRedis(), MakeApiKeyCacheKey(SessionToken), "API key",
								   SessionToken, Remaining,
								   [&]() { return SerializeApiKeyEntry(UInfo, ExpiresOn); });
					return true;
				} else {
					return false;
				}
			}
		} catch (...) {
			poco_error(Logger(), fmt::format("Failed to retrieve api key={} for TID={}",
											 Utils::SanitizeToken(SessionToken), TID));
		}
		Expired = false;
		return false;
	}

	bool AuthClient::IsValidApiKey(const std::string &SessionToken,
								   SecurityObjects::UserInfoAndPolicy &UInfo, std::uint64_t TID,
								   bool &Expired, bool &Contacted, bool &Suspended) {
		if (SessionToken.empty()) {
			Expired = false;
			Contacted = true;
			return false;
		}

		if (auto Redis = GetRedis()) {
			const std::string CacheKey = MakeApiKeyCacheKey(SessionToken);
			if (auto Raw = Redis->GetRaw(CacheKey)) {
				std::uint64_t ExpiresOn = 0;
				if (DeserializeApiKeyEntry(*Raw, UInfo, ExpiresOn)) {
					if (ExpiresOn != 0 && ExpiresOn <= Utils::Now()) {
						Expired = true;
						(void)Redis->DeleteRaw(CacheKey);
						return false;
					}
					Expired = false;
					return true;
				}
				poco_warning(Logger(), fmt::format("AuthClient: Malformed Redis API-key entry for key '{}'; deleting and revalidating.", CacheKey));
				(void)Redis->DeleteRaw(CacheKey);
			}
		}
		return RetrieveApiKeyInformation(SessionToken, UInfo, TID, Expired, Contacted, Suspended);
	}

} // namespace OpenWifi
