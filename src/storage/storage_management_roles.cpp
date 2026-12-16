//
//	License type: BSD 3-Clause License
//	License copy: https://github.com/Telecominfraproject/wlan-cloud-ucentralgw/blob/master/LICENSE
//
//	Created by Stephane Bourque on 2021-03-04.
//	Arilia Wireless Inc.
//

#include "storage_management_roles.h"
#include <unordered_set>
#include <Poco/JSON/Parser.h>
#include "RESTObjects/RESTAPI_SecurityObjects.h"
#include "framework/OpenWifiTypes.h"
#include "framework/RESTAPI_utils.h"

namespace OpenWifi {

	static ORM::FieldVec RolesDB_Fields{// object info
										ORM::Field{"id", 64, true},
										ORM::Field{"name", ORM::FieldType::FT_TEXT},
										ORM::Field{"description", ORM::FieldType::FT_TEXT},
										ORM::Field{"notes", ORM::FieldType::FT_TEXT},
										ORM::Field{"created", ORM::FieldType::FT_BIGINT},
										ORM::Field{"modified", ORM::FieldType::FT_BIGINT},
										ORM::Field{"managementPolicy", ORM::FieldType::FT_TEXT},
										ORM::Field{"users", ORM::FieldType::FT_TEXT},
										ORM::Field{"inUse", ORM::FieldType::FT_TEXT},
										ORM::Field{"tags", ORM::FieldType::FT_TEXT},
										ORM::Field{"entity", ORM::FieldType::FT_TEXT},
										ORM::Field{"venue", ORM::FieldType::FT_TEXT}};

	static ORM::IndexVec RolesDB_Indexes{
		{std::string("roles_name_index"),
		 ORM::IndexEntryVec{{std::string("name"), ORM::Indextype::ASC}}}};

	ManagementRoleDB::ManagementRoleDB(OpenWifi::DBType T, Poco::Data::SessionPool &P,
									   Poco::Logger &L)
		: DB(T, "roles", RolesDB_Fields, RolesDB_Indexes, P, L, "rol") {}

	bool ManagementRoleDB::Create() {
		try {
			Poco::Data::Session Session = Pool_.get();
			if (Type_ == OpenWifi::DBType::mysql) {
				std::string Statement =
					"CREATE TABLE IF NOT EXISTS " + TableName_ + " ("
					"id VARCHAR(64) UNIQUE PRIMARY KEY, "
					"name TEXT, "
					"description TEXT, "
					"notes TEXT, "
					"created BIGINT, "
					"modified BIGINT, "
					"managementPolicy VARCHAR(64) NOT NULL, "
					"users TEXT, "
					"inUse TEXT, "
					"tags TEXT, "
					"entity TEXT, "
					"venue TEXT, "
					"CONSTRAINT fk_roles_management_policy FOREIGN KEY (managementPolicy) REFERENCES policies(id) ON DELETE RESTRICT, "
					"INDEX roles_name_index (name(255)), "
					"INDEX roles_management_policy_idx (managementPolicy)"
					");";
				Session << Statement, Poco::Data::Keywords::now;

				uint64_t HasIndex = 0;
				std::string CheckIndex =
					"SELECT COUNT(*) FROM information_schema.statistics "
					"WHERE table_schema = DATABASE() AND table_name = '" + TableName_ + "' AND index_name = 'roles_name_index'";
				Session << CheckIndex, Poco::Data::Keywords::into(HasIndex), Poco::Data::Keywords::now;
				if (HasIndex == 0) {
					Session << "CREATE INDEX roles_name_index ON " + TableName_ + " (name(255));", Poco::Data::Keywords::now;
				}

				uint64_t HasPolicyIndex = 0;
				std::string CheckPolicyIndex =
					"SELECT COUNT(*) FROM information_schema.statistics "
					"WHERE table_schema = DATABASE() AND table_name = '" + TableName_ + "' AND index_name = 'roles_management_policy_idx'";
				Session << CheckPolicyIndex, Poco::Data::Keywords::into(HasPolicyIndex), Poco::Data::Keywords::now;
				if (HasPolicyIndex == 0) {
					Session << "CREATE INDEX roles_management_policy_idx ON " + TableName_ + " (managementPolicy);", Poco::Data::Keywords::now;
				}
			} else {
				std::string Statement =
					"CREATE TABLE IF NOT EXISTS " + TableName_ + " ("
					"id VARCHAR(64) UNIQUE PRIMARY KEY, "
					"name TEXT, "
					"description TEXT, "
					"notes TEXT, "
					"created BIGINT, "
					"modified BIGINT, "
					"managementPolicy VARCHAR(64) NOT NULL, "
					"users TEXT, "
					"inUse TEXT, "
					"tags TEXT, "
					"entity TEXT, "
					"venue TEXT, "
					"CONSTRAINT fk_roles_management_policy FOREIGN KEY (managementPolicy) REFERENCES policies(id) ON DELETE RESTRICT"
					");";
				Session << Statement, Poco::Data::Keywords::now;

				std::string IndexStatement =
					"CREATE INDEX IF NOT EXISTS roles_name_index ON " + TableName_ + " (name);";
				Session << IndexStatement, Poco::Data::Keywords::now;

				std::string PolicyIndexStatement =
					"CREATE INDEX IF NOT EXISTS roles_management_policy_idx ON " + TableName_ + " (managementPolicy);";
				Session << PolicyIndexStatement, Poco::Data::Keywords::now;
			}
		} catch (const Poco::Exception &E) {
			Logger_.error("Failure to create ManagementRoleDB table resources.");
			Logger_.log(E);
			return false;
		}
		return DB::Upgrade();
	}

