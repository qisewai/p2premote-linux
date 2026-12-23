package main

import (
	"context"
	"encoding/json"
	"log"
	"time"

	bolt "go.etcd.io/bbolt"
)

var sessionsBucket = []byte("account-sessions-v1")

// The bucket key is the digest of the bearer token. Neither the token nor
// the original installation ID or password is needed to restore a session.
type storedSession struct {
	Account, Installation, DeviceName, Platform, ServiceDevice string
	Web                                                        bool
	Expires                                                    time.Time
}

func (s *accountSession) persist(tx *bolt.Tx, expires time.Time) error {
	data, err := json.Marshal(storedSession{s.account, s.installation, s.deviceName, s.platform, s.serviceDevice, s.web, expires})
	if err != nil {
		return err
	}
	return tx.Bucket(sessionsBucket).Put([]byte(s.digest), data)
}

func (m *managedService) restoreSessions() error {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.db.Update(func(tx *bolt.Tx) error {
		c := tx.Bucket(sessionsBucket).Cursor()
		for key, data := c.First(); key != nil; key, data = c.Next() {
			var record storedSession
			if err := json.Unmarshal(data, &record); err != nil {
				return err
			}
			if !record.Expires.After(time.Now()) {
				if err := c.Delete(); err != nil {
					return err
				}
				continue
			}
			m.attachSessionLocked(&accountSession{digest: string(key), account: record.Account, installation: record.Installation,
				deviceName: record.DeviceName, platform: record.Platform, serviceDevice: record.ServiceDevice,
				web: record.Web, expires: record.Expires})
		}
		return nil
	})
}

func (m *managedService) attachSessionLocked(s *accountSession) {
	s.ctx, s.cancel = context.WithCancel(context.Background())
	m.sessions[s.digest] = s
	m.byInstallation[s.key()] = s
	s.timer = time.AfterFunc(time.Until(s.expires), func() {
		m.mu.Lock()
		defer m.mu.Unlock()
		if m.sessions[s.digest] != s {
			return
		}
		// An old timer callback can be waiting for the lock during renewal.
		if remaining := time.Until(s.expires); remaining > 0 {
			s.timer.Reset(remaining)
			return
		}
		m.detachSessionLocked(s)
		if err := m.deleteSessionLocked(s); err != nil {
			log.Printf("expired session cleanup: %v", err)
		}
	})
}

func (m *managedService) detachSessionLocked(s *accountSession) {
	s.timer.Stop()
	s.cancel()
	delete(m.sessions, s.digest)
	delete(m.byInstallation, s.key())
}

func (m *managedService) issueSession(req accountRequest, web bool) (string, *accountSession, error) {
	return m.issueSessionReplacing(req, web, nil)
}

func (m *managedService) issueSessionReplacing(req accountRequest, web bool, previous *accountSession) (string, *accountSession, error) {
	token, err := makeToken(32)
	if err != nil {
		return "", nil, err
	}
	s := &accountSession{digest: tokenDigest(token), account: req.Name,
		installation: tokenDigest(req.InstallationID), deviceName: req.DeviceName, platform: req.Platform,
		serviceDevice: req.ServiceDevice, web: web, expires: time.Now().Add(accountSessionLifetime)}
	m.mu.Lock()
	defer m.mu.Unlock()
	// Replace the installation's previous login and the browser's previous
	// cookie in the same transaction as the new session.
	replaced := []*accountSession{m.byInstallation[s.key()], previous}
	err = m.db.Update(func(tx *bolt.Tx) error {
		for _, old := range replaced {
			if old != nil {
				if err := tx.Bucket(sessionsBucket).Delete([]byte(old.digest)); err != nil {
					return err
				}
			}
		}
		return s.persist(tx, s.expires)
	})
	if err != nil {
		return "", nil, err
	}
	for _, old := range replaced {
		if old != nil && m.sessions[old.digest] == old {
			m.detachSessionLocked(old)
		}
	}
	m.attachSessionLocked(s)
	return token, s, nil
}

func (m *managedService) deleteSessionLocked(s *accountSession) error {
	return m.db.Update(func(tx *bolt.Tx) error {
		return tx.Bucket(sessionsBucket).Delete([]byte(s.digest))
	})
}

func (m *managedService) revokeSession(s *accountSession) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	if s == nil || m.sessions[s.digest] != s {
		return nil
	}
	if err := m.deleteSessionLocked(s); err != nil {
		return err
	}
	m.detachSessionLocked(s)
	return nil
}

func (m *managedService) liveSessionLocked(digest string) *accountSession {
	s := m.sessions[digest]
	if s == nil || s.ctx.Err() != nil || !s.expires.After(time.Now()) {
		return nil
	}
	return s
}

// TURN checks are not proof of possession of the original account token.
func (m *managedService) sessionByDigest(digest string) *accountSession {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.liveSessionLocked(digest)
}

func (m *managedService) authenticatedSession(token string, web bool) *accountSession {
	m.mu.Lock()
	defer m.mu.Unlock()
	s := m.liveSessionLocked(tokenDigest(token))
	if s == nil || s.web != web {
		return nil
	}
	// Bound durable writes even when clients poll device status every few seconds.
	expires := time.Now().Add(accountSessionLifetime)
	if expires.Sub(s.expires) >= 30*time.Minute {
		err := m.db.Update(func(tx *bolt.Tx) error { return s.persist(tx, expires) })
		if err != nil {
			log.Printf("session renewal: %v", err)
		} else {
			s.expires = expires
			s.timer.Reset(time.Until(expires))
		}
	}
	return s
}
