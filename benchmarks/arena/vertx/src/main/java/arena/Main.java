package arena;

import io.vertx.core.AbstractVerticle;
import io.vertx.core.DeploymentOptions;
import io.vertx.core.Vertx;
import io.vertx.core.VertxOptions;
import io.vertx.core.buffer.Buffer;
import io.vertx.core.http.HttpServerOptions;
import io.vertx.core.json.JsonObject;

public class Main extends AbstractVerticle {
    private static final Buffer PLAIN = Buffer.buffer("Hello, World!");
    private static final CharSequence CT_PLAIN = "text/plain; charset=utf-8";
    private static final CharSequence CT_JSON = "application/json";

    @Override
    public void start() {
        int port = Integer.parseInt(System.getenv().getOrDefault("PORT", "8080"));
        HttpServerOptions opts = new HttpServerOptions()
                .setHost("127.0.0.1")
                .setPort(port)
                .setReusePort(true)
                .setTcpNoDelay(true)
                .setAcceptBacklog(4096);

        vertx.createHttpServer(opts).requestHandler(req -> {
            String path = req.path();
            if ("/plaintext".equals(path)) {
                req.response()
                        .putHeader("content-type", CT_PLAIN)
                        .end(PLAIN);
            } else if ("/json".equals(path)) {
                req.response()
                        .putHeader("content-type", CT_JSON)
                        .end(new JsonObject().put("message", "Hello, World!").toBuffer());
            } else {
                req.response().setStatusCode(404).end();
            }
        }).listen();
    }

    public static void main(String[] args) {
        int threads = Runtime.getRuntime().availableProcessors();
        String tenv = System.getenv("THREADS");
        if (tenv != null && !tenv.isBlank()) {
            try {
                int tv = Integer.parseInt(tenv);
                if (tv > 0) threads = tv;
            } catch (NumberFormatException ignored) {}
        }
        Vertx vertx = Vertx.vertx(new VertxOptions()
                .setEventLoopPoolSize(threads)
                .setPreferNativeTransport(true));
        vertx.deployVerticle(Main.class.getName(),
                new DeploymentOptions().setInstances(threads));
    }
}
