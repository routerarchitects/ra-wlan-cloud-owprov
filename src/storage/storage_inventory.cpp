/*
 * SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
 * Copyright (c) 2025 Infernet Systems Pvt Ltd
 * Portions copyright (c) Telecom Infra Project (TIP), BSD-3-Clause
 */

//
//	License type: BSD 3-Clause License
//	License copy: https://github.com/Telecominfraproject/wlan-cloud-ucentralgw/blob/master/LICENSE
//
//	Created by Stephane Bourque on 2021-03-04.
//	Arilia Wireless Inc.
//

#include "storage_inventory.h"
#include <algorithm>
#ifdef OWPROV_INVENTORY_TESTING
#include <functional>
#endif
#include <optional>
#include <set>
#include <string_view>
#include "inventory_serial_migration_sql.h"
#include "Kafka_ProvUpdater.h"
#include "RESTObjects/RESTAPI_SecurityObjects.h"
#include "StorageService.h"
#include "fmt/format.h"
#include "framework/MicroServiceFuncs.h"
#include "framework/OpenWifiTypes.h"
#include "framework/RESTAPI_utils.h"
#include "framework/RetryableTransaction.h"
#include "framework/utils.h"
#include "nlohmann/json.hpp"
#include "sdks/SDK_gw.h"

namespace OpenWifi {

#ifdef OWPROV_INVENTORY_TESTING
	namespace {
		std::function<void(std::size_t)> gRrmPageHookForTesting;
	}
	void SetRrmPageHookForTesting(std::function<void(std::size_t)> Hook) {
		gRrmPageHookForTesting = std::move(Hook);
	}
#endif

	namespace {
		constexpr const char *kSerialCanonicalUniqueIndex = "inventory_serial_canonical_unique_idx";
		constexpr const char *kCanonicalSerialExprSQL = "lower(serialnumber)";
		constexpr std::string_view kMigrationStatementMarker = "-- OWPROV_MIGRATION_STATEMENT";
		constexpr std::size_t kExpectedSerialMigrationStatements = 3;

		std::string_view TrimAscii(std::string_view Text) {
			const auto First = Text.find_first_not_of(" \t\r\n");
			return First == std::string_view::npos
				? std::string_view{}
				: Text.substr(First, Text.find_last_not_of(" \t\r\n") - First + 1);
		}

		std::optional<std::vector<std::string>> SplitMarkedMigrationStatements(std::string_view Sql) {
			std::vector<std::string> Statements;
			std::string Current;
			bool SawMarker = false;

			auto Flush = [&]() -> bool {
				auto Trimmed = TrimAscii(Current);
				if (!Trimmed.empty() && Trimmed.back() == ';') {
					Trimmed = TrimAscii(Trimmed.substr(0, Trimmed.size() - 1));
				}
				if (Trimmed.empty()) {
					return false;
				}
				Statements.emplace_back(Trimmed);
				Current.clear();
				return true;
			};

			for (std::size_t Pos = 0; Pos <= Sql.size();) {
				const auto End = Sql.find('\n', Pos);
				const auto Line = Sql.substr(Pos, End - Pos);
				if (TrimAscii(Line) == kMigrationStatementMarker) {
					if (SawMarker && !Flush()) {
						return std::nullopt;
					}
					SawMarker = true;
				} else if (SawMarker) {
					Current.append(Line).push_back('\n');
				}
				if (End == std::string_view::npos) {
					break;
				}
				Pos = End + 1;
			}

			if (!SawMarker || !Flush() || Statements.size() != kExpectedSerialMigrationStatements) {
				return std::nullopt;
			}
			return Statements;
		}
	} // namespace

	static ORM::FieldVec InventoryDB_Fields{
		// object info
		ORM::Field{"id", 64, true},
		ORM::Field{"name", ORM::FieldType::FT_TEXT},
		ORM::Field{"description", ORM::FieldType::FT_TEXT},
		ORM::Field{"notes", ORM::FieldType::FT_TEXT},
		ORM::Field{"created", ORM::FieldType::FT_BIGINT},
		ORM::Field{"modified", ORM::FieldType::FT_BIGINT},
		ORM::Field{"serialNumber", ORM::FieldType::FT_TEXT},
		ORM::Field{"venue", ORM::FieldType::FT_TEXT},
		ORM::Field{"entity", ORM::FieldType::FT_TEXT},
		ORM::Field{"subscriber", ORM::FieldType::FT_TEXT},
		ORM::Field{"deviceType", ORM::FieldType::FT_TEXT},
		ORM::Field{"qrcode", ORM::FieldType::FT_TEXT},
		ORM::Field{"geocode", ORM::FieldType::FT_TEXT},
		ORM::Field{"location", ORM::FieldType::FT_TEXT},
		ORM::Field{"contact", ORM::FieldType::FT_TEXT},
		ORM::Field{"deviceConfiguration", ORM::FieldType::FT_TEXT},
		ORM::Field{"deviceRules", ORM::FieldType::FT_TEXT},
		ORM::Field{"tags", ORM::FieldType::FT_TEXT},
		ORM::Field{"managementPolicy", ORM::FieldType::FT_TEXT},
		ORM::Field{"state", ORM::FieldType::FT_TEXT},
		ORM::Field{"devClass", ORM::FieldType::FT_TEXT},
		ORM::Field{"locale", ORM::FieldType::FT_TEXT},
		ORM::Field{"realMacAddress", ORM::FieldType::FT_TEXT},
		ORM::Field{"doNotAllowOverrides", ORM::FieldType::FT_BOOLEAN},
        ORM::Field{"imported", ORM::FieldType::FT_BIGINT},
        ORM::Field{"connected", ORM::FieldType::FT_BIGINT},
        ORM::Field{"platform", ORM::FieldType::FT_TEXT}};

