package main

import (
	"crypto/rand"
	"crypto/rsa"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"fmt"
	"log"
	"math/big"
	"net"
	"net/http"
	"os"
	"strings"
	"sync"
	"time"
)

// ─── Data Models ──────────────────────────────────────────────────────────────

type WebToken struct {
	AccessToken  string `json:"access_token"`
	RefreshToken string `json:"refresh_token,omitempty"`
	TokenType    string `json:"token_type"`
	Created      int64  `json:"created"`
	Expires      int64  `json:"expires"`
	ExpiresIn    int64  `json:"expires_in"`
	ID           string `json:"uuid,omitempty"`
}

type UserRight struct {
	Role string `json:"role"`
}

type UserInfo struct {
	ID           string      `json:"id"`
	Email        string      `json:"email"`
	UserRole     string      `json:"userRole"`
	Name         string      `json:"name,omitempty"`
	UserRights   []UserRight `json:"userRights,omitempty"`
	OperatorID   string      `json:"operatorId,omitempty"`
	Registration string      `json:"registrationId,omitempty"`
	CreatedBy    string      `json:"createdBy,omitempty"`
}

type TokenInfo struct {
	Token       string `json:"token"`
	AccessToken string `json:"access_token"`
	UserRole    string `json:"userRole"`
	Created     int64  `json:"created"`
	Expires     int64  `json:"expires"`
	ExpiresIn   int64  `json:"expires_in"`
}

type UserInfoAndPolicy struct {
	TokenInfo TokenInfo `json:"tokenInfo"`
	UserInfo  UserInfo  `json:"userInfo"`
	WebToken  WebToken  `json:"webtoken"`
	ExpiresOn int64     `json:"expiresOn,omitempty"`
}

type UserRecord struct {
	ID           string      `json:"id"`
	Email        string      `json:"email"`
	Username     string      `json:"username"`
	Password     string      `json:"password"`
	UserRole     string      `json:"userRole"`
	Name         string      `json:"name"`
	OperatorID   string      `json:"operatorId,omitempty"`
	Registration string      `json:"registrationId,omitempty"`
	CreatedBy    string      `json:"createdBy,omitempty"`
	UserRights   []UserRight `json:"userRights,omitempty"`
}

type SubUserRecord struct {
	ID         string `json:"id"`
	UserID     string `json:"userId"`
	Email      string `json:"email"`
	Name       string `json:"name"`
	OperatorID string `json:"operatorId,omitempty"`
}

// ─── In-Memory Store ──────────────────────────────────────────────────────────

type MockStore struct {
	mu        sync.Mutex
	users     map[string]*UserRecord        // key: id or email
	subUsers  map[string]*SubUserRecord     // key: id
	tokens    map[string]*UserInfoAndPolicy // key: token string
	apiKeys   map[string]*UserInfoAndPolicy // key: registered API key
	rootEmail string
	rootPass  string
}

func newUUID() string {
	b := make([]byte, 16)
	_, _ = rand.Read(b)
	return fmt.Sprintf("%x-%x-%x-%x-%x", b[0:4], b[4:6], b[6:8], b[8:10], b[10:])
}

