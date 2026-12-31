use ntex::web;
#[derive(serde::Serialize)]
struct Message { message: &'static str }
#[ntex::main]
async fn main() -> std::io::Result<()> {
    let addr = format!("127.0.0.1:{}",std::env::var("PORT").unwrap());
    web::HttpServer::new(|| {
        web::App::new()
            .route("/plaintext",web::get().to(|| async {
                web::HttpResponse::Ok().content_type("text/plain").body("Hello, World!")
            }))
            .route("/json",web::get().to(|| async {
                let body = serde_json::to_string(&Message{message:"Hello, World!"}).unwrap();
                web::HttpResponse::Ok().content_type("application/json").body(body)
            }))
    }).workers(2).bind(addr)?.run().await
}