	static ORM::IndexVec InventoryDB_Indexes{
		{std::string("inventory_name_index"),
		 ORM::IndexEntryVec{{std::string("name"), ORM::Indextype::ASC}}},
		{std::string("inventory_serial_index"),
		 ORM::IndexEntryVec{{std::string("serialNumber"), ORM::Indextype::ASC}}}};

	bool InventoryDB::Upgrade([[maybe_unused]] uint32_t from, uint32_t &to) {
		to = Version();
		std::vector<std::string> Script{
			"alter table " + TableName_ + " add column modified bigint",
			"alter table " + TableName_ + " add column state text",
			"alter table " + TableName_ + " add column locale varchar(16)",
			"alter table " + TableName_ + " add column realMacAddress text",
			"alter table " + TableName_ + " add column devClass text",
			"alter table " + TableName_ + " add column deviceRules text",
            "alter table " + TableName_ + " add column platform text",
            "alter table " + TableName_ + " add column imported bigint",
            "alter table " + TableName_ + " add column connected bigint",
			"alter table " + TableName_ + " add column doNotAllowOverrides boolean"};

		for (const auto &i : Script) {
			try {
				auto Session = Pool_.get();
				Session << i, Poco::Data::Keywords::now;
			} catch (...) {
			}
		}

		try {
			auto Session = Pool_.get();
			if (Type_ == OpenWifi::DBType::mysql) {
				uint64_t HasIndex = 0;
				std::string CheckIndex =
					"SELECT COUNT(*) FROM information_schema.statistics "
					"WHERE table_schema = DATABASE() AND table_name = ? "
					"AND index_name = 'inventory_modified_serial_index'";
				std::string UseTable = TableName_;
				Session << CheckIndex,
					Poco::Data::Keywords::into(HasIndex),
					Poco::Data::Keywords::use(UseTable),
					Poco::Data::Keywords::now;
				if (HasIndex == 0) {
					// MySQL requires a prefix for TEXT columns. This covers the full serial.
					Session << fmt::format("CREATE INDEX inventory_modified_serial_index ON {} "
											"(modified, serialnumber({}))",
											TableName_, uCentralProtocol::SERIAL_NUMBER_LENGTH),
						Poco::Data::Keywords::now;
				}
			} else {
				// On PostgreSQL allow older service instances to write during the index build.
				const auto Concurrently = Type_ == OpenWifi::DBType::pgsql ? "CONCURRENTLY " : "";
				Session << fmt::format("CREATE INDEX {}IF NOT EXISTS inventory_modified_serial_index "
											"ON {} (modified, serialnumber)",
											Concurrently, TableName_),
					Poco::Data::Keywords::now;
			}
		} catch (const Poco::Exception &E) {
			Logger().error(fmt::format(
				"InventoryDB: Failed to ensure composite index 'inventory_modified_serial_index' on '{}': {}",
				TableName_, E.displayText()));
			return false;
		} catch (const std::exception &E) {
			Logger().error(fmt::format(
				"InventoryDB: Failed to ensure composite index 'inventory_modified_serial_index' on '{}': {}",
				TableName_, E.what()));
			return false;
		}

		return EnsureSerialUniqueIndex();
	}