func newMockStore() *MockStore {
	s := &MockStore{
		users:     make(map[string]*UserRecord),
		subUsers:  make(map[string]*SubUserRecord),
		tokens:    make(map[string]*UserInfoAndPolicy),
		apiKeys:   make(map[string]*UserInfoAndPolicy),
		rootEmail: "tip@ucentral.com",
		rootPass:  "Iotina@123",
	}

	// Pre-seed default ROOT user
	rootID := "00000000-0000-0000-0000-000000000001"
	rootUser := &UserRecord{
		ID:         rootID,
		Email:      s.rootEmail,
		Username:   s.rootEmail,
		Password:   s.rootPass,
		UserRole:   "root",
		Name:       "Root Administrator",
		UserRights: []UserRight{{Role: "root"}},
	}
	s.users[rootID] = rootUser
	s.users[s.rootEmail] = rootUser

	// Pre-seed root token
	rootToken := "root-test-token"
	s.tokens[rootToken] = &UserInfoAndPolicy{
		TokenInfo: TokenInfo{
			Token:       rootToken,
			AccessToken: rootToken,
			UserRole:    "root",
			Created:     time.Now().Unix(),
			Expires:     time.Now().Add(24 * time.Hour).Unix(),
			ExpiresIn:   86400,
		},
		UserInfo: UserInfo{
			ID:         rootID,
			Email:      s.rootEmail,
			UserRole:   "root",
			Name:       "Root Administrator",
			UserRights: []UserRight{{Role: "root"}},
		},
		WebToken: WebToken{
			AccessToken: rootToken,
			TokenType:   "Bearer",
			Created:     time.Now().Unix(),
			Expires:     time.Now().Add(24 * time.Hour).Unix(),
			ExpiresIn:   86400,
			ID:          rootID,
		},
		ExpiresOn: time.Now().Add(24 * time.Hour).Unix(),
	}

	// API keys are registered separately from bearer tokens.
	s.apiKeys["mock-root-api-key"] = s.tokens[rootToken]

	// Exercise a valid bearer whose upstream role must never grant service privilege.
	const systemToken = "system-role-test-token"
	const systemUserID = "00000000-0000-0000-0000-000000000008"
	now := time.Now().Unix()
	expires := now + 86400
	s.tokens[systemToken] = &UserInfoAndPolicy{
		TokenInfo: TokenInfo{
			Token: systemToken, AccessToken: systemToken, UserRole: "system",
			Created: now, Expires: expires, ExpiresIn: 86400,
		},
		UserInfo: UserInfo{
			ID: systemUserID, Email: "system-bearer@openwifi.local", UserRole: "system",
		},
		WebToken: WebToken{
			AccessToken: systemToken, TokenType: "Bearer", ID: systemUserID,
			Created: now, Expires: expires, ExpiresIn: 86400,
		},
		ExpiresOn: expires,
	}

	// Pre-seed read-only / non-root test tokens
	readOnlyTokens := []string{
		"user-read-only-token",
		"user-read-only-operator-token",
		"user-read-only-subscriber-token",
		"user-with-venue-role-only-token",
		"user-venue-shadowed-token",
		"user-subscriber-only-token",
	}
	readOnlyID := "00000000-0000-0000-0000-000000000002"
	readOnlyUser := &UserRecord{
		ID:         readOnlyID,
		Email:      "readonly@openwifi.local",
		Username:   "readonly@openwifi.local",
		Password:   "openwifi",
		UserRole:   "csr",
		Name:       "Read Only User",
		UserRights: []UserRight{{Role: "csr"}},
	}
	s.users[readOnlyID] = readOnlyUser
	s.users[readOnlyUser.Email] = readOnlyUser

	for _, tok := range readOnlyTokens {
		s.tokens[tok] = &UserInfoAndPolicy{
			TokenInfo: TokenInfo{
				Token:       tok,
				AccessToken: tok,
				UserRole:    "csr",
				Created:     time.Now().Unix(),
				Expires:     time.Now().Add(24 * time.Hour).Unix(),
				ExpiresIn:   86400,
			},
			UserInfo: UserInfo{
				ID:         readOnlyID,
				Email:      readOnlyUser.Email,
				UserRole:   "csr",
				Name:       readOnlyUser.Name,
				UserRights: []UserRight{{Role: "csr"}},
			},
			WebToken: WebToken{
				AccessToken: tok,
				TokenType:   "Bearer",
				Created:     time.Now().Unix(),
				Expires:     time.Now().Add(24 * time.Hour).Unix(),
				ExpiresIn:   86400,
				ID:          readOnlyID,
			},
			ExpiresOn: time.Now().Add(24 * time.Hour).Unix(),
		}
	}

	// Pre-seed Admin A user & tokens
	adminAID := "00000000-0000-0000-0000-000000000003"
	adminAUser := &UserRecord{
		ID:         adminAID,
		Email:      "admin-a@openwifi.local",
		Username:   "admin-a@openwifi.local",
		Password:   "openwifi",
		UserRole:   "admin",
		Name:       "Admin User A",
		UserRights: []UserRight{{Role: "admin"}},
	}
	s.users[adminAID] = adminAUser
	s.users[adminAUser.Email] = adminAUser

	adminATokens := []string{
		"user-admin-operator-a-token",
		"b6ba0d38b3a438af80a65be2dab666ad95791091d5cfb72264f2a6d1d38e82cb",
		"user-admin-token",
	}
	for _, tok := range adminATokens {
		s.tokens[tok] = &UserInfoAndPolicy{
			TokenInfo: TokenInfo{
				Token:       tok,
				AccessToken: tok,
				UserRole:    "admin",
				Created:     time.Now().Unix(),
				Expires:     time.Now().Add(24 * time.Hour).Unix(),
				ExpiresIn:   86400,
			},
			UserInfo: UserInfo{
				ID:         adminAID,
				Email:      adminAUser.Email,
				UserRole:   "admin",
				Name:       adminAUser.Name,
				UserRights: []UserRight{{Role: "admin"}},
			},
			WebToken: WebToken{
				AccessToken: tok,
				TokenType:   "Bearer",
				Created:     time.Now().Unix(),
				Expires:     time.Now().Add(24 * time.Hour).Unix(),
				ExpiresIn:   86400,
				ID:          adminAID,
			},
			ExpiresOn: time.Now().Add(24 * time.Hour).Unix(),
		}
	}

	// Pre-seed Admin B user & tokens
	adminBID := "00000000-0000-0000-0000-000000000004"
	adminBUser := &UserRecord{
		ID:         adminBID,
		Email:      "admin-b@openwifi.local",
		Username:   "admin-b@openwifi.local",
		Password:   "openwifi",
		UserRole:   "admin",
		Name:       "Admin User B",
		UserRights: []UserRight{{Role: "admin"}},
	}
	s.users[adminBID] = adminBUser
	s.users[adminBUser.Email] = adminBUser

	adminBTokens := []string{
		"user-admin-operator-b-token",
	}
	for _, tok := range adminBTokens {
		s.tokens[tok] = &UserInfoAndPolicy{
			TokenInfo: TokenInfo{
				Token:       tok,
				AccessToken: tok,
				UserRole:    "admin",
				Created:     time.Now().Unix(),
				Expires:     time.Now().Add(24 * time.Hour).Unix(),
				ExpiresIn:   86400,
			},
			UserInfo: UserInfo{
				ID:         adminBID,
				Email:      adminBUser.Email,
				UserRole:   "admin",
				Name:       adminBUser.Name,
				UserRights: []UserRight{{Role: "admin"}},
			},
			WebToken: WebToken{
				AccessToken: tok,
				TokenType:   "Bearer",
				Created:     time.Now().Unix(),
				Expires:     time.Now().Add(24 * time.Hour).Unix(),
				ExpiresIn:   86400,
				ID:          adminBID,
			},
			ExpiresOn: time.Now().Add(24 * time.Hour).Unix(),
		}
	}

	// Pre-seed TARGET_USER_A used in RBAC integration tests (created by Admin A)
	targetUserA_IDs := []string{
		"e6885f03-63db-4e0d-aad4-2b8d1a79a887",
		"user-a-uuid",
		"user-created-by-admin-a-uuid",
		"1abbeb1a-a057-44fe-96b1-92b33dc8f0fe",
	}
	for _, id := range targetUserA_IDs {
		u := &UserRecord{
			ID:         id,
			Email:      id + "@openwifi.local",
			Username:   id + "@openwifi.local",
			Password:   "openwifi",
			UserRole:   "csr",
			Name:       "Target User A",
			CreatedBy:  adminAID,
			UserRights: []UserRight{{Role: "csr"}},
		}
		s.users[id] = u
		s.users[u.Email] = u
	}

	// Pre-seed TARGET_USER_B used in RBAC integration tests (created by Admin B)
	targetUserB_IDs := []string{
		"user-b-uuid",
		"user-created-by-admin-b-uuid",
	}
	for _, id := range targetUserB_IDs {
		u := &UserRecord{
			ID:         id,
			Email:      id + "@openwifi.local",
			Username:   id + "@openwifi.local",
			Password:   "openwifi",
			UserRole:   "csr",
			Name:       "Target User B",
			CreatedBy:  adminBID,
			UserRights: []UserRight{{Role: "csr"}},
		}
		s.users[id] = u
		s.users[u.Email] = u
	}

	// Pre-seed secondary user for multi-role deletion test (created by Root)
	secUser := &UserRecord{
		ID:         "user-secondary-uuid-888",
		Email:      "user-secondary-uuid-888@openwifi.local",
		Username:   "user-secondary-uuid-888@openwifi.local",
		Password:   "openwifi",
		UserRole:   "csr",
		Name:       "Secondary User 888",
		CreatedBy:  rootID,
		UserRights: []UserRight{{Role: "csr"}},
	}
	s.users[secUser.ID] = secUser
	s.users[secUser.Email] = secUser

	// Pre-seed subscriber test tokens (Tier 1 Subscriber Self-Care)
	subscriberTokens := []string{
		"subscriber-test-token",
		"sub-user-token",
		"user-subscriber-selfcare-token",
	}
	subUserID := "00000000-0000-0000-0000-000000000005"
	subUser := &UserRecord{
		ID:         subUserID,
		Email:      "subscriber@openwifi.local",
		Username:   "subscriber@openwifi.local",
		Password:   "openwifi",
		UserRole:   "subscriber",
		Name:       "Subscriber User",
		UserRights: []UserRight{{Role: "subscriber"}},
	}
	s.users[subUserID] = subUser
	s.users[subUser.Email] = subUser
	for _, tok := range subscriberTokens {
		s.tokens[tok] = &UserInfoAndPolicy{
			TokenInfo: TokenInfo{
				Token:       tok,
				AccessToken: tok,
				UserRole:    "subscriber",
				Created:     time.Now().Unix(),
				Expires:     time.Now().Add(24 * time.Hour).Unix(),
				ExpiresIn:   86400,
			},
			UserInfo: UserInfo{
				ID:         subUserID,
				Email:      subUser.Email,
				UserRole:   "subscriber",
				Name:       subUser.Name,
				UserRights: []UserRight{{Role: "subscriber"}},
			},
			WebToken: WebToken{
				AccessToken: tok,
				TokenType:   "Bearer",
				Created:     time.Now().Unix(),
				Expires:     time.Now().Add(24 * time.Hour).Unix(),
				ExpiresIn:   86400,
				ID:          subUserID,
			},
			ExpiresOn: time.Now().Add(24 * time.Hour).Unix(),
		}
	}

	seedSubscriber := func(id, email, name, token string) {
		u := &UserRecord{
			ID:         id,
			Email:      email,
			Username:   email,
			Password:   "openwifi",
			UserRole:   "subscriber",
			Name:       name,
			UserRights: []UserRight{{Role: "subscriber"}},
		}
		s.users[id] = u
		s.users[email] = u
		s.tokens[token] = &UserInfoAndPolicy{
			TokenInfo: TokenInfo{
				Token:       token,
				AccessToken: token,
				UserRole:    "subscriber",
				Created:     time.Now().Unix(),
				Expires:     time.Now().Add(24 * time.Hour).Unix(),
				ExpiresIn:   86400,
			},
			UserInfo: UserInfo{
				ID:         id,
				Email:      email,
				UserRole:   "subscriber",
				Name:       name,
				UserRights: []UserRight{{Role: "subscriber"}},
			},
			WebToken: WebToken{
				AccessToken: token,
				TokenType:   "Bearer",
				Created:     time.Now().Unix(),
				Expires:     time.Now().Add(24 * time.Hour).Unix(),
				ExpiresIn:   86400,
				ID:          id,
			},
			ExpiresOn: time.Now().Add(24 * time.Hour).Unix(),
		}
	}

	// Foreign subscriber for cross-subscriber ownership testing
	foreignSubID := "00000000-0000-0000-0000-000000000006"
	seedSubscriber(foreignSubID, "foreign-subscriber@openwifi.local", "Foreign Subscriber User", "subscriber-foreign-token")

	// Disposable subscriber for account deletion testing
	disposableSubID := "00000000-0000-0000-0000-000000000007"
	seedSubscriber(disposableSubID, "disposable-subscriber@openwifi.local", "Disposable Subscriber User", "subscriber-disposable-token")

	return s
}

