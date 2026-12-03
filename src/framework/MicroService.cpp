//
//
// Created by stephane bourque on 2022-10-26.
//
#include <algorithm>
#include <cctype>
#include <openssl/crypto.h>

#include "Poco/AsyncChannel.h"
#include "Poco/ConsoleChannel.h"
#include "Poco/FileChannel.h"
#include "Poco/FormattingChannel.h"
#include "Poco/JSON/JSONException.h"
#include "Poco/Net/FTPSStreamFactory.h"
#include "Poco/Net/FTPStreamFactory.h"
#include "Poco/Net/HTTPSStreamFactory.h"
#include "Poco/Net/HTTPStreamFactory.h"
#include "Poco/Net/SSLManager.h"
#include "Poco/NullChannel.h"
#include "Poco/PatternFormatter.h"
#include "Poco/SplitterChannel.h"
#include "Poco/UUIDGenerator.h"

#include "framework/ALBserver.h"
#include "framework/AuthClient.h"
#include "framework/KafkaManager.h"
#include "framework/MicroService.h"
#include "framework/MicroServiceErrorHandler.h"
#include "framework/MicroServiceNames.h"
#include "framework/RESTAPI_ExtServer.h"
#include "framework/RESTAPI_GenericServerAccounting.h"
#include "framework/RESTAPI_IntServer.h"
#include "framework/ServiceRegistry.h"
#include "framework/UI_WebSocketClientServer.h"
#include "framework/WebSocketLogger.h"
#include "framework/utils.h"

#ifdef  USE_MEDUSA_CLIENT
#include <medusa/MedusaClient.h>
#endif

namespace OpenWifi {

	static std::string MakeServiceListString(const Types::MicroServiceTypeMap &Services) {
		std::string SvcList;
		for (const auto &[Type, Instances] : Services) {
			if (!Instances.empty()) {
				if (!SvcList.empty()) SvcList += ", ";
				SvcList += Type;
			}
		}
		return SvcList;
	}

	void MicroService::BusMessageReceived([[maybe_unused]] const std::string &Key,
										  const std::string &Payload) {
		std::lock_guard G(InfraMutex_);

		Poco::Logger &BusLogger = EventBusManager()->Logger();

		try {
			Poco::JSON::Parser P;
			auto Object = P.parse(Payload).extract<Poco::JSON::Object::Ptr>();

			if (Object->has(KafkaTopics::ServiceEvents::Fields::ID) &&
				Object->has(KafkaTopics::ServiceEvents::Fields::EVENT)) {
				auto RawId = Object->get(KafkaTopics::ServiceEvents::Fields::ID);
				std::string MsgInstanceId = Object->optValue<std::string>("instanceId", "");
				if (MsgInstanceId.empty()) {
					std::string rawIdStr = RawId.toString();
					if (!rawIdStr.empty()) {
						bool isNumericId = RawId.isInteger() ||
										   std::all_of(rawIdStr.begin(), rawIdStr.end(),
													   [](unsigned char c) { return std::isdigit(c); });
						if (isNumericId) {
							std::string PrivateEndPoint = Object->optValue<std::string>(KafkaTopics::ServiceEvents::Fields::PRIVATE, "");
							if (!PrivateEndPoint.empty()) {
								MsgInstanceId = rawIdStr + "@" + PrivateEndPoint;
							} else {
								MsgInstanceId = rawIdStr;
							}
						} else {
							MsgInstanceId = rawIdStr;
						}
					}
				}
				if (MsgInstanceId.empty()) {
					poco_warning(BusLogger, "KAFKA-MSG: rejecting event, empty instance ID.");
				} else {
					// Self-event detection:
					// Only events carrying this process's unique runtime instance UUID are self-events.
					// Numeric-only events (legacy peers) are never self-events of this running process,
					// as this process always stamps its own broadcasts with its runtime UUID.
					bool isSelf = false;
					if (Object->has("instanceId") && !Object->get("instanceId").toString().empty()) {
						isSelf = (Object->get("instanceId").toString() == InstanceId());
					} else if (!RawId.isInteger()) {
						isSelf = (RawId.toString() == InstanceId());
					}

					if (!isSelf) {
						auto Event = Object->get(KafkaTopics::ServiceEvents::Fields::EVENT).toString();
						if (Event == KafkaTopics::ServiceEvents::EVENT_JOIN ||
							Event == KafkaTopics::ServiceEvents::EVENT_KEEP_ALIVE ||
							Event == KafkaTopics::ServiceEvents::EVENT_LEAVE) {
							if (Object->has(KafkaTopics::ServiceEvents::Fields::TYPE) &&
								Object->has(KafkaTopics::ServiceEvents::Fields::PUBLIC) &&
								Object->has(KafkaTopics::ServiceEvents::Fields::PRIVATE) &&
								Object->has(KafkaTopics::ServiceEvents::Fields::VRSN) &&
								Object->has(KafkaTopics::ServiceEvents::Fields::KEY)) {
								auto Type = Poco::toLower(Object->get(KafkaTopics::ServiceEvents::Fields::TYPE).toString());
								auto PrivateEndPoint = Object->get(KafkaTopics::ServiceEvents::Fields::PRIVATE).toString();
								if (Type.empty() || PrivateEndPoint.empty()) {
									poco_information(BusLogger, fmt::format("KAFKA-MSG: invalid event '{}', missing required fields.", Event));
								} else if (Event == KafkaTopics::ServiceEvents::EVENT_LEAVE) {
									auto it = Services_.find(Type);
									if (it != Services_.end()) {
										it->second.erase(MsgInstanceId);
										if (it->second.empty()) {
											Services_.erase(it);
										}
									}
									if (!RedisBootstrapDone_ || BootstrapInProgress_) {
										DepartedDuringBootstrap_.insert(MsgInstanceId);
									}
									poco_information(
										BusLogger,
										fmt::format("Service {} ID={} leaving system.", PrivateEndPoint, MsgInstanceId));
								} else if (Event == KafkaTopics::ServiceEvents::EVENT_JOIN ||
										   Event == KafkaTopics::ServiceEvents::EVENT_KEEP_ALIVE) {
									auto PublicEndPoint = Object->get(KafkaTopics::ServiceEvents::Fields::PUBLIC).toString();
									auto AccessKey = Object->get(KafkaTopics::ServiceEvents::Fields::KEY).toString();
									if (PublicEndPoint.empty() || AccessKey.empty()) {
										poco_information(BusLogger, fmt::format("KAFKA-MSG: invalid event '{}', empty public endpoint or key.", Event));
									} else {
										auto ServiceInfo = Types::MicroServiceMeta{
											.InstanceId = MsgInstanceId,
											.Id = RawId.isInteger() ? RawId.convert<uint64_t>() : 0,
											.Type = Type,
											.PrivateEndPoint = PrivateEndPoint,
											.PublicEndPoint = PublicEndPoint,
											.AccessKey = AccessKey,
											.Version = Object->get(KafkaTopics::ServiceEvents::Fields::VRSN).toString(),
											.LastUpdate = Utils::Now()};

										auto s1 = MakeServiceListString(Services_);
										Services_[Type][MsgInstanceId] = ServiceInfo;
										if (Event == KafkaTopics::ServiceEvents::EVENT_JOIN) {
											if (!s1.empty()) {
												poco_information(
													BusLogger,
													fmt::format("Service {} ID={} is joining the system.", PrivateEndPoint, MsgInstanceId));
											}
											poco_information(
												BusLogger,
												fmt::format("Current list of microservices: {}", MakeServiceListString(Services_)));
										}
									}
								}
							} else {
								poco_information(
									BusLogger,
									fmt::format("KAFKA-MSG: invalid event '{}', missing a field.", Event));
							}
						} else if (Event == KafkaTopics::ServiceEvents::EVENT_REMOVE_TOKEN) {
							if (Object->has(KafkaTopics::ServiceEvents::Fields::TOKEN)) {
	#ifndef TIP_SECURITY_SERVICE
								AuthClient()->RemovedCachedToken(
									Object->get(KafkaTopics::ServiceEvents::Fields::TOKEN).toString());
	#endif
							} else {
								poco_information(
									BusLogger,
									fmt::format("KAFKA-MSG: invalid event '{}', missing token", Event));
							}
						} else {
							poco_information(BusLogger,
									   fmt::format("Unknown Event: {} Source: {}", Event, RawId.toString()));
						}
					}
				}
			} else {
				std::ostringstream os;
				Object->stringify(std::cout);
				poco_error(BusLogger, fmt::format("Bad bus message: {}", os.str()));
			}

			// Prune stale instances (120-second timeout adapted to nested registry)
			auto now = Utils::Now();
			auto si1 = Services_.size();
			auto ss1 = MakeServiceListString(Services_);
			for (auto itType = Services_.begin(); itType != Services_.end(); ) {
				auto &Instances = itType->second;
				for (auto it = Instances.begin(); it != Instances.end(); ) {
					if (now >= it->second.LastUpdate && (now - it->second.LastUpdate) > 120) {
						poco_information(BusLogger, fmt::format("ZombieService: Removing service {}, instance {}", it->second.PublicEndPoint, it->first));
						it = Instances.erase(it);
					} else {
						++it;
					}
				}
				if (Instances.empty()) {
					itType = Services_.erase(itType);
				} else {
					++itType;
				}
			}
			if (Services_.size() != si1) {
				auto ss2 = MakeServiceListString(Services_);
				poco_information(BusLogger, fmt::format("Current list of microservices: {} -> {}", ss1, ss2));
			}

		} catch (const Poco::Exception &E) {
			BusLogger.log(E);
		}
	}

