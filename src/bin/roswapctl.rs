// SPDX-License-Identifier: GPL-2.0
use roswap::auth::{self, TlsFiles, TokenSend};
use roswap::genl::GenlClient;
use roswap::proto::cluster_service_client::ClusterServiceClient;
use roswap::proto::provider_service_client::ProviderServiceClient;
use roswap::proto::{
    CondemnRequest, DrainRequest, GetClusterRequest, GetLinkStatsRequest, GrowRequest,
    ReleaseChunksRequest, SetContributionRequest, WipeRequest,
};
use std::env;
use std::io::{self, Write};
use std::process;
use std::sync::Arc;
use tonic::transport::Channel;
use tonic::Request;

fn main() {
    let mut args = env::args().skip(1);
    let cmd = args.next();
    let result = match cmd.as_deref() {
        Some("status") => kernel_status(),
        Some("cluster") => cluster_command(args),
        Some("condemn") => node_command(args, true),
        Some("drain") => node_command(args, false),
        Some("grow") => grow_command(args),
        Some("contribute") => contribute_command(args),
        Some("release") => release_command(args),
        Some("wipe") => wipe_command(args),
        Some("links") => links_command(args),
        _ => {
            usage();
            process::exit(2);
        }
    };
    if let Err(err) = result {
        if err.kind() == io::ErrorKind::BrokenPipe {
            process::exit(0);
        }
        eprintln!("roswapctl: {err}");
        process::exit(1);
    }
}

fn kernel_status() -> io::Result<()> {
    let mut genl = GenlClient::open()?;
    let stats = genl.stats()?;
    let mut out = io::stdout().lock();
    writeln!(
        out,
        "slots {} used {} free_extents {} nodes {} chunks {} links_up {} degraded {} lost {} hedge_sent {} hedge_won {} key_wait {} rebuilt {} rebuild_failed {}",
        stats.nr_slots,
        stats.used_slots,
        stats.free_extents,
        stats.nr_nodes,
        stats.nr_chunks,
        stats.links_up,
        stats.degraded_slots,
        stats.lost_slots,
        stats.hedge_sent,
        stats.hedge_won,
        stats.key_wait_hits,
        stats.rebuilt_pages,
        stats.rebuild_failed
    )?;
    if stats.remote_extents > 0 {
        let pct = u64::from(stats.bound_extents) * 100 / u64::from(stats.remote_extents);
        writeln!(
            out,
            "remote used {} / {} MiB ({pct}%){}",
            stats.bound_extents,
            stats.remote_extents,
            if pct >= 90 { " WARN" } else { "" }
        )?;
    }
    if stats.capacity_mb > 0 {
        writeln!(
            out,
            "capacity {} MiB protection {} rebuild {} MiB/s map_epoch {}",
            stats.capacity_mb,
            if stats.protection == 1 {
                "replica2"
            } else {
                "single"
            },
            stats.rebuild_mbps,
            stats.map_epoch
        )?;
    }
    if stats.degraded_slots > 0 && stats.rebuild_mbps > 0 {
        let bytes = u64::from(stats.degraded_slots) * 4096;
        let per_sec = u64::from(stats.rebuild_mbps) * 1024 * 1024;
        writeln!(out, "rebuild_eta {}s", bytes / per_sec)?;
    }
    for node in &stats.nodes {
        let name = match node.state {
            1 => "suspect",
            2 => "dead",
            _ => "up",
        };
        writeln!(out, "node {} {}", node.id, name)?;
    }
    Ok(())
}

fn json_escape(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    for ch in text.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out
}

fn cluster_status(addr: &str, json: bool) -> io::Result<()> {
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_io()
        .enable_time()
        .build()?;
    rt.block_on(async {
        let mut client = cluster_client(addr).await?;
        let response = client
            .get_cluster(Request::new(GetClusterRequest {}))
            .await?
            .into_inner();
        let mut out = io::stdout().lock();
        if json {
            write!(out, "{{\"nodes\":[")?;
            for (i, node) in response.nodes.iter().enumerate() {
                if i > 0 {
                    write!(out, ",")?;
                }
                write!(
                    out,
                    "{{\"node_id\":{},\"epoch\":{},\"listen\":\"{}\",\"synced\":{},\"state\":{},\"boot\":{},\"chunks\":[",
                    node.node_id,
                    node.node_epoch,
                    json_escape(&node.listen_addr),
                    if node.kernel_synced { "true" } else { "false" },
                    node.node_state,
                    node.boot_id_lo
                )?;
                for (j, chunk) in node.chunks.iter().enumerate() {
                    if j > 0 {
                        write!(out, ",")?;
                    }
                    write!(
                        out,
                        "{{\"gid\":{},\"epoch\":{},\"raddr\":{},\"rkey\":{},\"size_mb\":{}}}",
                        chunk.gid, chunk.epoch, chunk.raddr, chunk.rkey, chunk.size_mb
                    )?;
                }
                write!(out, "]}}")?;
            }
            writeln!(out, "]}}")?;
            return Ok::<(), Box<dyn std::error::Error>>(());
        }
        if response.nodes.is_empty() {
            writeln!(out, "no nodes")?;
        }
        for node in response.nodes {
            writeln!(
                out,
                "node {} epoch {} listen {} synced {} state {} boot {:#x}",
                node.node_id,
                node.node_epoch,
                node.listen_addr,
                node.kernel_synced,
                node.node_state,
                node.boot_id_lo
            )?;
            for chunk in node.chunks {
                writeln!(
                    out,
                    "  chunk {} epoch {} raddr {:#x} rkey {:#x} {} MiB",
                    chunk.gid, chunk.epoch, chunk.raddr, chunk.rkey, chunk.size_mb
                )?;
            }
        }
        Ok::<(), Box<dyn std::error::Error>>(())
    })
    .map_err(|err| io::Error::other(err.to_string()))
}

