package main

import (
	"context"
	"crypto/x509"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"github.com/coder/websocket"
	"github.com/coder/websocket/wsjson"
)

func TestProbeSignalRoutesMiniRTCNegotiation(t *testing.T) {
	for _, viewer := range []string{viewerID, browserID} {
		t.Run(viewer, func(t *testing.T) { checkNegotiation(t, viewer) })
	}
}

func checkNegotiation(t *testing.T, viewerName string) {
	identities := map[string]string{hostID: "host@test-host-token", viewerName: viewerName + "@test-viewer-token"}
	ice := &iceConfiguration{Version: 1, ID: "a1b2", ExpiresAt: time.Now().Add(time.Minute).Unix(),
		Servers: []iceServer{{URLs: []string{"stun:127.0.0.1:3478"}}}}
	fixture := &probeSignal{viewer: viewerName, identities: identities, ice: ice, peers: make(map[string]*websocket.Conn)}
	nativeServer := httptest.NewTLSServer(fixture)
	defer nativeServer.Close()
	viewerServer := nativeServer
	if viewerName == browserID {
		viewerServer = httptest.NewServer(fixture)
		defer viewerServer.Close()
	}
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	send := func(conn *websocket.Conn, msg message) {
		t.Helper()
		if err := wsjson.Write(ctx, conn, msg); err != nil {
			t.Fatal(err)
		}
	}
	receive := func(conn *websocket.Conn, kind string) message {
		t.Helper()
		var msg message
		if err := wsjson.Read(ctx, conn, &msg); err != nil || msg.Type != kind {
			t.Fatalf("want %s, got %+v, %v", kind, msg, err)
		}
		return msg
	}
	login := func(server *httptest.Server, identity, expected string) *websocket.Conn {
		t.Helper()
		endpoint := "ws" + strings.TrimPrefix(server.URL, "http")
		conn, _, err := websocket.Dial(ctx, endpoint, &websocket.DialOptions{HTTPClient: server.Client()})
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { _ = conn.CloseNow() })
		send(conn, message{Type: "login", UserID: identity, IceVersion: 1})
		if reply := receive(conn, "login"); reply.Status != expected {
			t.Fatalf("want login %s, got %s", expected, reply.Status)
		}
		return conn
	}
	login(nativeServer, "host@unrecognized", "fail")
	login(viewerServer, viewerName+"@unrecognized", "fail")
	if viewerName == browserID {
		login(viewerServer, identities[hostID], "fail")
		login(nativeServer, identities[viewerName], "fail")
	}
	host := login(nativeServer, identities[hostID], "success")
	viewer := login(viewerServer, identities[viewerName], "success")
	send(viewer, message{Type: "join_transmission", UserID: viewerName, TransmissionID: hostID})
	if join := receive(host, "user_join_transmission"); join.UserID != viewerName || join.ICE == nil || join.ICE.ID != ice.ID {
		t.Fatalf("invalid join message: %+v", join)
	}
	send(host, message{Type: "offer", UserID: hostID, RemoteUserID: viewerName, TransmissionID: hostID, SDP: "offer-sdp"})
	if offer := receive(viewer, "offer"); offer.RemoteUserID != hostID || offer.SDP != "offer-sdp" || offer.ICE == nil {
		t.Fatalf("invalid offer: %+v", offer)
	}
	send(viewer, message{Type: "answer", UserID: viewerName, RemoteUserID: hostID, TransmissionID: hostID, SDP: "answer-sdp"})
	if answer := receive(host, "answer"); answer.RemoteUserID != viewerName || answer.SDP != "answer-sdp" {
		t.Fatalf("invalid answer: %+v", answer)
	}
	ufrag := "remote-fragment"
	send(viewer, message{Type: "new_candidate", UserID: viewerName, RemoteUserID: hostID, TransmissionID: hostID, SDP: "candidate-sdp", Ufrag: &ufrag})
	if candidate := receive(host, "new_candidate"); candidate.SDP != "candidate-sdp" || candidate.Ufrag == nil || *candidate.Ufrag != ufrag {
		t.Fatalf("invalid trickle message: %+v", candidate)
	}
	_ = viewer.CloseNow()
	if left := receive(host, "user_leave_transmission"); left.RemoteUserID != viewerName {
		t.Fatalf("invalid disconnect notification: %+v", left)
	}
}

func TestSessionCertificateUsedWithIPVerification(t *testing.T) {
	cert, publicCert, err := sessionCertificate()
	if err != nil {
		t.Fatal(err)
	}
	pool := x509.NewCertPool()
	if !pool.AppendCertsFromPEM(publicCert) {
		t.Fatal("invalid CA PEM")
	}
	leaf, err := x509.ParseCertificate(cert.Certificate[0])
	if err != nil {
		t.Fatal(err)
	}
	for _, addr := range []string{"127.0.0.1", "localhost"} {
		if _, err := leaf.Verify(x509.VerifyOptions{Roots: pool, DNSName: addr}); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := leaf.Verify(x509.VerifyOptions{Roots: pool, DNSName: "192.168.1.2"}); err == nil {
		t.Fatal("loopback certificate accepted for a LAN address")
	}
}
