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
| `previousVenueId` | Included on a venue update. Empty when the device previously had no venue |
| `platform` | Included on creation. Defaults to `AP` when empty |

An add reports a newly committed inventory row. A venue update reports the before
and after venue IDs for a committed change. A delete reports the last saved
placement of the removed inventory row. A device moved out of a venue can have
an empty `venueId` and a populated `previousVenueId`.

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
release note when the row belongs to the expired signup. These workflows do
not create or delete inventory or change its venue, so they do not emit a
lifecycle event. A consumer that tracks subscriber ownership must reconcile it
with OWPROV inventory.

On startup, the consistency check clears inventory references to missing
venues, entities, locations, and contacts, and normalizes legacy RRM rules.
It updates inventory directly as part of startup repair and emits no lifecycle
event. If it clears a venue, consumers can retain the old placement until they
reconcile against OWPROV inventory.
