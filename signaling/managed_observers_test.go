package main

import "testing"

func TestObserverSignalingBackpressureDoesNotCancelController(t *testing.T) {
	hostCanceled, observerCanceled := false, false
	host := &client{out: make(chan message, 1), cancel: func() { hostCanceled = true }}
	primary := &room{host: host}
	watch := &room{
		host: host, primary: primary, observerID: "observer",
		viewer: &client{cancel: func() { observerCanceled = true }},
	}
	primary.sendHost("minirtc", "controller packet")
	watch.sendHost("minirtc", "observer packet")
	if !observerCanceled || hostCanceled {
		t.Fatal("only the observer should close when the host queue is full")
	}
	if msg := <-host.out; msg.Type != "minirtc" || msg.Payload != "controller packet" {
		t.Fatal("observer signaling changed the queued controller packet")
	}
}