fn usage() {
    eprintln!(
        "Usage:\n  \
         roswapctl status\n  \
         roswapctl cluster [--json] [host:port]\n  \
         roswapctl condemn <node> [host:port]\n  \
         roswapctl drain <node> [--force] [host:port]\n  \
         roswapctl grow <capacity_mb> [host:port]\n  \
         roswapctl contribute <provider:port> <num_chunks>\n  \
         roswapctl release <provider:port> <gid>...\n  \
         roswapctl wipe <provider:port>\n  \
         roswapctl links <provider:port>\n\
         ROSWAP_TOKEN selects the shared token. ROSWAP_TLS_CA, ROSWAP_TLS_CERT,\n\
         ROSWAP_TLS_KEY and ROSWAP_TLS_NAME select TLS."
    );
}

fn cluster_command(args: impl Iterator<Item = String>) -> io::Result<()> {
    let mut json = false;
    let mut addr = None;
    for arg in args {
        if arg == "--json" {
            json = true;
        } else if addr.is_none() {
            addr = Some(arg);
        } else {
            usage();
            process::exit(2);
        }
    }
    let addr = addr.unwrap_or_else(|| "127.0.0.1:12221".to_string());
    cluster_status(&addr, json)
}

fn node_command(args: impl Iterator<Item = String>, condemn: bool) -> io::Result<()> {
    let args: Vec<String> = args.collect();
    let mut force = false;
    let mut words = Vec::new();
    for arg in args {
        if arg == "--force" {
            force = true;
        } else {
            words.push(arg);
        }
    }
    let node: u32 = words
        .first()
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "missing node id"))?
        .parse()
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "node id"))?;
    let addr = words
        .get(1)
        .cloned()
        .unwrap_or_else(|| "127.0.0.1:12221".to_string());
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_io()
        .enable_time()
        .build()?;
    rt.block_on(async {
        let mut client = cluster_client(&addr).await?;
        if condemn {
            client
                .condemn(Request::new(CondemnRequest { node_id: node }))
                .await
                .map_err(|err| io::Error::other(err.to_string()))?;
            println!("condemned {node}");
        } else {
            client
                .drain(Request::new(DrainRequest {
                    node_id: node,
                    force,
                }))
                .await
                .map_err(|err| io::Error::other(err.to_string()))?;
            println!("draining {node}");
        }
        Ok(())
    })
}

fn grow_command(mut args: impl Iterator<Item = String>) -> io::Result<()> {
    let mb: u32 = args
        .next()
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "missing capacity_mb"))?
        .parse()
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "capacity_mb"))?;
    let addr = args.next().unwrap_or_else(|| "127.0.0.1:12221".to_string());
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_io()
        .enable_time()
        .build()?;
    rt.block_on(async {
        let mut client = cluster_client(&addr).await?;
        let grown = client
            .grow(Request::new(GrowRequest { capacity_mb: mb }))
            .await
            .map_err(|err| io::Error::other(err.to_string()))?
            .into_inner();
        println!("capacity {} MiB", grown.capacity_mb);
        Ok(())
    })
}

fn contribute_command(mut args: impl Iterator<Item = String>) -> io::Result<()> {
    let addr = args
        .next()
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "missing provider address"))?;
    let total: u32 = args
        .next()
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "missing num_chunks"))?
        .parse()
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "num_chunks"))?;
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_io()
        .enable_time()
        .build()?;
    rt.block_on(async {
        let mut client = provider_client(&addr).await?;
        let reply = client
            .set_contribution(Request::new(SetContributionRequest { num_chunks: total }))
            .await
            .map_err(|err| io::Error::other(err.to_string()))?
            .into_inner();
        println!("chunks {}", reply.num_chunks);
        Ok(())
    })
}