	Types::MicroServiceMetaVec MicroService::GetServices(const std::string &Type) {
		std::lock_guard G(InfraMutex_);
		Types::MicroServiceMetaVec Res;
		auto it = Services_.find(Poco::toLower(Type));
		if (it != Services_.end()) {
			std::set<std::string> SeenEndpoints;
			for (const auto &[_, Meta] : it->second) {
				if (SeenEndpoints.insert(Meta.PrivateEndPoint).second) {
					Res.push_back(Meta);
				}
			}
		}
		return Res;
	}

	Types::MicroServiceMetaVec MicroService::GetServices() {
		std::lock_guard G(InfraMutex_);
		Types::MicroServiceMetaVec Res;
		for (const auto &[_, Instances] : Services_) {
			std::set<std::string> SeenEndpoints;
			for (const auto &[_, Meta] : Instances) {
				if (SeenEndpoints.insert(Meta.PrivateEndPoint).second) {
					Res.push_back(Meta);
				}
			}
		}
		return Res;
	}

	void MicroService::LoadConfigurationFile() {
        if(ConfigContent_.empty()) {
            std::string Location = Poco::Environment::get(DAEMON_CONFIG_ENV_VAR, ".");
            ConfigFileName_ =
                ConfigFileName_.empty() ? Location + "/" + DAEMON_PROPERTIES_FILENAME : ConfigFileName_;
            Poco::Path ConfigFile(ConfigFileName_);

            if (!ConfigFile.isFile()) {
                std::cerr << DAEMON_APP_NAME << ": Configuration " << ConfigFile.toString()
                          << " does not seem to exist. Please set " + DAEMON_CONFIG_ENV_VAR +
                                 " env variable the path of the " + DAEMON_PROPERTIES_FILENAME +
                                 " file."
                          << std::endl;
                std::exit(Poco::Util::Application::EXIT_CONFIG);
            }
            PropConfigurationFile_ = new Poco::Util::PropertyFileConfiguration(ConfigFile.toString());
        } else {
            std::istringstream is(ConfigContent_);
            PropConfigurationFile_ = new Poco::Util::PropertyFileConfiguration(is);
        }
		configPtr()->addWriteable(PropConfigurationFile_, PRIO_DEFAULT);
	}

	void MicroService::Reload() {
		LoadConfigurationFile();
		LoadMyConfig();
	}

	void MicroService::LoadMyConfig() {
		NoAPISecurity_ = ConfigGetBool("openwifi.security.restapi.disable", false);
		std::string KeyFile = ConfigPath("openwifi.service.key", "");
		if (!KeyFile.empty()) {
			std::string KeyFilePassword = ConfigPath("openwifi.service.key.password", "");
			AppKey_ = Poco::SharedPtr<Poco::Crypto::RSAKey>(
				new Poco::Crypto::RSAKey("", KeyFile, KeyFilePassword));
			Cipher_ = CipherFactory_.createCipher(*AppKey_);
			Signer_.setRSAKey(AppKey_);
			Signer_.addAllAlgorithms();
			NoBuiltInCrypto_ = false;
		} else {
			NoBuiltInCrypto_ = true;
		}

		ID_ = Utils::GetSystemId();
		if (!DebugMode_)
			DebugMode_ = ConfigGetBool("openwifi.system.debug", false);
		MyPrivateEndPoint_ = ConfigGetString("openwifi.system.uri.private");
		MyPublicEndPoint_ = ConfigGetString("openwifi.system.uri.public");
		UIURI_ = ConfigGetString("openwifi.system.uri.ui");
		// Keep the advertised credential stable across configuration reloads.
		if (MyHash_.empty()) {
			MyHash_ = Poco::Environment::get("OWPROV_INTERNAL_SYSTEM_KEY", "");
			if (MyHash_.empty()) {
				MyHash_ = Poco::UUIDGenerator::defaultGenerator().createRandom().toString();
			}
		}

		InitializeInstanceIdentityFromConfig();
	}