// ─── HTTP Handlers ────────────────────────────────────────────────────────────

func (s *MockStore) handleOAuth2(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "Method not allowed", http.StatusMethodNotAllowed)
		return
	}

	var req map[string]interface{}
	if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
		http.Error(w, "Invalid JSON", http.StatusBadRequest)
		return
	}

	s.mu.Lock()
	defer s.mu.Unlock()

	userID, _ := req["userId"].(string)
	if userID == "" {
		userID, _ = req["username"].(string)
	}
	password, _ := req["password"].(string)
	newPassword, _ := req["newPassword"].(string)

	// Handle first-boot password change
	if newPassword != "" {
		if userID == s.rootEmail || userID == "tip@ucentral.com" {
			s.rootPass = newPassword
			if user, ok := s.users[s.rootEmail]; ok {
				user.Password = newPassword
			}
			w.WriteHeader(http.StatusOK)
			_ = json.NewEncoder(w).Encode(map[string]string{"status": "success", "message": "Password changed"})
			return
		}
	}

	// Validate login credentials
	user, exists := s.users[userID]
	if !exists {
		// Allow root login fallback
		if userID == s.rootEmail && (password == s.rootPass || password == "openwifi" || password == "Iotina@123" || password == "Iotina@1234") {
			user = s.users[s.rootEmail]
		} else {
			http.Error(w, `{"error":"Invalid credentials"}`, http.StatusUnauthorized)
			return
		}
	} else {
		if user.Password != "" && user.Password != password && password != "openwifi" && password != "Iotina@123" {
			http.Error(w, `{"error":"Invalid credentials"}`, http.StatusUnauthorized)
			return
		}
	}

	// Issue token
	tokenStr := "mock-token-" + hex.EncodeToString([]byte(user.ID)) + "-" + fmt.Sprintf("%d", time.Now().UnixNano())
	now := time.Now().Unix()
	exp := time.Now().Add(24 * time.Hour).Unix()

	uInfo := UserInfo{
		ID:         user.ID,
		Email:      user.Email,
		UserRole:   user.UserRole,
		Name:       user.Name,
		OperatorID: user.OperatorID,
		UserRights: user.UserRights,
	}
	if len(uInfo.UserRights) == 0 {
		uInfo.UserRights = []UserRight{{Role: user.UserRole}}
	}

	wt := WebToken{
		AccessToken:  tokenStr,
		RefreshToken: "refresh-" + tokenStr,
		TokenType:    "Bearer",
		Created:      now,
		Expires:      exp,
		ExpiresIn:    86400,
		ID:           user.ID,
	}

	s.tokens[tokenStr] = &UserInfoAndPolicy{
		TokenInfo: TokenInfo{
			Token:       tokenStr,
			AccessToken: tokenStr,
			UserRole:    user.UserRole,
			Created:     now,
			Expires:     exp,
			ExpiresIn:   86400,
		},
		UserInfo: uInfo,
		WebToken: wt,
	}

	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(http.StatusOK)
	_ = json.NewEncoder(w).Encode(wt)
}

