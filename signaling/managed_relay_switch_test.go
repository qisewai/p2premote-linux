package main

import (
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
)

func TestManagedWebReferencesVersionedViewer(t *testing.T) {
	mux := http.NewServeMux()
	new(managedService).registerAccountWeb(mux)
	page := httptest.NewRecorder()
	mux.ServeHTTP(page, httptest.NewRequest(http.MethodGet, "/", nil))
	asset := "/viewer-" + machineViewerVersion + ".js"
	if page.Code != http.StatusOK || !strings.Contains(page.Body.String(),
		`src="`+asset+`" data-revision="`+machineViewerVersion+`"`) {
		t.Fatal("public viewer page did not reference the current script")
	}
	script := httptest.NewRecorder()
	mux.ServeHTTP(script, httptest.NewRequest(http.MethodGet, asset, nil))
	if script.Code != http.StatusOK || script.Body.String() != string(machineViewerJS) {
		t.Fatal("versioned viewer URL did not serve the embedded script")
	}
}

func TestRelaySwitchKeepsPrimaryUntilCommit(t *testing.T) {
	t.Run("web", func(t *testing.T) { testRelaySwitch(t, true, "viewer-web", "current") })
	t.Run("native", func(t *testing.T) { testRelaySwitch(t, false, "viewer", "native") })
}

func TestNativeRelayRequiresBothCapabilities(t *testing.T) {
	for _, tc := range []struct {
		name               string
		host, viewer, want bool
		mode               string
	}{
		{"both clients", true, true, true, "control"},
		{"browser-only host", false, true, false, "control"},
		{"older viewer", true, false, false, "control"},
		{"view only", true, true, false, "view"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			host := &client{out: make(chan message, 2), cancel: func() {}}
			viewer := &client{out: make(chan message, 2), cancel: func() {}}
			r := &room{deviceID: "123456789", host: host, viewer: viewer, stage: "requested",
				hostWebRelay: true, hostNativeRelay: tc.host, viewerNativeRelay: tc.viewer}
			h := &hub{deviceHosts: map[string]*room{r.deviceID: r}}
			if !h.relay(r, host, message{Type: "accept", Payload: tc.mode}) || r.relayEnabled != tc.want {
				t.Fatalf("native relay capability = %t, want %t", r.relayEnabled, tc.want)
			}
			if got := <-viewer.out; got.Type != "accepted" {
				t.Fatalf("received %s instead of accepted", got.Type)
			}
			select {
			case got := <-viewer.out:
				if !tc.want || got.Type != "relay_available" {
					t.Fatalf("unexpected %s after accepted", got.Type)
				}
			default:
				if tc.want {
					t.Fatal("missing relay availability")
				}
			}
		})
	}
}

