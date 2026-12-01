# Mango Cloud MDU — OWPROV Requirements Specification

**Version:** 0.1  |  **Status:** For engineering review  
**Target repository:** `routerarchitects/ra-wlan-cloud-owprov`  
**Design baseline:** Mango Cloud MDU – Subscriber Lifecycle and Network Activation Design Specification v0.2 (27 November 2026)

## 1. Purpose and scope

Own onboarding profiles, subscriber records/type, property/apartment infrastructure and desired gateway configuration. This document also specifies required OLG runtime behavior as an integration requirement; OWPROV does not itself forward traffic or enforce expiry.

This document specifies required behavior, not verified existing functionality. New API paths, schemas and event names are proposed unless identified as existing in the baseline. Implementation details remain subject to contract finalization.

## 2. Functional requirements

### Onboarding and property infrastructure

- **MDU-PROV-01:** Maintain property-scoped OnboardingProfile with generated onboardingId, name, entityId, subscriberType and enabled state. Derive operator from existing entity hierarchy; no second ownership mapping.
- **MDU-PROV-02:** Expose scoped CRUD, enable/disable and identifier rotation under OnboardingProfile RBAC; resolve enabled profile using authenticated service lookup, returning trusted property/operator/registration context.
- **MDU-PROV-03:** Administrator manually includes onboardingId in gateway captive portal URL; no automatic MDU gateway configuration is required. Treat the identifier as routing context, not authorization.
- **MDU-PROV-04:** Provide authorized property/apartment membership, existing venue/VLAN and serving OLG lookup; preserve apartment infrastructure across subscriber registration, purchase and move-out.

### Subscriber signup and profile

- **MDU-PROV-05:** Support authorized MDU signup with stable workflow reference; call OWSEC, persist signup reference and user UUID, reconcile partial or lost responses. Reject new MDU signup for an existing subscriber identity. Do not automatically reuse existing subscriber records, change subscriber types or transfer operator associations. Preserve idempotent recovery of the original signup workflow.
- **MDU-PROV-06:** Complete MDU OWPROV signup after trusted verification without a dedicated gateway/AP. Preserve existing Residential device-dependent signup; backfill existing subscriberType as RESIDENTIAL and persist MDU explicitly.
- **MDU-PROV-07:** Return scoped self-profile data (subscriber UUID, operator ID, subscriber type) to OWSUB. Never trust browser-supplied subscriberType or allow missing/unknown type to default to Residential.
- **MDU-PROV-08:** MDU owns subscriber-to-occupancy association. Do not create a new apartment venue/VLAN or transfer shared infrastructure during signup; retain logical subscriber venue only if required for existing RBAC.

### Desired gateway policy

- **MDU-PROV-09:** Accept authorized MDU apartment policy updates for existing VLAN and serving OLG. Maintain desired configuration and deploy complete uCentral configuration through OWGW; no direct OLG dynamic policy API. Initial deployment uses the existing apartment VLAN, serving OLG, occupancyId/accessGeneration and authorized network policy; no PPSK preparation, credential reference or RADIUS credential creation is a prerequisite.
- **MDU-PROV-10:** Accept occupancy-specific policy operations only with the MDU-owned immutable occupancyId and accessGeneration. Atomically enforce the latest persisted authorization fence with each desired-policy mutation, reject operations for a revoked/replaced occupancy or stale accessGeneration, and do not treat PMS occupancyVersion/ETag as the security fence. Benign PMS metadata updates, lease extensions and commercial entitlement transitions that preserve authorization must not invalidate otherwise current operations. Merge concurrent apartment updates atomically across requests and service replicas, preserving unrelated apartment policies, and reject stale occupancy mutations before they can enter a newer gateway configuration.
- **MDU-PROV-11:** Reuse the existing uCentral configuration `uuid` as the sole gateway configuration ordering identifier; do not introduce configurationRevision or a second OWPROV allocator. Coordinate with the existing OWGW UUID allocation mechanism so assigned UUIDs are strictly ordered, durable and unique per gateway under concurrent updates. Serialize/atomically order desired-configuration updates so an older desired state cannot receive a newer UUID and overwrite a more recent policy. Retain durable correlation from every OWGW-assigned UUID to the complete desired configuration and apartment-policy set it contains. Support reconciliation against confirmed applied configuration; a numerically newer UUID alone is insufficient evidence that the required current authorized apartment policy was applied.
- **MDU-PROV-12:** Represent aggregate upload/download caps in kbps, internet access enablement, local network access and the absolute UTC accessValidUntil supplied by MDU. Preserve that exact authoritative deadline across desired configuration, deployment, retry and reconciliation. Do not copy paidUntil/gracePeriodSeconds into enforcement policy, independently calculate grace or derive/extend the deadline from the purchased period or deployment time. These policy inputs and existing infrastructure context suffice for gateway configuration without a PPSK or credential state.

