package main

import (
	"bytes"
	"os"
	"runtime"
	"strconv"

	"github.com/tidwall/evio"
)

var (
	respPlain = []byte("HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: 13\r\n\r\nHello, World!")
	respJSON  = []byte("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 27\r\n\r\n{\"message\":\"Hello, World!\"}")
	resp404   = []byte("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
	hdrEnd    = []byte("\r\n\r\n")
)

func main() {
	port := os.Getenv("PORT")
	if port == "" {
		port = "8080"
	}
	threads := runtime.NumCPU()
	if t, err := strconv.Atoi(os.Getenv("THREADS")); err == nil && t > 0 {
		threads = t
	}

	var events evio.Events
	events.NumLoops = threads
	events.Serving = func(srv evio.Server) (action evio.Action) {
		return
	}
	events.Opened = func(c evio.Conn) (out []byte, opts evio.Options, action evio.Action) {
		opts.ReuseInputBuffer = true
		opts.TCPKeepAlive = 0
		return
	}
	events.Data = func(c evio.Conn, in []byte) (out []byte, action evio.Action) {
		data := in
		if prev, ok := c.Context().([]byte); ok && len(prev) > 0 {
			data = append(prev, in...)
		}
		consumed := 0
		for consumed < len(data) {
			idx := bytes.Index(data[consumed:], hdrEnd)
			if idx < 0 {
				break
			}
			req := data[consumed : consumed+idx]
			consumed += idx + 4
			if bytes.HasPrefix(req, []byte("GET /plaintext ")) {
				out = append(out, respPlain...)
			} else if bytes.HasPrefix(req, []byte("GET /json ")) {
				out = append(out, respJSON...)
			} else {
				out = append(out, resp404...)
			}
		}
		if consumed < len(data) {
			rem := make([]byte, len(data)-consumed)
			copy(rem, data[consumed:])
			c.SetContext(rem)
		} else {
			c.SetContext(nil)
		}
		return
	}

	if err := evio.Serve(events, "tcp://127.0.0.1:"+port+"?reuseport=true"); err != nil {
		panic(err)
	}
}
