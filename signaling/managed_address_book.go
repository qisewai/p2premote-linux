package main

import (
	"encoding/base64"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"time"

	bolt "go.etcd.io/bbolt"
)

var addressBooksBucket = []byte("address-books-v1")
var savedDevicesBucket = []byte("saved-devices-v1")
var errAddressBookConflict = errors.New("地址簿已在其他设备上更新，请重新读取后再保存")

const maxAddressBook = 256 * 1024
const maxSavedMachines = 100

type encryptedAddressBook struct {
	Revision int64  `json:"revision"`
	Salt     string `json:"salt,omitempty"`
	Nonce    string `json:"nonce,omitempty"`
	Data     string `json:"data,omitempty"`
}

func loadAddressBook(tx *bolt.Tx, bucket []byte, account string) (encryptedAddressBook, error) {
	var entry encryptedAddressBook
	var err error
	if data := tx.Bucket(bucket).Get([]byte(account)); data != nil {
		err = json.Unmarshal(data, &entry)
	}
	return entry, err
}

func decodeBookRequest(w http.ResponseWriter, r *http.Request, data any, limit int64) bool {
	d := json.NewDecoder(http.MaxBytesReader(w, r.Body, limit))
	d.DisallowUnknownFields()
	return d.Decode(data) == nil && d.Decode(new(any)) == io.EOF
}

func (m *managedService) readAddressBook(w http.ResponseWriter, r *http.Request) {
	m.readBook(w, m.deviceEditor(w, r), addressBooksBucket)
}

func (m *managedService) readBook(w http.ResponseWriter, session *accountSession, bucket []byte) {
	if session == nil {
		return
	}
	var entry encryptedAddressBook
	err := m.db.View(func(tx *bolt.Tx) error {
		var err error
		entry, err = loadAddressBook(tx, bucket, session.account)
		return err
	})
	if err != nil {
		accountError(w, http.StatusInternalServerError, "无法读取地址簿")
		return
	}
	sendJSON(w, http.StatusOK, entry)
}

func (m *managedService) writeAddressBook(w http.ResponseWriter, r *http.Request) {
	m.writeBook(w, r, m.deviceEditor(w, r), addressBooksBucket)
}

func (m *managedService) writeBook(w http.ResponseWriter, r *http.Request, session *accountSession, bucket []byte) {
	if session == nil {
		return
	}
	var entry encryptedAddressBook
	if !decodeBookRequest(w, r, &entry, maxAddressBook) || entry.Revision < 1 || entry.Revision > 1<<52 ||
		!validID(entry.Salt, 16) || !validID(entry.Nonce, 12) {
		accountError(w, http.StatusBadRequest, "地址簿密文格式无效")
		return
	}
	if data, err := base64.RawURLEncoding.Strict().DecodeString(entry.Data); err != nil || len(data) < 18 {
		accountError(w, http.StatusBadRequest, "地址簿密文格式无效")
		return
	}
	err := m.db.Update(func(tx *bolt.Tx) error {
		current, err := loadAddressBook(tx, bucket, session.account)
		if err != nil {
			return err
		}
		if current.Revision+1 != entry.Revision {
			return errAddressBookConflict
		}
		encoded, err := json.Marshal(entry)
		if err != nil {
			return err
		}
		return tx.Bucket(bucket).Put([]byte(session.account), encoded)
	})
	if errors.Is(err, errAddressBookConflict) {
		accountError(w, http.StatusConflict, err.Error())
		return
	}
	if err != nil {
		accountError(w, http.StatusInternalServerError, "无法保存地址簿")
		return
	}
	sendJSON(w, http.StatusOK, entry)
}

func (m *managedService) addressBookStatus(w http.ResponseWriter, r *http.Request) {
	session := m.deviceEditor(w, r)
	if session == nil {
		return
	}
	var query struct {
		Numbers []string `json:"numbers"`
	}
	if !decodeBookRequest(w, r, &query, 4096) || len(query.Numbers) > maxSavedMachines {
		accountError(w, http.StatusBadRequest, "设备列表无效")
		return
	}
	m.mu.Lock()
	now := time.Now()
	if now.Before(session.bookStatusAt) {
		m.mu.Unlock()
		accountError(w, http.StatusTooManyRequests, "设备状态刷新过于频繁")
		return
	}
	session.bookStatusAt = now.Add(time.Second)
	m.mu.Unlock()
	statuses := make(map[string]string, len(query.Numbers))
	m.signals.mu.Lock()
	for _, number := range query.Numbers {
		if !validMachineNumber(number) {
			continue
		}
		status := "offline"
		if room := m.signals.deviceHosts[number]; room != nil && room.machine {
			status = "online"
			if room.stage != "waiting" {
				status = "busy"
			}
		}
		statuses[number] = status
	}
	m.signals.mu.Unlock()
	sendJSON(w, http.StatusOK, statuses)
}
