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

- **MDU-PROV-09:** Accept authorized MDU apartment policy updates for existing VLAN and serving OLG. Maintain desired configuration and deploy complete uCentral configuration through OWGW; no direct OLG dynamic policy API.
- **MDU-PROV-10:** Merge concurrent apartment updates atomically; preserve unrelated policies. Fence changes by occupancy/version and desired generation so stale activation cannot overwrite revocation or replacement occupancy. Ensure configuration revisions are strictly ordered per gateway, including concurrent configuration updates.
- **MDU-PROV-11:** Retain correlation between desired configuration identity and included apartment policy; support reconciliation against confirmed applied configuration. A newer UUID alone is insufficient.
- **MDU-PROV-12:** Represent aggregate upload/download caps in kbps, internet access enablement, local network access and absolute UTC validUntil. Do not duplicate commercial billing terms or compute subscription deadlines.

### Gateway runtime requirements (OLG integration)

- **MDU-PROV-13:** Gateway shall enforce aggregate internet bandwidth per apartment VLAN, not per-device limits or private LAN bandwidth; no guaranteed minimum throughput in initial release.
- **MDU-PROV-14:** Gateway shall allow internet only when enabled and before absolute UTC expiry. Persist policy/expiry across reboot; use reliable time and prevent indefinite access if clock invalid. Block existing internet forwarding sessions at expiry even without cloud connectivity. Apartment VLANs shall deny internet access by default when no valid authorized internet policy is applied. Configuration failure or missing policy must not result in unrestricted internet access. Private LAN access shall remain subject to its independent entitlement.
- **MDU-PROV-15:** Preserve private LAN and restricted renewal/payment access during suspension/expiry; renewal extends deadline, plan change updates bandwidth at effective time, reactivation restores eligible access. Move-out removes occupancy-specific access without deleting apartment VLAN. Ensure previous occupancy-specific forwarding policies and sessions are removed or isolated while preserving the shared apartment VLAN infrastructure.
- **MDU-PROV-16:** Gateway shall truthfully report configuration application success/failure; queued or delivered command is not proof of enforcement. Validate schema, renderer and runtime capability before release. The gateway shall prevent older configurations from overwriting newer applied configurations, including during retries, reconnects and reboots. Reuse the existing uCentral configuration ordering mechanism where supported.

### Security and recovery

- **MDU-PROV-17:** Enforce existing entity/venue RBAC, narrowly scoped service calls and default deny. MDU subscribers must not administer shared APs, OLG or apartment venues. Independently enforce subscriber-type, resource ownership and operation-level authorization for subscriber-facing operations. Reject unauthorized MDU subscriber requests to modify shared APs, gateways, apartment venues, VLANs or network configurations, even when invoked through an authorized OWSUB service. Do not rely solely on upstream OWSUB authorization.
- **MDU-PROV-18:** Persist desired state, reconcile uncertain outcomes, permit deployment consolidation without lost updates, and coordinate delivery retries with OWGW. No plaintext PPSK in logs or configuration workflow records.

## 3. Interfaces and communication

| Interface | Requirement |
| --- | --- |
| `/api/v1/onboardingProfile` | Proposed administrative CRUD and rotation. |
| `GET /api/v1/onboarding/{onboardingId}` | Proposed service-authenticated context lookup. |
| MDU → OWPROV | Authorized signup, property/apartment lookup and desired policy update; exact internal paths TBD. |
| OWSUB → OWPROV | Scoped self-profile lookup by trusted UUID; exact internal path TBD. |
| OWPROV → OWGW → OLG | Complete desired uCentral config; application result correlation. |

Illustrative policy (not a finalized uCentral schema):
```json
{"occupancyId":"OCC-001","occupancyVersion":3,"vlanId":101,"downloadKbps":100000,"uploadKbps":100000,"internetAccess":true,"localNetworkAccess":true,"validUntil":"2026-12-28T10:30:00Z"}
```

## 4. Data ownership and persistence

OWPROV owns OnboardingProfile, subscriber type/record, apartment venue/VLAN and desired config identity/policy correlation. MDU owns occupancy, entitlement and network policy definitions; Billing owns commercial deadline.

## 5. Dependencies and implementation boundaries

OWSEC identity and verification; MDU authorization and desired policy requests; OWGW delivery/application results; gateway schema/renderer/runtime changes where required. OLG requirements are tracked here per agreed document distribution; actual enforcement remains on gateway.

## 6. Acceptance criteria

| ID | Scenario and expected result |
| --- | --- |
| AC-PROV-01 | Valid profile resolves correct property/operator; disabled/conflicting context rejects with no fallback (R02–R03). |
| AC-PROV-02 | Cross-property profile management and infrastructure access denied (R04, R13). |
| AC-PROV-03 | MDU signup completes without device; Residential lifecycle unchanged (R01, R07). |
| AC-PROV-04 | Repeated/lost signup response reconciles same UUID; profile type is explicit (R08, L05). |
| AC-PROV-05 | First purchase reuses VLAN and applies aggregate caps (P08). |
| AC-PROV-06 | Concurrent apartment updates preserve both policies; stale occupancy updates rejected (P10, P13). |
| AC-PROV-07 | Queued/delivered config cannot complete activation; confirmed superseding config must contain required policy (P09). |
| AC-PROV-08 | Expiry blocks existing sessions offline and after reboot; LAN and renewal access remain (P11). |
| AC-PROV-09 | Renewal, suspension/reactivation and plan change modify only relevant apartment policy (P12). |
| AC-PROV-10 | Successful RADIUS provisioning followed by gateway configuration failure must not grant unauthorized internet or private LAN access. Activation remains pending until the required policies are successfully applied. |
| AC-PROV-11 | New registration using an existing subscriber email is rejected. Retrying the original authorized registration workflow succeeds without creating duplicate identities or subscriber records. |
| AC-PROV-12 | MDU subscriber requests to administer shared infrastructure or perform Residential-only operations are rejected, including requests forwarded through OWSUB. |

## 7. Contract finalization / open items

Finalize OnboardingProfile schema, MDU signup and self-profile routes, stable apartment identifier, policy merge/generation contract and configuration identity lookup. Validate OLG schema/renderer, time, reboot, bandwidth and application confirmation. The exact gateway implementation repository is not selected here.
