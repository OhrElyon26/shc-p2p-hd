//! SHC-P2P sidecar entry point.
//!
//!   shc-p2p.exe            GUI (default)
//!   shc-p2p.exe --headless  bridge/transport only (used by tests and debugging)
//!   shc-p2p.exe --selftest  two-endpoint transport smoke test, then exit
mod app;
mod gui;
mod scdp;

use std::time::Duration;

use anyhow::Result;
use iroh::endpoint::presets;
use iroh::{Endpoint, EndpointAddr};
use tokio::io::AsyncWriteExt;
use tokio::net::UdpSocket;

use app::App;

fn main() -> Result<()> {
    std::panic::set_hook(Box::new(|info| {
        let msg = format!("PANIC: {info}");
        app::log_line(&app::log_path(), &msg);
        eprintln!("{msg}");
    }));
    let args: Vec<String> = std::env::args().skip(1).collect();
    let headless = args.iter().any(|a| a == "--headless");
    let want_host = args.iter().any(|a| a == "--host");
    let join_id = args.iter().position(|a| a == "--join").and_then(|i| args.get(i + 1)).cloned();
    let join_addrs: Vec<std::net::SocketAddr> = args.iter().position(|a| a == "--addr")
        .and_then(|i| args.get(i + 1))
        .map(|s| s.split(',').filter_map(|v| v.trim().parse().ok()).collect())
        .unwrap_or_default();
    let selftest = args.iter().any(|a| a == "--selftest");
    if args.iter().any(|a| a == "--version" || a == "-V") {
        println!("shc-p2p {}", env!("CARGO_PKG_VERSION"));
        return Ok(());
    }
    if selftest {
        let rt = tokio::runtime::Builder::new_multi_thread().enable_all().build()?;
        return rt.block_on(selftest_run());
    }

    let rt = tokio::runtime::Builder::new_multi_thread().enable_all().build()?;
    let ep = rt.block_on(app::bind_endpoint())?;
    let dll = rt.block_on(UdpSocket::bind(("127.0.0.1", 0)))?;
    let application = App::new(ep.clone(), dll);
    application.log(&format!("sidecar {} starting", env!("CARGO_PKG_VERSION")));
    app::log_line(&app::log_path(), &format!("endpoint id {}", application.snapshot().endpoint_id));

    {
        let a = application.clone();
        rt.spawn(async move {
            let reporter = a.clone();
            if let Err(e) = a.run().await {
                reporter.log(&format!("bridge failed: {e:#}"));
                reporter.report_error(&format!("Cannot start bridge: {e}"));
            }
        });
    }
    // No separate online logger here: relay_watch() already logs "endpoint
    // online" (and clears the LAN warning). Logging it twice from main.rs
    // produced a duplicated, interleaved line that made one run look like two
    // sidecars (BUG-09).

    application.set_join_addrs(join_addrs);
    if want_host {
        application.send_cmd(app::Cmd::Host { name: "Host".into() });
    }
    if let Some(id) = join_id {
        application.send_cmd(app::Cmd::Join { endpoint: id });
    }
    if headless {
        rt.block_on(async move {
            println!("endpoint_id={}", application.snapshot().endpoint_id);
            let socks = ep.bound_sockets();
            if let Some(s) = socks.first() {
                println!("port={}", s.port());
            }
            // stdout is a pipe when driven by a test harness, which makes it
            // block-buffered; flush so the parent sees these immediately.
            use std::io::Write;
            let _ = std::io::stdout().flush();
            tokio::signal::ctrl_c().await.ok();
            application.send_cmd(app::Cmd::Stop);
            let _ = tokio::time::timeout(std::time::Duration::from_secs(2), ep.close()).await;
        });
        return Ok(());
    }

    // GUI on the main thread; the tokio runtime keeps running in the background.
    let gui_app = application.clone();
    let result = gui::run(gui_app);
    // BUG-10: Stop has to finish broadcasting F_SESSION_CLOSED before the
    // endpoint closes, otherwise the close wins the race and every peer waits
    // out the full 6 s heartbeat timeout instead of seeing a clean shutdown.
    //
    // v1.1.6: wait for the actual flush instead of a fixed 300 ms guess. The
    // old sleep was simultaneously too short (slow peer queue -> the close
    // still won) and too long (idle exit always paid it). The timeout is only
    // a backstop for a wedged command loop.
    let ack = application.stop_notifier();
    application.send_cmd(app::Cmd::Stop);
    let _ = rt.block_on(tokio::time::timeout(std::time::Duration::from_secs(2), ack));
    let _ = application.send_cmd(app::Cmd::Quit);
    rt.block_on(async {
        let _ = tokio::time::timeout(std::time::Duration::from_secs(2), ep.close()).await;
    });
    result.map_err(|e| anyhow::anyhow!("GUI error: {e}"))?;
    drop(rt);
    Ok(())
}

async fn selftest_run() -> Result<()> {
    println!("selftest: binding two endpoints");
    let host = Endpoint::builder(presets::N0).alpns(vec![app::ALPN.to_vec()]).bind().await?;
    let client = Endpoint::bind(presets::N0).await?;
    println!("host={} client={}", host.id(), client.id());

    let host_addr = EndpointAddr::new(host.id()).with_addrs(host.addr().addrs.iter().cloned());
    let h = host.clone();
    let htask = tokio::spawn(async move {
        let incoming = tokio::time::timeout(Duration::from_secs(30), h.accept())
            .await
            .map_err(|_| anyhow::anyhow!("accept timed out"))?
            .ok_or_else(|| anyhow::anyhow!("endpoint closed"))?;
        let conn = incoming.await?;
        let (mut send, mut recv) = conn.accept_bi().await?;
        let mut buf = [0u8; 4];
        recv.read_exact(&mut buf).await?;
        if &buf != b"ping" { return Err(anyhow::anyhow!("bad hello")); }
        send.write_all(b"pong").await?;
        send.finish()?;
        tokio::time::sleep(Duration::from_millis(500)).await;
        Ok::<_, anyhow::Error>(())
    });

    let conn = tokio::time::timeout(Duration::from_secs(30), client.connect(host_addr, app::ALPN))
        .await
        .map_err(|_| anyhow::anyhow!("connect timed out"))??;
    let (mut send, mut recv) = conn.open_bi().await?;
    send.write_all(b"ping").await?;
    send.flush().await?;
    let mut buf = [0u8; 4];
    recv.read_exact(&mut buf).await?;
    if &buf != b"pong" { return Err(anyhow::anyhow!("bad reply")); }
    htask.await??;
    println!("SELFTEST OK: direct iroh connection and bi-directional stream");
    client.close().await;
    host.close().await;
    Ok(())
}








