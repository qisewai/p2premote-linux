package main

import (
	"embed"
	"io/fs"
	"net/http"
)

//go:embed web/index.html web/viewer.css web/viewer.js
var webAssets embed.FS

func serveBrowser(mux *http.ServeMux, address string) {
	assets, err := fs.Sub(webAssets, "web")
	if err != nil {
		panic(err)
	}
	files := http.FileServer(http.FS(assets))
	policy := "default-src 'self'; connect-src 'self' ws://" + address +
		"; object-src 'none'; frame-ancestors 'none'; base-uri 'none'"
	serve := func(w http.ResponseWriter, r *http.Request) {
		if r.TLS != nil {
			http.NotFound(w, r)
			return
		}
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		w.Header().Set("Content-Security-Policy", policy)
		files.ServeHTTP(w, r)
	}
	for _, path := range []string{"GET /{$}", "GET /viewer.css", "GET /viewer.js"} {
		mux.HandleFunc(path, serve)
	}
}