	bool InventoryDB::EnsureSerialUniqueIndex() {
		if (Type_ != OpenWifi::DBType::pgsql) {
			return true;
		}

		Logger().information("<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<");

		try {
			Poco::Data::Session Session = Pool_.get();
			if (Session.isTransaction()) {
				Logger().critical(fmt::format("InventoryDB: Cannot ensure unique index '{}' on '{}' while session has an active transaction.", kSerialCanonicalUniqueIndex, TableName_));
				return false;
			}

			std::string UseTable = TableName_;
			std::string UseIndex = kSerialCanonicalUniqueIndex;

			struct IndexState {
				std::string QuotedSchema;
				bool ExpectedDef = false;
				bool Valid = false;
			};

			// Inspect via PostgreSQL catalogs using identical criteria for startup validation,
			// invalid-index recovery, and post-operation verification.
			auto InspectIndex = [&]() -> IndexState {
				IndexState State;
				std::string InspectSQL = ConvertParams(
					"SELECT quote_ident(ns.nspname), "
					"       COALESCE(i.indrelid = tbl_cls.oid "
					"                AND i.indisunique AND i.indpred IS NULL "
					"                AND i.indnkeyatts = 1 AND i.indnatts = 1 "
					"                AND am.amname = 'btree' "
					"                AND opc.opcname = 'text_ops' AND opc.opcdefault "
					"                AND a.attcollation = i.indcollation[0] "
					"                AND (COALESCE((to_jsonb(i.*) ->> 'indnullsnotdistinct')::boolean, false) = false) "
					"                AND lower(replace(replace(pg_get_expr(i.indexprs, i.indrelid), ' ', ''), '\"', '')) "
					"                    IN ('lower(serialnumber)', 'lower((serialnumber)::text)'), false), "
					"       COALESCE(i.indisvalid, false) "
					"FROM pg_class tbl_cls "
					"JOIN pg_namespace ns ON ns.oid = tbl_cls.relnamespace "
					"JOIN pg_class idx_cls ON idx_cls.relnamespace = ns.oid "
					"LEFT JOIN pg_index i ON i.indexrelid = idx_cls.oid "
					"LEFT JOIN pg_am am ON am.oid = idx_cls.relam "
					"LEFT JOIN pg_opclass opc ON opc.oid = i.indclass[0] "
					"LEFT JOIN pg_attribute a ON a.attrelid = tbl_cls.oid "
					"                        AND a.attname = 'serialnumber' "
					"                        AND NOT a.attisdropped "
					"WHERE tbl_cls.oid = to_regclass(?) "
					"  AND idx_cls.oid = to_regclass(quote_ident(ns.nspname) || '.' || ?)");
				Session << InspectSQL,
					Poco::Data::Keywords::into(State.QuotedSchema),
					Poco::Data::Keywords::into(State.ExpectedDef),
					Poco::Data::Keywords::into(State.Valid),
					Poco::Data::Keywords::use(UseTable),
					Poco::Data::Keywords::use(UseIndex),
					Poco::Data::Keywords::now;
				return State;
			};

			auto State = InspectIndex();
			if (!State.QuotedSchema.empty()) {
				if (!State.ExpectedDef) {
					Logger().critical(fmt::format("InventoryDB: PostgreSQL index '{}' on table '{}' exists with a conflicting definition and does not match the required unique index on '{}'.", kSerialCanonicalUniqueIndex, TableName_, kCanonicalSerialExprSQL));
					return false;
				}
				if (State.Valid) {
					return true;
				}

				int ServerVersionNum = 0;
				Session << "SELECT current_setting('server_version_num')::int",
					Poco::Data::Keywords::into(ServerVersionNum),
					Poco::Data::Keywords::now;
				if (ServerVersionNum < 120000) {
					Logger().critical(fmt::format("InventoryDB: Invalid PostgreSQL unique index '{}.{}' requires PostgreSQL 12+ for concurrent reindexing (detected server_version_num={}); recover the index manually before starting OWPROV.", State.QuotedSchema, kSerialCanonicalUniqueIndex, ServerVersionNum));
					return false;
				}

				Logger().warning(fmt::format("InventoryDB: Reindexing invalid PostgreSQL unique index '{}.{}' concurrently.", State.QuotedSchema, kSerialCanonicalUniqueIndex));
				Session << fmt::format("REINDEX INDEX CONCURRENTLY {}.{}", State.QuotedSchema, kSerialCanonicalUniqueIndex),
					Poco::Data::Keywords::now;
			} else {
				const auto Statements = SplitMarkedMigrationStatements(StorageMigrations::InventorySerialCanonicalUniqueIdxSQL());
				if (!Statements) {
					Logger().critical(fmt::format("InventoryDB: Embedded migration for '{}' does not contain {} valid statement blocks.", kSerialCanonicalUniqueIndex, kExpectedSerialMigrationStatements));
					return false;
				}

				Logger().information(fmt::format("InventoryDB: Executing SQL migration for missing PostgreSQL unique index '{}' on '{}'.", kSerialCanonicalUniqueIndex, TableName_));
				for (const auto &Stmt : *Statements) {
					Session << Stmt, Poco::Data::Keywords::now;
				}
			}

			State = InspectIndex();
			if (State.QuotedSchema.empty() || !State.ExpectedDef || !State.Valid) {
				Logger().critical(fmt::format("InventoryDB: Post-operation verification failed for unique index '{}' on '{}'.", kSerialCanonicalUniqueIndex, TableName_));
				return false;
			}

			return true;
		} catch (const Poco::Exception &E) {
			Logger().critical(fmt::format("InventoryDB: Failed to ensure unique index '{}' on '{}': {}", kSerialCanonicalUniqueIndex, TableName_, E.displayText()));
			return false;
		} catch (const std::exception &E) {
			Logger().critical(fmt::format("InventoryDB: Failed to ensure unique index '{}' on '{}': {}", kSerialCanonicalUniqueIndex, TableName_, E.what()));
			return false;
		} catch (...) {
			Logger().critical(fmt::format("InventoryDB: Failed to ensure unique index '{}' on '{}': unknown exception", kSerialCanonicalUniqueIndex, TableName_));
			return false;
		}
	}

	namespace {
		template <typename ParentDBType, typename ParentRecordType>
		bool AddDeviceToParent(OpenWifi::DbTransaction &tx,
		                       OpenWifi::DBType dbType,
		                       ParentDBType &parentDb,
		                       const std::string &parentId,
		                       const std::string &deviceId,
		                       Poco::Logger &logger) {
			ParentRecordType parent;
			const bool loaded = (dbType == OpenWifi::DBType::pgsql)
				? parentDb.GetRecordForUpdate(tx, "id", parentId, parent)
				: parentDb.GetRecord(tx, "id", parentId, parent);
			if (!loaded) {
				logger.error(fmt::format(
					"CreateFromConnection could not load parent '{}' to add device '{}'.",
					parentId, deviceId));
				return false;
			}
			if (std::find(parent.devices.begin(), parent.devices.end(), deviceId) == parent.devices.end()) {
				parent.devices.push_back(deviceId);
				std::sort(parent.devices.begin(), parent.devices.end());
				if (!parentDb.UpdateRecord(tx, "id", parentId, parent)) {
					logger.error(fmt::format(
						"CreateFromConnection could not update parent '{}' membership for device '{}'.",
						parentId, deviceId));
					return false;
				}
			}
			return true;
		}
	} // namespace

