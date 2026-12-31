use may_minihttp::{HttpServer, HttpService, Request, Response};
#[derive(Clone)]
struct App;
#[derive(serde::Serialize)]
struct Message {message: &'static str}
impl HttpService for App {
    fn call(&mut self, req: Request, res: &mut Response) -> std::io::Result<()> {
        match req.path() {
            "/plaintext" => res.header("Content-Type: text/plain").body("Hello, World!"),
            "/json" => res.header("Content-Type: application/json").body_vec(
                serde_json::to_vec(&Message{message:"Hello, World!"}).unwrap()),
            _ => res.status_code(404, "Not Found").body(""),
        }
        Ok(())
    }
}
fn main() {
    may::config().set_workers(2);
    let addr = format!("127.0.0.1:{}",std::env::var("PORT").unwrap());
    HttpServer(App).start(addr.as_str()).unwrap().join().unwrap();
}