	void MicroService::InitializeInstanceIdentity(const std::string &ConfiguredSlot) {
		// Instance identity is captured once at initial startup and must not change on config reload.
		// ValidateSlotId trims whitespace and enforces the ASCII allowlist [A-Za-z0-9._-].
		if (!Identity_.IsInitialized()) {
			std::string WarnMsg;
			Identity_.Initialize(ConfiguredSlot, &WarnMsg);
			if (!WarnMsg.empty()) {
				Logger_.warning(WarnMsg);
			}
		} else {
			// Config reload: identity is already locked in. Never terminate the running
			// service over a slot ID change. Changing slot requires a process restart.
			std::string WarnMsg;
			auto ReloadRes = Identity_.HandleConfigReload(ConfiguredSlot, &WarnMsg);
			if (ReloadRes != InstanceIdentity::ReloadResult::Unchanged) {
				Logger_.warning(WarnMsg);
			}
		}
	}

	void MicroService::InitializeInstanceIdentityFromConfig() {
		// Ensure configuration file is loaded so openwifi.system.slot.id can be read.
		if (PropConfigurationFile_ == nullptr) {
			LoadConfigurationFile();
		}
		InitializeInstanceIdentity(ConfigGetString("openwifi.system.slot.id", ""));
	}

	void MicroService::ReloadInstanceIdentityFromConfigFile() {
		// Read openwifi.system.slot.id from the property file using a local config object.
		// This deliberately does NOT call LoadConfigurationFile() or configPtr()->addWriteable()
		// to avoid mutating the global Poco config layer while other cached MicroService
		// fields (endpoints, hash, security settings) remain unchanged.
		// Note: PropertyFileConfiguration has a protected destructor (Poco RefCounted pattern),
		// so it must be heap-allocated via Poco::AutoPtr, not stack-allocated.
		try {
			std::string ConfiguredSlot;

			if (ConfigContent_.empty()) {
				std::string Location = Poco::Environment::get(DAEMON_CONFIG_ENV_VAR, ".");
				std::string FileName = ConfigFileName_.empty() ? Location + "/" + DAEMON_PROPERTIES_FILENAME : ConfigFileName_;

				Poco::Path ConfigFile(FileName);
				if (!ConfigFile.isFile()) {
					Logger_.warning(fmt::format("Cannot reload openwifi.system.slot.id: configuration file '{}' does not exist.", ConfigFile.toString()));
					return;
				}

				Poco::AutoPtr<Poco::Util::PropertyFileConfiguration> LocalConfig(new Poco::Util::PropertyFileConfiguration(ConfigFile.toString()));
				ConfiguredSlot = LocalConfig->getString("openwifi.system.slot.id", "");
			} else {
				std::istringstream is(ConfigContent_);
				Poco::AutoPtr<Poco::Util::PropertyFileConfiguration> LocalConfig(new Poco::Util::PropertyFileConfiguration(is));
				ConfiguredSlot = LocalConfig->getString("openwifi.system.slot.id", "");
			}

			InitializeInstanceIdentity(ConfiguredSlot);
		} catch (const Poco::Exception &E) {
			Logger_.warning(fmt::format("Cannot reload openwifi.system.slot.id from configuration: {}", E.displayText()));
		}
	}

	const std::string &MicroService::SlotId() const noexcept {
		return Identity_.SlotId();
	}

	const std::string &MicroService::InstanceId() const {
		return Identity_.InstanceId();
	}

	void MicroService::InitializeLoggingSystem() {
		static auto initialized = false;

		if (!initialized) {
			initialized = true;
			LoadConfigurationFile();

			auto LoggingDestination =
				MicroService::instance().ConfigGetString("logging.type", "file");
			auto LoggingFormat = MicroService::instance().ConfigGetString(
				"logging.format", "%Y-%m-%d %H:%M:%S.%i %s: [%p][thr:%I] %t");
			auto UseAsyncLogs_ = MicroService::instance().ConfigGetBool("logging.asynch", true);
			auto DisableWebSocketLogging =
				MicroService::instance().ConfigGetBool("logging.websocket", false);

			if (LoggingDestination == "null") {
				Poco::AutoPtr<Poco::NullChannel> DevNull(new Poco::NullChannel);
				Poco::Logger::root().setChannel(DevNull);
			} else if (LoggingDestination == "console") {
				SetConsoleLogs(UseAsyncLogs_, DisableWebSocketLogging, LoggingFormat);
			} else if (LoggingDestination == "colorconsole") {
				SetColorConsoleLogs(UseAsyncLogs_, DisableWebSocketLogging, LoggingFormat);
			} else if (LoggingDestination == "sql") {
				SetSQLLogs(UseAsyncLogs_, DisableWebSocketLogging, LoggingFormat);
			} else if (LoggingDestination == "syslog") {
				SetSyslogLogs(UseAsyncLogs_, DisableWebSocketLogging, LoggingFormat);
			} else {
				SetFileLogs(UseAsyncLogs_, DisableWebSocketLogging, LoggingFormat,
							DAEMON_ROOT_ENV_VAR);
			}

			auto Level = Poco::Logger::parseLevel(
				MicroService::instance().ConfigGetString("logging.level", "debug"));
			Poco::Logger::root().setLevel(Level);
			if (!DisableWebSocketLogging) {
				static const UI_WebSocketClientServer::NotificationTypeIdVec Notifications = {
					{1, "log"}};
				UI_WebSocketClientServer()->RegisterNotifications(Notifications);
			}
		}
	}