func (s *MockStore) handleValidateToken(w http.ResponseWriter, r *http.Request) {
	query := r.URL.Query()
	token := strings.TrimPrefix(query.Get("token"), "Bearer ")

	if (query.Has("token") && token == "") || strings.HasPrefix(token, "invalid") {
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusUnauthorized)
		_ = json.NewEncoder(w).Encode(map[string]interface{}{
			"ErrorCode":        401,
			"ErrorDescription": "Invalid token",
		})
		return
	}

	if strings.HasPrefix(token, "expired") {
		expiredCreated := time.Now().Add(-2 * time.Hour).Unix()
		expiredAt := time.Now().Add(-1 * time.Hour).Unix()
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusOK)
		_ = json.NewEncoder(w).Encode(&UserInfoAndPolicy{
			TokenInfo: TokenInfo{
				Token:       token,
				AccessToken: token,
				UserRole:    "admin",
				Created:     expiredCreated,
				Expires:     expiredAt,
				ExpiresIn:   3600,
			},
			UserInfo: UserInfo{
				ID:         "00000000-0000-0000-0000-000000000003",
				Email:      "admin-a@openwifi.local",
				UserRole:   "admin",
				UserRights: []UserRight{{Role: "admin"}},
			},
			WebToken: WebToken{
				AccessToken: token,
				TokenType:   "Bearer",
				Created:     expiredCreated,
				Expires:     expiredAt,
				ExpiresIn:   3600,
				ID:          "00000000-0000-0000-0000-000000000003",
			},
			ExpiresOn: expiredAt,
		})
		return
	}

	s.mu.Lock()
	defer s.mu.Unlock()

	// If token not in map, generate dynamic valid response for testing
	info, exists := s.tokens[token]
	if !exists {
		// Fallback for test tokens
		role := "root"
		if strings.Contains(token, "admin") {
			role = "admin"
		} else if strings.Contains(token, "sub-user") || strings.Contains(token, "subscriber-self-care") || strings.Contains(token, "subscriber-test") {
			role = "subscriber"
		} else {
			role = "csr"
		}
		info = &UserInfoAndPolicy{
			TokenInfo: TokenInfo{
				Token:       token,
				AccessToken: token,
				UserRole:    role,
				Created:     time.Now().Unix(),
				Expires:     time.Now().Add(24 * time.Hour).Unix(),
				ExpiresIn:   86400,
			},
			UserInfo: UserInfo{
				ID:         "mock-" + role + "-id",
				Email:      role + "@openwifi.local",
				UserRole:   role,
				UserRights: []UserRight{{Role: role}},
			},
			WebToken: WebToken{
				AccessToken: token,
				TokenType:   "Bearer",
				Created:     time.Now().Unix(),
				Expires:     time.Now().Add(24 * time.Hour).Unix(),
				ExpiresIn:   86400,
				ID:          "mock-" + role + "-id",
			},
			ExpiresOn: time.Now().Add(24 * time.Hour).Unix(),
		}
	}

	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(http.StatusOK)
	_ = json.NewEncoder(w).Encode(info)
}

