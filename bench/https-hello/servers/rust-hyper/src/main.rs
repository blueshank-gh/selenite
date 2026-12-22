use std::fs::File;
use std::io::BufReader;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;

use bytes::Bytes;
use http_body_util::Full;
use hyper::body::Incoming;
use hyper::{Request, Response};
use hyper_util::rt::TokioIo;
use rustls_pemfile::{certs, private_key};
use tokio::net::TcpListener;
use tokio_rustls::rustls::ServerConfig;
use tokio_rustls::TlsAcceptor;

static COUNTER: AtomicU64 = AtomicU64::new(0);

async fn handle(_req: Request<Incoming>) -> Result<Response<Full<Bytes>>, hyper::Error> {
    let n = COUNTER.fetch_add(1, Ordering::Relaxed);
    let body = format!("Hello World! (request number: {})", n);
    let response = Response::builder()
        .status(200)
        .header("content-type", "text/html; charset=utf-8")
        .body(Full::new(Bytes::from(body)))
        .unwrap();
    Ok(response)
}

fn main() {
    let mut builder = tokio::runtime::Builder::new_multi_thread();
    builder.enable_all();
    if let Ok(workers) = std::env::var("TOKIO_WORKERS") {
        builder.worker_threads(workers.parse().unwrap());
    }
    builder.build().unwrap().block_on(serve());
}

async fn serve() {
    let cert_path = std::env::var("TLS_CERT").unwrap();
    let key_path = std::env::var("TLS_KEY").unwrap();
    let port = std::env::var("PORT").unwrap();

    let cert_file = File::open(cert_path).unwrap();
    let cert_chain: Vec<_> = certs(&mut BufReader::new(cert_file)).map(|r| r.unwrap()).collect();
    let key_file = File::open(key_path).unwrap();
    let key = private_key(&mut BufReader::new(key_file)).unwrap().unwrap();

    let mut config = ServerConfig::builder()
        .with_no_client_auth()
        .with_single_cert(cert_chain, key)
        .unwrap();
    config.alpn_protocols = vec![b"http/1.1".to_vec()];
    let acceptor = TlsAcceptor::from(Arc::new(config));

    let listener = TcpListener::bind(format!("127.0.0.1:{}", port)).await.unwrap();
    println!("listening rust-hyper port={}", port);
    loop {
        let (stream, _) = listener.accept().await.unwrap();
        let acceptor = acceptor.clone();
        tokio::spawn(async move {
            let tls = match acceptor.accept(stream).await {
                Ok(tls) => tls,
                Err(_) => return,
            };
            let service = hyper::service::service_fn(handle);
            let _ = hyper::server::conn::http1::Builder::new()
                .serve_connection(TokioIo::new(tls), service)
                .await;
        });
    }
}