	InventoryDB::InventoryDB(OpenWifi::DBType T, Poco::Data::SessionPool &P, Poco::Logger &L)
		: DB(T, "inventory", InventoryDB_Fields, InventoryDB_Indexes, P, L, "inv") {}

	bool InventoryDB::MovePlacement(DbTransaction &tx, const ProvObjects::InventoryTag &before,
									const ProvObjects::InventoryTag &after) {
		auto &entities = StorageService()->EntityDB();
		auto &venues = StorageService()->VenueDB();
		const auto &id = before.info.id.empty() ? after.info.id : before.info.id;
		return (before.entity == after.entity ||
				(entities.ManipulateVectorMember(tx, &ProvObjects::Entity::devices, before.entity, id, false) &&
				 entities.ManipulateVectorMember(tx, &ProvObjects::Entity::devices, after.entity, id, true))) &&
			   (before.venue == after.venue ||
				(venues.ManipulateVectorMember(tx, &ProvObjects::Venue::devices, before.venue, id, false) &&
				 venues.ManipulateVectorMember(tx, &ProvObjects::Venue::devices, after.venue, id, true)));
	}

	bool InventoryDB::CleanupAssociations(DbTransaction &tx, const ProvObjects::InventoryTag &record) {
		auto *storage = StorageService();
		const auto reference = Prefix() + ":" + record.info.id;
		return storage->PolicyDB().ManipulateVectorMember(tx, &ProvObjects::ManagementPolicy::inUse,
														 record.managementPolicy, reference, false) &&
			   storage->LocationDB().ManipulateVectorMember(tx, &ProvObjects::Location::inUse,
														   record.location, reference, false) &&
			   storage->ContactDB().ManipulateVectorMember(tx, &ProvObjects::Contact::inUse,
														  record.contact, reference, false) &&
			   MovePlacement(tx, record, {});
	}

	bool InventoryDB::CleanupConfiguration(DbTransaction &tx, const std::string &configId,
										   const std::string &inventoryId) {
		if (configId.empty()) {
			return true;
		}
		auto &db = StorageService()->ConfigurationDB();
		ProvObjects::DeviceConfiguration config;
		if (!db.GetRecordForMutation(tx, configId, config)) {
			return !tx.HasFailed();
		}
		if (config.subscriberOnly) {
			return db.DeleteRecord(tx, "id", configId);
		}
		const auto reference = Prefix() + ":" + inventoryId;
		const auto it = std::find(config.inUse.begin(), config.inUse.end(), reference);
		if (inventoryId.empty() || it == config.inUse.end()) {
			return true;
		}
		config.inUse.erase(it);
		return db.UpdateRecord(tx, "id", configId, config);
	}

	bool InventoryDB::LifecycleFieldsChanged(const ProvObjects::InventoryTag &before,
												 const ProvObjects::InventoryTag &after) {
		return before.venue != after.venue || before.entity != after.entity ||
			   before.deviceType != after.deviceType || before.platform != after.platform ||
			   before.subscriber != after.subscriber;
	}

	std::optional<std::string> InventoryDB::ResolveLifecycleEntity(
		const ProvObjects::InventoryTag &record, DbTransaction *tx) {
		if (record.venue.empty()) {
			return record.entity;
		}

		auto &venues = StorageService()->VenueDB();
		auto &entities = StorageService()->EntityDB();
		std::set<std::string> visited;
		auto venueId = record.venue;
		std::string inheritedEntity;
		while (visited.insert(venueId).second) {
			ProvObjects::Venue venue;
			const auto found = tx ? venues.GetRecord(*tx, "id", venueId, venue)
								  : venues.GetRecord("id", venueId, venue);
			if (!found) {
				break;
			}
			// Child venues can carry a copied entity value. Reject a legacy hierarchy
			// with conflicting owners rather than publishing ambiguous ownership.
			if (!venue.entity.empty()) {
				if (!inheritedEntity.empty() && inheritedEntity != venue.entity) {
					break;
				}
				inheritedEntity = venue.entity;
			}
			if (!venue.parent.empty()) {
				venueId = venue.parent;
				continue;
			}
			if (!venue.entity.empty() && !EntityDB::IsRoot(venue.entity)) {
				ProvObjects::Entity entity;
				if (tx ? entities.GetRecord(*tx, "id", venue.entity, entity)
					   : entities.Exists("id", venue.entity)) {
					return venue.entity;
				}
			}
			break;
		}

		Logger().error(fmt::format("Cannot resolve owning entity for inventory '{}' in venue '{}'.",
								   record.info.id, record.venue));
		return std::nullopt;
	}