	bool ManagementRoleDB::Upgrade(uint32_t from, uint32_t &to) {
		to = from;

		// Step 1: Version 1 -> 2 (Add entity & venue columns)
		if (from < 2) {
			std::vector<std::string> v2Statements;
			if (Type_ == OpenWifi::DBType::pgsql) {
				v2Statements = {
					"alter table " + TableName_ + " add column if not exists entity text;",
					"alter table " + TableName_ + " add column if not exists venue text;"};
			} else if (Type_ == OpenWifi::DBType::mysql) {
				auto HasCol = [this](const std::string &col) -> bool {
					try {
						std::size_t count = 0;
						Poco::Data::Session Session = Pool_.get();
						std::string Q = "SELECT COUNT(*) FROM information_schema.columns "
										"WHERE table_schema = database() AND lower(table_name) = '" +
										Poco::toLower(TableName_) + "' AND lower(column_name) = '" +
										Poco::toLower(col) + "';";
						Session << Q, Poco::Data::Keywords::into(count), Poco::Data::Keywords::now;
						return count > 0;
					} catch (...) {
						return false;
					}
				};
				if (!HasCol("entity")) {
					v2Statements.push_back("alter table " + TableName_ + " add column entity text;");
				}
				if (!HasCol("venue")) {
					v2Statements.push_back("alter table " + TableName_ + " add column venue text;");
				}
			} else {
				v2Statements = {
					"alter table " + TableName_ + " add column entity text;",
					"alter table " + TableName_ + " add column venue text;"};
			}
			for (const auto &st : v2Statements) {
				try {
					auto Session = Pool_.get();
					Session << st, Poco::Data::Keywords::now;
				} catch (const Poco::Exception &E) {
					Logger_.log(E);
				}
			}
			to = 2;
		}

		// Step 2: Version 2 -> 3 (Auto-purge corrupt roles & add FK constraint)
		if (from < 3) {
			std::string PurgeCorruptRoles =
				"DELETE FROM " + TableName_ +
				" WHERE managementPolicy IS NULL OR managementPolicy = '' OR "
				"managementPolicy NOT IN (SELECT id FROM policies);";

			try {
				auto Session = Pool_.get();
				Session << PurgeCorruptRoles, Poco::Data::Keywords::now;
			} catch (const Poco::Exception &E) {
				Logger_.error(Poco::format("ManagementRoleDB::Upgrade: Auto-purge failed on table %s: %s",
										   TableName_, E.displayText()));
				return false;
			}

			if (Type_ == OpenWifi::DBType::pgsql || Type_ == OpenWifi::DBType::mysql) {
				// 1. Set NOT NULL on managementPolicy
				try {
					auto Session = Pool_.get();
					std::string NotNullQuery = (Type_ == OpenWifi::DBType::pgsql)
						? "alter table " + TableName_ + " alter column managementPolicy set not null;"
						: "alter table " + TableName_ + " modify managementPolicy varchar(64) not null;";
					Session << NotNullQuery, Poco::Data::Keywords::now;
				} catch (const Poco::Exception &E) {
					Logger_.error(Poco::format("ManagementRoleDB::Upgrade: Failed to set NOT NULL on %s.managementPolicy: %s",
											   TableName_, E.displayText()));
					return false;
				}

				// 2. Check if constraint already exists in catalog for active schema/database
				auto HasConstraint = [this](const std::string &ConstraintName) -> bool {
					try {
						std::size_t count = 0;
						Poco::Data::Session Session = Pool_.get();
						std::string SchemaFilter;
						if (Type_ == OpenWifi::DBType::pgsql) {
							SchemaFilter = " AND table_schema = current_schema()";
						} else if (Type_ == OpenWifi::DBType::mysql) {
							SchemaFilter = " AND table_schema = DATABASE()";
						}
						std::string CheckQ =
							"SELECT COUNT(*) FROM information_schema.table_constraints "
							"WHERE lower(table_name) = '" + Poco::toLower(TableName_) +
							"' AND lower(constraint_name) = '" + Poco::toLower(ConstraintName) + "'" +
							SchemaFilter + ";";
						Session << CheckQ, Poco::Data::Keywords::into(count), Poco::Data::Keywords::now;
						return count > 0;
					} catch (...) {
						return false;
					}
				};

				// 3. Add constraint if not already present
				if (!HasConstraint("fk_roles_management_policy")) {
					try {
						auto Session = Pool_.get();
						std::string AddFkQuery =
							"alter table " + TableName_ +
							" add constraint fk_roles_management_policy foreign key (managementPolicy) references policies(id) on delete restrict;";
						Session << AddFkQuery, Poco::Data::Keywords::now;
					} catch (const Poco::Exception &E) {
						Logger_.error(Poco::format("ManagementRoleDB::Upgrade: Failed to add foreign key constraint on table %s: %s",
												   TableName_, E.displayText()));
						return false;
					}
				}

				// 4. Post-Verification: Confirm constraint is registered in DB catalog
				if (!HasConstraint("fk_roles_management_policy")) {
					Logger_.error(Poco::format("ManagementRoleDB::Upgrade: Constraint fk_roles_management_policy is missing after migration on table %s",
											   TableName_));
					return false;
				}
			}

			// 5. Ensure index on managementPolicy exists for fast FK checks and HasPolicy lookups
			try {
				auto Session = Pool_.get();
				if (Type_ == OpenWifi::DBType::mysql) {
					uint64_t HasPolicyIndex = 0;
					std::string CheckPolicyIndex =
						"SELECT COUNT(*) FROM information_schema.statistics "
						"WHERE table_schema = DATABASE() AND table_name = '" + TableName_ + "' AND index_name = 'roles_management_policy_idx'";
					Session << CheckPolicyIndex, Poco::Data::Keywords::into(HasPolicyIndex), Poco::Data::Keywords::now;
					if (HasPolicyIndex == 0) {
						Session << "CREATE INDEX roles_management_policy_idx ON " + TableName_ + " (managementPolicy);", Poco::Data::Keywords::now;
					}
				} else {
					std::string PolicyIndexStatement =
						"CREATE INDEX IF NOT EXISTS roles_management_policy_idx ON " + TableName_ + " (managementPolicy);";
					Session << PolicyIndexStatement, Poco::Data::Keywords::now;
				}
			} catch (const Poco::Exception &E) {
				Logger_.error(Poco::format("ManagementRoleDB::Upgrade: Failed to create index roles_management_policy_idx on table %s: %s",
										   TableName_, E.displayText()));
				return false;
			}

			to = 3;
		}

		// Step 3: Version 3 -> 4 (PostgreSQL GIN expression index on users::jsonb)
		if (from < 4 && Type_ == OpenWifi::DBType::pgsql) {
			auto GinIndexValid = [this](Poco::Data::Session &S, bool &exists) -> bool {
				std::size_t cnt = 0, valid = 0;
				S << "SELECT COUNT(*), COALESCE(SUM(CASE WHEN i.indisvalid AND am.amname='gin' "
					 "AND i.indpred IS NULL AND i.indnkeyatts=1 AND i.indnatts=1 AND i.indkey[0]=0 "
					 "AND opc.opcname='jsonb_path_ops' "
					 "AND regexp_replace(lower(pg_get_expr(i.indexprs, i.indrelid)), '[()[:space:]]', '', 'g')='users::jsonb' "
					 "THEN 1 ELSE 0 END), 0) "
					 "FROM pg_index i JOIN pg_class c ON c.oid=i.indexrelid JOIN pg_am am ON am.oid=c.relam "
					 "JOIN pg_opclass opc ON opc.oid=i.indclass[0] "
					 "JOIN pg_class t ON t.oid=i.indrelid JOIN pg_namespace n ON n.oid=t.relnamespace "
					 "WHERE n.nspname=current_schema() AND lower(t.relname)='" + Poco::toLower(TableName_) +
					 "' AND lower(c.relname)='roles_users_gin_idx';",
					Poco::Data::Keywords::into(cnt), Poco::Data::Keywords::into(valid), Poco::Data::Keywords::now;
				exists = (cnt > 0);
				return valid > 0;
			};
			try {
				Poco::Data::Session S = Pool_.get();
				bool idxExists = false;
				if (!GinIndexValid(S, idxExists)) {
					if (idxExists) {
						S << "DROP INDEX CONCURRENTLY IF EXISTS roles_users_gin_idx;", Poco::Data::Keywords::now;
					}
					std::vector<Poco::Tuple<std::string, std::string>> rows;
					S << "SELECT id, COALESCE(users, '') FROM " + TableName_,
						Poco::Data::Keywords::into(rows), Poco::Data::Keywords::now;
					Poco::JSON::Parser parser;
					for (const auto &row : rows) {
						bool ok = false;
						if (!row.get<1>().empty()) {
							try {
								auto arr = parser.parse(row.get<1>()).extract<Poco::JSON::Array::Ptr>();
								ok = !arr.isNull();
								for (size_t i = 0; ok && i < arr->size(); ++i) {
									ok = arr->get(static_cast<unsigned int>(i)).isString();
								}
							} catch (...) {
								ok = false;
							}
						}
						if (!ok) {
							Logger_.error("ManagementRoleDB::Upgrade: Role '" + row.get<0>() + "' has invalid users JSON");
							return false;
						}
					}
					S << "CREATE INDEX CONCURRENTLY IF NOT EXISTS roles_users_gin_idx ON " +
						 TableName_ + " USING GIN ((users::jsonb) jsonb_path_ops);", Poco::Data::Keywords::now;
					if (!GinIndexValid(S, idxExists)) {
						Logger_.error("ManagementRoleDB::Upgrade: roles_users_gin_idx missing or invalid");
						return false;
					}
				}
			} catch (const Poco::Exception &E) {
				Logger_.error("ManagementRoleDB::Upgrade: roles_users_gin_idx migration failed: " + E.displayText());
				return false;
			}
			to = 4;
		} else if (from < 4) {
			to = 4;
		}

		return true;
	}