fn release_command(mut args: impl Iterator<Item = String>) -> io::Result<()> {
    let addr = args
        .next()
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "missing provider address"))?;
    let mut gids = Vec::new();
    for arg in args {
        gids.push(
            arg.parse::<u32>()
                .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "gid"))?,
        );
    }
    if gids.is_empty() {
        return Err(io::Error::new(io::ErrorKind::InvalidInput, "missing gid"));
    }
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_io()
        .enable_time()
        .build()?;
    rt.block_on(async {
        let mut client = provider_client(&addr).await?;
        client
            .release_chunks(Request::new(ReleaseChunksRequest { gids }))
            .await
            .map_err(|err| io::Error::other(err.to_string()))?;
        println!("released");
        Ok(())
    })
}

fn wipe_command(mut args: impl Iterator<Item = String>) -> io::Result<()> {
    let addr = args
        .next()
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "missing provider address"))?;
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_io()
        .enable_time()
        .build()?;
    rt.block_on(async {
        let mut client = provider_client(&addr).await?;
        client
            .wipe(Request::new(WipeRequest {}))
            .await
            .map_err(|err| io::Error::other(err.to_string()))?;
        println!("wiped");
        Ok(())
    })
}

fn links_command(mut args: impl Iterator<Item = String>) -> io::Result<()> {
    let addr = args
        .next()
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "missing provider address"))?;
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_io()
        .enable_time()
        .build()?;
    rt.block_on(async {
        let mut client = provider_client(&addr).await?;
        let stats = client
            .get_link_stats(Request::new(GetLinkStatsRequest {}))
            .await
            .map_err(|err| io::Error::other(err.to_string()))?
            .into_inner();
        println!(
            "transport {} connections {} chunks {}",
            stats.transport, stats.connections, stats.chunks
        );
        Ok(())
    })
}

fn tls_from_env() -> TlsFiles {
    TlsFiles {
        cert: env::var_os("ROSWAP_TLS_CERT").map(Into::into),
        key: env::var_os("ROSWAP_TLS_KEY").map(Into::into),
        ca: env::var_os("ROSWAP_TLS_CA").map(Into::into),
        name: env::var("ROSWAP_TLS_NAME").unwrap_or_else(|_| "roswap".to_string()),
    }
}

fn socket_from(addr: &str) -> io::Result<std::net::SocketAddr> {
    let bare = addr
        .trim_start_matches("http://")
        .trim_start_matches("https://");
    bare.parse()
        .map_err(|err| io::Error::new(io::ErrorKind::InvalidInput, format!("address: {err}")))
}

async fn open_channel(addr: &str) -> io::Result<Channel> {
    auth::connect(socket_from(addr)?, &tls_from_env()).await
}

async fn cluster_client(
    addr: &str,
) -> io::Result<
    ClusterServiceClient<tonic::service::interceptor::InterceptedService<Channel, TokenSend>>,
> {
    let channel = open_channel(addr).await?;
    let token = env::var("ROSWAP_TOKEN").unwrap_or_default();
    Ok(ClusterServiceClient::with_interceptor(
        channel,
        TokenSend(Arc::from(token)),
    ))
}

async fn provider_client(
    addr: &str,
) -> io::Result<
    ProviderServiceClient<tonic::service::interceptor::InterceptedService<Channel, TokenSend>>,
> {
    let channel = open_channel(addr).await?;
    let token = env::var("ROSWAP_TOKEN").unwrap_or_default();
    Ok(ProviderServiceClient::with_interceptor(
        channel,
        TokenSend(Arc::from(token)),
    ))
}

#[cfg(test)]
fn normalize_http(addr: &str) -> String {
    if addr.starts_with("http://") || addr.starts_with("https://") {
        addr.to_string()
    } else {
        format!("http://{addr}")
    }
}

#[cfg(test)]
mod tests {
    use super::{json_escape, normalize_http};

    #[test]
    fn cluster_address_keeps_a_scheme_and_adds_http() {
        assert_eq!(
            normalize_http("http://127.0.0.1:12221"),
            "http://127.0.0.1:12221"
        );
        assert_eq!(
            normalize_http("https://controller:12221"),
            "https://controller:12221"
        );
        assert_eq!(normalize_http("127.0.0.1:12221"), "http://127.0.0.1:12221");
        assert_eq!(normalize_http("[::1]:12221"), "http://[::1]:12221");
    }

    #[test]
    fn json_escape_quotes_and_controls() {
        assert_eq!(json_escape("a\"b\\c"), "a\\\"b\\\\c");
        assert_eq!(json_escape("line\n"), "line\\u000a");
    }
}
