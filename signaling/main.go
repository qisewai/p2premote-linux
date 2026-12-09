package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"log"
	"net/http"
	"net/netip"
	"strings"
	"sync"
	"time"

	"github.com/coder/websocket"
)

const (
	messageLimit = 256 * 1024
	roomLifetime = 2 * time.Minute
)

var (
	signalPingInterval = 10 * time.Second
	signalPingTimeout  = 10 * time.Second
	signalMaxMisses    = 3
	signalWriteTimeout = 5 * time.Second
)

type message struct {
	Type              string `json:"type"`
	Payload           string `json:"payload"`
	Retryable         bool   `json:"retryable,omitempty"`
	Observers         bool   `json:"observers,omitempty"`
	RelaySwitch       bool   `json:"relay_switch,omitempty"`
	NativeRelaySwitch bool   `json:"native_relay_switch,omitempty"`
}

var (
	errDirectUnavailable = errors.New("设备未在线或正在使用中")
	errDirectHostInUse   = errors.New("设备已在线")
)

type client struct {
	out      chan message
	cancel   context.CancelFunc
	ip       netip.Addr
	identity *accountSession
}

func (c *client) send(kind string, payload string) {
	c.sendMessage(message{Type: kind, Payload: payload})
}

func (c *client) sendMessage(m message) {
	if c != nil && !c.enqueue(m) {
		c.cancel()
	}
}

func (c *client) enqueue(m message) bool {
	select {
	case c.out <- m:
		return true
	default:
		return false
	}
}

type room struct {
	deviceID          string
	host, viewer      *client
	stage             string
	expiration        *time.Timer
	miniJoined        bool
	diagnostics       bool
	machine           bool
	webHost           bool
	webViewer         bool
	machineNonce      string
	machineTurn       [2]string
	primary           *room
	observerID        string
	observers         map[string]*room
	hostWebRelay      bool
	hostNativeRelay   bool
	viewerNativeRelay bool
	relayEnabled      bool
	relayID           string
	relaySwitch       *room
	relayCommitting   bool
	viewerRevision    string
}

type hub struct {
	mu          sync.Mutex
	managed     *managedService
	deviceHosts map[string]*room
}

func (h *hub) contains(r *room) bool {
	if r.primary != nil {
		return h.deviceHosts[r.deviceID] == r.primary && r.primary.observers[r.observerID] == r
	}
	return h.deviceHosts[r.deviceID] == r
}

func (h *hub) remove(r *room) {
	if r.primary != nil {
		delete(r.primary.observers, r.observerID)
	} else {
		delete(h.deviceHosts, r.deviceID)
		h.clearRelaySwitch(r)
		for _, observer := range r.observers {
			h.remove(observer)
			observer.viewer.send("ended", "控制会话已结束")
		}
	}
	if r.expiration != nil {
		r.expiration.Stop()
	}
	if r.machineTurn[0] != "" {
		h.managed.relay.revokeMachine(r.machineTurn)
	}
}

func (h *hub) startExpiry(r *room) {
	viewer := r.viewer
	r.expiration = time.AfterFunc(roomLifetime, func() {
		h.mu.Lock()
		defer h.mu.Unlock()
		if h.contains(r) && r.viewer == viewer && r.stage == "requested" {
			h.remove(r)
			if r.primary == nil {
				r.host.send("error", "会话已过期，请重新连接")
			} else {
				r.sendHost("ended", "")
			}
			r.viewer.send("error", "会话已过期，请重新连接")
		}
	})
}

func request(r *room, viewer *client) {
	r.viewer, r.stage = viewer, "requested"
	viewer.send("waiting", "")
	kind := "request"
	if r.diagnostics {
		kind = "request_diagnostics"
	} else if r.webViewer {
		kind = "request_browser"
	}
	r.sendHost(kind, viewer.ip.String())
}

func (h *hub) enter(c *client, first message) (*room, error) {
	h.mu.Lock()
	defer h.mu.Unlock()
	return h.enterManaged(c, first)
}

func (h *hub) relay(r *room, from *client, m message) bool {
	h.mu.Lock()
	defer h.mu.Unlock()
	if m.Type == "observer" && from == r.host && r.observers != nil {
		h.relayObserver(r, m.Payload)
		return true
	}
	if strings.HasPrefix(m.Type, "relay_") && r.primary == nil && r.relayEnabled && h.contains(r) &&
		(from == r.host || from == r.viewer) {
		h.routeRelaySwitch(r, from, m)
		return true
	}
	return h.relayRoom(r, from, m)
}

