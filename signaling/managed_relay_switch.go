package main

import (
	"encoding/json"
	"strings"
	"time"
)

func (h *hub) clearRelaySwitch(r *room) {
	if pending := r.relaySwitch; pending != nil {
		if pending.expiration != nil {
			pending.expiration.Stop()
		}
		h.managed.relay.revokeMachine(pending.machineTurn)
		r.relaySwitch = nil
	}
}

func (h *hub) cancelRelaySwitch(r *room) {
	id := r.relaySwitch.relayID
	h.clearRelaySwitch(r)
	r.host.send("relay_failed", id)
	r.viewer.send("relay_failed", id)
}

func (h *hub) startRelaySwitch(r *room) {
	if r.relaySwitch != nil {
		return
	}
	if r.stage != "answered" || h.managed.relay == nil {
		r.viewer.send("relay_failed", "")
		return
	}
	id, err := makeToken(16)
	if err != nil {
		r.viewer.send("relay_failed", "")
		return
	}
	grants, err := h.managed.relay.grantMachine()
	if err != nil {
		r.viewer.send("relay_failed", "")
		return
	}
	next := &room{host: r.host, viewer: r.viewer, webViewer: true, stage: "accepted", relayID: id, machineTurn: grants}
	r.relaySwitch = next
	next.expiration = time.AfterFunc(20*time.Second, func() {
		h.mu.Lock()
		defer h.mu.Unlock()
		if h.contains(r) && r.relaySwitch == next && !next.relayCommitted && !next.relayCommitting {
			h.cancelRelaySwitch(r)
		}
	})
	hostICE, _ := json.Marshal(h.managed.relay.iceServersFor(grants[0]))
	viewerICE, _ := json.Marshal(h.managed.relay.iceServersFor(grants[1]))
	r.host.send("relay_prepare", id+"\n"+string(hostICE))
	r.viewer.send("relay_prepare", id+"\n"+string(viewerICE))
}

func (h *hub) routeRelaySwitch(r *room, from *client, m message) {
	if from == r.viewer && m.Type == "relay_start" {
		h.startRelaySwitch(r)
		return
	}
	next := r.relaySwitch
	if next == nil {
		return
	}
	id, payload, _ := strings.Cut(m.Payload, "\n")
	if id != next.relayID {
		return
	}
	switch m.Type {
	case "relay_signal":
		// A delayed signal from this path must never end the primary session.
		if !relayMiniRTC(next, from, message{Type: "minirtc", Payload: payload}) && !next.relayCommitted {
			h.cancelRelaySwitch(r)
		}
	case "relay_cancel":
		if !next.relayCommitted && (!next.relayCommitting || from == r.host) {
			h.cancelRelaySwitch(r)
		}
	case "relay_commit":
		if next.stage != "answered" || next.relayCommitted {
			return
		}
		if from == r.viewer && !next.relayCommitting {
			next.relayCommitting = true
			next.expiration.Stop()
			next.expiration = time.AfterFunc(5*time.Second, func() {
				h.mu.Lock()
				defer h.mu.Unlock()
				if h.contains(r) && r.relaySwitch == next && !next.relayCommitted {
					h.cancelRelaySwitch(r)
				}
			})
			r.host.send("relay_commit", next.relayID)
		} else if from == r.host && next.relayCommitting {
			next.relayCommitted = true
			next.expiration.Stop()
			h.managed.relay.revokeMachine(r.machineTurn)
			r.machineTurn = [2]string{}
			r.viewer.send("relay_commit", next.relayID)
		}
	}
}
