package main

import (
	"encoding/json"
	"log"
	"strings"
	"time"
)

func (h *hub) clearRelaySwitch(r *room) {
	if pending := r.relaySwitch; pending != nil {
		if pending.expiration != nil {
			pending.expiration.Stop()
		}
		if pending.machineTurn[0] != "" {
			h.managed.relay.revokeMachine(pending.machineTurn)
		}
		r.relaySwitch = nil
	}
}

func (h *hub) cancelRelaySwitch(r *room, source, reason string) {
	pending := r.relaySwitch
	mode := "direct"
	if pending.machineTurn[0] != "" {
		mode = "turn"
	}
	log.Printf("relay switch canceled mode=%s stage=%s source=%s reason=%s viewer=%s",
		mode, pending.stage, source, reason, pending.viewerRevision)
	id := pending.relayID
	h.clearRelaySwitch(r)
	r.host.send("relay_failed", id)
	r.viewer.send("relay_failed", id)
}

func (h *hub) startRelaySwitch(r *room, relayOnly bool, revision string) {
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
	var grants [2]string
	var hostICE, viewerICE []byte
	prepareType := "relay_direct_prepare"
	if relayOnly {
		grants, err = h.managed.relay.grantMachine()
		if err != nil {
			r.viewer.send("relay_failed", "")
			return
		}
		hostICE, _ = json.Marshal(h.managed.relay.iceServersFor(grants[0]))
		viewerICE, _ = json.Marshal(h.managed.relay.iceServersFor(grants[1]))
		prepareType = "relay_prepare"
	} else {
		stunICE, _ := json.Marshal(h.managed.relay.stunIceServers())
		hostICE, viewerICE = stunICE, stunICE
	}
	viewerRevision := "unversioned"
	if !r.webViewer {
		viewerRevision = "native"
	} else if revision == machineViewerVersion {
		viewerRevision = "current"
	} else if revision != "" {
		viewerRevision = "other"
	}
	next := &room{host: r.host, viewer: r.viewer, webViewer: r.webViewer, stage: "accepted",
		relayID: id, machineTurn: grants, viewerRevision: viewerRevision}
	r.relaySwitch = next
	next.expiration = time.AfterFunc(20*time.Second, func() {
		h.mu.Lock()
		defer h.mu.Unlock()
		if h.contains(r) && r.relaySwitch == next && !next.relayCommitting {
			h.cancelRelaySwitch(r, "signaling", "prepare-timeout")
		}
	})
	r.host.send(prepareType, id+"\n"+string(hostICE))
	r.viewer.send(prepareType, id+"\n"+string(viewerICE))
}

func (h *hub) routeRelaySwitch(r *room, from *client, m message) {
	if from == r.viewer && (m.Type == "relay_start" || m.Type == "relay_stop") {
		h.startRelaySwitch(r, m.Type == "relay_start", m.Payload)
		return
	}
	id, payload, _ := strings.Cut(m.Payload, "\n")
	if m.Type == "relay_signal" && r.relayID != "" && id == r.relayID {
		// Keep trickle ICE on the active switched path non-fatal to the room.
		_ = relayMiniRTC(r, from, message{Type: "minirtc", Payload: payload})
		return
	}
	next := r.relaySwitch
	if next == nil || id != next.relayID {
		return
	}
	source := "viewer"
	if from == r.host {
		source = "host"
	}
	switch m.Type {
	case "relay_signal":
		// A delayed signal from this path must never end the primary session.
		if !relayMiniRTC(next, from, message{Type: "minirtc", Payload: payload}) {
			kind := "invalid-message"
			var signal miniRTCSignal
			if json.Unmarshal([]byte(payload), &signal) == nil {
				switch signal.Type {
				case "join_transmission", "offer", "answer", "new_candidate", "new_candidate_mid":
					kind = "rejected-" + signal.Type
				}
			}
			h.cancelRelaySwitch(r, source, kind)
		}
	case "relay_cancel":
		if !next.relayCommitting || from == r.host {
			reason := "peer-cancel"
			if from == r.viewer {
				switch payload {
				case "signal-decode", "remote-description", "queued-candidate", "create-answer", "local-description",
					"remote-candidate", "ice-failed", "video-playback", "control-closed", "prepare", "candidate-path",
					"video-incomplete-frame", "video-no-packets", "video-await-decode", "video-await-display", "timeout":
					reason = payload
				}
			}
			h.cancelRelaySwitch(r, source, reason)
		}
	case "relay_commit":
		if next.stage != "answered" {
			return
		}
		if from == r.viewer && !next.relayCommitting {
			next.relayCommitting = true
			next.expiration.Stop()
			next.expiration = time.AfterFunc(5*time.Second, func() {
				h.mu.Lock()
				defer h.mu.Unlock()
				if h.contains(r) && r.relaySwitch == next {
					h.cancelRelaySwitch(r, "signaling", "commit-timeout")
				}
			})
			r.host.send("relay_commit", next.relayID)
		} else if from == r.host && next.relayCommitting {
			next.expiration.Stop()
			if r.machineTurn[0] != "" {
				h.managed.relay.revokeMachine(r.machineTurn)
			}
			r.machineTurn = next.machineTurn
			r.relayID = next.relayID
			r.stage = next.stage
			r.miniJoined = next.miniJoined
			r.relaySwitch = nil
			r.viewer.send("relay_commit", r.relayID)
			log.Printf("relay switch committed turn=%t viewer=%s", next.machineTurn[0] != "", next.viewerRevision)
		}
	}
}
