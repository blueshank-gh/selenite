package main

import (
	"fmt"
	"log"
	"os"
	"sync/atomic"

	"github.com/valyala/fasthttp"
)

var counter atomic.Uint64

func handler(ctx *fasthttp.RequestCtx) {
	ctx.Response.Header.SetContentType("text/html; charset=utf-8")
	n := counter.Add(1) - 1
	fmt.Fprintf(ctx, "Hello World! (request number: %d)", n)
}

func main() {
	addr := "127.0.0.1:" + os.Getenv("PORT")
	log.Printf("listening go-fasthttp port=%s", os.Getenv("PORT"))
	if err := fasthttp.ListenAndServeTLS(addr, os.Getenv("TLS_CERT"), os.Getenv("TLS_KEY"), handler); err != nil {
		log.Fatal(err)
	}
}
