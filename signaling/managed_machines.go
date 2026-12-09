package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/x509"
	"encoding/base64"
	"encoding/json"
	"errors"
	"math/big"
	"net/netip"
	"strconv"
	"strings"
	"time"

	"github.com/coder/websocket"
	bolt "go.etcd.io/bbolt"
)

const (
	machineIdentityDomain = "p2premote:machine-host:v1\n"
	machineAuthLifetime   = 10 * time.Second
)

var (
	machineKeysBucket     = []byte("machine-keys-v1")
	machineNumbersBucket  = []byte("machine-numbers-v1")
	errMachineUnavailable = errors.New("机器号或验证码不正确，或设备暂不可连接")
	errMachineIdentity    = errors.New("设备身份验证失败")
)

func validMachineNumber(number string) bool {
	if len(number) != 9 || number[0] == '0' {
		return false
	}
	for _, digit := range number {
		if digit < '0' || digit > '9' {
			return false
		}
	}
	return true
}

func (m *managedService) machineNumber(keyDigest string) (string, error) {
	var assigned string
	err := m.db.Update(func(tx *bolt.Tx) error {
		keys, numbers := tx.Bucket(machineKeysBucket), tx.Bucket(machineNumbersBucket)
		if existing := keys.Get([]byte(keyDigest)); existing != nil {
			assigned = string(existing)
			return nil
		}
		for i := 0; i < 64; i++ {
			n, err := rand.Int(rand.Reader, big.NewInt(900_000_000))
			if err != nil {
				return err
			}
			number := strconv.FormatInt(100_000_000+n.Int64(), 10)
			if numbers.Get([]byte(number)) != nil {
				continue
			}
			if err := numbers.Put([]byte(number), []byte(keyDigest)); err != nil {
				return err
			}
			if err := keys.Put([]byte(keyDigest), []byte(number)); err != nil {
				return err
			}
			assigned = number
			return nil
		}
		return errors.New("could not assign a unique machine number")
	})
	return assigned, err
}

func (m *managedService) allowMachineAttempt(ip netip.Addr) bool {
	now := time.Now()
	m.mu.Lock()
	defer m.mu.Unlock()
	if !now.Before(m.machineUntil) {
		clear(m.machineAttempts)
		m.machineTotal = 0
		m.machineUntil = now.Add(time.Minute)
	}
	if m.machineTotal >= 180 || m.machineAttempts[ip] >= 15 {
		return false
	}
	m.machineTotal++
	m.machineAttempts[ip]++
	return true
}

func (h *hub) enterMachine(ctx context.Context, ws *websocket.Conn, c *client, first message) (*room, error) {
	switch first.Type {
	case "listen_machine", "listen_machine_web":
		webHost := first.Type == "listen_machine_web"
		return h.registerMachine(ctx, ws, c, first, webHost)
	case "join_machine":
		if c.identity == nil || c.identity.web || c.identity.serviceDevice != "" || c.identity.ctx.Err() != nil {
			return nil, errors.New("请先登录账号")
		}
		if !validMachineNumber(first.Payload) {
			return nil, errMachineUnavailable
		}
		return h.requestMachine(c, first.Payload, false, first.Observers, first.NativeRelaySwitch)
	default:
		return nil, errMachineUnavailable
	}
}

