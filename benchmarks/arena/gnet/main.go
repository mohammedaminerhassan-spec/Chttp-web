package main

import (
	"bytes"
	"os"
	"runtime"
	"strconv"

	"github.com/panjf2000/gnet/v2"
)

var (
	respPlain = []byte("HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: 13\r\n\r\nHello, World!")
	respJSON  = []byte("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 27\r\n\r\n{\"message\":\"Hello, World!\"}")
	resp404   = []byte("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
	hdrEnd    = []byte("\r\n\r\n")
)

type httpServer struct {
	gnet.BuiltinEventEngine
}

func (s *httpServer) OnTraffic(c gnet.Conn) gnet.Action {
	buf, err := c.Peek(-1)
	if err != nil || len(buf) == 0 {
		return gnet.None
	}
	var out []byte
	consumed := 0
	for consumed < len(buf) {
		idx := bytes.Index(buf[consumed:], hdrEnd)
		if idx < 0 {
			break
		}
		req := buf[consumed : consumed+idx]
		consumed += idx + 4
		if bytes.HasPrefix(req, []byte("GET /plaintext ")) {
			out = append(out, respPlain...)
		} else if bytes.HasPrefix(req, []byte("GET /json ")) {
			out = append(out, respJSON...)
		} else {
			out = append(out, resp404...)
		}
	}
	if consumed > 0 {
		_, _ = c.Discard(consumed)
		_, _ = c.Write(out)
	}
	return gnet.None
}

func main() {
	port := os.Getenv("PORT")
	if port == "" {
		port = "8080"
	}
	threads := runtime.NumCPU()
	if t, err := strconv.Atoi(os.Getenv("THREADS")); err == nil && t > 0 {
		threads = t
	}
	if err := gnet.Run(&httpServer{}, "tcp://127.0.0.1:"+port,
		gnet.WithMulticore(true),
		gnet.WithNumEventLoop(threads),
		gnet.WithReusePort(true),
		gnet.WithTCPNoDelay(gnet.TCPNoDelay),
	); err != nil {
		panic(err)
	}
}