	bool ManagementRoleDB::HasPolicy(const std::string &PolicyId, bool &InUse) {
		try {
			uint64_t Count = 0;
			Poco::Data::Session Session = Pool_.get();
			Poco::Data::Statement Select(Session);

			std::string St = "SELECT COUNT(*) FROM (SELECT 1 FROM " + TableName_ +
							 " WHERE managementPolicy=? LIMIT 1) AS t";
			auto tPolicyId{PolicyId};
			Select << ConvertParams(St), Poco::Data::Keywords::into(Count),
				Poco::Data::Keywords::use(tPolicyId);
			Select.execute();

			InUse = (Count > 0);
			return true;
		} catch (const Poco::Exception &E) {
			Logger_.log(E);
		}
		return false;
	}

	bool ManagementRoleDB::DeleteByFieldReturningUsers(OpenWifi::DbTransaction *tx,
													   const std::string &FieldName,
													   const std::string &FieldValue,
													   std::vector<std::string> &AffectedUsers) {
		AffectedUsers.clear();
		if (FieldName != "entity" && FieldName != "venue") {
			Logger_.error("DeleteByFieldReturningUsers called with unsupported field: " + FieldName);
			if (tx != nullptr) {
				tx->MarkFailed();
			}
			return false;
		}

		auto runDelete = [&](Poco::Data::Session &sess) {
			std::vector<std::string> rawUsersRows;
			auto tVal{FieldValue};
			if (Type_ == OpenWifi::DBType::pgsql) {
				Poco::Data::Statement Stmt(sess);
				std::string Sql = "DELETE FROM " + TableName_ + " WHERE " + FieldName + " = ? RETURNING COALESCE(users, '[]')";
				Stmt << ConvertParams(Sql), Poco::Data::Keywords::into(rawUsersRows), Poco::Data::Keywords::use(tVal);
				Stmt.execute();
			} else {
				// Non-PostgreSQL fallback retains SELECT+DELETE semantics within the session transaction.
				Poco::Data::Statement SelectStmt(sess);
				SelectStmt << ConvertParams("SELECT COALESCE(users, '[]') FROM " + TableName_ + " WHERE " + FieldName + " = ?"), Poco::Data::Keywords::into(rawUsersRows), Poco::Data::Keywords::use(tVal);
				SelectStmt.execute();

				Poco::Data::Statement DeleteStmt(sess);
				DeleteStmt << ConvertParams("DELETE FROM " + TableName_ + " WHERE " + FieldName + " = ?"), Poco::Data::Keywords::use(tVal);
				DeleteStmt.execute();
			}

			Poco::JSON::Parser parser;
			std::unordered_set<std::string> seen;
			for (const auto &raw : rawUsersRows) {
				auto arr = parser.parse(raw).extract<Poco::JSON::Array::Ptr>();
				if (arr.isNull()) {
					throw Poco::RuntimeException("Invalid users JSON array during role deletion");
				}
				for (size_t i = 0; i < arr->size(); ++i) {
					const auto &elem = arr->get(static_cast<unsigned int>(i));
					if (elem.isEmpty() || !elem.isString()) {
						throw Poco::RuntimeException("Non-string user ID in roles.users during role deletion");
					}
					const auto u = elem.convert<std::string>();
					if (!u.empty() && seen.insert(u).second) {
						AffectedUsers.push_back(u);
					}
				}
			}
		};

		try {
			if (tx != nullptr) {
				runDelete(tx->Session());
				return true;
			}
			Poco::Data::Session sess = Pool_.get();
			sess.begin();
			try {
				runDelete(sess);
				sess.commit();
				return true;
			} catch (...) {
				try {
					sess.rollback();
				} catch (...) {
				}
				throw;
			}
		} catch (const Poco::Exception &E) {
			Logger_.log(E);
			if (tx != nullptr) {
				tx->MarkFailed(E);
			}
		} catch (const std::exception &E) {
			Logger_.error("DeleteByFieldReturningUsers failed: " + std::string(E.what()));
			if (tx != nullptr) {
				tx->MarkFailed("", E.what());
			}
		} catch (...) {
			Logger_.error("DeleteByFieldReturningUsers failed: unknown exception");
			if (tx != nullptr) {
				tx->MarkFailed();
			}
		}
		return false;
	}

} // namespace OpenWifi

