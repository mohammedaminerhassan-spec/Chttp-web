const port = Number(process.env.PORT || 8080);

Bun.serve({
  hostname: "127.0.0.1",
  port,
  reusePort: true,
  fetch(req) {
    const url = req.url;
    if (url.endsWith("/plaintext")) {
      return new Response("Hello, World!", {
        headers: { "content-type": "text/plain; charset=utf-8" },
      });
    }
    if (url.endsWith("/json")) {
      return Response.json({ message: "Hello, World!" });
    }
    return new Response("Not Found", { status: 404 });
  },
});
