package main

import (
	"encoding/json"
	"os"
	"runtime"
	"strconv"

	"github.com/valyala/fasthttp"
)

type message struct {
	Message string `json:"message"`
}

func main() {
	port := os.Getenv("PORT")
	if port == "" {
		port = "8080"
	}
	if t, err := strconv.Atoi(os.Getenv("THREADS")); err == nil && t > 0 {
		runtime.GOMAXPROCS(t)
	}

	plainBody := []byte("Hello, World!")
	handler := func(ctx *fasthttp.RequestCtx) {
		switch string(ctx.Path()) {
		case "/plaintext":
			ctx.SetContentType("text/plain; charset=utf-8")
			ctx.SetBody(plainBody)
		case "/json":
			ctx.SetContentType("application/json")
			b, _ := json.Marshal(message{Message: "Hello, World!"})
			ctx.SetBody(b)
		default:
			ctx.SetStatusCode(fasthttp.StatusNotFound)
		}
	}

	srv := &fasthttp.Server{
		Handler:            handler,
		NoDefaultServerHeader: true,
		ReduceMemoryUsage:  false,
	}
	if err := srv.ListenAndServe("127.0.0.1:" + port); err != nil {
		panic(err)
	}
}
