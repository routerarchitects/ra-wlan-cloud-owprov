package main

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"testing"
)

func TestValidateAPIKeyRequiresRegistration(t *testing.T) {
	store := newMockStore()
	for _, tc := range []struct {
		name, query string
		status      int
	}{
		{"registered key", "?apikey=mock-root-api-key", http.StatusOK},
		{"unregistered key", "?apikey=unregistered-service-key", http.StatusUnauthorized},
		{"bearer used as a key", "?apikey=root-test-token", http.StatusUnauthorized},
		{"missing key", "", http.StatusUnauthorized},
	} {
		t.Run(tc.name, func(t *testing.T) {
			w := httptest.NewRecorder()
			store.handleValidateAPIKey(w, httptest.NewRequest(http.MethodGet, "/api/v1/validateApiKey"+tc.query, nil))
			if w.Code != tc.status {
				t.Fatalf("expected %d, got %d body=%s", tc.status, w.Code, w.Body)
			}
			if tc.status == http.StatusOK {
				var info UserInfoAndPolicy
				if err := json.Unmarshal(w.Body.Bytes(), &info); err != nil || info.UserInfo.UserRole != "root" {
					t.Fatalf("expected registered root identity, err=%v body=%s", err, w.Body)
				}
			}
		})
	}
}

func TestValidateSystemRoleBearerFixture(t *testing.T) {
	store := newMockStore()
	w := httptest.NewRecorder()
	store.handleValidateToken(w, httptest.NewRequest(http.MethodGet, "/api/v1/validateToken?token=system-role-test-token", nil))

	var info UserInfoAndPolicy
	if err := json.Unmarshal(w.Body.Bytes(), &info); err != nil || w.Code != http.StatusOK ||
		info.UserInfo.UserRole != "system" || info.UserInfo.ID == "" {
		t.Fatalf("expected valid system-role bearer fixture, status=%d err=%v body=%s", w.Code, err, w.Body)
	}
}
