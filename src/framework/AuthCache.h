#pragma once

#include <string>
#include <vector>

#include "RESTObjects/RESTAPI_ProvObjects.h"
#include "framework/orm.h"

namespace OpenWifi {

	class AuthCache {
	  public:
		static AuthCache *GetInstance() {
			static AuthCache Instance;
			return &Instance;
		}

		/// Shared cache-aside lookup for a user's ManagementRoles.
		/// Returns true if the user has at least one role, false otherwise (including cached empty).
		bool GetUserRoles(const std::string &userId,
						  std::vector<ProvObjects::ManagementRole> &roles,
						  ORM::ReadErrors errors = ORM::ReadErrors::Suppress);

		/// Shared cache-aside lookup for a ManagementPolicy by ID.
		/// Returns true if found, false otherwise.
		bool GetPolicy(const std::string &policyId, ProvObjects::ManagementPolicy &policy,
					   ORM::ReadErrors errors = ORM::ReadErrors::Suppress);

		/// Targeted shared Redis invalidation for a single user's role cache.
		void InvalidateUser(const std::string &userId);

		/// Targeted shared Redis invalidation for a deduplicated list of users.
		void InvalidateUsers(const std::vector<std::string> &userIds);

		/// Targeted shared Redis invalidation for a single policy cache.
		void InvalidatePolicy(const std::string &policyId);

	  private:
		AuthCache() = default;
		~AuthCache() = default;
		AuthCache(const AuthCache &) = delete;
		AuthCache &operator=(const AuthCache &) = delete;
	};

} // namespace OpenWifi
