const cluster = require("node:cluster");
const os = require("node:os");
const port = Number(process.env.PORT || 8080);
const threads = Number(process.env.THREADS || os.cpus().length || 1);

if (cluster.isPrimary && threads > 1) {
  for (let i = 0; i < threads; i++) cluster.fork();
} else {
  const fastify = require("fastify")({ logger: false });
  fastify.get("/plaintext", async (_req, reply) => {
    reply.type("text/plain; charset=utf-8").send("Hello, World!");
  });
  fastify.get("/json", async (_req, reply) => {
    reply.send({ message: "Hello, World!" });
  });
  fastify.listen({ port, host: "127.0.0.1", backlog: 4096 });
}
