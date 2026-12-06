package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"crypto/x509"
	"encoding/base64"
	"encoding/json"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/coder/websocket"
	"github.com/pion/turn/v4"
)

func TestMachineSignalingGatesMediaAndTURN(t *testing.T) {
	t.Run("native", func(t *testing.T) { testMachineSignaling(t, false) })
	t.Run("browser", func(t *testing.T) { testMachineSignaling(t, true) })
}

func testMachineSignaling(t *testing.T, browser bool) {
	db := filepath.Join(t.TempDir(), "machines.db")
	m, err := openManagedService(db, false)
	if err != nil {
		t.Fatal(err)
	}
	defer m.close()
	tcp, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	port := tcp.Addr().(*net.TCPAddr).Port
	tcp.Close()
	loopback := netip.MustParseAddr("127.0.0.1")
	m.relay, err = startManagedRelay(m, loopback, loopback, port, 45200, 45299, nil, true)
	if err != nil {
		t.Fatal(err)
	}
	defer m.relay.server.Close()
	server := httptest.NewTLSServer(m.routes())
	defer server.Close()
	for path, expected := range map[string]int{"/signal": 410, "/signal/web": 401, "/api/v2/web/session": 401, "/api/v2/web/saved-devices": 401, "/api/v2/saved-devices": 401, "/": 200} {
		response, err := server.Client().Get(server.URL + path)
		if err != nil {
			t.Fatal(err)
		}
		body, err := io.ReadAll(response.Body)
		response.Body.Close()
		if err != nil || response.StatusCode != expected {
			t.Fatalf("%s: got %d, want %d: %v", path, response.StatusCode, expected, err)
		}
		if path == "/" && (!strings.Contains(string(body), `id="web-login"`) ||
			strings.Contains(string(body), `id="code"`) || strings.Contains(string(body), `id="machine-number"`)) {
			t.Fatal("public page must only expose the account login")
		}
	}
	listen, requestType, viewerName := "listen_machine", "request", "viewer"
	ctx, cancel := context.WithTimeout(context.Background(), 8*time.Second)
	defer cancel()

	open := func(path string, header http.Header) *websocket.Conn {
		t.Helper()
		url := "wss" + strings.TrimPrefix(server.URL, "https") + path
		socket, _, err := websocket.Dial(ctx, url, &websocket.DialOptions{HTTPClient: server.Client(), HTTPHeader: header})
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { socket.CloseNow() })
		return socket
	}
	dial := func() *websocket.Conn { return open("/signal/machine", nil) }
	send := func(socket *websocket.Conn, kind, payload string) {
		t.Helper()
		if err := write(ctx, socket, message{Type: kind, Payload: payload}); err != nil {
			t.Fatal(err)
		}
	}
	receive := func(socket *websocket.Conn, kind string) string {
		t.Helper()
		msg, err := read(ctx, socket)
		if err != nil {
			t.Fatal(err)
		}
		if msg.Type != kind {
			t.Fatalf("received %s, want %s", msg.Type, kind)
		}
		return msg.Payload
	}
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	der, err := x509.MarshalPKIXPublicKey(&key.PublicKey)
	if err != nil {
		t.Fatal(err)
	}
	pub := base64.RawURLEncoding.EncodeToString(der)
	sign := func(nonce string) string {
		t.Helper()
		digest := sha256.Sum256([]byte(machineIdentityDomain + nonce))
		signature, err := ecdsa.SignASN1(rand.Reader, key, digest[:])
		if err != nil {
			t.Fatal(err)
		}
		return base64.RawURLEncoding.EncodeToString(signature)
	}
	owner := testAccount(t, "owner", "test viewer")
	if err := m.authenticateAccount(owner, true); err != nil {
		t.Fatal(err)
	}
	token, _, err := m.issueSession(owner, false)
	if err != nil {
		t.Fatal(err)
	}
	nativeHeaders := http.Header{"Authorization": {"Bearer " + token}}
	viewerHeaders := nativeHeaders
	viewerPath, join := "/signal/machine", "join_machine"
	var ownerCookie *http.Cookie
	if browser {
		body, err := json.Marshal(map[string]string{"username": owner.Name, "password": owner.Password})
		if err != nil {
			t.Fatal(err)
		}
		resp, err := server.Client().Post(server.URL+"/api/v2/web/login", "application/json", strings.NewReader(string(body)))
		if err != nil {
			t.Fatal(err)
		}
		resp.Body.Close()
		cookies := resp.Cookies()
		if resp.StatusCode != 204 || len(cookies) != 1 || !cookies[0].HttpOnly || !cookies[0].Secure ||
			cookies[0].SameSite != http.SameSiteStrictMode {
			t.Fatal("expected scoped web login cookie")
		}
		ownerCookie = cookies[0]
		viewerHeaders = http.Header{"Cookie": {ownerCookie.Name + "=" + ownerCookie.Value}}
		viewerPath, join = "/signal/web", "join_machine_browser"
		listen, requestType, viewerName = "listen_machine_web", "request_browser", "viewer-web"
	}
	host := dial()
	defer host.CloseNow()
	send(host, listen, pub)
	nonce := receive(host, "machine_identity_challenge")
	send(host, "machine_identity_proof", sign(nonce))
	number := receive(host, "ready")
	if !validMachineNumber(number) {
		t.Fatalf("invalid assigned number: %s", number)
	}
	duplicate := dial()
	send(duplicate, "listen_machine", pub)
	nonce = receive(duplicate, "machine_identity_challenge")
	send(duplicate, "machine_identity_proof", sign(nonce))
	if err := receive(duplicate, "error"); err != errDirectHostInUse.Error() {
		t.Fatalf("duplicate listener was not rejected: %s", err)
	}
	duplicate.CloseNow()

	spoof := dial()
	send(spoof, "listen_machine", pub)
	receive(spoof, "machine_identity_challenge")
	send(spoof, "machine_identity_proof", sign(nonce))
	if err := receive(spoof, "error"); err != errMachineIdentity.Error() {
		t.Fatal("replayed device signature was accepted")
	}
	spoof.CloseNow()

	proof := func(code, challenge string) string {
		mac := hmac.New(sha256.New, []byte(code))
		mac.Write([]byte("p2premote:machine-access:v1\n" + number + "\n" + challenge))
		return challenge + "\n" + base64.RawURLEncoding.EncodeToString(mac.Sum(nil))
	}
	assertNoTURN := func() {
		t.Helper()
		m.relay.mu.Lock()
		defer m.relay.mu.Unlock()
		if len(m.relay.grants) != 0 {
			t.Fatal("TURN credentials issued before authorization")
		}
	}
	oldWeb := open("/signal/machine", nativeHeaders)
	send(oldWeb, "join_machine_browser", number)
	receive(oldWeb, "error")
	oldWeb.CloseNow()
	anonymous := dial()
	send(anonymous, "join_machine", number)
	receive(anonymous, "error")
	anonymous.CloseNow()
	assertNoTURN()
	const code = "random-test-access-code"
	wrong := open(viewerPath, viewerHeaders)
	send(wrong, join, number)
	wrongNonce := receive(wrong, "machine_challenge")
	send(wrong, "machine_proof", proof("incorrect", wrongNonce))
	if candidate := receive(host, "machine_verify"); candidate == proof(code, wrongNonce) {
		t.Fatal("test sent the valid proof when testing rejection")
	}
	assertNoTURN()
	send(host, "machine_deny", wrongNonce)
	if err := receive(wrong, "error"); err != errMachineUnavailable.Error() {
		t.Fatalf("unexpected rejection: %s", err)
	}
	wrong.CloseNow()
	assertNoTURN()

	viewer := open(viewerPath, viewerHeaders)
	send(viewer, join, number)
	viewerNonce := receive(viewer, "machine_challenge")
	send(viewer, "machine_proof", proof(code, viewerNonce))
	if candidate := receive(host, "machine_verify"); !hmac.Equal([]byte(candidate), []byte(proof(code, viewerNonce))) {
		t.Fatal("valid proof did not reach the host")
	}
	send(host, "machine_allow", wrongNonce)
	assertNoTURN()
	send(host, "machine_allow", viewerNonce)
	defer viewer.CloseNow()
	var hostICE, viewerICE []managedIceServer
	if err := json.Unmarshal([]byte(receive(host, "machine_ice")), &hostICE); err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal([]byte(receive(viewer, "machine_ice")), &viewerICE); err != nil {
		t.Fatal(err)
	}
	if len(hostICE) != 2 || len(viewerICE) != 2 || hostICE[1].Username == viewerICE[1].Username ||
		!m.relay.validMachineGrant(hostICE[1].Username) || !m.relay.validMachineGrant(viewerICE[1].Username) {
		t.Fatal("expected separate session TURN grants")
	}
	canAllocate := func(ice managedIceServer) bool {
		t.Helper()
		conn, err := net.ListenPacket("udp4", "127.0.0.1:0")
		if err != nil {
			t.Fatal(err)
		}
		defer conn.Close()
		client, err := turn.NewClient(&turn.ClientConfig{Conn: conn, TURNServerAddr: m.relay.address,
			Username: ice.Username, Password: ice.Credential, Realm: turnRealm})
		if err != nil {
			t.Fatal(err)
		}
		defer client.Close()
		if err := client.Listen(); err != nil {
			t.Fatal(err)
		}
		allocated, err := client.Allocate()
		if err != nil {
			return false
		}
		allocated.Close()
		return true
	}
	_, legacy, err := m.issueSession(testAccount(t, "owner", "test-device"), false)
	if err != nil {
		t.Fatal(err)
	}
	if canAllocate(m.relay.iceServers(legacy)[1]) {
		t.Fatal("public TURN accepted a legacy account credential")
	}
	if !canAllocate(viewerICE[1]) {
		t.Fatal("TURN server rejected an authenticated machine viewer")
	}
	receive(host, requestType)
	receive(viewer, "waiting")
	send(host, "accept", "control")
	receive(viewer, "accepted")
	send(viewer, "minirtc", `{"type":"join_transmission"}`)
	var joining miniRTCSignal
	if err := json.Unmarshal([]byte(receive(host, "minirtc")), &joining); err != nil || joining.UserID != viewerName {
		t.Fatalf("host did not receive the expected viewer kind: %v", err)
	}
	if browser {
		req, err := http.NewRequestWithContext(ctx, http.MethodPost, server.URL+"/api/v2/web/logout", nil)
		if err != nil {
			t.Fatal(err)
		}
		req.AddCookie(ownerCookie)
		resp, err := server.Client().Do(req)
		if err != nil {
			t.Fatal(err)
		}
		resp.Body.Close()
		if resp.StatusCode != 204 || m.authenticateWeb(req) != nil {
			t.Fatal("web logout did not revoke the login")
		}
	} else {
		send(viewer, "stop", "")
	}
	receive(host, "ended")
	assertNoTURN()
	if canAllocate(viewerICE[1]) {
		t.Fatal("TURN server accepted a grant after the room ended")
	}

	server.Close()
	m.close()
	reopened, err := openManagedService(db, false)
	if err != nil {
		t.Fatal(err)
	}
	defer reopened.close()
	restored, err := reopened.machineNumber(tokenDigest(string(der)))
	if err != nil || restored != number {
		t.Fatalf("machine number changed after server restart: %q, %v", restored, err)
	}
}
