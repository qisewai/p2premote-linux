package main

import (
	"mime"
	"net/http"
	"net/url"
	"strings"
)

const webSessionCookie = "__Host-p2premote-session"

func (m *managedService) authenticateWeb(r *http.Request) *accountSession {
	cookie, err := r.Cookie(webSessionCookie)
	if err != nil || !validID(cookie.Value, 32) {
		return nil
	}
	s := m.sessionByDigest(tokenDigest(cookie.Value))
	if s == nil || !s.web {
		return nil
	}
	return s
}

func webSessionHeader(w http.ResponseWriter, token string, maxAge int) {
	w.Header().Set("Cache-Control", "no-store")
	http.SetCookie(w, &http.Cookie{Name: webSessionCookie, Value: token, Path: "/", MaxAge: maxAge,
		HttpOnly: true, Secure: true, SameSite: http.SameSiteStrictMode})
}

func (m *managedService) setWebSession(w http.ResponseWriter, r *http.Request, token string) {
	m.endWebSession(r)
	webSessionHeader(w, token, 0)
}

func (m *managedService) endWebSession(r *http.Request) {
	if s := m.authenticateWeb(r); s != nil {
		m.mu.Lock()
		m.removeSessionLocked(s)
		m.mu.Unlock()
	}
}

func sameWebOrigin(r *http.Request) bool {
	origin := r.Header.Get("Origin")
	if origin == "" {
		return true
	}
	parsed, err := url.Parse(origin)
	return err == nil && (parsed.Scheme == "https" || parsed.Scheme == "http") &&
		parsed.User == nil && strings.EqualFold(parsed.Host, r.Host)
}

func (m *managedService) registerWebAccountRoutes(mux *http.ServeMux) {
	mux.HandleFunc("POST /api/v2/web/login", func(w http.ResponseWriter, r *http.Request) {
		content, _, _ := mime.ParseMediaType(r.Header.Get("Content-Type"))
		if !sameWebOrigin(r) || content != "application/json" {
			accountError(w, http.StatusForbidden, "无效的网页登录请求")
			return
		}
		m.login(w, r, false, true)
	})
	mux.HandleFunc("GET /api/v2/web/session", func(w http.ResponseWriter, r *http.Request) {
		session := m.authenticateWeb(r)
		if session == nil {
			accountError(w, http.StatusUnauthorized, "登录已失效，请重新登录")
			return
		}
		sendJSON(w, http.StatusOK, map[string]string{"username": session.account})
	})
	mux.HandleFunc("GET /api/v2/web/saved-devices", func(w http.ResponseWriter, r *http.Request) {
		session := m.authenticateWeb(r)
		if session == nil {
			accountError(w, http.StatusUnauthorized, "登录已失效，请重新登录")
			return
		}
		m.readBook(w, session, savedDevicesBucket)
	})
	mux.HandleFunc("POST /api/v2/web/saved-devices", func(w http.ResponseWriter, r *http.Request) {
		session := m.authenticateWeb(r)
		if session == nil {
			accountError(w, http.StatusUnauthorized, "登录已失效，请重新登录")
			return
		}
		if !sameWebOrigin(r) {
			accountError(w, http.StatusForbidden, "无效的设备保存请求")
			return
		}
		m.writeBook(w, r, session, savedDevicesBucket)
	})
	mux.HandleFunc("POST /api/v2/web/logout", func(w http.ResponseWriter, r *http.Request) {
		if !sameWebOrigin(r) {
			accountError(w, http.StatusForbidden, "无效的网页退出请求")
			return
		}
		m.endWebSession(r)
		webSessionHeader(w, "", -1)
		w.WriteHeader(http.StatusNoContent)
	})
	mux.HandleFunc("GET /signal/web", m.signals.serveWeb)
}

func (h *hub) enterWeb(c *client, first message) (*room, error) {
	if c.identity == nil || !c.identity.web || c.identity.ctx.Err() != nil ||
		first.Type != "join_machine_browser" || !validMachineNumber(first.Payload) {
		return nil, errMachineUnavailable
	}
	return h.requestMachine(c, first.Payload, true, true, false)
}
