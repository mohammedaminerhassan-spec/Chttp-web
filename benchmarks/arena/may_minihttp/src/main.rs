use may_minihttp::{HttpServer, HttpService, Request, Response};
use serde::Serialize;
use std::io;

#[derive(Serialize)]
struct Message<'a> {
    message: &'a str,
}

#[derive(Clone)]
struct ArenaService;

impl HttpService for ArenaService {
    fn call(&mut self, req: Request, rsp: &mut Response) -> io::Result<()> {
        match req.path() {
            "/plaintext" => {
                rsp.header("Content-Type: text/plain; charset=utf-8");
                rsp.body("Hello, World!");
            }
            "/json" => {
                let body = serde_json::to_vec(&Message {
                    message: "Hello, World!",
                })
                .unwrap();
                rsp.header("Content-Type: application/json");
                rsp.body_vec(body);
            }
            _ => {
                rsp.status_code(404, "Not Found");
            }
        }
        Ok(())
    }
}

fn main() {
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

    may::config().set_workers(threads);
    let server = HttpServer(ArenaService)
        .start(("127.0.0.1", port))
        .expect("failed to start may_minihttp server");
    server.join().unwrap();
}
