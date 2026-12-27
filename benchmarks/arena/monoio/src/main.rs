use monoio::io::{AsyncReadRent, AsyncWriteRentExt};
use monoio::net::{ListenerOpts, TcpListener, TcpStream};
use serde::Serialize;

#[derive(Serialize)]
struct Message<'a> {
    message: &'a str,
}

const RESP_PLAIN: &[u8] = b"HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: 13\r\n\r\nHello, World!";
const RESP_JSON_HDR: &[u8] = b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 27\r\n\r\n";
const RESP_404: &[u8] = b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";

fn find_hdr_end(buf: &[u8]) -> Option<usize> {
    buf.windows(4).position(|w| w == b"\r\n\r\n")
}

async fn handle_conn(mut stream: TcpStream) {
    let mut rbuf = vec![0u8; 8192];
    let mut pending: Vec<u8> = Vec::with_capacity(8192);
    let mut out: Vec<u8> = Vec::with_capacity(4096);
    loop {
        let (res, b) = stream.read(rbuf).await;
        rbuf = b;
        let n = match res {
            Ok(0) | Err(_) => return,
            Ok(n) => n,
        };
        pending.extend_from_slice(&rbuf[..n]);
        out.clear();
        let mut consumed = 0;
        while let Some(pos) = find_hdr_end(&pending[consumed..]) {
            let req = &pending[consumed..consumed + pos];
            consumed += pos + 4;
            if req.starts_with(b"GET /plaintext ") {
                out.extend_from_slice(RESP_PLAIN);
            } else if req.starts_with(b"GET /json ") {
                let body = serde_json::to_vec(&Message {
                    message: "Hello, World!",
                })
                .unwrap();
                out.extend_from_slice(RESP_JSON_HDR);
                out.extend_from_slice(&body);
            } else {
                out.extend_from_slice(RESP_404);
            }
        }
        if consumed > 0 {
            pending.drain(..consumed);
            let (wr, o) = stream.write_all(out).await;
            out = o;
            if wr.is_err() {
                return;
            }
        }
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

    let mut handles = Vec::with_capacity(threads);
    for _ in 0..threads {
        handles.push(std::thread::spawn(move || {
            let mut rt = monoio::RuntimeBuilder::<monoio::IoUringDriver>::new()
                .build()
                .expect("failed to build monoio runtime");
            rt.block_on(async move {
                let opts = ListenerOpts::new().reuse_port(true).backlog(4096);
                let listener = TcpListener::bind_with_config(("127.0.0.1", port), &opts)
                    .expect("failed to bind");
                loop {
                    if let Ok((stream, _)) = listener.accept().await {
                        let _ = stream.set_nodelay(true);
                        monoio::spawn(handle_conn(stream));
                    }
                }
            });
        }));
    }
    for h in handles {
        let _ = h.join();
    }
}
