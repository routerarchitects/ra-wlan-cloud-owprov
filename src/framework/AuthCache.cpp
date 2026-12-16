#include "framework/AuthCache.h"

#include <memory>
#include <sstream>
#include <unordered_set>

#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>
#include <Poco/Logger.h>

#include "StorageService.h"
#include "framework/RedisCache.h"

namespace OpenWifi {

	namespace {
		RedisCache *GetRedis() {
			static std::unique_ptr<RedisCache> instance = []() -> std::unique_ptr<RedisCache> {
				auto cfg = MakeRedisCacheConfig();
				if (!cfg.enabled) {
					return nullptr;
				}
				return std::make_unique<RedisCache>(cfg, Poco::Logger::get("AuthCache"));
			}();
			return instance.get();
		}

		std::string UserRolesKey(const std::string &userId) {
			return "auth-cache:rbac-user:" + userId;
		}

		std::string PolicyKey(const std::string &policyId) {
			return "auth-cache:rbac-policy:" + policyId;
		}

		bool HasString(const Poco::JSON::Object::Ptr &obj, const char *key, bool allowEmpty) {
			return obj->has(key) && !obj->isNull(key) && obj->get(key).isString() &&
				   (allowEmpty || !obj->getValue<std::string>(key).empty());
		}

		bool HasStringArray(const Poco::JSON::Object::Ptr &obj, const char *key, bool allowEmpty) {
			if (!obj->isArray(key)) {
				return false;
			}
			auto arr = obj->getArray(key);
			if (arr.isNull() || (!allowEmpty && arr->size() == 0)) {
				return false;
			}
			for (size_t i = 0; i < arr->size(); ++i) {
				const auto &e = arr->get(static_cast<unsigned int>(i));
				if (e.isEmpty() || !e.isString()) {
					return false;
				}
			}
			return true;
		}

		bool DeserializeRoles(const std::string &raw,
							  const std::string &expectedUserId,
							  std::vector<ProvObjects::ManagementRole> &roles) {
			try {
				Poco::JSON::Parser parser;
				auto parsed = parser.parse(raw);
				auto obj = parsed.extract<Poco::JSON::Object::Ptr>();
				if (obj.isNull() || !obj->isArray("roles")) {
					return false;
				}
				auto arr = obj->getArray("roles");
				std::vector<ProvObjects::ManagementRole> out;
				out.reserve(arr->size());
				for (size_t i = 0; i < arr->size(); ++i) {
					auto roleObj = arr->getObject(static_cast<unsigned int>(i));
					if (roleObj.isNull() ||
						!HasString(roleObj, "id", false) ||
						!HasString(roleObj, "managementPolicy", false) ||
						!HasString(roleObj, "entity", true) ||
						!HasString(roleObj, "venue", true) ||
						!HasStringArray(roleObj, "users", false)) {
						return false;
					}
					ProvObjects::ManagementRole role;
					if (!role.from_json(roleObj)) {
						return false;
					}
					bool hasExpectedUser = false;
					for (const auto &u : role.users) {
						if (u == expectedUserId) {
							hasExpectedUser = true;
							break;
						}
					}
					if (!hasExpectedUser) {
						return false;
					}
					out.push_back(std::move(role));
				}
				roles = std::move(out);
				return true;
			} catch (...) {
				return false;
			}
		}

		std::string SerializeRoles(const std::vector<ProvObjects::ManagementRole> &roles) {
			Poco::JSON::Object root;
			Poco::JSON::Array arr;
			for (const auto &role : roles) {
				Poco::JSON::Object roleObj;
				role.to_json(roleObj);
				arr.add(roleObj);
			}
			root.set("roles", arr);
			std::ostringstream oss;
			root.stringify(oss);
			return oss.str();
		}

