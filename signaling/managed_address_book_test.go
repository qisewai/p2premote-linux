package main

import (
	"bytes"
	"encoding/base64"
	"encoding/json"
	"net/http/httptest"
	"path/filepath"
	"testing"
)

func TestAddressBookAccountIsolationAndRevision(t *testing.T) {
	m, err := openManagedService(filepath.Join(t.TempDir(), "accounts.db"), false)
	if err != nil {
		t.Fatal(err)
	}
	defer m.close()
	router := m.routes()
	call := func(method, path, token string, payload any, expected int, result any) {
		t.Helper()
		data, err := json.Marshal(payload)
		if err != nil {
			t.Fatal(err)
		}
		request := httptest.NewRequest(method, "/api/v2/"+path, bytes.NewReader(data))
		if token != "" {
			request.Header.Set("Authorization", "Bearer "+token)
		}
		response := httptest.NewRecorder()
		router.ServeHTTP(response, request)
		if response.Code != expected {
			t.Fatalf("%s %s returned %d, want %d: %s", method, path, response.Code, expected, response.Body)
		}
		if result != nil && json.Unmarshal(response.Body.Bytes(), result) != nil {
			t.Fatalf("invalid response to %s", path)
		}
	}
	register := func(user string) string {
		t.Helper()
		var session map[string]any
		call("POST", "register", "", testAccount(t, user, "Test device"), 200, &session)
		token, _ := session["accessToken"].(string)
		if token == "" || session["addressBook"] != true || len(session["iceServers"].([]any)) != 0 {
			t.Fatal("account login did not create an address-book-only session")
		}
		return token
	}
	owner, other := register("owner"), register("other")
	randomField := func(n int) string {
		return base64.RawURLEncoding.EncodeToString(bytes.Repeat([]byte{0x42}, n))
	}
	for _, endpoint := range []string{"address-book", "saved-devices"} {
		call("GET", endpoint, "", nil, 401, nil)
		var stored encryptedAddressBook
		call("GET", endpoint, owner, nil, 200, &stored)
		if stored.Revision != 0 {
			t.Fatalf("%s has an unexpected initial revision %d", endpoint, stored.Revision)
		}
		entry := encryptedAddressBook{Revision: 1, Salt: randomField(16), Nonce: randomField(12), Data: randomField(32)}
		call("POST", endpoint, owner, entry, 200, nil)
		call("POST", endpoint, owner, entry, 409, nil)
		call("POST", endpoint, owner, map[string]string{"password": "plaintext"}, 400, nil)
		call("GET", endpoint, owner, nil, 200, &stored)
		if entry != stored {
			t.Fatal("server changed the encrypted payload")
		}
		stored = encryptedAddressBook{}
		call("GET", endpoint, other, nil, 200, &stored)
		if stored.Revision != 0 || stored.Data != "" {
			t.Fatal("another account can read the owner's address book")
		}
	}
	call("POST", "logout", owner, nil, 204, nil)
	call("GET", "address-book", owner, nil, 401, nil)
	call("GET", "saved-devices", owner, nil, 401, nil)
}