	bool InventoryDB::QueueLifecycleUpdate(DbTransaction &tx,
											const ProvObjects::InventoryTag &saved,
											const std::string &previousVenue) {
		const auto entityId = ResolveLifecycleEntity(saved, &tx);
		if (!entityId) {
			return false;
		}
		tx.AfterCommit([saved, entityId = *entityId, previousVenue]() {
			PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_venue_updated,
										saved, entityId, previousVenue);
		});
		return true;
	}

	bool InventoryDB::CreateFromConnection(const std::string &SerialNumberRaw,
										   const std::string &ConnectionInfo,
										   const std::string &DeviceType,
										   const std::string &Locale,
										   const bool isConnection,
										   const std::string &Platform) {

		const std::string SerialNumber = Poco::toLower(SerialNumberRaw);
		const std::string NormalizedPlatform = Utils::NormalizePlatform(Platform);
		if (!Utils::ValidSerialNumber(SerialNumber)) {
			Logger().error(fmt::format(
				"CreateFromConnection called with invalid serial number '{}'.", SerialNumberRaw));
			return false;
		}

		// Check inventory existence before entering transaction to keep venue/entity
		// discovery outside the active PostgreSQL transaction and avoid holding locks
		// or exhausting session-pool connections during IP scans.
		bool PreflightFound = false;
		try {
			Poco::Data::Session PreflightSession = Pool_.get();
			std::string PreflightId;
			std::string key = SerialNumber;
			Poco::Data::Statement select(PreflightSession);
			select << ConvertParams(fmt::format(
				"SELECT id FROM {} WHERE {} = ? LIMIT 1",
				TableName_, kCanonicalSerialExprSQL)),
				Poco::Data::Keywords::into(PreflightId),
				Poco::Data::Keywords::use(key);
			PreflightFound = (select.execute() == 1 && !PreflightId.empty());
		} catch (const Poco::Exception &E) {
			Logger().error(fmt::format(
				"CreateFromConnection preflight lookup database error for '{}': {}",
				SerialNumber, E.displayText()));
			return false;
		} catch (const std::exception &E) {
			Logger().error(fmt::format(
				"CreateFromConnection preflight lookup database error for '{}': {}",
				SerialNumber, E.what()));
			return false;
		} catch (...) {
			Logger().error(fmt::format(
				"CreateFromConnection preflight lookup database error for '{}': unknown exception",
				SerialNumber));
			return false;
		}

		std::string MatchedVenue;
		std::string MatchedEntity;
		if (!PreflightFound) {
			auto Tokens = Poco::StringTokenizer(ConnectionInfo, "@:");
			if (Tokens.count() == 3 && !Tokens[1].empty()) {
				const std::string &IP = Tokens[1];
				StorageService()->VenueDB().GetByIP(IP, MatchedVenue);
				if (MatchedVenue.empty()) {
					StorageService()->EntityDB().GetByIP(IP, MatchedEntity);
				}
			}
		}

		bool CreatedNew = false;
		ProvObjects::InventoryTag CommittedDevice;

		RetryableTransactionOptions TxOpts;
		TxOpts.logContext = "inventory_create_from_connection";

		for (int Pass = 0; Pass < 2; ++Pass) {
			auto Res = RunRetryableTransaction(
				Logger(),
				TxOpts,
				[&]() { return StorageService()->BeginTransaction(); },
				[&](DbTransaction &tx) -> bool {
					CreatedNew = false;
					CommittedDevice = ProvObjects::InventoryTag{};

					std::string ExistingId;
					try {
						Poco::Data::Statement select(tx.Session());
						std::string key = SerialNumber;
						select << ConvertParams(fmt::format(
							"SELECT id FROM {} WHERE {} = ? LIMIT 1",
							TableName_, kCanonicalSerialExprSQL)),
							Poco::Data::Keywords::into(ExistingId),
							Poco::Data::Keywords::use(key);
						select.execute();
					} catch (const Poco::Exception &E) {
						tx.MarkFailed(E);
						return false;
					} catch (const std::exception &E) {
						tx.MarkFailed("", E.what());
						return false;
					} catch (...) {
						tx.MarkFailed();
						return false;
					}

					if (ExistingId.empty()) {
						// If preflight found a record that was deleted before this transaction,
						// fail this attempt so Kafka retries with full IP discovery.
						if (PreflightFound) {
							Logger().warning(fmt::format(
								"CreateFromConnection: device '{}' was present during preflight but deleted before transaction; "
								"failing for retry with discovery.",
								SerialNumber));
							return false;
						}

						ProvObjects::InventoryTag NewDevice;
						uint64_t Now = Utils::Now();
						NewDevice.info.id = MicroServiceCreateUUID();
						NewDevice.info.name = SerialNumber;
						NewDevice.info.created = NewDevice.info.modified = Now;
						NewDevice.info.notes.push_back(SecurityObjects::NoteInfo{
							.created = Now, .createdBy = "*system", .note = "Auto discovered"});
						NewDevice.serialNumber = SerialNumber;
						NewDevice.deviceType = DeviceType;
						NewDevice.platform = NormalizedPlatform;
						NewDevice.locale = Locale;
						nlohmann::json StateDoc;
						StateDoc["method"] = "auto-discovery";
						StateDoc["date"] = Now;
						NewDevice.state = to_string(StateDoc);
						NewDevice.devClass = "any";
						NewDevice.connected = Now;
						NewDevice.imported = 0;
						NewDevice.venue = MatchedVenue;
						NewDevice.entity = MatchedEntity;

						ProvObjects::InventoryTag saved;
						if (!CreateRecord(tx, NewDevice) ||
							!GetRecord(tx, "id", NewDevice.info.id, saved)) {
							return false;
						}
						const auto lifecycleEntity = ResolveLifecycleEntity(saved, &tx);
						if (!lifecycleEntity) {
							return false;
						}

						if (!saved.entity.empty()) {
							if (!AddDeviceToParent<EntityDB, ProvObjects::Entity>(
									tx, Type_, StorageService()->EntityDB(), saved.entity, saved.info.id, Logger())) {
								return false;
							}
						} else if (!saved.venue.empty()) {
							if (!AddDeviceToParent<VenueDB, ProvObjects::Venue>(
									tx, Type_, StorageService()->VenueDB(), saved.venue, saved.info.id, Logger())) {
								return false;
							}
						}

						tx.AfterCommit([Device = saved, entityId = *lifecycleEntity]() {
							PublishDeviceLifecycleEvent(DeviceLifecycleEvent::device_added, Device, entityId);
						});
						CreatedNew = true;
						CommittedDevice = std::move(saved);
						return true;
					}

					ProvObjects::InventoryTag ExistingDevice;
					const bool Loaded = (Type_ == OpenWifi::DBType::pgsql)
						? GetRecordForUpdate(tx, "id", ExistingId, ExistingDevice)
						: GetRecord(tx, "id", ExistingId, ExistingDevice);
					if (!Loaded) {
						return false;
					}

					// Device already exists, do we need to modify anything?
					const std::string previousDeviceType = ExistingDevice.deviceType;
					const std::string previousPlatform = ExistingDevice.platform;
					const std::string previousVenue = ExistingDevice.venue;
					bool modified = false;
					if (!DeviceType.empty() && ExistingDevice.deviceType != DeviceType) {
						ExistingDevice.deviceType = DeviceType;
						modified = true;
					}
					if (!NormalizedPlatform.empty() && ExistingDevice.platform != NormalizedPlatform) {
						ExistingDevice.platform = NormalizedPlatform;
						modified = true;
					}

					// if this device is being claimed, now it is claimed.
					if (!ExistingDevice.state.empty()) {
						auto State = nlohmann::json::parse(ExistingDevice.state);
						if (State["method"] == "claiming") {
							uint64_t Date = State["date"];
							uint64_t Now = Utils::Now();

							if ((Now - Date) < (24 * 60 * 60)) {
								State["method"] = "claimed";
								State["date"] = Utils::Now();
								ExistingDevice.state = to_string(State);
								modified = true;
							} else {
								ExistingDevice.state = "";
								modified = true;
							}
						}
					} else {
						ExistingDevice.devClass = "any";
						modified = true;
					}

					if (Locale != ExistingDevice.locale) {
						ExistingDevice.locale = Locale;
						modified = true;
					}

					if (modified) {
						ExistingDevice.info.modified = Utils::Now();
						ExistingDevice.connected = Utils::Now();
						if (!UpdateRecord(tx, "id", ExistingDevice.info.id, ExistingDevice)) {
							Logger().error(Poco::format("Could not update %s in inventory.", SerialNumber));
							return false;
						}

						if (ExistingDevice.deviceType != previousDeviceType ||
							ExistingDevice.platform != previousPlatform) {
							ProvObjects::InventoryTag saved;
							if (!GetRecord(tx, "id", ExistingDevice.info.id, saved) ||
								!QueueLifecycleUpdate(tx, saved, previousVenue)) {
								return false;
							}
							ExistingDevice = std::move(saved);
						}
					}

					CreatedNew = false;
					CommittedDevice = std::move(ExistingDevice);
					return true;
				});

			if (Res.Succeeded()) {
				break;
			}

			if (Res.status == RetryableTransactionStatus::UniqueViolation && Pass == 0) {
				Logger().information(fmt::format(
					"CreateFromConnection concurrent insert conflict for '{}' (SQLSTATE 23505); "
					"re-reading existing record in fresh transaction.",
					SerialNumber));
				continue;
			}

			Logger().error(fmt::format("CreateFromConnection failed for '{}': {}",
				SerialNumber, Res.lastFailureMessage));
			return false;
		}

		if (CreatedNew) {
			std::string FullUUID;
			if (!CommittedDevice.entity.empty()) {
				FullUUID = StorageService()->EntityDB().Prefix() + ":" + CommittedDevice.entity;
			} else if (!CommittedDevice.venue.empty()) {
				FullUUID = StorageService()->VenueDB().Prefix() + ":" + CommittedDevice.venue;
			}

			if (!FullUUID.empty()) {
				if (SDK::GW::Device::SetVenue(nullptr, CommittedDevice.serialNumber, FullUUID)) {
					Logger().information(Poco::format("%s: GW set entity/venue property.",
													  CommittedDevice.serialNumber));
				} else {
					Logger().information(Poco::format(
						"%s: could not set GW entity/venue property.", CommittedDevice.serialNumber));
				}
			}
			Logger().information(Poco::format("Adding %s to inventory.", SerialNumber));
			return true;
		}

		// Push ownership properties in a single GW PUT, only on connect (not ping).
		if (isConnection && (!CommittedDevice.venue.empty() || !CommittedDevice.entity.empty() ||
							 !CommittedDevice.subscriber.empty())) {
			if (SDK::GW::Device::SetOwnerShip(nullptr, CommittedDevice.serialNumber,
											  CommittedDevice.entity, CommittedDevice.venue,
											  CommittedDevice.subscriber)) {
				Logger().information(
					Poco::format("%s: GW set ownership properties (entity/venue/subscriber).",
								 CommittedDevice.serialNumber));
			} else {
				Logger().information(Poco::format(
					"%s: could not set GW ownership properties (entity/venue/subscriber).",
					CommittedDevice.serialNumber));
			}
		}

		return true;
	}

	bool InventoryDB::EvaluateDeviceIDRules(const std::string &id,
											ProvObjects::DeviceRules &Rules) {
		ProvObjects::InventoryTag T;
		if (GetRecord("id", id, T))
			return EvaluateDeviceRules(T, Rules);
		return false;
	}

	bool InventoryDB::EvaluateDeviceSerialNumberRules(const std::string &serialNumber,
													  ProvObjects::DeviceRules &Rules, ORM::ReadErrors Errors) {
		ProvObjects::InventoryTag T;
		if (GetRecord("serialNumber", serialNumber, T, Errors))
			return EvaluateDeviceRules(T, Rules, Errors);
		return false;
	}

	bool InventoryDB::EvaluateDeviceRules(const ProvObjects::InventoryTag &T,
										  ProvObjects::DeviceRules &Rules, ORM::ReadErrors Errors) {
		Rules = T.deviceRules;
		if (!T.venue.empty())
			return StorageService()->VenueDB().EvaluateDeviceRules(T.venue, Rules, Errors);
		if (!T.entity.empty())
			return StorageService()->EntityDB().EvaluateDeviceRules(T.venue, Rules, Errors);
		return Storage::ApplyConfigRules(Rules);
	}

	bool InventoryDB::GetRRMDeviceList(Types::UUIDvec_t &DeviceList, ORM::ReadErrors Errors) {
		Types::UUIDvec_t Results;
		std::string LastSerial;
		std::size_t PageIndex = 0;
		for (;;) {
#ifdef OWPROV_INVENTORY_TESTING
			if (PageIndex > 0 && gRrmPageHookForTesting)
				gRrmPageHookForTesting(PageIndex);
#endif
			ProvObjects::InventoryTagVec Page;
			bool QueryOk = false;
			const std::string Where =
				LastSerial.empty()
					? ""
					: ("serialNumber > '" + Poco::replace(LastSerial, "'", "''") + "'");
			GetRecords(0, 50, Page, Where, " ORDER BY serialNumber ASC", &QueryOk);
			if (!QueryOk) {
				if (Errors == ORM::ReadErrors::Propagate)
					throw ORM::ReadFailure();
				return false;
			}
			if (Page.empty())
				break;
			for (const auto &T : Page) {
				ProvObjects::DeviceRules Rules;
				if (EvaluateDeviceRules(T, Rules, Errors) && Rules.rrm != "no" &&
					Rules.rrm != "inherit") {
					Results.push_back(Poco::toLower(T.serialNumber));
				}
			}
			LastSerial = Page.back().serialNumber;
			if (Page.size() < 50)
				break;
			++PageIndex;
		}
		std::sort(Results.begin(), Results.end());
		DeviceList.insert(DeviceList.end(), Results.begin(), Results.end());
		return true;
	}

	bool InventoryDB::SearchSerialNumbers(const std::string &SearchTerm, bool IsSuffix,
										  const InventoryReadScope &Scope,
										  std::vector<std::string> &SerialNumbers,
										  std::size_t Limit, ORM::ReadErrors Errors) {
		SerialNumbers.clear();
		if (Limit == 0 || (!Scope.AllowAll && Scope.AllowedEntities.empty() && Scope.AllowedVenues.empty()))
			return true;

		std::string Pattern = Poco::toLower(SearchTerm);
		Pattern = IsSuffix ? ("%" + Pattern) : (Pattern + "%");
		std::vector<std::string> Params{Pattern};
		std::string Where = "LOWER(serialNumber) LIKE ?";
		if (!Scope.AllowAll) {
			auto AppendIn = [&](const char *Col, const std::set<std::string> &Ids, bool Negate = false) {
				std::string S = std::string(Col) + (Negate ? " NOT IN (" : " IN (");
				for (std::size_t i = 0; i < Ids.size(); ++i)
					S += (i == 0 ? "?" : ",?");
				Params.insert(Params.end(), Ids.begin(), Ids.end());
				return S + ")";
			};
			std::string EntityClause;
			if (!Scope.AllowedEntities.empty()) {
				EntityClause = AppendIn("entity", Scope.AllowedEntities);
				if (!Scope.DeniedVenues.empty())
					EntityClause = "(" + EntityClause + " AND (venue IS NULL OR venue='' OR " + AppendIn("venue", Scope.DeniedVenues, true) + "))";
			}
			if (!EntityClause.empty() && !Scope.AllowedVenues.empty())
				Where += " AND (" + EntityClause + " OR " + AppendIn("venue", Scope.AllowedVenues) + ")";
			else
				Where += " AND " + (EntityClause.empty() ? AppendIn("venue", Scope.AllowedVenues) : EntityClause);
		}
		try {
			Poco::Data::Session Session = Pool_.get();
			Poco::Data::Statement Select(Session);
			std::string Sql = "SELECT serialNumber FROM " + TableName_ + " WHERE " + Where + " ORDER BY LOWER(serialNumber) ASC, serialNumber ASC LIMIT " + std::to_string(Limit);
			Select << ConvertParams(Sql), Poco::Data::Keywords::into(SerialNumbers);
			for (auto &P : Params)
				Select, Poco::Data::Keywords::use(P);
			Select.execute();
			return true;
		} catch (const Poco::Exception &E) {
			SerialNumbers.clear();
			Logger_.log(E);
			if (Errors == ORM::ReadErrors::Propagate)
				throw ORM::ReadFailure();
		}
		return false;
	}

    bool InventoryDB::GetDevicesForVenue(const std::string &venue_uuid, std::vector<std::string> &devices) {
        try {
            Iterate([&](const ProvObjects::InventoryTag &tag) {
                devices.push_back(tag.serialNumber);
                return true;
            }, fmt::format(" venue='{}' ", venue_uuid));
            return true;
        } catch(const Poco::Exception &E) {
            Logger().log(E);
            return false;
        } catch(const std::exception &E) {
            Logger().error(fmt::format("std::exception: {}",E.what()));
            return false;
        } catch(...) {
            Logger().error("Unknown exception");
            return false;
        }
        return false;
    }

    bool InventoryDB::GetDevicesUUIDForVenue(const std::string &venue_uuid, std::vector<std::string> &devices) {
        try {
            Iterate([&](const ProvObjects::InventoryTag &tag) {
                devices.push_back(tag.info.id);
                return true;
            }, fmt::format(" venue='{}' ", venue_uuid));
            return true;
        } catch(const Poco::Exception &E) {
            Logger().log(E);
            return false;
        } catch(const std::exception &E) {
            Logger().error(fmt::format("std::exception: {}",E.what()));
            return false;
        } catch(...) {
            Logger().error("Unknown exception");
            return false;
        }
        return false;
    }

    bool InventoryDB::GetDevicesForVenue(const std::string &venue_uuid, std::vector<ProvObjects::InventoryTag> &devices) {
        try {
            Iterate([&](const ProvObjects::InventoryTag &tag) {
                devices.push_back(tag);
                return true;
            }, fmt::format(" venue='{}' ", venue_uuid));
            return true;
        } catch(const Poco::Exception &E) {
            Logger().log(E);
            return false;
        } catch(const std::exception &E) {
            Logger().error(fmt::format("std::exception: {}",E.what()));
            return false;
        } catch(...) {
            Logger().error("Unknown exception");
            return false;
        }

        return false;
    }


} // namespace OpenWifi

