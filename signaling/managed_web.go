package main

import (
	"crypto/sha256"
	"embed"
	"encoding/hex"
	"html/template"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"
)

//go:embed cmd/minirtcsignal/web/* web_account.html web_account.css web_landscape.svg
var machineWeb embed.FS

const machineWebDir = "cmd/minirtcsignal/web/"

var (
	machineViewerJS, _   = machineWeb.ReadFile(machineWebDir + "viewer.js")
	machineViewerDigest  = sha256.Sum256(machineViewerJS)
	machineViewerVersion = hex.EncodeToString(machineViewerDigest[:6])
	clientVersionPattern = regexp.MustCompile(`^[0-9]+\.[0-9]+\.[0-9]+$`)
)

// Only expose the two installer names, never the contents of the directory.
var clientInstallers = map[string]string{
	"windows": "windows-x64-setup.exe",
	"linux":   "linux-x64.tar.gz",
}

func clientVersion(dir string) string {
	if dir == "" {
		return ""
	}
	data, err := os.ReadFile(filepath.Join(dir, "VERSION"))
	version := strings.TrimSpace(string(data))
	if err != nil || !clientVersionPattern.MatchString(version) {
		return ""
	}
	for _, suffix := range clientInstallers {
		info, err := os.Lstat(filepath.Join(dir, "p2premote-"+version+"-"+suffix))
		if err != nil || !info.Mode().IsRegular() || info.Size() == 0 {
			return ""
		}
	}
	return version
}

func (m *managedService) registerClientDownloads(mux *http.ServeMux, dir string, page *template.Template) {
	// Check the web session before looking up the release, including for HEAD,
	// conditional requests and byte ranges handled by ServeContent.
	authorized := func(next func(http.ResponseWriter, *http.Request, string)) http.HandlerFunc {
		return func(w http.ResponseWriter, r *http.Request) {
			w.Header().Set("Cache-Control", "private, no-store")
			w.Header().Set("X-Content-Type-Options", "nosniff")
			if m.authenticateWeb(r) == nil {
				accountError(w, http.StatusUnauthorized, "请先登录后再下载客户端")
				return
			}
			next(w, r, clientVersion(dir))
		}
	}
	mux.HandleFunc("GET /api/v2/web/downloads", authorized(func(w http.ResponseWriter, _ *http.Request, version string) {
		if version == "" {
			w.WriteHeader(http.StatusNoContent)
			return
		}
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		_ = page.ExecuteTemplate(w, "downloads", version)
	}))
	if dir == "" {
		return
	}
	for platform, suffix := range clientInstallers {
		mux.HandleFunc("GET /downloads/"+platform, authorized(func(w http.ResponseWriter, r *http.Request, version string) {
			if version == "" {
				http.NotFound(w, r)
				return
			}
			name := "p2premote-" + version + "-" + suffix
			f, err := os.Open(filepath.Join(dir, name))
			if err != nil {
				http.NotFound(w, r)
				return
			}
			defer f.Close()
			w.Header().Set("Content-Type", "application/octet-stream")
			w.Header().Set("Content-Disposition", `attachment; filename="`+name+`"`)
			w.Header().Set("ETag", `"`+name+`"`)
			http.ServeContent(w, r, name, time.Time{}, f)
		}))
	}
}

func (m *managedService) registerAccountWeb(mux *http.ServeMux) {
	index, _ := machineWeb.ReadFile(machineWebDir + "index.html")
	form, _ := machineWeb.ReadFile("web_account.html")
	viewerURL := "/viewer-" + machineViewerVersion + ".js"
	head, entry, _ := strings.Cut(string(index), `        <form id="connect">`)
	_, tail, _ := strings.Cut(entry, `</form>`)
	page := strings.NewReplacer(
		"局域网主控", "公网主控",
		`<script src="/viewer.js" defer></script>`, `<meta name="p2premote-account" content="1">
    <link rel="stylesheet" href="/web-account.css">
    <script src="/clipboard-sync.js" defer></script>
    <script src="/file-clipboard.js" defer></script>
    <script src="`+viewerURL+`" data-revision="`+machineViewerVersion+`" defer></script>
    <script src="/web-account.js" defer></script>`,
	).Replace(head) + string(form) + tail
	headers := func(w http.ResponseWriter, contentType string) {
		w.Header().Set("Content-Type", contentType)
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		w.Header().Set("Referrer-Policy", "no-referrer")
		w.Header().Set("Content-Security-Policy", "default-src 'none'; script-src 'self'; style-src 'self'; img-src data:; connect-src 'self'; media-src 'self' blob:; base-uri 'none'; frame-ancestors 'none'; form-action 'self'")
	}
	serve := func(contentType, body string) http.HandlerFunc {
		return func(w http.ResponseWriter, _ *http.Request) {
			headers(w, contentType)
			_, _ = w.Write([]byte(body))
		}
	}
	home := template.Must(template.New("home").Parse(page))
	template.Must(home.ParseFS(machineWeb, "web_landscape.svg"))
	m.registerClientDownloads(mux, os.Getenv("P2PREMOTE_DOWNLOAD_DIR"), home)
	mux.HandleFunc("GET /{$}", func(w http.ResponseWriter, _ *http.Request) {
		headers(w, "text/html; charset=utf-8")
		_ = home.Execute(w, nil)
	})
	viewer := serve("text/javascript; charset=utf-8", string(machineViewerJS))
	mux.HandleFunc("GET "+viewerURL, viewer)
	mux.HandleFunc("GET /viewer.js", viewer)
	accountCSS, _ := machineWeb.ReadFile("web_account.css")
	mux.HandleFunc("GET /web-account.css", serve("text/css; charset=utf-8", string(accountCSS)))
	for _, asset := range []string{"clipboard-sync.js", "file-clipboard.js", "web-account.js", "viewer.css"} {
		content, _ := machineWeb.ReadFile(machineWebDir + asset)
		contentType := "text/javascript; charset=utf-8"
		if strings.HasSuffix(asset, ".css") {
			contentType = "text/css; charset=utf-8"
		}
		mux.HandleFunc("GET /"+asset, serve(contentType, string(content)))
	}
}