func (h *hub) relayRoom(r *room, from *client, m message) bool {
	if r.machineNonce != "" {
		return h.relayMachineAuth(r, from, m)
	}
	if r.machine && from == r.host && (m.Type == "machine_allow" || m.Type == "machine_deny") {
		return true // The viewer may have disconnected before the host finished verification.
	}
	if !h.contains(r) {
		return false
	}
	if r.stage == "requested" {
		if from == r.host && r.diagnostics && m.Type == "reject" {
			r.viewer.send("error", "远端未开启只读诊断")
			r.viewer, r.stage, r.diagnostics = nil, "waiting", false
			if r.expiration != nil {
				r.expiration.Stop()
				r.expiration = nil
			}
			return true
		}
		validMode := m.Payload == "diagnostics" && r.diagnostics ||
			!r.diagnostics && (m.Payload == "control" || m.Payload == "view")
		if r.primary != nil {
			validMode = m.Payload == "view"
		}
		if from != r.host || m.Type != "accept" || !validMode {
			return false
		}
		r.stage = "accepted"
		if r.expiration != nil {
			r.expiration.Stop()
		}
		r.viewer.send("accepted", m.Payload)
		relaySupported := r.webViewer && r.hostWebRelay || !r.webViewer && r.hostNativeRelay && r.viewerNativeRelay
		r.relayEnabled = r.primary == nil && relaySupported && m.Payload == "control"
		if r.relayEnabled {
			r.viewer.send("relay_available", "")
		}
		return true
	}
	return relayMiniRTC(r, from, m)
}

func (h *hub) leave(r *room, c *client, interrupted bool) {
	h.mu.Lock()
	defer h.mu.Unlock()
	if r.machine && r.host == nil && r.expiration != nil {
		r.expiration.Stop()
	}
	if !h.contains(r) || (c != r.host && c != r.viewer) {
		return
	}
	if r.primary != nil {
		h.remove(r)
		r.sendHost("ended", "")
		return
	}
	if r.machineNonce != "" && c == r.viewer {
		h.resetMachineRequest(r)
		return
	}
	h.remove(r)
	peer, reason := r.host, "Viewer 已结束会话"
	if c == r.host {
		peer, reason = r.viewer, "Host 已结束会话"
	}
	if interrupted {
		reason = "对端信令连接中断"
	}
	peer.sendMessage(message{Type: "ended", Payload: reason, Retryable: interrupted})
}

func read(ctx context.Context, ws *websocket.Conn) (message, error) {
	var m message
	kind, data, err := ws.Read(ctx)
	if err != nil {
		return m, err
	}
	if kind != websocket.MessageText {
		return m, errors.New("expected a text message")
	}
	err = json.Unmarshal(data, &m)
	return m, err
}

func write(ctx context.Context, ws *websocket.Conn, m message) error {
	data, err := json.Marshal(m)
	if err != nil {
		return err
	}
	bounded, cancel := context.WithTimeout(ctx, signalWriteTimeout)
	defer cancel()
	return ws.Write(bounded, websocket.MessageText, data)
}

func (h *hub) serve(w http.ResponseWriter, r *http.Request) {
	h.serveSignal(w, r, false, false)
}

func (h *hub) serveMachine(w http.ResponseWriter, r *http.Request) {
	h.serveSignal(w, r, true, false)
}

func (h *hub) serveWeb(w http.ResponseWriter, r *http.Request) {
	h.serveSignal(w, r, false, true)
}