template <>
void ORM::DB<OpenWifi::InventoryDBRecordType, OpenWifi::ProvObjects::InventoryTag>::Convert(
	const OpenWifi::InventoryDBRecordType &In, OpenWifi::ProvObjects::InventoryTag &Out) {
	Out.info.id = In.get<0>();
	Out.info.name = In.get<1>();
	Out.info.description = In.get<2>();
	Out.info.notes =
		OpenWifi::RESTAPI_utils::to_object_array<OpenWifi::SecurityObjects::NoteInfo>(In.get<3>());
	Out.info.created = In.get<4>();
	Out.info.modified = In.get<5>();
	Out.serialNumber = In.get<6>();
	Out.venue = In.get<7>();
	Out.entity = In.get<8>();
	Out.subscriber = In.get<9>();
	Out.deviceType = In.get<10>();
	Out.qrCode = In.get<11>();
	Out.geoCode = In.get<12>();
	Out.location = In.get<13>();
	Out.contact = In.get<14>();
	Out.deviceConfiguration = In.get<15>();
	Out.deviceRules =
		OpenWifi::RESTAPI_utils::to_object<OpenWifi::ProvObjects::DeviceRules>(In.get<16>());
	Out.info.tags = OpenWifi::RESTAPI_utils::to_taglist(In.get<17>());
	Out.managementPolicy = In.get<18>();
	Out.state = In.get<19>();
	Out.devClass = In.get<20>();
	Out.locale = In.get<21>();
	Out.realMacAddress = In.get<22>();
	Out.doNotAllowOverrides = In.get<23>();
    Out.imported = In.get<24>();
    Out.connected = In.get<25>();
    Out.platform = In.get<26>();
}

