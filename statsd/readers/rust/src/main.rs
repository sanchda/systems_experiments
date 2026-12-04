// Vector-style UDP reader: tokio UdpSocket (mio, edge-triggered epoll), one recv_from per await.
// Vector's statsd source uses UdpFramed, which does the same recv_from per poll. Current-thread runtime.
use std::time::{Duration, Instant};
use tokio::net::UdpSocket;
// MT=1: multi-thread runtime with one worker per available CPU (Vector's default runtime); otherwise current_thread.
fn main() {
    let mt = std::env::var("MT").is_ok();
    let mut b = if mt { tokio::runtime::Builder::new_multi_thread() } else { tokio::runtime::Builder::new_current_thread() };
    b.enable_all().build().unwrap().block_on(run());
}
async fn run() {
    let s = UdpSocket::bind("127.0.0.1:8125").await.unwrap();
    if let Some(v) = std::env::var("RCVBUF").ok().filter(|v| !v.is_empty()) { // dogstatsd_so_rcvbuf equivalent
        extern "C" { fn setsockopt(fd: i32, level: i32, name: i32, val: *const i32, len: u32) -> i32; }
        use std::os::fd::AsRawFd;
        let b: i32 = v.parse().unwrap();
        unsafe { setsockopt(s.as_raw_fd(), 1, 8, &b, 4); } // SOL_SOCKET, SO_RCVBUF
    }
    let mut buf = vec![0u8; 8192];
    let (mut next, mut seen) = ([0i64; 16], [false; 16]);
    let (mut rx, mut lost, mut runs, mut stalls, mut lines) = (0i64, 0i64, 0i64, 0i64, 0i64);
    let mut last: Option<Instant> = None;
    loop {
        let r = if lines == 0 { Ok(s.recv_from(&mut buf).await) } else { tokio::time::timeout(Duration::from_millis(300), s.recv_from(&mut buf)).await };
        let now = Instant::now();
        let n = match r { Ok(Ok((n, _))) => n, _ => break };
        if let Some(l) = last { if now - l >= Duration::from_millis(1) { stalls += 1; } }
        last = Some(now);
        lines += buf[..n].iter().filter(|&&c| c == b'\n').count() as i64; // metrics received, tagged or not
        for line in String::from_utf8_lossy(&buf[..n]).lines() {
            let Some(i) = line.find("#s:") else { continue };
            let p: Vec<&str> = line[i + 3..].split(',').collect();
            if p.len() < 2 { continue; }
            let th: usize = p[0].parse().unwrap_or(99);
            let q: i64 = p[1].trim_start_matches("q:").parse().unwrap_or(-1);
            if th > 15 || q < 0 { continue; }
            rx += 1;
            if seen[th] && q > next[th] { lost += q - next[th]; runs += 1; }
            seen[th] = true; next[th] = q + 1;
        }
    }
    println!("srv dgrams={} lost_inferred={} loss_runs={} stalls_ge_1ms={} metrics={}", rx, lost, runs, stalls, lines);
}