### Gateway runtime requirements (OLG integration)

- **MDU-PROV-13:** Gateway shall enforce aggregate internet bandwidth per apartment VLAN, not per-device limits or private LAN bandwidth; no guaranteed minimum throughput in initial release.
- **MDU-PROV-14:** Gateway shall deny apartment internet by default unless a valid authorized policy is actually applied, enabled and before its absolute UTC accessValidUntil. Persist the original deadline across reboot/reconnect, use reliable time, prevent indefinite access if clock invalid and stop existing forwarding sessions at the deadline without cloud connectivity. Never add/restart local grace. Apply an extension only through a newer valid authorized configuration correlated to the currently effective policy; stale configuration cannot restore an older deadline. Missing policy, failure or delivery alone cannot grant access. During initial activation, no new private PPSK is created before confirmed application of the required current authorized policy. Before applying an internet-enabled policy, require verified isolation of alternative access paths to the apartment VLAN, including unauthorized wired ports, onboarding/default credentials and previous-occupancy sessions and authentication/roaming caches. If isolation is unconfirmed or lost, keep or restore fail-closed forwarding and keep activation pending; gateway policy application alone must not grant unauthorized access. Internet expiry does not itself revoke otherwise authorized private LAN/PPSK, and gateway forwarding restrictions are insufficient Layer 2 protection.
- **MDU-PROV-15:** For initial activation, validate occupancyId/accessGeneration and verified alternative-path isolation, then deploy the complete authorized apartment policy without preparing a PPSK. Confirm actual application of the required current policy through OWGW, correlated to the gateway serial and uCentral UUID/content. Only after that confirmation and MDU revalidation of current occupancy authorization, effective commercial entitlement/deadline, required policy and isolation may MDU request a single idempotent create/ensure-active PPSK operation directly from RADIUS. No new credential is created if gateway application fails or remains unconfirmed; uncertain RADIUS outcomes must reconcile the same operation without generating another PPSK. MDU owns credential orchestration; OWPROV does not create or enable credentials. Persist/enforce the latest authorization fence atomically with policy changes, reject revoked/replaced occupancy operations, and require confirmed downstream revocation fencing and network cleanup before replacement-occupancy activation. After successful initial activation, preserve authorized private LAN and the existing PPSK during renewal, plan change, suspension and reactivation according to entitlement policy; suspension/expiry blocks internet while retaining restricted renewal/payment access. Move-out removes occupancy-specific access and sessions without deleting apartment VLAN infrastructure.
- **MDU-PROV-16:** Gateway shall truthfully report configuration application success/failure correlated to the existing uCentral configuration `uuid`; queued or delivered command is not proof of enforcement. Preserve strict ordering and prevent older configurations from overwriting newer applied configurations during retries, reconnects, restarts and reboots. Validate schema, renderer, stale-application rejection and runtime confirmation capability before release; do not treat timestamp-derived UUIDs as proof of strict ordering.

### Security and recovery

