package main

import (
	"embed"
	"io/fs"
	"net/http"
)

// The Svelte UI, built with `npm run build` in ui/, is compiled into the
// binary so that dec406-web runs as a single file.
//
//go:embed all:ui/dist
var uiFiles embed.FS

func uiHandler() http.Handler {
	sub, err := fs.Sub(uiFiles, "ui/dist")
	if err != nil {
		panic(err)
	}
	return http.FileServer(http.FS(sub))
}
