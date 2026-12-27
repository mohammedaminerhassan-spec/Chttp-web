import std/[asyncdispatch, options, os, strutils]
import httpbeast

var port = Port(8080)
if existsEnv("PORT"):
  port = Port(parseInt(getEnv("PORT")))

proc onRequest(req: Request): Future[void] {.async, gcsafe.} =
  if req.httpMethod == some(HttpGet):
    case req.path.get("")
    of "/plaintext":
      req.send(Http200, "Hello, World!", "Content-Type: text/plain; charset=utf-8")
      return
    of "/json":
      req.send(Http200, "{\"message\":\"Hello, World!\"}", "Content-Type: application/json")
      return
    else:
      discard
  req.send(Http404, "Not Found", "Content-Type: text/plain")

run(onRequest, initSettings(port = port, bindAddr = "127.0.0.1"))
