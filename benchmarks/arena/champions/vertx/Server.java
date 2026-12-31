import io.vertx.core.Vertx;
import io.vertx.core.VertxOptions;
import io.vertx.core.http.HttpServerOptions;
import io.vertx.core.json.JsonObject;

class Server {
    public static void main(String[] args) {
        Vertx v = Vertx.vertx(new VertxOptions().setEventLoopPoolSize(2));
        for (int i=0; i<2; i++) {
            v.createHttpServer(new HttpServerOptions().setTcpNoDelay(true)).requestHandler(req -> {
                var r = req.response();
                switch (req.path()) {
                    case "/plaintext" -> r.putHeader("Content-Type", "text/plain").end("Hello, World!");
                    case "/json" -> r.putHeader("Content-Type", "application/json")
                        .end(new JsonObject().put("message","Hello, World!").encodeToBuffer());
                    default -> r.setStatusCode(404).end();
                }
            }).listen(Integer.parseInt(System.getenv("PORT")), "127.0.0.1");
        }
    }
}