- **MDU-PROV-17:** Independently authenticate the calling service and, for subscriber-initiated operations, require an independently verifiable original subscriber credential rather than trusting OWSUB service authentication alone. Validate the forwarded subscriber token through the existing OWSEC contract when its audience/scope permits, derive the trusted subscriber UUID from validated identity, and resolve subscriberType and operator scope from authoritative OWPROV records. Independently enforce subscriber type, operator scope, resource ownership, entity/venue RBAC and operation-level authorization. Reject missing, expired, revoked or inappropriate credentials and all client-supplied identity/type/operator overrides. MDU subscribers must not invoke Residential-only operations or administer shared APs, OLGs, apartment venues, VLANs or network configuration. Keep authorized service-owned provisioning workflows distinct from subscriber-initiated requests.
- **MDU-PROV-18:** Persist desired state, latest occupancyId/accessGeneration fence, complete policy-to-uCentral-UUID correlation and reconciliation intent. Enforce fencing atomically with desired-policy changes, consolidate deployments without lost unrelated updates and coordinate retries with OWGW. Provide authoritative topology/configuration for every AP, roaming path, wired access path and onboarding/default credential mapping capable of reaching an affected apartment VLAN, and account for topology changes during initial activation and cleanup. Support MDU in obtaining verified isolation evidence before internet-enabled deployment and revalidating it before credential creation; missing evidence is not proof of isolation. Coordinate occupancy revocation so every relevant AP confirms session/cache enforcement or independently verified secure isolation; an unreachable AP, accepted request, RADIUS credential revocation or gateway internet block alone is not confirmed private Layer 2 isolation. Preserve unrelated apartment policies and report incomplete enforcement durably for reconnect/restart reconciliation. No plaintext PPSK in logs or configuration workflow records.

## 3. Interfaces and communication

| Interface | Requirement |
| --- | --- |
| `/api/v1/onboardingProfile` | Proposed administrative CRUD and rotation. |
| `GET /api/v1/onboarding/{onboardingId}` | Proposed service-authenticated context lookup. |
| MDU → OWPROV | Authorized signup, property/apartment/AP topology lookup, desired policy and revocation-enforcement coordination; exact internal paths TBD. |
| OWSUB → OWPROV | Scoped self-profile/subscriber operation with independently authenticated OWSUB service identity plus original subscriber token; derive UUID from validated identity; exact internal path TBD. |
| OWPROV → OWGW → OLG | Complete desired uCentral config; application result correlation. |

Illustrative policy (not a finalized uCentral schema):
```json
{"occupancyId":"OCC-001","accessGeneration":3,"vlanId":101,"downloadKbps":100000,"uploadKbps":100000,"internetAccess":true,"localNetworkAccess":true,"accessValidUntil":"2027-01-02T10:00:00Z"}
```

## 4. Data ownership and persistence

OWPROV owns OnboardingProfile, subscriber type/record, authoritative AP/property/apartment topology, venue/VLAN, desired gateway configuration and policy-to-uCentral-UUID correlation. MDU owns occupancyId, accessGeneration, registration and activation/cleanup orchestration; PMS occupancyVersion/ETag remains concurrency metadata only. Billing owns authoritative commercial entitlement and its resourceVersion.

## 5. Dependencies and implementation boundaries

OWSEC identity and verification; MDU authorization and desired policy/cleanup requests; RADIUS credential/session enforcement coordination; OWGW delivery/application results; gateway schema/renderer/runtime changes where required. Targeted AP disconnect, PPSK/authentication/roaming cache invalidation, enforcement confirmation, reconnect/restart reconciliation and secure isolation must be verified against OpenWiFi AP source/runtime. Exact AP mechanism/control-plane owner remains implementation design and is not claimed as existing. OLG requirements are tracked here per agreed document distribution; actual enforcement remains on gateway.

## 6. Acceptance criteria