	void MicroService::SetConsoleLogs(bool UseAsync, bool DisableWebSocketLogging,
									  const std::string &FormatterPattern) {

		Poco::AutoPtr<Poco::ConsoleChannel> Console(new Poco::ConsoleChannel);
		Poco::AutoPtr<Poco::PatternFormatter> Formatter(new Poco::PatternFormatter);
		Formatter->setProperty("pattern", FormatterPattern);
		Poco::AutoPtr<Poco::FormattingChannel> FormattingChannel(
			new Poco::FormattingChannel(Formatter, Console));

		if (DisableWebSocketLogging) {
			if (UseAsync) {
				Poco::AutoPtr<Poco::AsyncChannel> Async(new Poco::AsyncChannel(FormattingChannel));
				Poco::Logger::root().setChannel(Async);
			} else {
				Poco::Logger::root().setChannel(FormattingChannel);
			}
		} else {
			Poco::AutoPtr<WebSocketLogger> WSLogger(new WebSocketLogger);
			Poco::AutoPtr<Poco::SplitterChannel> Splitter(new Poco::SplitterChannel);
			Splitter->addChannel(WSLogger);
			Splitter->addChannel(FormattingChannel);
			if (UseAsync) {
				Poco::AutoPtr<Poco::AsyncChannel> Async(new Poco::AsyncChannel(Splitter));
				Poco::Logger::root().setChannel(Async);
			} else {
				Poco::Logger::root().setChannel(Splitter);
			}
		}
		Poco::Logger::root().information(fmt::format("Enabled console logs: asynch={} websocket={}",
													 UseAsync, DisableWebSocketLogging));
	}

	void MicroService::SetColorConsoleLogs(bool UseAsync, bool DisableWebSocketLogging,
										   const std::string &FormatterPattern) {

		Poco::AutoPtr<Poco::ColorConsoleChannel> Console(new Poco::ColorConsoleChannel);
		Poco::AutoPtr<Poco::PatternFormatter> Formatter(new Poco::PatternFormatter);
		Formatter->setProperty("pattern", FormatterPattern);
		Poco::AutoPtr<Poco::FormattingChannel> FormattingChannel(
			new Poco::FormattingChannel(Formatter, Console));

		if (DisableWebSocketLogging) {
			if (UseAsync) {
				Poco::AutoPtr<Poco::AsyncChannel> Async(new Poco::AsyncChannel(FormattingChannel));
				Poco::Logger::root().setChannel(Async);
			} else {
				Poco::Logger::root().setChannel(FormattingChannel);
			}
		} else {
			Poco::AutoPtr<WebSocketLogger> WSLogger(new WebSocketLogger);
			Poco::AutoPtr<Poco::SplitterChannel> Splitter(new Poco::SplitterChannel);
			Splitter->addChannel(WSLogger);
			Splitter->addChannel(FormattingChannel);
			if (UseAsync) {
				Poco::AutoPtr<Poco::AsyncChannel> Async(new Poco::AsyncChannel(Splitter));
				Poco::Logger::root().setChannel(Async);
			} else {
				Poco::Logger::root().setChannel(Splitter);
			}
		}
		Poco::Logger::root().information(
			fmt::format("Enabled color console logs: asynch={} websocket={}", UseAsync,
						DisableWebSocketLogging));
	}

	void MicroService::SetSQLLogs([[maybe_unused]] bool UseAsync,
								  [[maybe_unused]] bool DisableWebSocketLogging,
								  [[maybe_unused]] const std::string &FormatterPattern) {
		//"CREATE TABLE T_POCO_LOG (Source VARCHAR, Name VARCHAR, ProcessId INTEGER, Thread VARCHAR,
		//ThreadId INTEGER, Priority INTEGER, Text VARCHAR, DateTime DATE)"
	}

	void MicroService::SetSyslogLogs([[maybe_unused]] bool UseAsync,
									 [[maybe_unused]] bool DisableWebSocketLogging,
									 [[maybe_unused]] const std::string &FormatterPattern) {}

	void MicroService::SetFileLogs(bool UseAsync, bool DisableWebSocketLogging,
								   const std::string &FormatterPattern,
								   const std::string &root_env_var) {
		std::string DefaultLogPath = fmt::format("${}/logs", root_env_var);
		auto LoggingLocationDir =
			MicroService::instance().ConfigPath("logging.path", DefaultLogPath);
		Poco::File LD(LoggingLocationDir);
		try {
			if (!LD.exists()) {
				LD.createDirectory();
			}
		} catch (const Poco::Exception &E) {
			std::cout << "Cannot create " << LD.path() << "  Error: " << E.message() << std::endl;
		}
		auto LoggingLocationDirFilePattern = LoggingLocationDir + "/log";

		Poco::AutoPtr<Poco::FileChannel> FileChannel(new Poco::FileChannel);
		FileChannel->setProperty("rotation", "10 M");
		FileChannel->setProperty("archive", "timestamp");
		FileChannel->setProperty("purgeCount", "10");
		FileChannel->setProperty("path", LoggingLocationDirFilePattern);

		Poco::AutoPtr<Poco::PatternFormatter> Formatter(new Poco::PatternFormatter);
		Formatter->setProperty("pattern", FormatterPattern);
		Poco::AutoPtr<Poco::FormattingChannel> FormattingChannel(
			new Poco::FormattingChannel(Formatter, FileChannel));

		if (DisableWebSocketLogging) {
			if (UseAsync) {
				Poco::AutoPtr<Poco::AsyncChannel> Async(new Poco::AsyncChannel(FormattingChannel));
				Poco::Logger::root().setChannel(Async);
			} else {
				Poco::Logger::root().setChannel(FormattingChannel);
			}
		} else {
			Poco::AutoPtr<WebSocketLogger> WSLogger(new WebSocketLogger);
			Poco::AutoPtr<Poco::SplitterChannel> Splitter(new Poco::SplitterChannel);
			Splitter->addChannel(WSLogger);
			Splitter->addChannel(FormattingChannel);
			if (UseAsync) {
				Poco::AutoPtr<Poco::AsyncChannel> Async(new Poco::AsyncChannel(Splitter));
				Poco::Logger::root().setChannel(Async);
			} else {
				Poco::Logger::root().setChannel(Splitter);
			}
		}
		Poco::Logger::root().information(fmt::format("Enabled file logs: asynch={} websocket={}",
													 UseAsync, DisableWebSocketLogging));
	}

	void DaemonPostInitialization(Poco::Util::Application &self);