func (h *hub) registerMachine(ctx context.Context, ws *websocket.Conn, c *client, first message, webHost bool) (*room, error) {
	publicKey := first.Payload
	if len(publicKey) > 160 {
		return nil, errMachineIdentity
	}
	der, err := base64.RawURLEncoding.Strict().DecodeString(publicKey)
	if err != nil {
		return nil, errMachineIdentity
	}
	parsed, err := x509.ParsePKIXPublicKey(der)
	key, ok := parsed.(*ecdsa.PublicKey)
	if err != nil || !ok || key.Curve != elliptic.P256() {
		return nil, errMachineIdentity
	}
	canonical, err := x509.MarshalPKIXPublicKey(key)
	if err != nil {
		return nil, errMachineIdentity
	}
	nonce, err := makeToken(32)
	if err != nil {
		return nil, errMachineIdentity
	}
	if err := write(ctx, ws, message{Type: "machine_identity_challenge", Payload: nonce}); err != nil {
		return nil, errMachineIdentity
	}
	bounded, cancel := context.WithTimeout(ctx, machineAuthLifetime)
	defer cancel()
	reply, err := read(bounded, ws)
	if err != nil || reply.Type != "machine_identity_proof" || len(reply.Payload) > 96 {
		return nil, errMachineIdentity
	}
	signature, err := base64.RawURLEncoding.Strict().DecodeString(reply.Payload)
	digest := sha256.Sum256([]byte(machineIdentityDomain + nonce))
	if err != nil || !ecdsa.VerifyASN1(key, digest[:], signature) {
		return nil, errMachineIdentity
	}
	number, err := h.managed.machineNumber(tokenDigest(string(canonical)))
	if err != nil {
		return nil, errors.New("无法签发机器号")
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.deviceHosts[number] != nil {
		return nil, errDirectHostInUse
	}
	r := &room{deviceID: number, host: c, stage: "waiting", machine: true, webHost: webHost,
		hostWebRelay: webHost && first.RelaySwitch, hostNativeRelay: first.NativeRelaySwitch}
	if webHost && first.Observers {
		r.observers = make(map[string]*room)
	}
	h.deviceHosts[number] = r
	c.send("ready", number)
	return r, nil
}

func (h *hub) requestMachine(viewer *client, number string, web, allowObservers, nativeRelay bool) (*room, error) {
	nonce, err := makeToken(32)
	if err != nil {
		return nil, errMachineUnavailable
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	r := h.deviceHosts[number]
	if allowObservers && r != nil && r.canAddObserver() {
		observer := &room{
			deviceID: number, stage: "waiting", machine: true, webHost: r.webHost, host: r.host, primary: r, observerID: nonce,
		}
		r.observers[nonce] = observer
		r = observer
	}
	if r == nil || !r.machine || r.stage != "waiting" {
		// Return the same challenge format without reserving a room for an offline or busy device.
		r = &room{machine: true, stage: "machine_challenge"}
	}
	r.viewer, r.stage, r.machineNonce = viewer, "machine_challenge", nonce
	r.webViewer = web
	r.viewerNativeRelay = nativeRelay
	if r.host == nil {
		r.expiration = time.AfterFunc(machineAuthLifetime, viewer.cancel)
	} else {
		r.expiration = time.AfterFunc(machineAuthLifetime, func() {
			h.mu.Lock()
			defer h.mu.Unlock()
			if h.contains(r) && r.viewer == viewer && r.machineNonce == nonce {
				h.rejectMachineRequest(r)
			}
		})
	}
	viewer.send("machine_challenge", nonce)
	return r, nil
}

func (h *hub) resetMachineRequest(r *room) {
	if r.expiration != nil {
		r.expiration.Stop()
		r.expiration = nil
	}
	r.viewer, r.stage, r.machineNonce = nil, "waiting", ""
}

func (h *hub) rejectMachineRequest(r *room) {
	r.viewer.send("error", errMachineUnavailable.Error())
	if r.primary != nil {
		h.remove(r)
		r.sendHost("ended", "")
		return
	}
	h.resetMachineRequest(r)
}

func (h *hub) authorizeMachineRoom(r *room, viewer *client) error {
	if h.managed.relay == nil {
		return errDirectUnavailable
	}
	users, err := h.managed.relay.grantMachine()
	if err != nil {
		return err
	}
	r.machineTurn = users
	if r.expiration != nil {
		r.expiration.Stop()
	}
	r.machineNonce = ""
	hostICE, _ := json.Marshal(h.managed.relay.iceServersFor(users[0]))
	viewerICE, _ := json.Marshal(h.managed.relay.iceServersFor(users[1]))
	viewer.send("machine_ice", string(viewerICE))
	if r.primary == nil {
		r.sendHost("machine_ice", string(hostICE))
		request(r, viewer)
	} else {
		r.stage = "requested"
		viewer.send("waiting", "")
		kind := "request"
		if r.webViewer {
			kind = "request_browser"
		}
		r.sendHost(kind, string(hostICE))
	}
	h.startExpiry(r)
	return nil
}

func (h *hub) relayMachineAuth(r *room, from *client, m message) bool {
	if from == r.viewer && r.stage == "machine_challenge" && m.Type == "machine_proof" {
		nonce, proof, ok := strings.Cut(m.Payload, "\n")
		if !ok || nonce != r.machineNonce || !validID(proof, 32) || r.host == nil || !h.contains(r) {
			h.rejectMachineRequest(r)
			return true
		}
		r.stage = "machine_verifying"
		r.sendHost("machine_verify", m.Payload)
		return true
	}
	if from != r.host || (m.Type != "machine_allow" && m.Type != "machine_deny") {
		return false
	}
	if r.stage != "machine_verifying" || m.Payload != r.machineNonce {
		return true // A verdict for a disconnected viewer has no effect on the next request.
	}
	if m.Type == "machine_deny" || r.viewer == nil || r.viewer.identity == nil || r.viewer.identity.ctx.Err() != nil {
		h.rejectMachineRequest(r)
		return true
	}
	if r.webViewer && !r.webHost {
		r.viewer.send("error", "被控端需要升级到支持公网网页控制的版本")
		h.resetMachineRequest(r)
		return true
	}
	if h.authorizeMachineRoom(r, r.viewer) != nil {
		h.rejectMachineRequest(r)
	}
	return true
}