| ID | Scenario and expected result |
| --- | --- |
| AC-PROV-01 | Valid profile resolves correct property/operator; disabled/conflicting context rejects with no fallback (R02–R03). |
| AC-PROV-02 | Cross-property profile management and infrastructure access denied (R04, R13). |
| AC-PROV-03 | MDU signup completes without device; Residential lifecycle unchanged (R01, R07). |
| AC-PROV-04 | Repeated/lost signup response reconciles same UUID; profile type is explicit (R08, L05). |
| AC-PROV-05 | First purchase reuses VLAN and applies aggregate caps (P08). |
| AC-PROV-06 | Concurrent apartment updates preserve unrelated policies; OWPROV atomically orders desired-state submissions, OWGW assigns non-conflicting strictly ordered uCentral UUIDs, and stale accessGeneration mutations are rejected before submission (P10, P13). |
| AC-PROV-07 | Queued/delivered config cannot complete activation; an applied or superseding UUID is acceptable only when durable correlation proves it contains the required current authorized policy (P09). |
| AC-PROV-08 | Expiry blocks existing sessions offline and after reboot; LAN and renewal access remain (P11). |
| AC-PROV-09 | Renewal, suspension/reactivation and plan change modify only relevant apartment policy (P12). |
| AC-PROV-10 | Initial gateway deployment requires no PPSK preparation. Failed or unconfirmed gateway application creates no new PPSK; only confirmed application of the required current authorized policy, followed by MDU revalidation, permits one idempotent RADIUS create/ensure-active operation. Duplicate application notifications or uncertain RADIUS responses cannot create another PPSK. Unauthorized wired, onboarding/default credential and prior-occupancy session/cache paths must be verified isolated before internet-enabled deployment and credential creation; otherwise activation remains pending and forwarding fails closed. Gateway forwarding restrictions alone are insufficient Layer 2 isolation. |
| AC-PROV-11 | New registration using an existing subscriber email is rejected. Retrying the original authorized registration workflow succeeds without creating duplicate identities or subscriber records. |
| AC-PROV-12 | MDU subscriber requests to administer shared infrastructure or perform Residential-only operations are rejected, including requests forwarded through OWSUB. |
| AC-PROV-13 | Benign PMS metadata/lease updates do not invalidate a current policy request, while stale operations after persisted downstream revocation fencing cannot mutate desired policy or restore replacement-occupancy access. Fences survive restart. |
| AC-PROV-14 | Configuration ordering and policy correlation survive controller restart; stale retry/reconnect configuration cannot supersede newer applied state, and no separate configurationRevision is introduced. |
| AC-PROV-15 | Valid OWSUB service authentication without a valid subscriber credential cannot authorize subscriber-initiated operations; invalid/revoked credentials, cross-owner access and browser-supplied identity/operator overrides are rejected while authorized service-owned workflows remain functional. |
| AC-PROV-16 | Move-out topology includes all APs/roaming paths serving the apartment VLAN and is re-evaluated when topology changes; credential deletion or gateway blocking alone cannot complete cleanup. |
| AC-PROV-17 | A connected/cached client cannot reconnect or roam after revocation; an offline AP remains pending until it confirms enforcement after reconnect/restart or secure isolation is independently verified, so replacement activation remains blocked while unrelated residents/policies are preserved. |
| AC-PROV-18 | Authorized grace uses the exact accessValidUntil supplied by MDU; cloud loss or reboot does not restart it, a zero-grace policy supplies the paid-period boundary as the deadline, and forwarding sessions stop at that absolute deadline. |
| AC-PROV-19 | Only a newer valid currently authorized policy may extend accessValidUntil; future-effective or stale configuration cannot apply early or restore access, while internet expiry preserves otherwise authorized private LAN/PPSK. |

## 7. Contract finalization / open items

Finalize OnboardingProfile schema, MDU signup and self-profile routes, accessGeneration/fencing API semantics, authoritative AP-topology/revocation contract, atomic policy merge/serialization and the contract between OWPROV policy correlation and OWGW-owned uCentral UUID allocation. Confirm that the existing OWSEC subscriber-token audience and validation contract permits forwarding from OWSUB to OWPROV; otherwise finalize that contract without weakening validation or inventing a new token. Existing OWGW code uses wall-clock-derived UUID allocation in multiple paths, so cross-replica atomic ordering and restart/clock-regression guarantees require implementation validation/improvement in the existing OWGW mechanism. Finalize the alternative-access-path isolation evidence and responsibility across MDU, OWPROV, OLG and RADIUS before enabling gateway-first activation; verify wired access, onboarding/default VLAN mapping and prior-occupancy session/cache isolation. Coordinate the post-application idempotent create/ensure-active credential contract with MDU #40 and rdcore #6. Verify OpenWiFi AP disconnect/cache/roaming/isolation/reporting behavior; validate OLG schema/renderer, stale UUID rejection after reboot, time, bandwidth and truthful application confirmation. The exact AP-side mechanism/control-plane responsibility and gateway implementation repository are not selected here.
