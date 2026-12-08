package main

import "strings"

const maxMachineObservers = 3

func (r *room) canAddObserver() bool {
	return r.observers != nil && len(r.observers) < maxMachineObservers &&
		(r.stage == "accepted" || r.stage == "offered" || r.stage == "answered")
}

// Observer IDs belong to the machine registration. Only the host socket sees
// routed messages, so each viewer can use the existing authentication and RTC protocol.
func (r *room) sendHost(kind, payload string) {
	if r.primary == nil {
		r.host.send(kind, payload)
		return
	}
	if !r.host.enqueue(message{Type: "observer", Payload: r.observerID + "\n" + kind + "\n" + payload}) {
		r.viewer.cancel()
	}
}

func (h *hub) relayObserver(primary *room, body string) {
	id, rest, ok := strings.Cut(body, "\n")
	r := primary.observers[id]
	if !ok || r == nil || !h.contains(r) {
		return
	}
	kind, payload, ok := strings.Cut(rest, "\n")
	if ok && kind != "stop" && h.relayRoom(r, r.host, message{Type: kind, Payload: payload}) {
		return
	}
	h.remove(r)
	r.viewer.send("ended", "观看会话已结束")
	r.sendHost("ended", "")
}