func testRelaySwitch(t *testing.T, web bool, viewerID, revision string) {
	relay := &managedRelay{address: "127.0.0.1:3478", secret: "fixture"}
	original, err := relay.grantMachine()
	if err != nil {
		t.Fatal(err)
	}
	host := &client{out: make(chan message, 16), cancel: func() {}}
	viewer := &client{out: make(chan message, 16), cancel: func() {}}
	primary := &room{deviceID: "123456789", host: host, viewer: viewer, machine: true,
		hostWebRelay: web, hostNativeRelay: !web, viewerNativeRelay: !web,
		webViewer: web, stage: "requested", machineTurn: original}
	h := &hub{managed: &managedService{relay: relay}, deviceHosts: map[string]*room{primary.deviceID: primary}}
	defer h.remove(primary)
	send := func(from *client, kind, payload string) {
		t.Helper()
		if !h.relay(primary, from, message{Type: kind, Payload: payload}) {
			t.Fatalf("%s ended the primary room", kind)
		}
	}
	receive := func(target *client, kind string) string {
		t.Helper()
		select {
		case m := <-target.out:
			if m.Type != kind {
				t.Fatalf("got %s, want %s", m.Type, kind)
			}
			return m.Payload
		default:
			t.Fatalf("missing %s", kind)
			return ""
		}
	}
	send(host, "accept", "control")
	receive(viewer, "accepted")
	receive(viewer, "relay_available")
	send(viewer, "minirtc", `{"type":"join_transmission"}`)
	receive(host, "minirtc")
	send(host, "minirtc", `{"type":"offer","sdp":"offer"}`)
	receive(viewer, "minirtc")
	send(viewer, "minirtc", `{"type":"answer","sdp":"answer"}`)
	receive(host, "minirtc")
	start := func(kind, prepareKind string) (string, string) {
		t.Helper()
		send(viewer, kind, machineViewerVersion)
		hostID, hostICE, _ := strings.Cut(receive(host, prepareKind), "\n")
		id, viewerICE, _ := strings.Cut(receive(viewer, prepareKind), "\n")
		if id == "" || id != hostID || viewerICE == "" || viewerICE != hostICE && prepareKind == "relay_direct_prepare" {
			t.Fatalf("%s/%s prepared mismatched relay paths", kind, prepareKind)
		}
		if primary.relaySwitch.viewerRevision != revision {
			t.Fatal("relay request's viewer revision was not recognized")
		}
		return id, viewerICE
	}
	negotiate := func(id string) {
		t.Helper()
		send(viewer, "relay_signal", id+"\n"+`{"type":"join_transmission"}`)
		if got := receive(host, "relay_signal"); !strings.Contains(got, `"user_id":"`+viewerID+`"`) {
			t.Fatalf("replacement path used the wrong viewer ID: %s", got)
		}
		send(host, "relay_signal", id+"\n"+`{"type":"offer","sdp":"offer"}`)
		receive(viewer, "relay_signal")
		send(viewer, "relay_signal", id+"\n"+`{"type":"new_candidate_mid","mid":"0","candidate":""}`)
		send(viewer, "relay_signal", id+"\n"+`{"type":"answer","sdp":"answer"}`)
		receive(host, "relay_signal")
		send(viewer, "relay_commit", id)
		receive(host, "relay_commit")
	}

	first, _ := start("relay_start", "relay_prepare")
	failed := primary.relaySwitch.machineTurn
	send(viewer, "relay_cancel", first)
	receive(viewer, "relay_failed")
	receive(host, "relay_failed")
	if relay.validMachineGrant(failed[0]) || !relay.validMachineGrant(original[0]) || primary.stage != "answered" {
		t.Fatal("failed relay affected the original path")
	}

	id, _ := start("relay_start", "relay_prepare")
	next := primary.relaySwitch.machineTurn
	negotiate(id)
	if !relay.validMachineGrant(original[0]) {
		t.Fatal("old grant revoked before host confirmed the switch")
	}
	send(host, "relay_commit", id)
	receive(viewer, "relay_commit")
	if relay.validMachineGrant(original[0]) || !relay.validMachineGrant(next[0]) || primary.stage != "answered" ||
		primary.relaySwitch != nil || primary.relayID != id {
		t.Fatal("relay commit did not promote the switched room cleanly")
	}
	send(host, "relay_signal", id+"\n"+`{"type":"new_candidate_mid","mid":"0","candidate":"candidate:1 1 udp 1 127.0.0.1 9 typ host"}`)
	if got := receive(viewer, "relay_signal"); !strings.HasPrefix(got, id+"\n") {
		t.Fatalf("trickle candidate after commit got %q", got)
	}
	send(viewer, "relay_signal", id+"\n{invalid")

	stopCancel, directICE := start("relay_stop", "relay_direct_prepare")
	if !strings.Contains(directICE, `"stun:`) || strings.Contains(directICE, `"turn:`) || primary.relaySwitch.machineTurn != ([2]string{}) {
		t.Fatalf("relay_direct_prepare must use STUN-only ICE and no TURN grant, got %s", directICE)
	}
	send(viewer, "relay_cancel", stopCancel)
	receive(viewer, "relay_failed")
	receive(host, "relay_failed")
	if !relay.validMachineGrant(next[0]) || primary.relayID != id || primary.relaySwitch != nil {
		t.Fatal("cancelled relay_stop altered the active relay session")
	}

	directID, _ := start("relay_stop", "relay_direct_prepare")
	negotiate(directID)
	if !relay.validMachineGrant(next[0]) {
		t.Fatal("relay grant revoked before host confirmed switching back to direct")
	}
	send(host, "relay_commit", directID)
	receive(viewer, "relay_commit")
	if relay.validMachineGrant(next[0]) || primary.machineTurn != ([2]string{}) || primary.relayID != directID ||
		primary.relaySwitch != nil || primary.stage != "answered" {
		t.Fatal("relay_stop commit did not revoke TURN grant or switch to direct path")
	}

	againID, againICE := start("relay_start", "relay_prepare")
	if !strings.Contains(againICE, `"turn:`) || primary.relaySwitch == nil || primary.relaySwitch.relayID != againID {
		t.Fatalf("could not start relay again after stopping relay: %s", againICE)
	}
}
