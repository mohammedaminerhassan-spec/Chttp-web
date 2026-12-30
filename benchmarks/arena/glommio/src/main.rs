use futures_lite::{AsyncReadExt, AsyncWriteExt};
use glommio::net::TcpListener;
use glommio::{LocalExecutorBuilder, Placement};
use std::net::SocketAddr;
use std::thread;

const PLAIN: &[u8] =
    b"HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: 13\r\n\r\nHello, World!";
const JSON: &[u8] =
    b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 27\r\n\r\n{\"message\":\"Hello, World!\"}";

fn main() {
    let port: u16 = std::env::var("PORT").ok().and_then(|v| v.parse().ok()).unwrap_or(8080);
    let threads: usize = std::env::var("THREADS").ok().and_then(|v| v.parse().ok()).unwrap_or(4);
    let addr: SocketAddr = format!("127.0.0.1:{}", port).parse().unwrap();

    let mut handles = Vec::with_capacity(threads);
    for _ in 0..threads {
        handles.push(thread::spawn(move || {
            let ex = LocalExecutorBuilder::new(Placement::Unbound).make().unwrap();
            ex.run(async move {
                let listener = TcpListener::bind(addr).unwrap();
                loop {
                    let mut stream = match listener.accept().await {
                        Ok(s) => s,
                        Err(_) => continue,
                    };
                    let _ = stream.set_nodelay(true);
                    glommio::spawn_local(async move {
                        let mut buf = [0u8; 8192];
                        let mut out = Vec::with_capacity(8192);
                        let mut used = 0usize;
                        loop {
                            let n = match stream.read(&mut buf[used..]).await {
                                Ok(0) | Err(_) => return,
                                Ok(n) => n,
                            };
                            used += n;
                            out.clear();
                            let mut off = 0usize;
                            while let Some(pos) = buf[off..used].windows(4).position(|w| w == b"\r\n\r\n") {
                                let req = &buf[off..off + pos + 4];
                                if req.starts_with(b"GET /json ") {
                                    out.extend_from_slice(JSON);
                                } else {
                                    out.extend_from_slice(PLAIN);
                                }
                                off += pos + 4;
                            }
                            if off > 0 {
                                if off < used {
                                    buf.copy_within(off..used, 0);
                                    used -= off;
                                } else {
                                    used = 0;
                                }
                                if stream.write_all(&out).await.is_err() {
                                    return;
                                }
                            } else if used == buf.len() {
                                return;
                            }
                        }
                    })
                    .detach();
                }
            });
        }));
    }
    for h in handles {
        let _ = h.join();
    }
}