template <>
void ORM::DB<OpenWifi::ManagementRoleDBRecordType, OpenWifi::ProvObjects::ManagementRole>::Convert(
	const OpenWifi::ManagementRoleDBRecordType &In, OpenWifi::ProvObjects::ManagementRole &Out) {
	Out.info.id = In.get<0>();
	Out.info.name = In.get<1>();
	Out.info.description = In.get<2>();
	Out.info.notes =
		OpenWifi::RESTAPI_utils::to_object_array<OpenWifi::SecurityObjects::NoteInfo>(In.get<3>());
	Out.info.created = In.get<4>();
	Out.info.modified = In.get<5>();
	Out.managementPolicy = In.get<6>();
	Out.users = OpenWifi::RESTAPI_utils::to_object_array(In.get<7>());
	Out.inUse = OpenWifi::RESTAPI_utils::to_object_array(In.get<8>());
	Out.info.tags = OpenWifi::RESTAPI_utils::to_taglist(In.get<9>());
	Out.entity = In.get<10>();
	Out.venue = In.get<11>();
}

template <>
void ORM::DB<OpenWifi::ManagementRoleDBRecordType, OpenWifi::ProvObjects::ManagementRole>::Convert(
	const OpenWifi::ProvObjects::ManagementRole &In, OpenWifi::ManagementRoleDBRecordType &Out) {
	Out.set<0>(In.info.id);
	Out.set<1>(In.info.name);
	Out.set<2>(In.info.description);
	Out.set<3>(OpenWifi::RESTAPI_utils::to_string(In.info.notes));
	Out.set<4>(In.info.created);
	Out.set<5>(In.info.modified);
	Out.set<6>(In.managementPolicy);
	Out.set<7>(OpenWifi::RESTAPI_utils::to_string(In.users));
	Out.set<8>(OpenWifi::RESTAPI_utils::to_string(In.inUse));
	Out.set<9>(OpenWifi::RESTAPI_utils::to_string(In.info.tags));
	Out.set<10>(In.entity);
	Out.set<11>(In.venue);
}