template <>
void ORM::DB<OpenWifi::InventoryDBRecordType, OpenWifi::ProvObjects::InventoryTag>::Convert(
	const OpenWifi::ProvObjects::InventoryTag &In, OpenWifi::InventoryDBRecordType &Out) {
	Out.set<0>(In.info.id);
	Out.set<1>(In.info.name);
	Out.set<2>(In.info.description);
	Out.set<3>(OpenWifi::RESTAPI_utils::to_string(In.info.notes));
	Out.set<4>(In.info.created);
	Out.set<5>(In.info.modified);
	Out.set<6>(In.serialNumber);
	Out.set<7>(In.venue);
	Out.set<8>(In.entity);
	Out.set<9>(In.subscriber);
	Out.set<10>(In.deviceType);
	Out.set<11>(In.qrCode);
	Out.set<12>(In.geoCode);
	Out.set<13>(In.location);
	Out.set<14>(In.contact);
	Out.set<15>(In.deviceConfiguration);
	Out.set<16>(OpenWifi::RESTAPI_utils::to_string(In.deviceRules));
	Out.set<17>(OpenWifi::RESTAPI_utils::to_string(In.info.tags));
	Out.set<18>(In.managementPolicy);
	Out.set<19>(In.state);
	Out.set<20>(In.devClass);
	Out.set<21>(In.locale);
	Out.set<22>(In.realMacAddress);
	Out.set<23>(In.doNotAllowOverrides);
    Out.set<24>(In.imported);
    Out.set<25>(In.connected);
    Out.set<26>(In.platform);
}
