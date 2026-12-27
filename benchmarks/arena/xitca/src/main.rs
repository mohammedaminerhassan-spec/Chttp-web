use serde::Serialize;
use xitca_web::{
    handler::handler_service,
    http::{header::CONTENT_TYPE, WebResponse},
    route::get,
    App, HttpServer,
};

#[derive(Serialize)]
struct Message<'a> {
    message: &'a str,
}

async fn plaintext() -> WebResponse {
    WebResponse::builder()
        .header(CONTENT_TYPE, "text/plain; charset=utf-8")
        .body("Hello, World!".into())
        .unwrap()
}

async fn json_endpoint() -> WebResponse {
    let body = serde_json::to_vec(&Message {
        message: "Hello, World!",
    })
    .unwrap();
    WebResponse::builder()
        .header(CONTENT_TYPE, "application/json")
        .body(body.into())
        .unwrap()
}

fn main() -> std::io::Result<()> {
    let threads = std::env::var("THREADS")
        .ok()
        .and_then(|v| v.parse::<usize>().ok())
        .unwrap_or_else(|| {
            std::thread::available_parallelism()
                .map(|n| n.get())
                .unwrap_or(1)
        });
    let port: u16 = std::env::var("PORT")
        .ok()
        .and_then(|v| v.parse().ok())
        .unwrap_or(8080);

    HttpServer::new(|| {
        App::new()
            .at("/plaintext", get(handler_service(plaintext)))
            .at("/json", get(handler_service(json_endpoint)))
            .finish()
    })
    .worker_threads(threads)
    .backlog(4096)
    .bind(("127.0.0.1", port))?
    .run()
    .wait()
}
