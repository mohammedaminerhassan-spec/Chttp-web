use compio::buf::BufResult;
use compio::io::{AsyncRead, AsyncWriteExt};
use compio::net::{TcpListener, TcpStream};
use compio::runtime::Runtime;
use std::net::SocketAddr;
use std::thread;

const PLAIN_RESP: &[u8] =
    b"HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: 13\r\n\r\nHello, World!";
const JSON_RESP: &[u8] =
    b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 27\r\n\r\n{\"message\":\"Hello, World!\"}";

async fn handle(mut stream: TcpStream) {
    let mut read_buf = vec![0u8; 16384];
    let mut acc = Vec::with_capacity(16384);
    let mut out = Vec::with_capacity(32768);

    loop {
        let BufResult(res, ret_buf) = stream.read(read_buf).await;
        read_buf = ret_buf;
        let n = match res {
            Ok(0) | Err(_) => return,
            Ok(n) => n,
        };
        acc.extend_from_slice(&read_buf[..n]);

        out.clear();
        let mut off = 0usize;
        while let Some(pos) = acc[off..].windows(4).position(|w| w == b"\r\n\r\n") {
            let req = &acc[off..off + pos + 4];
            if req.starts_with(b"GET /json ") {
                out.extend_from_slice(JSON_RESP);
            } else {
                out.extend_from_slice(PLAIN_RESP);
            }
            off += pos + 4;
        }
        if off > 0 {
            if off < acc.len() {
                acc.drain(..off);
            } else {
                acc.clear();
            }
            if !out.is_empty() {
                let BufResult(wr, ret_out) = stream.write_all(out).await;
                out = ret_out;
                if wr.is_err() {
                    return;
                }
            }
        }
    }
}

fn main() {
    let port: u16 = std::env::var("PORT").ok().and_then(|v| v.parse().ok()).unwrap_or(8080);
    let threads: usize = std::env::var("THREADS").ok().and_then(|v| v.parse().ok()).unwrap_or(4);
    let addr: SocketAddr = format!("127.0.0.1:{}", port).parse().unwrap();

    if threads <= 1 {
        let rt = Runtime::new().expect("compio runtime");
        rt.block_on(async move {
            let listener = TcpListener::bind(addr).await.expect("bind");
            loop {
                if let Ok((stream, _)) = listener.accept().await {
                    compio::runtime::spawn(handle(stream)).detach();
                }
            }
        });
        return;
    }

    // Bind once and accept in a single runtime or per-thread with SO_REUSEPORT via Runtime
    let rt = Runtime::new().expect("compio runtime");
    rt.block_on(async move {
        let listener = TcpListener::bind(addr).await.expect("bind");
        loop {
            if let Ok((stream, _)) = listener.accept().await {
                compio::runtime::spawn(handle(stream)).detach();
            }
        }
    });
}
