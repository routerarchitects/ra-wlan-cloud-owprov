//
// Created by stephane bourque on 2021-10-28.
//

#include "JobController.h"
#include "Tasks/VenueConfigUpdater.h"
#include "Tasks/VenueRebooter.h"
#include "Tasks/VenueUpgrade.h"

namespace OpenWifi {

	namespace {
		Job *CreateRuntimeJob(const DurableJobRecord &Record, Poco::Logger &Logger) {
			if (!Record.valid_devices || Record.id.empty() || Record.venue_id.empty())
				return nullptr;
			if (Record.type == "venue_config_update")
				return new VenueConfigUpdater(Record, Logger);
			if (Record.type == "venue_reboot")
				return new VenueRebooter(Record, Logger);
			if (Record.type == "venue_upgrade") {
				if (!Record.revision.has_value() || Record.revision->empty())
					return nullptr;
				return new VenueUpgrade(Record, Logger);
			}
			return nullptr;
		}
	} // namespace

	void RegisterJobTypes() { JobController()->SetJobFactory(&CreateRuntimeJob); }

} // namespace OpenWifi