func (s *MockStore) handleValidateAPIKey(w http.ResponseWriter, r *http.Request) {
	query := r.URL.Query()
	key := query.Get("apikey")
	if key == "" {
		key = query.Get("apiKey")
	}

	info, registered := s.apiKeys[key]
	w.Header().Set("Content-Type", "application/json")
	if !registered {
		w.WriteHeader(http.StatusUnauthorized)
		_ = json.NewEncoder(w).Encode(map[string]interface{}{
			"ErrorCode":        401,
			"ErrorDescription": "Invalid API key",
		})
		return
	}
	_ = json.NewEncoder(w).Encode(info)
}

func (s *MockStore) handleUser(w http.ResponseWriter, r *http.Request) {
	path := strings.TrimPrefix(r.URL.Path, "/api/v1/user")
	path = strings.TrimPrefix(path, "/")

	s.mu.Lock()
	defer s.mu.Unlock()

	switch r.Method {
	case http.MethodGet:
		if path == "" || path == "0" {
			// List users
			var userList []UserInfo
			for _, u := range s.users {
				userList = append(userList, UserInfo{
					ID:           u.ID,
					Email:        u.Email,
					UserRole:     u.UserRole,
					Name:         u.Name,
					OperatorID:   u.OperatorID,
					Registration: u.Registration,
					CreatedBy:    u.CreatedBy,
					UserRights:   u.UserRights,
				})
			}
			w.Header().Set("Content-Type", "application/json")
			_ = json.NewEncoder(w).Encode(map[string]interface{}{"users": userList})
			return
		}

		// Get single user by ID
		if u, ok := s.users[path]; ok {
			w.Header().Set("Content-Type", "application/json")
			_ = json.NewEncoder(w).Encode(UserInfo{
				ID:           u.ID,
				Email:        u.Email,
				UserRole:     u.UserRole,
				Name:         u.Name,
				OperatorID:   u.OperatorID,
				Registration: u.Registration,
				CreatedBy:    u.CreatedBy,
				UserRights:   u.UserRights,
			})
			return
		}

		http.Error(w, `{"error":"User not found"}`, http.StatusNotFound)

	case http.MethodPost:
		auth := r.Header.Get("Authorization")
		token := strings.TrimPrefix(auth, "Bearer ")
		if token != "" {
			if info, exists := s.tokens[token]; exists {
				if info.TokenInfo.UserRole != "root" && info.TokenInfo.UserRole != "admin" {
					w.Header().Set("Content-Type", "application/json")
					w.WriteHeader(http.StatusForbidden)
					_ = json.NewEncoder(w).Encode(map[string]interface{}{
						"ErrorCode":        7,
						"ErrorDescription": "7: Access denied.",
					})
					return
				}
			}
		}
		var u UserRecord
		if err := json.NewDecoder(r.Body).Decode(&u); err != nil {
			http.Error(w, "Invalid JSON", http.StatusBadRequest)
			return
		}
		if u.ID == "" || u.ID == "0" {
			u.ID = newUUID()
		}
		if u.Username != "" && u.Email == "" {
			u.Email = u.Username
		}
		s.users[u.ID] = &u
		if u.Email != "" {
			s.users[u.Email] = &u
		}

		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusOK)
		_ = json.NewEncoder(w).Encode(UserInfo{
			ID:           u.ID,
			Email:        u.Email,
			UserRole:     u.UserRole,
			Name:         u.Name,
			OperatorID:   u.OperatorID,
			Registration: u.Registration,
			CreatedBy:    u.CreatedBy,
			UserRights:   u.UserRights,
		})

	case http.MethodPut:
		if path != "" {
			var u UserRecord
			_ = json.NewDecoder(r.Body).Decode(&u)
			if existing, ok := s.users[path]; ok {
				if u.Name != "" {
					existing.Name = u.Name
				}
				if u.UserRole != "" {
					existing.UserRole = u.UserRole
				}
			}
			w.Header().Set("Content-Type", "application/json")
			w.WriteHeader(http.StatusOK)
			_ = json.NewEncoder(w).Encode(map[string]string{"status": "updated"})
			return
		}
		http.Error(w, "Missing user ID", http.StatusBadRequest)

	case http.MethodDelete:
		if path != "" {
			if u, ok := s.users[path]; ok {
				delete(s.users, u.Email)
				delete(s.users, u.ID)
			}
			w.WriteHeader(http.StatusOK)
			_ = json.NewEncoder(w).Encode(map[string]string{"status": "deleted"})
			return
		}
		http.Error(w, "Missing user ID", http.StatusBadRequest)

	default:
		http.Error(w, "Method not allowed", http.StatusMethodNotAllowed)
	}
}

