package main

import (
	"crypto/tls"
	"fmt"
	"log"
	"net/http"
	"os"
	"sync/atomic"
)

func main() {
	var n atomic.Uint64
	mux := http.NewServeMux()
	mux.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		fmt.Fprintf(w, "Hello World! (request number: %d)", n.Add(1)-1)
	})
	port := os.Getenv("PORT")
	server := &http.Server{
		Addr:         "127.0.0.1:" + port,
		Handler:      mux,
		TLSNextProto: make(map[string]func(*http.Server, *tls.Conn, http.Handler)),
	}
	log.Printf("listening go-nethttp port=%s", port)
	if err := server.ListenAndServeTLS(os.Getenv("TLS_CERT"), os.Getenv("TLS_KEY")); err != nil {
		log.Fatal(err)
	}
}
