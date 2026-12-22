use bytes::Bytes;
use http_body_util::Full;
use hyper::body::Incoming;
use hyper::{Request, Response};
use hyper_util::rt::TokioIo;
use rustls_pemfile::{certs, private_key};
use std::fs::File;
use std::io::BufReader;
use std::net::TcpListener;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use tokio::net::TcpStream;
use tokio::runtime::{Builder, Handle};
use tokio_rustls::rustls::ServerConfig;
use tokio_rustls::TlsAcceptor;

/// rust-hyper-shards benchmark for selenite comparison
/// credit: cryotheum

static COUNTER: AtomicU64 = AtomicU64::new(0);

fn main() {
	let cert_path = std::env::var("TLS_CERT").unwrap();
	let key_path = std::env::var("TLS_KEY").unwrap();
	let port = std::env::var("PORT").unwrap();
	let workers = match std::env::var("TOKIO_WORKERS") {
		Ok(workers) => workers.parse().unwrap(),
		Err(_) => default_workers(),
	};

	let cert_file = File::open(cert_path).unwrap();
	let cert_chain: Vec<_> = certs(&mut BufReader::new(cert_file)).map(|r| r.unwrap()).collect();
	let key_file = File::open(key_path).unwrap();
	let key = private_key(&mut BufReader::new(key_file)).unwrap().unwrap();
	let mut config = ServerConfig::builder().with_no_client_auth().with_single_cert(cert_chain, key).unwrap();

	config.alpn_protocols = vec![b"http/1.1".to_vec()];
	let acceptor = TlsAcceptor::from(Arc::new(config));
	let listener = TcpListener::bind(format!("127.0.0.1:{}", port)).unwrap();
	let workers: Vec<Handle> = (0..workers).map(|_| start_worker()).collect();

	println!("listening rust-hyper-shards port={} workers={}", port, workers.len());

	for worker in workers.iter().cycle() {
		let (stream, _) = listener.accept().unwrap();
		stream.set_nodelay(true).unwrap();
		stream.set_nonblocking(true).unwrap();
		worker.spawn(serve(stream, acceptor.clone()));
	}
}

/// Half of the logical CPUs, between 1 and 8. The load generator and the loopback stack need
/// the rest, and on hybrid CPUs more workers would spill from performance to efficiency cores.
fn default_workers() -> usize {
	let cpus = std::thread::available_parallelism().map_or(1, |cpus| cpus.get());

	(cpus / 2).clamp(1, 8)
}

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

async fn serve(stream: std::net::TcpStream, acceptor: TlsAcceptor) {
	let stream = TcpStream::from_std(stream).unwrap();
	let tls = match acceptor.accept(stream).await {
		Ok(tls) => tls,
		Err(_) => return,
	};

	let service = hyper::service::service_fn(handle);
	let _ = hyper::server::conn::http1::Builder::new()
		.serve_connection(TokioIo::new(tls), service)
		.await;
}

/// Starts a thread that runs its own single-threaded runtime.
///
/// A connection stays on the worker it was given to, so serving a request never wakes another
/// thread or moves a task between threads, as the multi-threaded runtime's work stealing does.
fn start_worker() -> Handle {
	let runtime = Builder::new_current_thread().enable_io().build().unwrap();
	let handle = runtime.handle().clone();

	std::thread::spawn(move || runtime.block_on(std::future::pending::<()>()));

	handle
}