    void MicroService::StartEverything(Poco::Util::Application &self) {
        LoadConfigurationFile();
        InitializeLoggingSystem();

        static bool InitializedBaseService=false;
        if(!InitializedBaseService) {
            InitializedBaseService = true;
            SubSystems_.push_back(KafkaManager());
            SubSystems_.push_back(ALBHealthCheckServer());
            SubSystems_.push_back(RESTAPI_ExtServer());
            SubSystems_.push_back(RESTAPI_IntServer());
#ifndef TIP_SECURITY_SERVICE
            SubSystems_.push_back(AuthClient());
#endif

            Poco::Net::initializeSSL();
            Poco::Net::HTTPStreamFactory::registerFactory();
            Poco::Net::HTTPSStreamFactory::registerFactory();
            Poco::Net::FTPStreamFactory::registerFactory();
            Poco::Net::FTPSStreamFactory::registerFactory();
        }

        Poco::File DataDir(ConfigPath("openwifi.system.data"));
        DataDir_ = DataDir.path();
        if (!DataDir.exists()) {
            try {
                DataDir.createDirectory();
            } catch (const Poco::Exception &E) {
                Logger_.log(E);
            }
        }
        WWWAssetsDir_ = ConfigPath("openwifi.restapi.wwwassets", "");
        if (WWWAssetsDir_.empty())
            WWWAssetsDir_ = DataDir_;

        LoadMyConfig();

        AllowExternalMicroServices_ = ConfigGetBool("allowexternalmicroservices", true);

        InitializeSubSystemServers();
        ServerApplication::initialize(self);
        DaemonPostInitialization(self);

        Types::TopicNotifyFunction F = [this](const std::string &Key, const std::string &Payload) {
            this->BusMessageReceived(Key, Payload);
        };
        ServiceEventsWatcherId_ = KafkaManager()->RegisterTopicWatcher(
            KafkaTopics::SERVICE_EVENTS, F, KafkaConsumerType::Broadcast);
    }

    void MicroService::StopEverything([[maybe_unused]] Poco::Util::Application &self) {
        BootstrapShutdown_ = true;
        if (BootstrapThread_.joinable()) {
            BootstrapThread_.join();
        }

        // Remove this instance's Redis registration on clean shutdown.
        // Must happen before Kafka LEAVE is published so that peer services
        // receiving the Kafka LEAVE event find no stale Redis entry.
        DeleteRedisRegistration();

        if (ServiceEventsWatcherId_ != 0) {
            KafkaManager()->UnregisterTopicWatcher(
                KafkaTopics::SERVICE_EVENTS, ServiceEventsWatcherId_, KafkaConsumerType::Broadcast);
            ServiceEventsWatcherId_ = 0;
        }
    }

    void MicroService::RefreshRedisRegistration() {
        try {
            if (!ConfigGetBool("openwifi.redis.enable", true)) {
                return;
            }
            std::string host = ConfigGetString("openwifi.redis.host", "");
            if (host.empty() || host == "none") {
                return;
            }
            int port = static_cast<int>(ConfigGetInt("openwifi.redis.port", 6379));
            std::string password = ConfigGetString("openwifi.redis.password", "");
            int db = static_cast<int>(ConfigGetInt("openwifi.redis.db", 0));
            int timeoutMs = static_cast<int>(ConfigGetInt("openwifi.redis.timeout", 2000));
            int ttl = static_cast<int>(ConfigGetInt("openwifi.redis.service_registry.ttl", 60));
            if (ttl < 20) {
                poco_warning(Logger_, fmt::format("openwifi.redis.service_registry.ttl ({}s) is unsafe for the 10s keep-alive interval (minimum 20s); falling back to default 60s.", ttl));
                ttl = 60;
            }

            Types::MicroServiceMeta meta;
            meta.InstanceId = InstanceId();
            meta.Id = ID_;
            meta.Type = Poco::toLower(DAEMON_APP_NAME);
            meta.PrivateEndPoint = MyPrivateEndPoint_;
            meta.PublicEndPoint = MyPublicEndPoint_;
            meta.AccessKey = MyHash_;
            meta.Version = Version_;
            meta.LastUpdate = Utils::Now();

            ServiceRegistry::WriteRegistration(host, port, password, db, timeoutMs, meta, ttl);
        } catch (const std::exception &e) {
            poco_warning(Logger_, fmt::format("RefreshRedisRegistration error: {}", e.what()));
        } catch (...) {
            poco_warning(Logger_, "RefreshRedisRegistration error: unknown exception");
        }
    }

    void MicroService::DeleteRedisRegistration() {
        try {
            if (!ConfigGetBool("openwifi.redis.enable", true)) {
                return;
            }
            std::string host = ConfigGetString("openwifi.redis.host", "");
            if (host.empty() || host == "none") {
                return;
            }
            int port = static_cast<int>(ConfigGetInt("openwifi.redis.port", 6379));
            std::string password = ConfigGetString("openwifi.redis.password", "");
            int db = static_cast<int>(ConfigGetInt("openwifi.redis.db", 0));
            int timeoutMs = static_cast<int>(ConfigGetInt("openwifi.redis.timeout", 2000));

            std::string serviceType = Poco::toLower(DAEMON_APP_NAME);
            std::string instanceId = InstanceId();

            ServiceRegistry::DeleteRegistration(host, port, password, db, timeoutMs, serviceType, instanceId);
        } catch (const std::exception &e) {
            poco_warning(Logger_, fmt::format("DeleteRedisRegistration error: {}", e.what()));
        } catch (...) {
            poco_warning(Logger_, "DeleteRedisRegistration error: unknown exception");
        }
    }

