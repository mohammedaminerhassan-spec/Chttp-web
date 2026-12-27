use compio::buf::BufResult;
use compio::io::{AsyncRead, AsyncWriteExt};
use compio::net::{TcpListener, TcpStream};
use compio::runtime::Runtime;
use socket2::{Domain, Protocol, Socket, Type};
use std::net::SocketAddr;
use std::thread;

const PLAIN_RESP: &[u8] =
    b"HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: 13\r\n\r\nHello, World!";
const JSON_RESP: &[u8] =
    b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 27\r\n\r\n{\"message\":\"Hello, World!\"}";

fn create_listener(addr: SocketAddr) -> std::io::Result<std::net::TcpListener> {
    let sock = Socket::new(Domain::IPV4, Type::STREAM, Some(Protocol::TCP))?;
    sock.set_reuse_address(true)?;
    #[cfg(unix)]
    sock.set_reuse_port(true)?;
    sock.set_nonblocking(true)?;
    sock.bind(&addr.into())?;
    sock.listen(4096)?;
    Ok(sock.into())
}

async fn handle(mut stream: TcpStream) {
    let _ = stream.set_nodelay(true);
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

    let mut handles = Vec::with_capacity(threads);
    for _ in 0..threads {
        handles.push(thread::spawn(move || {
            let rt = Runtime::new().expect("compio runtime");
            rt.block_on(async move {
                let std_listener = create_listener(addr).expect("bind");
                let listener = TcpListener::from_std(std_listener).expect("listener");
                loop {
                    if let Ok((stream, _)) = listener.accept().await {
                        compio::runtime::spawn(handle(stream)).detach();
                    }
                }
            });
        }));
    }
    for h in handles {
        let _ = h.join();
    }
}