		bool DeserializePolicy(const std::string &raw,
							   const std::string &expectedPolicyId,
							   ProvObjects::ManagementPolicy &policy) {
			try {
				Poco::JSON::Parser parser;
				auto parsed = parser.parse(raw);
				auto obj = parsed.extract<Poco::JSON::Object::Ptr>();
				if (obj.isNull() || !obj->isObject("policy")) {
					return false;
				}
				auto policyObj = obj->getObject("policy");
				if (policyObj.isNull() ||
					!HasString(policyObj, "id", false) ||
					!policyObj->isArray("entries")) {
					return false;
				}
				auto entriesArr = policyObj->getArray("entries");
				for (size_t i = 0; i < entriesArr->size(); ++i) {
					auto entryObj = entriesArr->getObject(static_cast<unsigned int>(i));
					if (entryObj.isNull() ||
						!HasStringArray(entryObj, "resources", true) ||
						!HasStringArray(entryObj, "access", true)) {
						return false;
					}
				}
				ProvObjects::ManagementPolicy parsedPolicy;
				if (!parsedPolicy.from_json(policyObj) || parsedPolicy.info.id != expectedPolicyId) {
					return false;
				}
				policy = std::move(parsedPolicy);
				return true;
			} catch (...) {
				return false;
			}
		}

		std::string SerializePolicy(const ProvObjects::ManagementPolicy &policy) {
			Poco::JSON::Object root;
			Poco::JSON::Object policyObj;
			policy.to_json(policyObj);
			root.set("policy", policyObj);
			std::ostringstream oss;
			root.stringify(oss);
			return oss.str();
		}
	} // namespace

	bool AuthCache::GetUserRoles(const std::string &userId,
								 std::vector<ProvObjects::ManagementRole> &roles,
								 ORM::ReadErrors errors) {
		roles.clear();
		if (userId.empty()) {
			return false;
		}

		const std::string key = UserRolesKey(userId);
		auto *redis = GetRedis();
		if (redis != nullptr) {
			if (auto raw = redis->GetRaw(key)) {
				if (DeserializeRoles(*raw, userId, roles)) {
					return !roles.empty();
				}
				// Malformed or mismatched entry: best-effort delete and reload from PostgreSQL.
				(void)redis->DeleteRaw(key);
			}
		}

		const bool readOk = StorageService()->RolesDB().GetRolesByUser(userId, roles, ORM::ReadErrors::Propagate);
		if (!readOk) {
			if (errors == ORM::ReadErrors::Propagate) {
				throw ORM::ReadFailure();
			}
			roles.clear();
			return false;
		}

		if (redis != nullptr && !roles.empty()) {
			(void)redis->SetRawWithTtl(key, SerializeRoles(roles), redis->CacheTtlSec());
		}

		return !roles.empty();
	}

	bool AuthCache::GetPolicy(const std::string &policyId, ProvObjects::ManagementPolicy &policy,
							  ORM::ReadErrors errors) {
		if (policyId.empty()) {
			return false;
		}

		const std::string key = PolicyKey(policyId);
		auto *redis = GetRedis();
		if (redis != nullptr) {
			if (auto raw = redis->GetRaw(key)) {
				if (DeserializePolicy(*raw, policyId, policy)) {
					return true;
				}
				// Malformed or mismatched entry: best-effort delete and reload from PostgreSQL.
				(void)redis->DeleteRaw(key);
			}
		}

		if (!StorageService()->PolicyDB().GetRecord("id", policyId, policy, errors)) {
			return false;
		}

		if (redis != nullptr) {
			(void)redis->SetRawWithTtl(key, SerializePolicy(policy), redis->CacheTtlSec());
		}

		return true;
	}

	void AuthCache::InvalidateUser(const std::string &userId) {
		if (userId.empty()) {
			return;
		}
		if (auto *redis = GetRedis()) {
			if (!redis->DeleteRaw(UserRolesKey(userId))) {
				poco_error(Poco::Logger::get("AuthCache"),
						   "AuthCache: failed to invalidate Redis user role cache for " + userId);
			}
		}
	}

	void AuthCache::InvalidateUsers(const std::vector<std::string> &userIds) {
		if (userIds.empty()) {
			return;
		}
		std::unordered_set<std::string> uniqueIds;
		uniqueIds.reserve(userIds.size());
		for (const auto &id : userIds) {
			if (!id.empty() && uniqueIds.insert(id).second) {
				InvalidateUser(id);
			}
		}
	}

	void AuthCache::InvalidatePolicy(const std::string &policyId) {
		if (policyId.empty()) {
			return;
		}
		if (auto *redis = GetRedis()) {
			if (!redis->DeleteRaw(PolicyKey(policyId))) {
				poco_error(Poco::Logger::get("AuthCache"),
						   "AuthCache: failed to invalidate Redis policy cache for " + policyId);
			}
		}
	}

} // namespace OpenWifi
