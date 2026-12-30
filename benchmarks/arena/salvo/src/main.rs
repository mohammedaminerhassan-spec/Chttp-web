use salvo::prelude::*;

#[handler]
async fn plaintext(res: &mut Response) {
    res.headers_mut().insert(
        "content-type",
        "text/plain; charset=utf-8".parse().unwrap(),
    );
    res.write_body("Hello, World!").ok();
}

#[handler]
async fn json(res: &mut Response) {
    res.headers_mut().insert(
        "content-type",
        "application/json".parse().unwrap(),
    );
    res.write_body(r#"{"message":"Hello, World!"}"#).ok();
}

#[tokio::main]
async fn main() {
    let port = std::env::var("PORT").unwrap_or_else(|_| "8080".into());
    let addr = format!("127.0.0.1:{}", port);
    let router = Router::new()
        .push(Router::with_path("plaintext").get(plaintext))
        .push(Router::with_path("json").get(json));
    let acceptor = TcpListener::new(addr).bind().await;
    Server::new(acceptor).serve(router).await;
}
