package main

import (
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestClientDownloads(t *testing.T) {
	dir := t.TempDir()
	t.Setenv("P2PREMOTE_DOWNLOAD_DIR", dir)
	m, err := openManagedService(filepath.Join(t.TempDir(), "accounts.db"), false)
	if err != nil {
		t.Fatal(err)
	}
	defer m.close()
	mux := m.routes()
	var token string
	login := func(web bool) *accountSession {
		t.Helper()
		value, session, err := m.issueSession(testAccount(t, "owner", "Test"), web)
		if err != nil {
			t.Fatal(err)
		}
		token = value
		return session
	}
	put := func(name, data string) {
		t.Helper()
		if err := os.WriteFile(filepath.Join(dir, name), []byte(data), 0644); err != nil {
			t.Fatal(err)
		}
	}
	request := func(method, path, byteRange string, status int) *httptest.ResponseRecorder {
		t.Helper()
		req := httptest.NewRequest(method, path, nil)
		if token != "" {
			req.AddCookie(&http.Cookie{Name: webSessionCookie, Value: token})
		}
		if byteRange != "" {
			req.Header.Set("Range", byteRange)
		}
		w := httptest.NewRecorder()
		mux.ServeHTTP(w, req)
		if w.Code != status {
			t.Fatalf("%s %s: got %d, want %d", method, path, w.Code, status)
		}
		return w
	}
	page := func() string { return request("GET", "/", "", 200).Body.String() }
	put("VERSION", "1.2.3\n")
	put("p2premote-1.2.3-windows-x64-setup.exe", "windows")
	withoutDownloads := page()
	if strings.Contains(withoutDownloads, "/downloads/") {
		t.Fatal("incomplete release advertised")
	}
	for _, want := range []string{`href="/web-account.css"`, `class="portal-art"`, `id="web-login"`, `id="web-device-row"`, `id="web-connect-machine"`} {
		if !strings.Contains(withoutDownloads, want) {
			t.Errorf("account page without downloads missing %s", want)
		}
	}
	css := request("GET", "/web-account.css", "", 200)
	if !strings.HasPrefix(css.Header().Get("Content-Type"), "text/css") || !strings.Contains(css.Body.String(), ".account-panel") {
		t.Fatal("missing account stylesheet")
	}
	const links = "/api/v2/web/downloads"
	login(true)
	request("GET", links, "", 204)
	request("GET", "/downloads/windows", "", 404)
	put("p2premote-1.2.3-linux-x64.tar.gz", "linux")
	token = ""
	guest := page()
	for _, hidden := range []string{"/downloads/", "下载客户端", "v1.2.3"} {
		if strings.Contains(guest, hidden) {
			t.Errorf("login page contains %s", hidden)
		}
	}
	denied := func() {
		t.Helper()
		request("GET", links, "", 401)
		for platform := range clientInstallers {
			path := "/downloads/" + platform
			request("GET", path, "", 401)
			request("HEAD", path, "", 401)
			request("GET", path, "bytes=1-3", 401)
		}
	}
	denied()
	login(false) // A native client token cannot act as a web session.
	denied()
	login(true).cancel()
	denied()
	login(true)
	body := request("GET", links, "", 200).Body.String()
	for _, want := range []string{"v1.2.3", `href="/downloads/windows"`, `href="/downloads/linux"`} {
		if !strings.Contains(body, want) {
			t.Errorf("download panel missing %s", want)
		}
	}
	for platform, suffix := range map[string]string{"windows": "windows-x64-setup.exe", "linux": "linux-x64.tar.gz"} {
		path := "/downloads/" + platform
		w := request("GET", path, "", 200)
		if !strings.Contains(w.Header().Get("Cache-Control"), "no-store") {
			t.Errorf("cacheable installer for %s", platform)
		}
		if w.Body.String() != platform || w.Header().Get("Content-Disposition") != `attachment; filename="p2premote-1.2.3-`+suffix+`"` {
			t.Fatalf("wrong package or filename for %s", platform)
		}
		if request("HEAD", path, "", 200).Body.Len() != 0 || request("GET", path, "bytes=1-3", 206).Body.String() != platform[1:4] {
			t.Fatalf("HEAD or resume failed for %s", platform)
		}
		request("POST", path, "", 405)
	}
	put("private.txt", "private")
	request("GET", "/downloads/private.txt", "", 404)
	request("GET", "/downloads/", "", 404)
	request("POST", "/api/v2/web/logout", "", 204)
	denied() // Replaying the old cookie after logout must fail.
	login(true)
	put("VERSION", "../private")
	request("GET", "/downloads/linux", "", 404)
	request("GET", links, "", 204)
}
