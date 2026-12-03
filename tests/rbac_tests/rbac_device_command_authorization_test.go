package rbac_tests

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"os"
	"reflect"
	"strings"
	"testing"
	"time"
)

/*
 * TestDeviceCommandAuthorization
 *
 * VALIDATES POST /api/v1/authorization/deviceCommand:
 *   1. Normal authorization (entity-owned and venue-owned devices, MAC normalization, ROOT on existing device).
 *   2. Missing, invalid, and expired bearer credentials.
 *   3. Bearer token authorization denies access to devices outside the user's entity scope.
 *   4. F5: Malformed serial numbers rejected with 400; ROOT on nonexistent device returns allowed=false (DEVICE_NOT_FOUND).
 *   5. Venue override precedence: authoritative venue role overrides broader entity role; no venue role falls back to venue's entity.
 *   6. F4: Entity-owned devices require exact entity role (no parent->child entity inheritance or ancestor shadowing).
 *   7. Action-specific permissions & aliases (BLINK/LEDS, WIFI_SCAN/WIFISCAN, FACTORY_RESET/FACTORY, RE_ENROLL/REENROLL).
 *   8. F7: Unknown actions rejected rather than authorized under FULL policy (or ROOT).
 *   9. Valid internal service credentials delegate user permissions and preserve service-only list access.
 */
