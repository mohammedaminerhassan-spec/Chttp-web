use axum::{routing::get, Json, Router};
#[derive(serde::Serialize)]
struct Message {message: &'static str}
#[tokio::main(worker_threads = 2)]
async fn main() {
    let app = Router::new()
        .route("/plaintext",get(|| async { "Hello, World!" }))
        .route("/json",get(|| async { Json(Message{message:"Hello, World!"}) }));
    let addr = format!("127.0.0.1:{}",std::env::var("PORT").unwrap());
    axum::serve(tokio::net::TcpListener::bind(addr).await.unwrap(), app).await.unwrap();
}