    void MicroService::BootstrapFromRedisSnapshot() {
        try {
            if (!ConfigGetBool("openwifi.redis.enable", true)) {
                poco_information(Logger_, "Redis service-registry bootstrap skipped: openwifi.redis.enable is false.");
                std::lock_guard G(InfraMutex_);
                BootstrapInProgress_ = false;
                RedisBootstrapDone_ = true;
                return;
            }
            std::string host = ConfigGetString("openwifi.redis.host", "");
            if (host.empty() || host == "none") {
                poco_information(Logger_, "Redis service-registry bootstrap skipped: openwifi.redis.host is not configured.");
                std::lock_guard G(InfraMutex_);
                BootstrapInProgress_ = false;
                RedisBootstrapDone_ = true;
                return;
            }
            int port = static_cast<int>(ConfigGetInt("openwifi.redis.port", 6379));
            std::string password = ConfigGetString("openwifi.redis.password", "");
            int db = static_cast<int>(ConfigGetInt("openwifi.redis.db", 0));
            int timeoutMs = static_cast<int>(ConfigGetInt("openwifi.redis.timeout", 2000));

            poco_information(Logger_, fmt::format("Starting Redis service-registry bootstrap snapshot load from {}:{} (db={})", host, port, db));

            {
                std::unique_lock G(InfraMutex_);
                BootstrapInProgress_ = true;
            }

            std::vector<Types::MicroServiceMeta> entries;
            bool incompleteSnapshot = false;
            if (!BootstrapShutdown_) {
                try {
                    entries = ServiceRegistry::LoadAll(host, port, password, db, timeoutMs, &BootstrapShutdown_, &incompleteSnapshot);
                    if (incompleteSnapshot) {
                        poco_warning(Logger_, fmt::format(
                            "BootstrapFromRedisSnapshot: Redis snapshot load was incomplete (loaded {} entries due to Redis failure). "
                            "Service discovery will rely on live Kafka events to complete registry state.", entries.size()));
                    }
                } catch (const std::exception &e) {
                    poco_warning(Logger_, fmt::format("BootstrapFromRedisSnapshot: error loading snapshot: {}", e.what()));
                } catch (...) {
                    poco_warning(Logger_, "BootstrapFromRedisSnapshot: unknown error loading snapshot");
                }
            }

            if (BootstrapShutdown_) {
                std::lock_guard G(InfraMutex_);
                BootstrapInProgress_ = false;
                return;
            }

            // Apply loaded snapshot entries under InfraMutex_ with race guards.
            {
                std::unique_lock G(InfraMutex_);
                auto now = Utils::Now();
                std::size_t seededCount = 0;

                for (auto &meta : entries) {
                    if (meta.LastUpdate == 0) {
                        poco_debug(Logger_, fmt::format(
                            "BootstrapFromRedisSnapshot: Skipping snapshot entry '{}' for service '{}' with zero timestamp",
                            meta.InstanceId, meta.Type));
                        continue;
                    }

                    if (meta.InstanceId == InstanceId()) {
                        continue;
                    }

                    if (DepartedDuringBootstrap_.count(meta.InstanceId) > 0) {
                        poco_information(Logger_, fmt::format(
                            "BootstrapFromRedisSnapshot: Skipping departed instance '{}' for service '{}'",
                            meta.InstanceId, meta.Type));
                        continue;
                    }

                    auto &typeServices = Services_[meta.Type];
                    auto it = typeServices.find(meta.InstanceId);
                    if (it == typeServices.end()) {
                        meta.LastUpdate = now;
                        typeServices[meta.InstanceId] = std::move(meta);
                        ++seededCount;
                    } else {
                        poco_debug(Logger_, fmt::format(
                            "BootstrapFromRedisSnapshot: Instance '{}' for service '{}' already discovered via Kafka, preserving live state.",
                            meta.InstanceId, meta.Type));
                    }
                }

                DepartedDuringBootstrap_.clear();
                BootstrapInProgress_ = false;
                RedisBootstrapDone_ = true;

                poco_information(Logger_, fmt::format(
                    "BootstrapFromRedisSnapshot: Registry populated with {} entries from Redis snapshot. Current services: {}",
                    seededCount, MakeServiceListString(Services_)));
            }
        } catch (const std::exception &e) {
            poco_warning(Logger_, fmt::format("BootstrapFromRedisSnapshot error: {}", e.what()));
            std::lock_guard G(InfraMutex_);
            BootstrapInProgress_ = false;
            RedisBootstrapDone_ = true;
        } catch (...) {
            poco_warning(Logger_, "BootstrapFromRedisSnapshot error: unknown exception");
            std::lock_guard G(InfraMutex_);
            BootstrapInProgress_ = false;
            RedisBootstrapDone_ = true;
        }
    }

