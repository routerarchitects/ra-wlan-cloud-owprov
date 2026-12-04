/*
 * SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
 * Copyright (c) 2025 Infernet Systems Pvt Ltd
 * Portions copyright (c) Telecom Infra Project (TIP), BSD-3-Clause
 */

//
// Created by stephane bourque on 2022-04-01.
//

#pragma once

#include "Poco/String.h"
#include "RESTObjects/RESTAPI_ProvObjects.h"
#include "framework/KafkaManager.h"
#include "framework/KafkaTopics.h"
#include "framework/utils.h"
#include "fmt/format.h"

namespace OpenWifi {

	enum ProvisioningOperation { creation = 0, modification, removal };

	template <typename ObjectType>
	inline bool UpdateKafkaProvisioningObject(ProvisioningOperation op, const ObjectType &obj) {
		static const std::vector<std::string> Ops{"creation", "modification", "removal"};

		if (static_cast<std::size_t>(op) >= Ops.size()) {
			return false;
		}

		std::string OT{"object"};
		if constexpr (std::is_same_v<ObjectType, ProvObjects::Venue>) {
			OT = "Venue";
		}
		if constexpr (std::is_same_v<ObjectType, ProvObjects::Entity>) {
			OT = "Entity";
		}
		if constexpr (std::is_same_v<ObjectType, ProvObjects::InventoryTag>) {
			OT = "InventoryTag";
		}
		if constexpr (std::is_same_v<ObjectType, ProvObjects::Contact>) {
			OT = "Contact";
		}
		if constexpr (std::is_same_v<ObjectType, ProvObjects::Location>) {
			OT = "Location";
		}
		if constexpr (std::is_same_v<ObjectType, ProvObjects::DeviceConfiguration>) {
			OT = "DeviceConfiguration";
		}

		// Key-based partitioning contract requires a valid, stable object ID.
		// Reject publishing before serialization when the object identity is missing or empty
		// to prevent incorrectly keyed events or partition collisions.
		if (obj.info.id.empty()) {
			poco_warning(KafkaManager()->Logger(),
						 fmt::format("Cannot publish Kafka provisioning change for {}: missing object ID", OT));
			return false;
		}

		Poco::JSON::Object Payload;
		obj.to_json(Payload);
		Payload.set("ObjectType", OT);
		Payload.set("operation", Ops[op]);

		std::string Key = fmt::format("{}:{}", OT, obj.info.id);
		KafkaManager()->PostMessage(KafkaTopics::PROVISIONING_CHANGE, Key, Payload, true,
									KAFKA_PARTITION_UNASSIGNED);

		return true;
	}

	enum class DeviceLifecycleEvent { device_added, device_deleted, device_venue_updated };

	inline const char *DeviceLifecycleEventName(DeviceLifecycleEvent event) {
		switch (event) {
		case DeviceLifecycleEvent::device_added:
			return "device_added";
		case DeviceLifecycleEvent::device_deleted:
			return "device_deleted";
		case DeviceLifecycleEvent::device_venue_updated:
			return "device_venue_updated";
		}
		return "";
	}

	inline bool PublishDeviceLifecycleEvent(DeviceLifecycleEvent event,
											const ProvObjects::InventoryTag &tag,
											const std::string &entityId,
											const std::string &previousVenueId = "") {
		const std::string CanonicalSerial = Poco::toLower(Poco::trim(tag.serialNumber));
		if (CanonicalSerial.empty()) {
			poco_warning(KafkaManager()->Logger(),
						 "Cannot publish Kafka device lifecycle event: missing serial number");
			return false;
		}
		if (!tag.venue.empty() && entityId.empty()) {
			poco_warning(KafkaManager()->Logger(),
						 fmt::format("Cannot publish device lifecycle event for venue '{}': missing entity ID",
									 tag.venue));
			return false;
		}

		Poco::JSON::Object Payload;
		Payload.set("event", DeviceLifecycleEventName(event));
		Payload.set("serialNumber", CanonicalSerial);
		Payload.set("id", tag.info.id);
		Payload.set("timestamp", Utils::Now());
		Payload.set("venueId", tag.venue);
		Payload.set("deviceType", tag.deviceType);
		Payload.set("platform", tag.platform);
		Payload.set("entityId", entityId);
		Payload.set("subscriberId", tag.subscriber);
		if (event == DeviceLifecycleEvent::device_venue_updated) {
			Payload.set("previousVenueId", previousVenueId);
		}

		KafkaManager()->PostMessage(KafkaTopics::DEVICE_LIFECYCLE, CanonicalSerial, Payload, true,
									KAFKA_PARTITION_UNASSIGNED);
		return true;
	}
} // namespace OpenWifi