namespace OpenWifi {
	bool ManagementRoleDB::GetRolesByUser(const std::string &UserId, std::vector<ProvObjects::ManagementRole> &Roles, ORM::ReadErrors Errors) {
		Roles.clear();
		if (UserId.empty()) {
			return true;
		}
		if (Type_ == OpenWifi::DBType::pgsql) {
			try {
				Poco::Data::Session Session = Pool_.get();
				Poco::Data::Statement Select(Session);
				RecordList RL;
				auto tUserId{UserId};
				std::string St = "SELECT " + SelectFields() + " FROM " + TableName_ + " WHERE users::jsonb @> jsonb_build_array(CAST(? AS text))";
				Select << ConvertParams(St), Poco::Data::Keywords::into(RL),
					Poco::Data::Keywords::use(tUserId);
				Select.execute();
				for (const auto &rt : RL) {
					ProvObjects::ManagementRole role;
					Convert(rt, role);
					Roles.emplace_back(std::move(role));
				}
				return true;
			} catch (const Poco::Exception &E) {
				Logger_.log(E);
				return Errors == ORM::ReadErrors::Suppress;
			}
		}
		return Iterate(
			[&](const ProvObjects::ManagementRole &role) {
				for (const auto &u : role.users) {
					if (u == UserId) {
						Roles.push_back(role);
						break;
					}
				}
				return true;
			},
			"", Errors);
	}
} // namespace OpenWifi
