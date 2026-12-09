package main

import (
	"crypto/sha256"
	"embed"
	"encoding/hex"
	"net/http"
	"strings"
)

//go:embed cmd/minirtcsignal/web/* web_account.html
var machineWeb embed.FS

const machineWebDir = "cmd/minirtcsignal/web/"

var (
	machineViewerJS, _   = machineWeb.ReadFile(machineWebDir + "viewer.js")
	machineViewerDigest  = sha256.Sum256(machineViewerJS)
	machineViewerVersion = hex.EncodeToString(machineViewerDigest[:6])
)

func registerAccountWeb(mux *http.ServeMux) {
	index, _ := machineWeb.ReadFile(machineWebDir + "index.html")
	form, _ := machineWeb.ReadFile("web_account.html")
	viewerURL := "/viewer-" + machineViewerVersion + ".js"
	head, entry, _ := strings.Cut(string(index), `        <form id="connect">`)
	_, tail, _ := strings.Cut(entry, `</form>`)
	page := strings.NewReplacer(
		"局域网主控", "公网主控",
		`<script src="/viewer.js" defer></script>`, `<meta name="p2premote-account" content="1">
    <script src="/clipboard-sync.js" defer></script>
    <script src="/file-clipboard.js" defer></script>
    <script src="`+viewerURL+`" data-revision="`+machineViewerVersion+`" defer></script>
    <script src="/web-account.js" defer></script>`,
	).Replace(head) + string(form) + tail
	serve := func(contentType, body string) http.HandlerFunc {
		return func(w http.ResponseWriter, _ *http.Request) {
			w.Header().Set("Content-Type", contentType)
			w.Header().Set("Cache-Control", "no-store")
			w.Header().Set("X-Content-Type-Options", "nosniff")
			w.Header().Set("Referrer-Policy", "no-referrer")
			w.Header().Set("Content-Security-Policy", "default-src 'none'; script-src 'self'; style-src 'self'; img-src data:; connect-src 'self'; media-src 'self' blob:; base-uri 'none'; frame-ancestors 'none'; form-action 'self'")
			_, _ = w.Write([]byte(body))
		}
	}
	mux.HandleFunc("GET /{$}", serve("text/html; charset=utf-8", page))
	viewer := serve("text/javascript; charset=utf-8", string(machineViewerJS))
	mux.HandleFunc("GET "+viewerURL, viewer)
	mux.HandleFunc("GET /viewer.js", viewer)
	for _, asset := range []string{"clipboard-sync.js", "file-clipboard.js", "web-account.js", "viewer.css"} {
		content, _ := machineWeb.ReadFile(machineWebDir + asset)
		contentType := "text/javascript; charset=utf-8"
		if strings.HasSuffix(asset, ".css") {
			contentType = "text/css; charset=utf-8"
		}
		mux.HandleFunc("GET /"+asset, serve(contentType, string(content)))
	}
}