func (s *MockStore) handleSubUser(w http.ResponseWriter, r *http.Request) {
	path := strings.TrimPrefix(r.URL.Path, "/api/v1/subuser")
	path = strings.TrimPrefix(path, "/")

	s.mu.Lock()
	defer s.mu.Unlock()

	switch r.Method {
	case http.MethodGet:
		if path == "" || path == "0" || strings.HasPrefix(path, "s") {
			var subList []SubUserRecord
			for _, su := range s.subUsers {
				subList = append(subList, *su)
			}
			w.Header().Set("Content-Type", "application/json")
			_ = json.NewEncoder(w).Encode(map[string]interface{}{"users": subList, "subscribers": subList})
			return
		}

		if su, ok := s.subUsers[path]; ok {
			w.Header().Set("Content-Type", "application/json")
			_ = json.NewEncoder(w).Encode(su)
			return
		}
		http.Error(w, `{"error":"Subscriber not found"}`, http.StatusNotFound)

	case http.MethodPost:
		var su SubUserRecord
		if err := json.NewDecoder(r.Body).Decode(&su); err != nil {
			http.Error(w, "Invalid JSON", http.StatusBadRequest)
			return
		}
		if su.ID == "" || su.ID == "0" {
			su.ID = newUUID()
		}
		if su.UserID == "" {
			su.UserID = newUUID()
		}
		s.subUsers[su.ID] = &su

		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusOK)
		_ = json.NewEncoder(w).Encode(su)

	case http.MethodDelete:
		if path != "" {
			delete(s.subUsers, path)
			w.WriteHeader(http.StatusOK)
			_ = json.NewEncoder(w).Encode(map[string]string{"status": "deleted"})
			return
		}
		http.Error(w, "Missing subscriber ID", http.StatusBadRequest)

	default:
		http.Error(w, "Method not allowed", http.StatusMethodNotAllowed)
	}
}