    void MicroService::ScheduleRedisBootstrap() {
        try {
            {
                std::lock_guard G(InfraMutex_);
                if (RedisBootstrapDone_ || BootstrapInProgress_) {
                    return;
                }
                BootstrapInProgress_ = true;
            }

            if (KafkaManager()->Enabled()) {
                const auto maxWaitMs = static_cast<uint64_t>(ConfigGetInt("openwifi.service.bootstrap.kafka_wait_ms", 5000));
                const auto startTime = std::chrono::steady_clock::now();

                while (!BootstrapShutdown_ &&
                       KafkaManager()->BroadcastConsumer().IsRunning() &&
                       !KafkaManager()->BroadcastConsumer().HasPartitionAssignment()) {
                    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - startTime).count();
                    if (elapsedMs >= static_cast<int64_t>(maxWaitMs)) {
                        break;
                    }
                    uint64_t waitChunkMs = std::min<uint64_t>(200, maxWaitMs - elapsedMs);
                    if (KafkaManager()->BroadcastConsumer().WaitForPartitionAssignment(waitChunkMs)) {
                        break;
                    }
                }

                if (BootstrapShutdown_) {
                    std::lock_guard G(InfraMutex_);
                    BootstrapInProgress_ = false;
                    return;
                }

                if (!KafkaManager()->BroadcastConsumer().HasPartitionAssignment()) {
                    poco_warning(Logger_,
                        "Kafka partition assignment wait timed out or consumer not assigned; proceeding with Redis snapshot bootstrap.");
                }
            }

            if (BootstrapShutdown_) {
                std::lock_guard G(InfraMutex_);
                BootstrapInProgress_ = false;
                return;
            }

            BootstrapFromRedisSnapshot();
        } catch (const std::exception &e) {
            poco_warning(Logger_, fmt::format("ScheduleRedisBootstrap error: {}", e.what()));
            std::lock_guard G(InfraMutex_);
            BootstrapInProgress_ = false;
        } catch (...) {
            poco_warning(Logger_, "ScheduleRedisBootstrap error: unknown exception");
            std::lock_guard G(InfraMutex_);
            BootstrapInProgress_ = false;
        }
    }

    void MicroService::initialize([[maybe_unused]] Poco::Util::Application &self) {
#ifndef USE_MEDUSA_CLIENT
        StartEverything(self);
#endif
	}

	void MicroService::uninitialize() {
		StopEverything(*this);
		ServerApplication::uninitialize();
	}

	void MicroService::reinitialize(Poco::Util::Application &self) {
		ServerApplication::reinitialize(self);

		// Do not call Reload()/LoadMyConfig() here. Full MicroService config hot-reload
		// is intentionally out of scope for this runtime identity PR and would refresh
		// cached fields (endpoints, hash, security settings, debug settings,
		// signer/cipher, etc.) without restarting dependent runtime components.
		// Only the instance identity slot is re-checked from the property file.
		ReloadInstanceIdentityFromConfigFile();
	}

	void MicroService::defineOptions(Poco::Util::OptionSet &options) {
		ServerApplication::defineOptions(options);

		options.addOption(
			Poco::Util::Option("help", "", "display help information on command line arguments")
				.required(false)
				.repeatable(false)
				.callback(
					Poco::Util::OptionCallback<MicroService>(this, &MicroService::handleHelp)));

		options.addOption(Poco::Util::Option("file", "", "specify the configuration file")
							  .required(false)
							  .repeatable(false)
							  .argument("file")
							  .callback(Poco::Util::OptionCallback<MicroService>(
								  this, &MicroService::handleConfig)));

		options.addOption(Poco::Util::Option("debug", "", "to run in debug, set to true")
							  .required(false)
							  .repeatable(false)
							  .callback(Poco::Util::OptionCallback<MicroService>(
								  this, &MicroService::handleDebug)));

		options.addOption(
			Poco::Util::Option("logs", "", "specify the log directory and file (i.e. dir/file.log)")
				.required(false)
				.repeatable(false)
				.argument("dir")
				.callback(
					Poco::Util::OptionCallback<MicroService>(this, &MicroService::handleLogs)));

		options.addOption(Poco::Util::Option("version", "", "get the version and quit.")
							  .required(false)
							  .repeatable(false)
							  .callback(Poco::Util::OptionCallback<MicroService>(
								  this, &MicroService::handleVersion)));
	}

	void MicroService::handleHelp([[maybe_unused]] const std::string &name,
								  [[maybe_unused]] const std::string &value) {
		HelpRequested_ = true;
		displayHelp();
		stopOptionsProcessing();
	}

	void MicroService::handleVersion([[maybe_unused]] const std::string &name,
									 [[maybe_unused]] const std::string &value) {
		HelpRequested_ = true;
		std::cout << Version() << std::endl;
		stopOptionsProcessing();
	}

	void MicroService::handleDebug([[maybe_unused]] const std::string &name,
								   const std::string &value) {
		if (value == "true")
			DebugMode_ = true;
	}

	void MicroService::handleLogs([[maybe_unused]] const std::string &name,
								  const std::string &value) {
		LogDir_ = value;
	}

	void MicroService::handleConfig([[maybe_unused]] const std::string &name,
									const std::string &value) {
		ConfigFileName_ = value;
	}

	void MicroService::displayHelp() {
		Poco::Util::HelpFormatter helpFormatter(options());
		helpFormatter.setCommand(commandName());
		helpFormatter.setUsage("OPTIONS");
		helpFormatter.setHeader("A " + DAEMON_APP_NAME + " implementation for TIP.");
		helpFormatter.format(std::cout);
	}

	void MicroService::InitializeSubSystemServers() {
		for (auto i : SubSystems_) {
			addSubsystem(i);
		}
	}

	void MicroService::StartSubSystemServers() {
		AddActivity("Starting");
		for (auto i : SubSystems_) {
			i->Start();
		}
		BootstrapThread_ = std::thread([this]() {
			try {
				this->ScheduleRedisBootstrap();
			} catch (...) {
			}
		});
		EventBusManager()->Start();
	}

	void MicroService::StopSubSystemServers() {
		AddActivity("Stopping");
		EventBusManager()->Stop();
		BootstrapShutdown_ = true;
		if (BootstrapThread_.joinable()) {
			BootstrapThread_.join();
		}
		for (auto i = SubSystems_.rbegin(); i != SubSystems_.rend(); ++i) {
			(*i)->Stop();
		}
		{
			std::lock_guard G(InfraMutex_);
			RedisBootstrapDone_ = false;
			BootstrapInProgress_ = false;
			BootstrapShutdown_ = false;
		}
	}

	[[nodiscard]] std::string MicroService::CreateUUID() {
		static std::random_device rd;
		static std::mt19937_64 gen(rd());
		static std::uniform_int_distribution<> dis(0, 15);
		static std::uniform_int_distribution<> dis2(8, 11);

		std::stringstream ss;
		int i;
		ss << std::hex;
		for (i = 0; i < 8; i++) {
			ss << dis(gen);
		}
		ss << "-";
		for (i = 0; i < 4; i++) {
			ss << dis(gen);
		}
		ss << "-4";
		for (i = 0; i < 3; i++) {
			ss << dis(gen);
		}
		ss << "-";
		ss << dis2(gen);
		for (i = 0; i < 3; i++) {
			ss << dis(gen);
		}
		ss << "-";
		for (i = 0; i < 12; i++) {
			ss << dis(gen);
		};
		return ss.str();
	}

	bool MicroService::SetSubsystemLogLevel(const std::string &SubSystem,
											const std::string &Level) {
		try {
			auto P = Poco::Logger::parseLevel(Level);
			auto Sub = Poco::toLower(SubSystem);

			if (Sub == "all") {
				for (auto i : SubSystems_) {
					i->Logger().setLevel(P);
				}
				return true;
			} else {
				for (auto i : SubSystems_) {
					if (Sub == Poco::toLower(i->Name())) {
						i->Logger().setLevel(P);
						return true;
					}
				}
			}
		} catch (const Poco::Exception &E) {
			std::cerr << "Exception" << std::endl;
		}
		return false;
	}

	void MicroService::Reload(const std::string &Sub) {
		for (auto i : SubSystems_) {
			if (Poco::toLower(Sub) == Poco::toLower(i->Name())) {
				i->reinitialize(Poco::Util::Application::instance());
				return;
			}
		}
	}

	Types::StringVec MicroService::GetSubSystems() const {
		Types::StringVec Result;
		for (auto i : SubSystems_)
			Result.push_back(Poco::toLower(i->Name()));
		return Result;
	}

	Types::StringPairVec MicroService::GetLogLevels() {
		Types::StringPairVec Result;

		for (auto &i : SubSystems_) {
			auto P = std::make_pair(i->Name(), Utils::LogLevelToString(i->GetLoggingLevel()));
			Result.push_back(P);
		}
		return Result;
	}

	const Types::StringVec &MicroService::GetLogLevelNames() {
		static Types::StringVec LevelNames{"none",	 "fatal",		"critical", "error", "warning",
										   "notice", "information", "debug",	"trace"};
		return LevelNames;
	}

	uint64_t MicroService::ConfigGetInt(const std::string &Key, uint64_t Default) {
		return (uint64_t)config().getInt64(Key, Default);
	}

	uint64_t MicroService::ConfigGetInt(const std::string &Key) { return config().getInt(Key); }

	uint64_t MicroService::ConfigGetBool(const std::string &Key, bool Default) {
		return config().getBool(Key, Default);
	}

	uint64_t MicroService::ConfigGetBool(const std::string &Key) { return config().getBool(Key); }

	std::string MicroService::ConfigGetString(const std::string &Key, const std::string &Default) {
		return config().getString(Key, Default);
	}

	std::string MicroService::ConfigGetString(const std::string &Key) {
		return config().getString(Key);
	}

	std::string MicroService::ConfigPath(const std::string &Key, const std::string &Default) {
		std::string R = config().getString(Key, Default);
		return Poco::Path::expand(R);
	}

	std::string MicroService::ConfigPath(const std::string &Key) {
		std::string R = config().getString(Key);
		return Poco::Path::expand(R);
	}

	std::string MicroService::Encrypt(const std::string &S) {
		if (NoBuiltInCrypto_) {
			return S;
		}
		return Cipher_->encryptString(S, Poco::Crypto::Cipher::Cipher::ENC_BASE64);
		;
	}

	std::string MicroService::Decrypt(const std::string &S) {
		if (NoBuiltInCrypto_) {
			return S;
		}
		return Cipher_->decryptString(S, Poco::Crypto::Cipher::Cipher::ENC_BASE64);
		;
	}

	std::string MicroService::MakeSystemEventMessage(const std::string &Type) const {
		Poco::JSON::Object Obj;
		Obj.set(KafkaTopics::ServiceEvents::Fields::EVENT, Type);

		// Retain numeric 'id' for legacy peer compatibility; 'instanceId' identifies runtime instances.
		Obj.set(KafkaTopics::ServiceEvents::Fields::ID, ID_);
		Obj.set("instanceId", InstanceId());

		Obj.set(KafkaTopics::ServiceEvents::Fields::TYPE, Poco::toLower(DAEMON_APP_NAME));
		Obj.set(KafkaTopics::ServiceEvents::Fields::PUBLIC, MyPublicEndPoint_);
		Obj.set(KafkaTopics::ServiceEvents::Fields::PRIVATE, MyPrivateEndPoint_);
		Obj.set(KafkaTopics::ServiceEvents::Fields::KEY, MyHash_);
		Obj.set(KafkaTopics::ServiceEvents::Fields::VRSN, Version_);
		std::stringstream ResultText;
		Poco::JSON::Stringifier::stringify(Obj, ResultText);
		return ResultText.str();
	}

	[[nodiscard]] bool MicroService::IsValidAPIKEY(const Poco::Net::HTTPServerRequest &Request) {
		try {
			auto APIKEY = Request.get("X-API-KEY");
			return !MyHash_.empty() && APIKEY.size() == MyHash_.size() &&
				   CRYPTO_memcmp(APIKEY.data(), MyHash_.data(), MyHash_.size()) == 0;
		} catch (const Poco::Exception &E) {
			Logger_.log(E);
		}
		return false;
	}

	void MicroService::SavePID() {
		try {
			std::ofstream O;
			O.open(MicroService::instance().DataDir() + "/pidfile",
				   std::ios::binary | std::ios::trunc);
			O << Poco::Process::id();
			O.close();
		} catch (...) {
			std::cout << "Could not save system ID" << std::endl;
		}
	}

	int MicroService::main([[maybe_unused]] const ArgVec &args) {
		MicroServiceErrorHandler ErrorHandler(*this);
		Poco::ErrorHandler::set(&ErrorHandler);

        Args_ = args;

		if (!HelpRequested_) {
			SavePID();

			Poco::Logger &logger = Poco::Logger::get(DAEMON_APP_NAME);
			logger.notice(fmt::format("Starting {} version {}.", DAEMON_APP_NAME, Version()));

			if (Poco::Net::Socket::supportsIPv6())
				poco_information(logger, "System supports IPv6.");
			else
				poco_information(logger, "System does NOT support IPv6.");

			if (config().getBool("application.runAsDaemon", false)) {
				poco_information(logger, "Starting as a daemon.");
			}

			// In Medusa builds, StartEverything() is not called from initialize(),
			// so identity may not be initialized yet. Ensure configuration file
			// is loaded before capturing instance identity from config.
			if (!Identity_.IsInitialized()) {
				if (PropConfigurationFile_ == nullptr) {
					LoadConfigurationFile();
				}
				InitializeInstanceIdentityFromConfig();
			}

			poco_information(logger, fmt::format("Runtime incarnation ID: {}", RuntimeIncarnationId()));
			poco_information(logger, fmt::format("Slot ID: {}", SlotId().empty() ? std::string("<not configured>") : SlotId()));
			poco_information(logger, fmt::format("Effective runtime instance ID: {}", InstanceId()));

#ifdef USE_MEDUSA_CLIENT
            MedusaClient::instance()->SetSubSystems(SubSystems_);
            MedusaClient::instance()->Start();
			waitForTerminationRequest();
            MedusaClient::instance()->Stop();
#else
			poco_information(logger, fmt::format("System ID set to {}", ID_));
			StartSubSystemServers();
			waitForTerminationRequest();
			StopSubSystemServers();
			logger.notice(fmt::format("Stopped {}...", DAEMON_APP_NAME));
#endif
		}

		return Application::EXIT_OK;
	}

	void MicroService::AddActivity(const std::string &Activity) {
		if (!DataDir_.empty()) {
			std::string ActivityFile{DataDir_ + "/activity.log"};
			try {
				std::ofstream of(ActivityFile, std::ios_base::app | std::ios_base::out);
				auto t = std::chrono::system_clock::now();
				std::time_t now = std::chrono::system_clock::to_time_t(t);
				of << Activity << " at " << std::ctime(&now);
			} catch (...) {
			}
		}
	}

	[[nodiscard]] std::string MicroService::Sign(Poco::JWT::Token &T, const std::string &Algo) {
		if (NoBuiltInCrypto_) {
			return T.toString();
		} else {
			return Signer_.sign(T, Algo);
		}
	}

	void MicroService::DeleteOverrideConfiguration() {
		Poco::File F(DataDir_ + ExtraConfigurationFilename);

		try {
			if (F.exists())
				F.remove();
		} catch (...) {
		}
	}

} // namespace OpenWifi