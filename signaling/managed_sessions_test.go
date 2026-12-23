package main

import (
	"bytes"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"testing"
	"time"

	bolt "go.etcd.io/bbolt"
)

func TestAccountSessionRenewalAndRestart(t *testing.T) {
	path := filepath.Join(t.TempDir(), "accounts.db")
	open := func() *managedService {
		t.Helper()
		m, err := openManagedService(path, false)
		if err != nil {
			t.Fatal(err)
		}
		return m
	}
	m := open()
	defer func() { m.close() }()
	for _, web := range []bool{false, true} {
		owner := testAccount(t, "owner", "test")
		old, oldSession, err := m.issueSession(owner, web)
		if err != nil {
			t.Fatal(err)
		}
		token, s, err := m.issueSession(owner, web)
		if err != nil {
			t.Fatal(err)
		}
		if oldSession.ctx.Err() == nil {
			t.Fatal("replaced session still active")
		}
		original := time.Now().Add(time.Minute)
		m.mu.Lock()
		s.expires = original
		m.mu.Unlock()
		if m.authenticatedSession(token, !web) != nil || m.sessionByDigest(s.digest) != s || !s.expires.Equal(original) {
			t.Fatal("wrong token type or relay lookup renewed a session")
		}
		req := httptest.NewRequest("POST", "/api/v2/logout", nil)
		auth := func() *accountSession { return m.authenticate(req) }
		if web {
			req = httptest.NewRequest("POST", "/api/v2/web/logout", nil)
			req.AddCookie(&http.Cookie{Name: webSessionCookie, Value: token})
			auth = func() *accountSession { return m.authenticateWeb(req) }
		} else {
			req.Header.Set("Authorization", "Bearer "+token)
		}
		if auth() != s || time.Until(s.expires) < accountSessionLifetime-time.Minute {
			t.Fatal("session not renewed")
		}
		deadline := s.expires
		if auth() != s || !s.expires.Equal(deadline) {
			t.Fatal("repeated polling moved deadline")
		}
		err = m.db.View(func(tx *bolt.Tx) error {
			data := tx.Bucket(sessionsBucket).Get([]byte(s.digest))
			for _, private := range []string{token, owner.Password, owner.InstallationID} {
				if len(data) == 0 || bytes.Contains(data, []byte(private)) {
					t.Error("invalid stored session")
				}
			}
			return nil
		})
		if err != nil {
			t.Fatal(err)
		}
		m.close()
		m = open()
		restored := auth()
		if restored == nil || restored.account != owner.Name || restored.key() != s.key() || !restored.expires.Equal(deadline) ||
			m.authenticatedSession(old, web) != nil {
			t.Fatal("session not restored correctly")
		}
		w := httptest.NewRecorder()
		m.routes().ServeHTTP(w, req)
		if w.Code != 204 || restored.ctx.Err() == nil || auth() != nil {
			t.Fatal("logout did not revoke session")
		}
		m.close()
		m = open()
		if auth() != nil {
			t.Fatal("revoked session restored")
		}
	}
}

func TestExpiredSessionsCannotReturn(t *testing.T) {
	path := filepath.Join(t.TempDir(), "db")
	m, err := openManagedService(path, false)
	if err != nil {
		t.Fatal(err)
	}
	defer func() { m.close() }()
	_, s, err := m.issueSession(testAccount(t, "owner", "test"), false)
	if err != nil {
		t.Fatal(err)
	}
	m.mu.Lock()
	s.expires = time.Now()
	s.timer.Reset(0)
	m.mu.Unlock()
	select {
	case <-s.ctx.Done():
	case <-time.After(2 * time.Second):
		t.Fatal("live session not cancelled on expiry")
	}
	if err = m.db.Update(func(tx *bolt.Tx) error {
		for range 5 {
			digest, err := makeToken(32)
			if err != nil {
				return err
			}
			expired := accountSession{digest: digest, account: "owner"}
			if err := expired.persist(tx, time.Now().Add(-time.Hour)); err != nil {
				return err
			}
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	m.close()
	m, err = openManagedService(path, false)
	if err != nil {
		t.Fatal(err)
	}
	err = m.db.View(func(tx *bolt.Tx) error {
		if len(m.sessions) != 0 || tx.Bucket(sessionsBucket).Stats().KeyN != 0 {
			t.Error("expired logins survived restart")
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
}