func (h *hub) serveSignal(w http.ResponseWriter, r *http.Request, machine, web bool) {
	address, _ := netip.ParseAddrPort(r.RemoteAddr)
	ip := address.Addr().Unmap()
	var identity *accountSession
	if machine || web {
		if !h.managed.allowMachineAttempt(ip) {
			http.Error(w, "Too many connection attempts", http.StatusTooManyRequests)
			return
		}
	}
	if web {
		identity = h.managed.authenticateWeb(r)
		if identity == nil || !sameWebOrigin(r) {
			http.Error(w, "Unauthorized", http.StatusUnauthorized)
			return
		}
	} else if !machine || r.Header.Get("Authorization") != "" {
		identity = h.managed.authenticate(r)
		if identity == nil {
			http.Error(w, "Unauthorized", http.StatusUnauthorized)
			return
		}
	}
	ws, err := websocket.Accept(w, r, nil)
	if err != nil {
		return
	}
	defer ws.CloseNow()
	ws.SetReadLimit(messageLimit)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	if identity != nil {
		unwatch := context.AfterFunc(identity.ctx, cancel)
		defer unwatch()
	}

	initial, timeout := context.WithTimeout(ctx, 5*time.Second)
	first, err := read(initial, ws)
	timeout()
	if err != nil {
		return
	}
	c := &client{out: make(chan message, 64), cancel: cancel, ip: ip, identity: identity}
	var session *room
	if web {
		session, err = h.enterWeb(c, first)
	} else if machine {
		session, err = h.enterMachine(ctx, ws, c, first)
	} else {
		session, err = h.enter(c, first)
	}
	if err != nil {
		retry := errors.Is(err, errDirectUnavailable) || errors.Is(err, errDirectHostInUse)
		_ = write(ctx, ws, message{Type: "error", Payload: err.Error(), Retryable: retry})
		return
	}
	interrupted := false
	defer func() { h.leave(session, c, interrupted) }()

	pingInterval := signalPingInterval
	pingTimeout := signalPingTimeout
	maxMisses := signalMaxMisses

	writerDone := make(chan struct{})
	go func() {
		defer close(writerDone)
		defer cancel()
		for {
			select {
			case <-ctx.Done():
				return
			case next := <-c.out:
				if write(ctx, ws, next) != nil || next.Type == "ended" || next.Type == "error" {
					return
				}
			}
		}
	}()

	pingDone := make(chan struct{})
	go func() {
		defer close(pingDone)
		if pingInterval <= 0 || maxMisses <= 0 {
			return
		}
		ticker := time.NewTicker(pingInterval)
		defer ticker.Stop()
		missed := 0
		for {
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
				bounded, cancelPing := context.WithTimeout(ctx, pingTimeout)
				err := ws.Ping(bounded)
				cancelPing()
				if err == nil {
					missed = 0
					continue
				}
				if ctx.Err() != nil {
					return
				}
				if errors.Is(err, context.DeadlineExceeded) && strings.Contains(err.Error(), "wait for pong") {
					missed++
					if missed < maxMisses {
						continue
					}
				}
				cancel()
				return
			}
		}
	}()
	defer func() {
		cancel()
		<-writerDone
		<-pingDone
	}()

	for {
		m, err := read(ctx, ws)
		if err != nil {
			interrupted = websocket.CloseStatus(err) != websocket.StatusNormalClosure
			return
		}
		if m.Type == "stop" {
			return
		}
		if !h.relay(session, c, m) {
			return
		}
	}
}

func main() {
	bind := flag.String("bind", "127.0.0.1", "IPv4 address to listen on")
	port := flag.Int("port", 8788, "TCP port")
	managedDB := flag.String("managed-db", "", "Persistent accounts and devices database")
	legacyLocalAccounts := flag.Bool("legacy-local-accounts", false, "Enable the old account protocol for loopback tests")
	cert := flag.String("tls-cert", "", "HTTPS certificate chain")
	key := flag.String("tls-key", "", "HTTPS private key")
	proxySocket := flag.String("proxy-socket", "", "Private Unix socket for a trusted reverse proxy")
	proxyGID := flag.Int("proxy-gid", -1, "Group ID allowed to connect to the reverse proxy socket")
	turnIP := flag.String("turn-ip", "", "Public IPv4 address advertised by the STUN/TURN service")
	turnBind := flag.String("turn-bind", "", "IPv4 address to listen on for STUN/TURN")
	turnPort := flag.Int("turn-port", 3478, "UDP and TCP port for STUN/TURN")
	turnPublicPort := flag.Int("turn-public-port", 0, "Public STUN/TURN port, defaults to -turn-port")
	stunURLsFlag := flag.String("stun-urls", "", "Optional comma-separated STUN URLs (e.g. stun:103.236.93.69:23969) overriding default STUN")
	relayMin := flag.Int("relay-min", 40000, "First UDP relay port")
	relayMax := flag.Int("relay-max", 40199, "Last UDP relay port")
	relayPortMap := flag.String("relay-port-map", "", "Comma-separated public:local UDP relay port pairs, overrides the relay range")
	flag.Parse()
	if *managedDB == "" {
		log.Fatal("-managed-db is required")
	}
	ip, _ := netip.ParseAddr(*bind)
	relay, _ := netip.ParseAddr(*turnIP)
	relayBind := ip
	if *turnBind != "" {
		relayBind, _ = netip.ParseAddr(*turnBind)
	}
	var stunURLs []string
	for _, item := range strings.Split(*stunURLsFlag, ",") {
		if u := strings.TrimSpace(item); u != "" {
			if !strings.HasPrefix(u, "stun:") {
				log.Fatalf("invalid -stun-urls entry %q: must start with stun:", u)
			}
			stunURLs = append(stunURLs, u)
		}
	}
	log.Fatal(runManaged(managedConfig{db: *managedDB, cert: *cert, key: *key, bind: ip, port: *port,
		proxySocket: *proxySocket, proxyGID: *proxyGID, legacyLocalAccounts: *legacyLocalAccounts,
		relay: managedRelayConfig{
			bind: relayBind, advertise: relay, port: *turnPort, publicPort: *turnPublicPort,
			minPort: *relayMin, maxPort: *relayMax, portMap: *relayPortMap, stunURLs: stunURLs,
		}}))
}
