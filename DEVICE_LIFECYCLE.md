<!-- SPDX-License-Identifier: AGPL-3.0 OR LicenseRef-Commercial
     Copyright (c) 2025 Infernet Systems Pvt Ltd -->

# Device lifecycle Kafka events

OWPROV publishes one device per message on `device_lifecycle`. The message key and
`payload.serialNumber` are the lowercase device serial number. Each message has
a `system` envelope with the publishing service's `id` and `host`, and a
`payload` with the event fields below.

| Field | Content |
| --- | --- |
| `event` | `device_added`, `device_venue_updated`, or `device_deleted` |
| `id` | OWPROV inventory record ID |
| `serialNumber` | Lowercase device serial number |
| `timestamp` | Time OWPROV enqueued the message, in Unix seconds |
| `venueId` | Saved venue ID, or an empty string when the device has no venue |
| `entityId` | Owning entity ID whenever `venueId` is set. With no venue, this is the inventory record's direct entity ID or an empty string |
| `deviceType` | Saved device type |
| `subscriberId` | Saved subscriber ID, or an empty string when unassigned |
| `previousVenueId` | Included on `device_venue_updated`. Empty when the device previously had no venue |
| `platform` | Saved platform, or an empty string when unknown |

An add reports a newly committed inventory row. The existing
`device_venue_updated` event also reports changes to entity, subscriber,
device type, and platform. Its `previousVenueId` and `venueId` can be identical.
A delete reports the last saved inventory state. A device moved out of a venue can
have an empty `venueId` and a populated `previousVenueId`.

If legacy inventory refers to a venue whose owning entity cannot be resolved,
the delete returns an error and preserves both inventory and any subscriber
device record. For unclaimed inventory, an administrator can correct the device's
placement using the inventory API and retry. For subscriber-assigned inventory,
correct the legacy venue data through database maintenance before retrying.
The venue API keeps venue ownership and parent references immutable.

OWPROV queues events in memory after the database transaction commits. Delivery
is asynchronous and best effort. A successful write response does not confirm
broker delivery. A process or broker failure can leave a committed database
change without a corresponding Kafka event. OWPROV does not use a durable outbox
or guarantee exactly-once delivery.

The serial key keeps a device's messages on a single partition while the
partition layout is stable. Kafka partition order is the order in which the
broker records messages. Concurrent requests or OWPROV instances can enqueue
committed changes in a different order from their database commits. Treat the
timestamp as event metadata. Consumers should tolerate duplicates and use
authoritative inventory when they need to reconcile missing or out-of-order
updates.

## Signup and startup repair

Signup completion updates the subscriber link, MAC address, and signup state
on an existing inventory row. Timeout cleanup can clear that link and add a
release note when the row belongs to the expired signup. Both operations emit
`device_venue_updated` when their inventory write commits.

On startup, the consistency check clears inventory references to missing
venues, entities, locations, and contacts, and normalizes legacy RRM rules.
Each committed inventory repair updates the modification timestamp and emits
`device_venue_updated` with the current inventory values.

## Inventory reconciliation reads

A full scan starts with `GET /api/v1/inventory?limit=N`. The next page
uses the last returned serial number as `after`. A delta scan also sends
the same inclusive `modifiedAfter` on every page. The server returns
`500` on a database failure, including on the first page. Consumers
advance the cursor after each successful page and the watermark after
the full scan succeeds.
[OWPROV #159](https://github.com/routerarchitects/ra-wlan-cloud-owprov/issues/159) ·
[Common Mods PR #37](https://github.com/routerarchitects/ow-common-mods/pull/37) ·
[FMS PR #29](https://github.com/routerarchitects/mango-fms/pull/29)

An authorized point lookup returns `404` for an absent inventory, venue,
or entity record. Database failures return `500`, including failures while
resolving access. Existing RBAC denials still apply. An authorized delegated
count with no visible devices returns `{"count":0}`.
[OWPROV #162](https://github.com/routerarchitects/ra-wlan-cloud-owprov/issues/162) ·
[OWPROV #163](https://github.com/routerarchitects/ra-wlan-cloud-owprov/issues/163)

Mango FMS checks the discovered device-type set from committed inventory
on its catalog polling interval. It publishes `discovered_catalog_changed`
on `firmware_events` when membership changes. OWPROV refreshes both
`deviceSet` and `missingDeviceSet` on that event and on firmware changes.
A failed fetch preserves the last complete set. The worker retries up to
three times with delays of 250 ms, 500 ms, and 1 second. The hourly refresh
remains available for missed notifications.
[FMS PR #29](https://github.com/routerarchitects/mango-fms/pull/29)