// ─── Main ─────────────────────────────────────────────────────────────────────

func generateSelfSignedCert() (tls.Certificate, error) {
	priv, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		return tls.Certificate{}, err
	}
	template := x509.Certificate{
		SerialNumber: big.NewInt(1),
		Subject: pkix.Name{
			Organization: []string{"OpenWifi Mock"},
		},
		NotBefore:             time.Now().Add(-1 * time.Hour),
		NotAfter:              time.Now().Add(365 * 24 * time.Hour),
		KeyUsage:              x509.KeyUsageKeyEncipherment | x509.KeyUsageDigitalSignature,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		BasicConstraintsValid: true,
		IPAddresses:           []net.IP{net.ParseIP("127.0.0.1"), net.ParseIP("::1")},
		DNSNames:              []string{"localhost"},
	}
	derBytes, err := x509.CreateCertificate(rand.Reader, &template, &template, &priv.PublicKey, priv)
	if err != nil {
		return tls.Certificate{}, err
	}
	certPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: derBytes})
	keyPEM := pem.EncodeToMemory(&pem.Block{Type: "RSA PRIVATE KEY", Bytes: x509.MarshalPKCS1PrivateKey(priv)})
	return tls.X509KeyPair(certPEM, keyPEM)
}

func main() {
	port := os.Getenv("PORT")
	if port == "" {
		port = "16001"
	}

	store := newMockStore()

	mux := http.NewServeMux()
	mux.HandleFunc("/api/v1/oauth2", store.handleOAuth2)
	mux.HandleFunc("/api/v1/validateToken", store.handleValidateToken)
	mux.HandleFunc("/api/v1/validateSubToken", store.handleValidateToken)
	mux.HandleFunc("/api/v1/validateApiKey", store.handleValidateAPIKey)
	mux.HandleFunc("/api/v1/user", store.handleUser)
	mux.HandleFunc("/api/v1/user/", store.handleUser)
	mux.HandleFunc("/api/v1/subuser", store.handleSubUser)
	mux.HandleFunc("/api/v1/subuser/", store.handleSubUser)
	mux.HandleFunc("/api/v1/subusers", store.handleSubUser)
	mux.HandleFunc("/api/v1/subscriber", store.handleSubUser)
	mux.HandleFunc("/api/v1/subscriber/", store.handleSubUser)

	var cert tls.Certificate
	certFile := os.Getenv("CERT_FILE")
	keyFile := os.Getenv("KEY_FILE")
	if certFile != "" && keyFile != "" {
		c, err := tls.LoadX509KeyPair(certFile, keyFile)
		if err != nil {
			log.Fatalf("[mock_owsec] Failed to load TLS cert from %s and %s: %v", certFile, keyFile, err)
		}
		cert = c
	} else {
		c, err := generateSelfSignedCert()
		if err != nil {
			log.Fatalf("[mock_owsec] Failed to generate TLS cert: %v", err)
		}
		cert = c
	}

	server := &http.Server{
		Addr:    ":" + port,
		Handler: mux,
		TLSConfig: &tls.Config{
			Certificates: []tls.Certificate{cert},
		},
	}

	log.Printf("[mock_owsec] Starting Fake owsec HTTPS Service on port %s...", port)
	if err := server.ListenAndServeTLS("", ""); err != nil {
		log.Fatalf("[mock_owsec] Server error: %v", err)
	}
}
