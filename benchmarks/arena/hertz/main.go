package main

import (
	"context"
	"os"
	"runtime"
	"strconv"

	"github.com/cloudwego/hertz/pkg/app"
	"github.com/cloudwego/hertz/pkg/app/server"
	"github.com/cloudwego/hertz/pkg/common/hlog"
)

var (
	plainBody = []byte("Hello, World!")
	jsonBody  = []byte(`{"message":"Hello, World!"}`)
)

func main() {
	hlog.SetLevel(hlog.LevelFatal)
	port := os.Getenv("PORT")
	if port == "" {
		port = "8080"
	}
	if t, err := strconv.Atoi(os.Getenv("THREADS")); err == nil && t > 0 {
		runtime.GOMAXPROCS(t)
	}

	h := server.New(
		server.WithHostPorts("127.0.0.1:"+port),
		server.WithDisablePrintRoute(true),
		server.WithDisableDefaultDate(true),
	)
	h.GET("/plaintext", func(ctx context.Context, c *app.RequestContext) {
		c.SetContentType("text/plain; charset=utf-8")
		c.SetBody(plainBody)
	})
	h.GET("/json", func(ctx context.Context, c *app.RequestContext) {
		c.SetContentType("application/json")
		c.SetBody(jsonBody)
	})
	h.Spin()
}