func TestDeviceCommandAuthorization(t *testing.T) {
	baseURL := getEnvOrDefault("OWPROV_URL", "https://openwifi.wlan.local:16005/api/v1")
	client := NewTestClient(baseURL)
	rootToken, adminToken, adminUserId, _, _, _ := getLiveTestTokensAndFixtures(t)
	readOnlyToken := getEnvOrDefault("TOKEN_NO_ACCESS", "Bearer user-read-only-token")

	if adminToken == "" || adminUserId == "" {
		t.Skip("Skipping test: no non-root admin user/token available")
	}

	type authzResp struct {
		Allowed      bool   `json:"allowed"`
		Reason       string `json:"reason"`
		Details      string `json:"details"`
		Resource     string `json:"resource"`
		Action       string `json:"action"`
		SerialNumber string `json:"serialNumber"`
		UserID       string `json:"userId"`
		PolicyID     string `json:"policyId"`
		PolicyName   string `json:"policyName"`
	}

	doRequestWithHeaders := func(method, targetURL string, headers map[string]string, body interface{}) (int, []byte, error) {
		var bodyReader io.Reader
		if body != nil {
			raw, err := json.Marshal(body)
			if err != nil {
				return 0, nil, err
			}
			bodyReader = bytes.NewBuffer(raw)
		}
		req, err := http.NewRequest(method, targetURL, bodyReader)
		if err != nil {
			return 0, nil, err
		}
		req.Header.Set("Content-Type", "application/json")
		for k, v := range headers {
			req.Header.Set(k, v)
		}
		resp, err := client.Client.Do(req)
		if err != nil {
			return 0, nil, err
		}
		defer resp.Body.Close()
		respBody, err := io.ReadAll(resp.Body)
		return resp.StatusCode, respBody, err
	}

	callAuthz := func(token string, serial, action string) (int, authzResp, []byte) {
		t.Helper()
		headers := map[string]string{}
		if token != "" {
			headers["Authorization"] = token
		}
		status, body, err := doRequestWithHeaders(http.MethodPost, baseURL+"/authorization/deviceCommand", headers, map[string]interface{}{
			"serialNumber": serial,
			"action":       action,
		})
		if err != nil {
			t.Fatalf("Request to /authorization/deviceCommand failed: %v", err)
		}
		var parsed authzResp
		_ = json.Unmarshal(body, &parsed)
		return status, parsed, body
	}

	ts := time.Now().UnixNano()
	macCounter := uint64(ts & 0xFFFFFFFF)
	nextSerial := func() string {
		macCounter++
		return fmt.Sprintf("ddcc%08x", macCounter)
	}

	// Discover the live UserID for adminToken directly from the endpoint (works across mock_owsec and real owsec)
	if status, probeResp, probeBody := callAuthz(adminToken, nextSerial(), "REBOOT"); status == http.StatusOK && probeResp.UserID != "" {
		adminUserId = probeResp.UserID
	} else {
		t.Logf("Probe for admin userId returned status=%d body=%s; using fixture userId=%s", status, string(probeBody), adminUserId)
	}

	createEntity := func(name, parentID string) (string, func()) {
		s, b, e := client.DoRequest("POST", "/entity/0", rootToken, map[string]interface{}{
			"name":   name,
			"parent": parentID,
		})
		if e != nil || (s != http.StatusOK && s != http.StatusCreated) {
			t.Fatalf("Failed to create entity %s: status=%d err=%v body=%s", name, s, e, string(b))
		}
		var resp struct {
			ID string `json:"id"`
		}
		_ = json.Unmarshal(b, &resp)
		return resp.ID, func() {
			_, _, _ = client.DoRequest("DELETE", fmt.Sprintf("/entity/%s", resp.ID), rootToken, nil)
		}
	}

	createVenue := func(name, entityID string) (string, func()) {
		s, b, e := client.DoRequest("POST", "/venue/0", rootToken, map[string]interface{}{
			"name":   name,
			"entity": entityID,
		})
		if e != nil || (s != http.StatusOK && s != http.StatusCreated) {
			t.Fatalf("Failed to create venue %s: status=%d err=%v body=%s", name, s, e, string(b))
		}
		var resp struct {
			ID string `json:"id"`
		}
		_ = json.Unmarshal(b, &resp)
		return resp.ID, func() {
			_, _, _ = client.DoRequest("DELETE", fmt.Sprintf("/venue/%s", resp.ID), rootToken, nil)
		}
	}

	createDevice := func(serial, entityID, venueID string) func() {
		payload := map[string]interface{}{
			"serialNumber": serial,
			"name":         fmt.Sprintf("dev-%s", serial),
			"deviceType":   "edgecore_eap101",
			"devClass":     "any",
		}
		if venueID != "" {
			payload["venue"] = venueID
		} else if entityID != "" {
			payload["entity"] = entityID
		}
		s, b, e := client.DoRequest("POST", fmt.Sprintf("/inventory/%s", serial), rootToken, payload)
		if e != nil || (s != http.StatusOK && s != http.StatusCreated) {
			t.Fatalf("Failed to create device %s: status=%d err=%v body=%s", serial, s, e, string(b))
		}
		return func() {
			_, _, _ = client.DoRequest("DELETE", fmt.Sprintf("/inventory/%s", serial), rootToken, nil)
		}
	}

	createPolicy := func(name string, entries []map[string]interface{}) (string, func()) {
		s, b, e := client.DoRequest("POST", "/managementPolicy/0", rootToken, map[string]interface{}{
			"name":        name,
			"description": "Regression test policy for deviceCommand authorization",
			"entries":     entries,
		})
		if e != nil || (s != http.StatusOK && s != http.StatusCreated) {
			t.Fatalf("Failed to create policy %s: status=%d err=%v body=%s", name, s, e, string(b))
		}
		var resp struct {
			ID string `json:"id"`
		}
		_ = json.Unmarshal(b, &resp)
		return resp.ID, func() {
			_, _, _ = client.DoRequest("DELETE", fmt.Sprintf("/managementPolicy/%s", resp.ID), rootToken, nil)
		}
	}

	assignRole := func(entityID, venueID, policyID, userID string) func() {
		s, b, e := client.DoRequest("POST", "/managementRole/0", rootToken, map[string]interface{}{
			"name":             fmt.Sprintf("devcmd-role-%d", time.Now().UnixNano()),
			"description":      "Test role for deviceCommand authorization",
			"entity":           entityID,
			"venue":            venueID,
			"managementPolicy": policyID,
			"users":            []string{userID},
		})
		if e != nil || (s != http.StatusOK && s != http.StatusCreated) {
			t.Fatalf("Failed to assign role: status=%d err=%v body=%s", s, e, string(b))
		}
		var resp struct {
			ID string `json:"id"`
		}
		_ = json.Unmarshal(b, &resp)
		return func() {
			_, _, _ = client.DoRequest("DELETE", fmt.Sprintf("/managementRole/%s", resp.ID), rootToken, nil)
		}
	}

	createOperatorEntity := func(name, regID string) (string, func()) {
		s, b, e := client.DoRequest("POST", "/operator/0", rootToken, map[string]interface{}{
			"name":           name,
			"registrationId": regID,
		})
		if e != nil || (s != http.StatusOK && s != http.StatusCreated) {
			t.Fatalf("Failed to create operator %s: status=%d err=%v body=%s", name, s, e, string(b))
		}
		var resp struct {
			ID       string `json:"id"`
			EntityID string `json:"entityId"`
		}
		_ = json.Unmarshal(b, &resp)
		if resp.ID == "" || resp.EntityID == "" {
			t.Fatalf("Operator created without id/entityId: %s", string(b))
		}
		return resp.EntityID, func() {
			_, _, _ = client.DoRequest("DELETE", fmt.Sprintf("/operator/%s", resp.ID), rootToken, nil)
		}
	}

	// Provision isolated tenant topology: Entity A, Operator Parent -> Child Entity, Venues A1/A2, Entity B
	entityAId, cleanupEntA := createEntity(fmt.Sprintf("devcmd-ent-a-%d", ts), "0000-0000-0000")
	defer cleanupEntA()
	opParentEntityId, cleanupOpParent := createOperatorEntity(
		fmt.Sprintf("devcmd-op-parent-%d", ts),
		fmt.Sprintf("reg-devcmd-%d", ts),
	)
	defer cleanupOpParent()
	entityAChildId, cleanupEntAChild := createEntity(fmt.Sprintf("devcmd-ent-a-child-%d", ts), opParentEntityId)
	defer cleanupEntAChild()
	entityBId, cleanupEntB := createEntity(fmt.Sprintf("devcmd-ent-b-%d", ts), "0000-0000-0000")
	defer cleanupEntB()

	venueA1Id, cleanupVenA1 := createVenue(fmt.Sprintf("devcmd-ven-a1-%d", ts), entityAId)
	defer cleanupVenA1()
	venueA2Id, cleanupVenA2 := createVenue(fmt.Sprintf("devcmd-ven-a2-%d", ts), entityAId)
	defer cleanupVenA2()

	entADeviceSerial := nextSerial()
	cleanupDevEntA := createDevice(entADeviceSerial, entityAId, "")
	defer cleanupDevEntA()

	entAChildDeviceSerial := nextSerial()
	cleanupDevEntAChild := createDevice(entAChildDeviceSerial, entityAChildId, "")
	defer cleanupDevEntAChild()

	venA1DeviceSerial := nextSerial()
	cleanupDevVenA1 := createDevice(venA1DeviceSerial, "", venueA1Id)
	defer cleanupDevVenA1()

	venA2DeviceSerial := nextSerial()
	cleanupDevVenA2 := createDevice(venA2DeviceSerial, "", venueA2Id)
	defer cleanupDevVenA2()

	entBDeviceSerial := nextSerial()
	cleanupDevEntB := createDevice(entBDeviceSerial, entityBId, "")
	defer cleanupDevEntB()

	// Policies
	polFullId, cleanupPolFull := createPolicy(fmt.Sprintf("devcmd-full-%d", ts), []map[string]interface{}{
		{"resources": []string{"deviceCommand"}, "access": []string{"FULL"}},
	})
	defer cleanupPolFull()

	polPartialId, cleanupPolPartial := createPolicy(fmt.Sprintf("devcmd-partial-%d", ts), []map[string]interface{}{
		{"resources": []string{"deviceCommand"}, "access": []string{"REBOOT", "CONFIGURE", "BLINK", "WIFI_SCAN", "FACTORY_RESET", "RE_ENROLL"}},
	})
	defer cleanupPolPartial()

	polTelemetryOnlyId, cleanupPolTelemetry := createPolicy(fmt.Sprintf("devcmd-telemetry-%d", ts), []map[string]interface{}{
		{"resources": []string{"deviceCommand"}, "access": []string{"TELEMETRY"}},
	})
	defer cleanupPolTelemetry()

	polNoCmdId, cleanupPolNoCmd := createPolicy(fmt.Sprintf("devcmd-nocmd-%d", ts), []map[string]interface{}{
		{"resources": []string{"inventory"}, "access": []string{"FULL"}},
	})
	defer cleanupPolNoCmd()

	// 1. Auth & Token Validation
	t.Run("Missing and invalid tokens are rejected", func(t *testing.T) {
		s, _, b := callAuthz("", entADeviceSerial, "REBOOT")
		if s != http.StatusUnauthorized && s != http.StatusForbidden {
			t.Fatalf("Expected 401/403 without token, got %d body=%s", s, string(b))
		}

		s, _, b = callAuthz("Bearer invalid-devicecmd-token", entADeviceSerial, "REBOOT")
		if s != http.StatusUnauthorized && s != http.StatusForbidden {
			t.Fatalf("Expected 401/403 for invalid token, got %d body=%s", s, string(b))
		}

		s, _, b = callAuthz("Bearer expired-devicecmd-token", entADeviceSerial, "REBOOT")
		if s != http.StatusUnauthorized && s != http.StatusForbidden {
			t.Fatalf("Expected 401/403 for expired token, got %d body=%s", s, string(b))
		}
	})

	// 2. F5: ROOT & Input Validation
	t.Run("Malformed serial rejected and ROOT denied for nonexistent device", func(t *testing.T) {
		for _, badSerial := range []string{"not-a-mac", "12345", "zzzzzzzzzzzz"} {
			s, _, b := callAuthz(rootToken, badSerial, "REBOOT")
			if s != http.StatusBadRequest {
				t.Fatalf("Expected 400 for malformed serial '%s', got %d body=%s", badSerial, s, string(b))
			}
		}

		missingSerial := nextSerial()
		s, resp, b := callAuthz(rootToken, missingSerial, "REBOOT")
		if s != http.StatusOK || resp.Allowed || resp.Reason != "DEVICE_NOT_FOUND" {
			t.Fatalf("Expected ROOT on nonexistent device to return allowed=false DEVICE_NOT_FOUND, got status=%d resp=%+v body=%s", s, resp, string(b))
		}

		s, resp, b = callAuthz(rootToken, entADeviceSerial, "REBOOT")
		if s != http.StatusOK || !resp.Allowed || resp.Reason != "ALLOWED" {
			t.Fatalf("Expected ROOT on existing device to return allowed=true ALLOWED, got status=%d resp=%+v body=%s", s, resp, string(b))
		}
	})

	// 3. Zero-role user
	t.Run("User with no roles returns USER_HAS_NO_ROLES", func(t *testing.T) {
		s, resp, b := callAuthz(readOnlyToken, entADeviceSerial, "REBOOT")
		if s != http.StatusOK || resp.Allowed || resp.Reason != "USER_HAS_NO_ROLES" {
			t.Fatalf("Expected allowed=false USER_HAS_NO_ROLES, got status=%d resp=%+v body=%s", s, resp, string(b))
		}
	})

	// 4. Bearer authorization: entity ownership, MAC normalization, unknown actions, and scope enforcement
	t.Run("Entity FULL policy, MAC normalization, unknown action rejection, and Bearer scope enforcement", func(t *testing.T) {
		cleanupRoleA := assignRole(entityAId, "", polFullId, adminUserId)
		defer cleanupRoleA()

		// Colon-separated uppercase serial must normalize and authorize
		formattedSerial := strings.ToUpper(fmt.Sprintf("%s:%s:%s:%s:%s:%s",
			entADeviceSerial[0:2], entADeviceSerial[2:4], entADeviceSerial[4:6],
			entADeviceSerial[6:8], entADeviceSerial[8:10], entADeviceSerial[10:12]))
		s, resp, b := callAuthz(adminToken, formattedSerial, "reboot")
		if s != http.StatusOK || !resp.Allowed || resp.Reason != "ALLOWED" ||
			resp.SerialNumber != entADeviceSerial || resp.Resource != "deviceCommand" ||
			resp.Action != "REBOOT" || resp.PolicyID != polFullId {
			t.Fatalf("Expected normalized ALLOWED response, got status=%d resp=%+v body=%s", s, resp, string(b))
		}

		// Unknown actions (and policy keyword "FULL") must be rejected even under a FULL policy or ROOT
		for _, unknownAct := range []string{"UNKNOWN_CMD", "FULL", "DELETE"} {
			s, resp, b = callAuthz(adminToken, entADeviceSerial, unknownAct)
			if s != http.StatusBadRequest || resp.Allowed {
				t.Fatalf("Expected 400 rejection for unknown action '%s' under FULL policy, got status=%d resp=%+v body=%s", unknownAct, s, resp, string(b))
			}
			s, resp, b = callAuthz(rootToken, entADeviceSerial, unknownAct)
			if s != http.StatusBadRequest || resp.Allowed {
				t.Fatalf("Expected 400 rejection for unknown action '%s' as ROOT, got status=%d resp=%+v body=%s", unknownAct, s, resp, string(b))
			}
		}

		// The admin Bearer token must deny access to out-of-scope Entity B.
		s, resp, b = callAuthz(adminToken, entBDeviceSerial, "REBOOT")
		if s != http.StatusOK || resp.Allowed || resp.Reason != "OUT_OF_SCOPE" {
			t.Fatalf("Expected Bearer user to be denied with OUT_OF_SCOPE, got status=%d resp=%+v body=%s", s, resp, string(b))
		}
	})

	// 5. Action-specific permissions & aliases
	t.Run("Action-specific permissions and aliases enforced strictly", func(t *testing.T) {
		cleanupRolePartial := assignRole(entityAId, "", polPartialId, adminUserId)
		defer cleanupRolePartial()

		allowedActions := []string{"REBOOT", "CONFIGURE", "configure", "BLINK", "leds", "WIFI_SCAN", "wifiscan", "FACTORY_RESET", "factory", "RE_ENROLL", "reenroll"}
		for _, act := range allowedActions {
			s, resp, b := callAuthz(adminToken, entADeviceSerial, act)
			if s != http.StatusOK || !resp.Allowed || resp.Reason != "ALLOWED" {
				t.Fatalf("Expected action '%s' to be allowed by partial policy, got status=%d resp=%+v body=%s", act, s, resp, string(b))
			}
		}

		deniedActions := []string{"UPGRADE", "TELEMETRY", "RTTY", "TRACE", "SCRIPT", "EVENTQUEUE"}
		for _, act := range deniedActions {
			s, resp, b := callAuthz(adminToken, entADeviceSerial, act)
			if s != http.StatusOK || resp.Allowed || resp.Reason != "ACTION_NOT_GRANTED" {
				t.Fatalf("Expected action '%s' to be denied (ACTION_NOT_GRANTED), got status=%d resp=%+v body=%s", act, s, resp, string(b))
			}
		}
	})

	t.Run("EVENTQUEUE permission authorizes only event queue in the assigned scope", func(t *testing.T) {
		policyID, cleanupPolicy := createPolicy(fmt.Sprintf("devcmd-eventqueue-%d", ts), []map[string]interface{}{
			{"resources": []string{"deviceCommand"}, "access": []string{"EVENTQUEUE"}},
		})
		defer cleanupPolicy()
		cleanupRole := assignRole(entityAId, "", policyID, adminUserId)
		defer cleanupRole()

		for _, action := range []string{"EVENTQUEUE", "eventqueue"} {
			status, resp, body := callAuthz(adminToken, entADeviceSerial, action)
			if status != http.StatusOK || !resp.Allowed || resp.Reason != "ALLOWED" ||
				resp.Resource != "deviceCommand" || resp.Action != "EVENTQUEUE" ||
				resp.SerialNumber != entADeviceSerial || resp.PolicyID != policyID {
				t.Fatalf("Expected EVENTQUEUE authorization, got status=%d resp=%+v body=%s", status, resp, body)
			}
		}
		status, resp, body := callAuthz(adminToken, entADeviceSerial, "REBOOT")
		if status != http.StatusOK || resp.Allowed || resp.Reason != "ACTION_NOT_GRANTED" {
			t.Fatalf("EVENTQUEUE-only policy must deny REBOOT, got status=%d resp=%+v body=%s", status, resp, body)
		}
		status, resp, body = callAuthz(adminToken, entBDeviceSerial, "EVENTQUEUE")
		if status != http.StatusOK || resp.Allowed || resp.Reason != "OUT_OF_SCOPE" {
			t.Fatalf("EVENTQUEUE must respect device scope, got status=%d resp=%+v body=%s", status, resp, body)
		}
	})

	// 6. Venue override & entity fallback behavior
	t.Run("Venue role overrides entity role and venue falls back to owning entity when absent", func(t *testing.T) {
		cleanupEntityRole := assignRole(entityAId, "", polFullId, adminUserId)
		defer cleanupEntityRole()

		// Without venue role on Venue A1, entity role covers Venue A1 device
		s, resp, b := callAuthz(adminToken, venA1DeviceSerial, "REBOOT")
		if s != http.StatusOK || !resp.Allowed || resp.Reason != "ALLOWED" {
			t.Fatalf("Expected entity role fallback to allow Venue A1 device, got status=%d resp=%+v body=%s", s, resp, string(b))
		}

		// Assigning narrower TELEMETRY-only venue role on Venue A1 overrides Entity A FULL role
		cleanupVenueRole := assignRole(entityAId, venueA1Id, polTelemetryOnlyId, adminUserId)
		defer cleanupVenueRole()

		s, resp, b = callAuthz(adminToken, venA1DeviceSerial, "REBOOT")
		if s != http.StatusOK || resp.Allowed || resp.Reason != "ACTION_NOT_GRANTED" || resp.PolicyID != polTelemetryOnlyId {
			t.Fatalf("Expected venue role to override entity FULL role and deny REBOOT, got status=%d resp=%+v body=%s", s, resp, string(b))
		}

		s, resp, b = callAuthz(adminToken, venA1DeviceSerial, "TELEMETRY")
		if s != http.StatusOK || !resp.Allowed || resp.Reason != "ALLOWED" || resp.PolicyID != polTelemetryOnlyId {
			t.Fatalf("Expected venue role to allow TELEMETRY, got status=%d resp=%+v body=%s", s, resp, string(b))
		}

		// Sibling Venue A2 (no specific venue role) still inherits Entity A FULL role
		s, resp, b = callAuthz(adminToken, venA2DeviceSerial, "REBOOT")
		if s != http.StatusOK || !resp.Allowed || resp.Reason != "ALLOWED" || resp.PolicyID != polFullId {
			t.Fatalf("Expected Venue A2 without venue role to fall back to Entity A role, got status=%d resp=%+v body=%s", s, resp, string(b))
		}
	})

	// 7. F4: Entity ownership strictness (no parent->child inheritance)
	t.Run("F4 Entity-owned devices require exact entity role without ancestor inheritance", func(t *testing.T) {
		cleanupParentRole := assignRole(opParentEntityId, "", polFullId, adminUserId)
		defer cleanupParentRole()

		// Parent entity role alone must NOT authorize child entity device
		s, resp, b := callAuthz(adminToken, entAChildDeviceSerial, "REBOOT")
		if s != http.StatusOK || resp.Allowed || resp.Reason != "OUT_OF_SCOPE" {
			t.Fatalf("F4 regression: Parent entity role granted access to child entity device; got status=%d resp=%+v body=%s", s, resp, string(b))
		}

		// Adding restricted child entity role evaluates child role and denies REBOOT (never shadowed by parent role)
		cleanupChildRestrictedRole := assignRole(entityAChildId, "", polNoCmdId, adminUserId)
		s, resp, b = callAuthz(adminToken, entAChildDeviceSerial, "REBOOT")
		cleanupChildRestrictedRole()
		if s != http.StatusOK || resp.Allowed || resp.Reason != "ACTION_NOT_GRANTED" || resp.PolicyID != polNoCmdId {
			t.Fatalf("F4 regression: Expected restricted child entity role to deny REBOOT, got status=%d resp=%+v body=%s", s, resp, string(b))
		}

		// Direct FULL role on child entity authorizes child entity device
		cleanupChildFullRole := assignRole(entityAChildId, "", polFullId, adminUserId)
		defer cleanupChildFullRole()
		s, resp, b = callAuthz(adminToken, entAChildDeviceSerial, "REBOOT")
		if s != http.StatusOK || !resp.Allowed || resp.Reason != "ALLOWED" || resp.PolicyID != polFullId {
			t.Fatalf("Expected direct child entity FULL role to allow REBOOT, got status=%d resp=%+v body=%s", s, resp, string(b))
		}
	})

	t.Run("Private bearer has priority over service credentials", func(t *testing.T) {
		internalBaseURL := getEnvOrDefault("OWPROV_INTERNAL_URL", strings.Replace(baseURL, ":16005", ":17005", 1))
		if internalBaseURL == baseURL {
			t.Skip("Set OWPROV_INTERNAL_URL to test private auth")
		}

		for _, tc := range []struct{ name, key, internalName string }{
			{"bearer only", "", ""},
			{"invalid service key", "invalid-service-key", "owgw-test"},
			{"missing internal name", "invalid-service-key", ""},
		} {
			t.Run(tc.name, func(t *testing.T) {
				headers := map[string]string{"Authorization": rootToken}
				if tc.key != "" {
					headers["X-API-KEY"] = tc.key
				}
				if tc.internalName != "" {
					headers["X-INTERNAL-NAME"] = tc.internalName
				}
				status, body, err := doRequestWithHeaders(http.MethodPost, internalBaseURL+"/authorization/deviceCommand", headers,
					map[string]interface{}{"serialNumber": entADeviceSerial, "action": "REBOOT"})
				if err != nil {
					t.Fatal(err)
				}
				var decision authzResp
				if err := json.Unmarshal(body, &decision); err != nil || status != http.StatusOK || !decision.Allowed {
					t.Fatalf("Expected allowed root decision, got %d body=%s", status, body)
				}
			})
		}
	})

	// 9. Valid service authentication must preserve delegated user RBAC and service-only APIs.
	t.Run("Internal authenticated delegation and service-only access", func(t *testing.T) {
		internalBaseURL := os.Getenv("OWPROV_INTERNAL_URL")
		serviceKey := os.Getenv("OWPROV_INTERNAL_API_KEY")
		serviceName := os.Getenv("OWPROV_INTERNAL_NAME")
		if internalBaseURL == "" || serviceKey == "" || serviceName == "" {
			if os.Getenv("CI") == "true" {
				t.Fatal("Internal authentication coverage requires OWPROV_INTERNAL_URL, OWPROV_INTERNAL_API_KEY, and OWPROV_INTERNAL_NAME in CI")
			}
			t.Skip("Set OWPROV_INTERNAL_URL, OWPROV_INTERNAL_API_KEY, and OWPROV_INTERNAL_NAME to run internal authentication integration tests")
		}
		cleanupRole := assignRole(entityAId, "", polFullId, adminUserId)
		defer cleanupRole()

		for _, tc := range []struct {
			name   string
			key    string
			serial string
			allow  bool
			reason string
		}{
			{"Delegated admin authorized in own entity", serviceKey, entADeviceSerial, true, "ALLOWED"},
			{"Delegated admin denied outside entity", serviceKey, entBDeviceSerial, false, "OUT_OF_SCOPE"},
			{"Delegated admin denied outside entity with invalid service credentials", "invalid-service-key", entBDeviceSerial, false, "OUT_OF_SCOPE"},
		} {
			t.Run(tc.name, func(t *testing.T) {
				status, body, err := doRequestWithHeaders(http.MethodPost, internalBaseURL+"/authorization/deviceCommand", map[string]string{
					"X-INTERNAL-NAME": serviceName,
					"X-API-KEY":       tc.key,
					"Authorization":   adminToken,
				}, map[string]interface{}{"serialNumber": tc.serial, "action": "REBOOT"})
				if err != nil {
					t.Fatalf("Internal delegated request failed: %v", err)
				}
				var resp authzResp
				if err := json.Unmarshal(body, &resp); err != nil {
					t.Fatalf("Invalid authorization response: %v", err)
				}
				if status != http.StatusOK || resp.Allowed != tc.allow || resp.Reason != tc.reason || resp.UserID != adminUserId || resp.SerialNumber != tc.serial {
					t.Fatalf("Expected delegated user decision allowed=%v reason=%s, got status=%d resp=%+v", tc.allow, tc.reason, status, resp)
				}
				if tc.allow && resp.PolicyID != polFullId {
					t.Fatalf("Expected delegated user's policy %s, got %s", polFullId, resp.PolicyID)
				}
			})
		}

		t.Run("Private SYSTEM can authorize a device command", func(t *testing.T) {
			status, body, err := doRequestWithHeaders(http.MethodPost, internalBaseURL+"/authorization/deviceCommand",
				map[string]string{"X-INTERNAL-NAME": serviceName, "X-API-KEY": serviceKey},
				map[string]interface{}{"serialNumber": entADeviceSerial, "action": "REBOOT"})
			if err != nil {
				t.Fatal(err)
			}
			var decision authzResp
			if err := json.Unmarshal(body, &decision); err != nil || status != http.StatusOK ||
				!decision.Allowed || decision.Reason != "ALLOWED" || decision.UserID != "" {
				t.Fatalf("Expected allowed service decision, got %d body=%s", status, body)
			}
		})

		for _, tc := range []struct {
			name, url, key, internalName string
		}{
			{"private request with wrong key", internalBaseURL, "invalid-service-key", serviceName},
			{"private request with missing name", internalBaseURL, serviceKey, ""},
			{"public request with service credentials", baseURL, serviceKey, serviceName},
		} {
			t.Run(tc.name, func(t *testing.T) {
				status, body, err := doRequestWithHeaders(http.MethodPost, tc.url+"/authorization/deviceCommand",
					map[string]string{"X-INTERNAL-NAME": tc.internalName, "X-API-KEY": tc.key},
					map[string]interface{}{"serialNumber": entADeviceSerial, "action": "REBOOT"})
				if err != nil {
					t.Fatal(err)
				}
				if status != http.StatusUnauthorized && status != http.StatusForbidden {
					t.Fatalf("Expected 401/403, got %d body=%s", status, body)
				}
			})
		}

		type authorizationCase struct{ name, value string }
		invalidAuthorization := []authorizationCase{
			{"Empty authorization rejected despite valid service key", ""},
			{"Malformed authorization rejected despite valid service key", "Basic invalid-devicecmd-token"},
			{"Invalid delegated token rejected despite valid service key", "Bearer invalid-devicecmd-token"},
			{"Expired delegated token rejected despite valid service key", "Bearer expired-devicecmd-token"},
		}
		if token := os.Getenv("OWPROV_SYSTEM_BEARER_TOKEN"); token != "" {
			invalidAuthorization = append(invalidAuthorization, authorizationCase{
				"Bearer resolving to SYSTEM rejected despite valid service key", token,
			})
		} else if os.Getenv("CI") == "true" {
			t.Fatal("Set OWPROV_SYSTEM_BEARER_TOKEN to a valid bearer that resolves to SYSTEM in the lab")
		}
		for _, tc := range invalidAuthorization {
			t.Run(tc.name, func(t *testing.T) {
				headers := map[string]string{
					"X-INTERNAL-NAME": serviceName,
					"X-API-KEY":       serviceKey,
					"Authorization":   tc.value,
				}
				status, body, err := doRequestWithHeaders(http.MethodPost, internalBaseURL+"/authorization/deviceCommand", headers,
					map[string]interface{}{"serialNumber": entADeviceSerial, "action": "REBOOT"})
				if err != nil {
					t.Fatalf("Internal request failed: %v", err)
				}
				if status != http.StatusUnauthorized && status != http.StatusForbidden {
					t.Fatalf("Expected 401/403, got %d body=%s", status, body)
				}
			})
		}

		t.Run("Private SYSTEM can create a management policy and assign a role", func(t *testing.T) {
			headers := map[string]string{"X-INTERNAL-NAME": serviceName, "X-API-KEY": serviceKey}
			status, body, err := doRequestWithHeaders(http.MethodPost, internalBaseURL+"/managementPolicy/0", headers,
				map[string]interface{}{
					"name": fmt.Sprintf("system-policy-%d", ts),
					"entries": []map[string]interface{}{
						{"resources": []string{"deviceCommand"}, "access": []string{"REBOOT"}},
					},
				})
			if err != nil || (status != http.StatusOK && status != http.StatusCreated) {
				t.Fatalf("SYSTEM policy creation failed: status=%d err=%v body=%s", status, err, body)
			}
			var policy struct {
				ID string `json:"id"`
			}
			if err := json.Unmarshal(body, &policy); err != nil || policy.ID == "" {
				t.Fatalf("Expected a created policy ID, err=%v body=%s", err, body)
			}
			t.Cleanup(func() {
				status, body, err := client.DoRequest(http.MethodDelete, "/managementPolicy/"+policy.ID, rootToken, nil)
				if err != nil || status != http.StatusOK {
					t.Errorf("Policy cleanup failed: status=%d err=%v body=%s", status, err, body)
				}
			})

			status, body, err = doRequestWithHeaders(http.MethodPost, internalBaseURL+"/managementRole/0", headers,
				map[string]interface{}{
					"name":             fmt.Sprintf("system-role-%d", ts),
					"entity":           entityBId,
					"managementPolicy": policy.ID,
					"users":            []string{adminUserId},
				})
			if err != nil || (status != http.StatusOK && status != http.StatusCreated) {
				t.Fatalf("SYSTEM role assignment failed: status=%d err=%v body=%s", status, err, body)
			}
			var role struct {
				ID string `json:"id"`
			}
			if err := json.Unmarshal(body, &role); err != nil || role.ID == "" {
				t.Fatalf("Expected an assigned role ID, err=%v body=%s", err, body)
			}
			t.Cleanup(func() {
				status, body, err := client.DoRequest(http.MethodDelete, "/managementRole/"+role.ID, rootToken, nil)
				if err != nil || status != http.StatusOK {
					t.Errorf("Role cleanup failed: status=%d err=%v body=%s", status, err, body)
				}
			})

			status, body, err = doRequestWithHeaders(http.MethodPost, internalBaseURL+"/authorization/deviceCommand",
				map[string]string{"Authorization": adminToken}, map[string]interface{}{"serialNumber": entBDeviceSerial, "action": "REBOOT"})
			var decision authzResp
			if err != nil || status != http.StatusOK || json.Unmarshal(body, &decision) != nil ||
				!decision.Allowed || decision.PolicyID != policy.ID || decision.UserID != adminUserId {
				t.Fatalf("Expected the assigned policy to authorize the delegated user: status=%d err=%v body=%s", status, err, body)
			}
		})

		t.Run("Private SYSTEM can read the complete entity tree", func(t *testing.T) {
			status, body, err := doRequestWithHeaders(http.MethodGet, internalBaseURL+"/entity?getTree=true",
				map[string]string{"X-INTERNAL-NAME": serviceName, "X-API-KEY": serviceKey}, nil)
			if err != nil || status != http.StatusOK {
				t.Fatalf("SYSTEM entity tree request failed: status=%d err=%v body=%s", status, err, body)
			}
			rootStatus, rootBody, err := client.DoRequest(http.MethodGet, "/entity?getTree=true", rootToken, nil)
			if err != nil || rootStatus != http.StatusOK {
				t.Fatalf("ROOT entity tree request failed: status=%d err=%v body=%s", rootStatus, err, rootBody)
			}
			var serviceTree, rootTree map[string]any
			if err := json.Unmarshal(body, &serviceTree); err != nil {
				t.Fatalf("Invalid SYSTEM entity tree: %v body=%s", err, body)
			}
			if rootID, _ := serviceTree["uuid"].(string); rootID == "" {
				t.Fatalf("Expected a rooted entity tree, got %s", body)
			}
			for _, entityID := range []string{entityAId, entityAChildId, entityBId} {
				if !bytes.Contains(body, []byte(entityID)) {
					t.Errorf("SYSTEM entity tree omitted fixture %s: %s", entityID, body)
				}
			}
			if err := json.Unmarshal(rootBody, &rootTree); err != nil {
				t.Fatal(err)
			}
			if !reflect.DeepEqual(serviceTree, rootTree) {
				t.Fatalf("SYSTEM and ROOT returned different entity trees: SYSTEM=%s ROOT=%s", body, rootBody)
			}
		})

		for _, tc := range []struct{ path, field string }{
			{"/configuration", "configurations"},
			{"/variable", "variableBlocks"},
		} {
			t.Run("Service-only GET "+tc.path, func(t *testing.T) {
				status, body, err := doRequestWithHeaders(http.MethodGet, internalBaseURL+tc.path, map[string]string{
					"X-INTERNAL-NAME": serviceName,
					"X-API-KEY":       serviceKey,
				}, nil)
				if err != nil {
					t.Fatalf("Service-only list request failed: %v", err)
				}
				if status != http.StatusOK {
					t.Fatalf("Expected service-only list access to succeed, got %d body=%s", status, body)
				}
				var resp map[string]json.RawMessage
				if err := json.Unmarshal(body, &resp); err != nil {
					t.Fatalf("Invalid list response: %v", err)
				}
				var items []json.RawMessage
				if raw, ok := resp[tc.field]; !ok || json.Unmarshal(raw, &items) != nil || items == nil {
					t.Fatalf("Expected %s array in service-only response, got %s", tc.field, body)
				}
			})
		}
	})

}
