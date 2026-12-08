package main

import (
	"strings"
	"testing"
)

func TestRelaySwitchKeepsPrimaryUntilCommit(t *testing.T) {
	relay := &managedRelay{address: "127.0.0.1:3478", secret: "fixture"}
	original, err := relay.grantMachine()
	if err != nil {
		t.Fatal(err)
	}
	host := &client{out: make(chan message, 16), cancel: func() {}}
	viewer := &client{out: make(chan message, 16), cancel: func() {}}
	primary := &room{deviceID: "123456789", host: host, viewer: viewer, machine: true,
		webRelay: true, webViewer: true, stage: "answered", miniJoined: true, machineTurn: original}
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
	start := func() string {
		t.Helper()
		send(viewer, "relay_start", "")
		hostID, _, _ := strings.Cut(receive(host, "relay_prepare"), "\n")
		id, _, _ := strings.Cut(receive(viewer, "relay_prepare"), "\n")
		if id == "" || id != hostID {
			t.Fatal("relay paths must have a shared id")
		}
		return id
	}

	first := start()
	failed := primary.relaySwitch.machineTurn
	send(viewer, "relay_cancel", first)
	receive(viewer, "relay_failed")
	receive(host, "relay_failed")
	if relay.validMachineGrant(failed[0]) || !relay.validMachineGrant(original[0]) || primary.stage != "answered" {
		t.Fatal("failed relay affected the original path")
	}

	id := start()
	next := primary.relaySwitch.machineTurn
	send(viewer, "relay_signal", id+"\n"+`{"type":"join_transmission"}`)
	receive(host, "relay_signal")
	send(host, "relay_signal", id+"\n"+`{"type":"offer","sdp":"offer"}`)
	receive(viewer, "relay_signal")
	send(viewer, "relay_signal", id+"\n"+`{"type":"answer","sdp":"answer"}`)
	receive(host, "relay_signal")
	send(viewer, "relay_commit", id)
	receive(host, "relay_commit")
	if !relay.validMachineGrant(original[0]) {
		t.Fatal("old grant revoked before host confirmed the switch")
	}
	send(host, "relay_commit", id)
	receive(viewer, "relay_commit")
	if relay.validMachineGrant(original[0]) || !relay.validMachineGrant(next[0]) || primary.stage != "answered" {
		t.Fatal("relay commit affected the room or retained the old grant")
	}
}
