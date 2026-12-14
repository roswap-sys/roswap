// SPDX-License-Identifier: GPL-2.0
use crate::chunk::{Chunk, HeartbeatPage};
use crate::rdma::{
    admit_passive_qp, chunk_size_error, cm_event_drops_connection, device_max_qp, rdma_dev_ipv4,
    snapshot_cm_event, sockaddr_from_v4, CmEventView, ConnPrivateData, PassiveConnection,
    QpPurpose, RdmaDeviceContext,
};
use crate::sys;
use log::{debug, info, warn};
use serde::{Deserialize, Deserializer};
use std::collections::{HashMap, HashSet};
use std::fs;
use std::io;
use std::net::{Ipv4Addr, SocketAddr, SocketAddrV4};
use std::path::PathBuf;
use std::ptr::NonNull;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

#[derive(Clone, Copy, Debug, Default, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "lowercase")]
pub enum Transport {
    #[default]
    Rdma,
    Tcp,
}

fn empty_string_as_none<'de, D>(deserializer: D) -> Result<Option<String>, D::Error>
where
    D: Deserializer<'de>,
{
    let value = Option::<String>::deserialize(deserializer)?;
    Ok(value.filter(|s| !s.is_empty()))
}

#[derive(Clone, Debug, PartialEq, Eq, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub struct ProviderConfig {
    #[serde(deserialize_with = "empty_string_as_none")]
    pub device_name: Option<String>,
    pub listen_addr: SocketAddrV4,
    pub grpc_addr: SocketAddr,
    pub mem_dir: PathBuf,
    pub chunk_size_mb: usize,
    pub num_chunks: usize,
    pub node_epoch: u32,
    #[serde(default = "default_node_id")]
    pub node_id: u16,
    #[serde(default)]
    pub controller_addr: String,
    #[serde(default)]
    pub transport: Transport,
    #[serde(default)]
    pub token: String,
    #[serde(default)]
    pub tls_cert: Option<PathBuf>,
    #[serde(default)]
    pub tls_key: Option<PathBuf>,
    #[serde(default)]
    pub tls_ca: Option<PathBuf>,
    #[serde(default = "default_tls_name")]
    pub tls_name: String,
}

fn default_tls_name() -> String {
    "roswap".to_string()
}

impl ProviderConfig {
    pub fn tls(&self) -> crate::auth::TlsFiles {
        crate::auth::TlsFiles {
            cert: self.tls_cert.clone(),
            key: self.tls_key.clone(),
            ca: self.tls_ca.clone(),
            name: self.tls_name.clone(),
        }
    }
}

fn default_node_id() -> u16 {
    1
}

impl Default for ProviderConfig {
    fn default() -> Self {
        Self {
            device_name: None,
            listen_addr: SocketAddrV4::new(Ipv4Addr::UNSPECIFIED, 18515),
            grpc_addr: SocketAddr::from((Ipv4Addr::UNSPECIFIED, 12220)),
            mem_dir: PathBuf::from("/dev/shm/roswap"),
            chunk_size_mb: 64,
            num_chunks: 1,
            node_epoch: 1,
            node_id: default_node_id(),
            controller_addr: String::new(),
            transport: Transport::Rdma,
            token: String::new(),
            tls_cert: None,
            tls_key: None,
            tls_ca: None,
            tls_name: default_tls_name(),
        }
    }
}

impl ProviderConfig {
    pub fn controller_endpoint(&self) -> io::Result<Option<SocketAddr>> {
        if self.controller_addr.is_empty() {
            return Ok(None);
        }
        self.controller_addr.parse().map(Some).map_err(|err| {
            io::Error::new(
                io::ErrorKind::InvalidData,
                format!("controller_addr: {err}"),
            )
        })
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ChunkExport {
    pub gid: u32,
    pub epoch: u32,
    pub raddr: u64,
    pub rkey: u32,
    pub size_mb: u32,
}

pub struct LinkStats {
    pub connections: u32,
    pub chunks: u32,
    pub transport: String,
}

enum ProviderCmd {
    Grow {
        total: usize,
        reply: Sender<io::Result<usize>>,
    },
    Release {
        gids: Vec<u32>,
        reply: Sender<io::Result<()>>,
    },
    Wipe {
        reply: Sender<io::Result<()>>,
    },
    Stats {
        reply: Sender<LinkStats>,
    },
}

#[derive(Clone)]
pub struct ProviderApi {
    tx: Sender<ProviderCmd>,
}

impl ProviderApi {
    pub fn disconnected() -> Self {
        let (tx, _rx) = mpsc::channel();
        Self { tx }
    }

    pub fn grow(&self, total: usize) -> io::Result<usize> {
        self.call(|reply| ProviderCmd::Grow { total, reply })
    }

    pub fn release(&self, gids: Vec<u32>) -> io::Result<()> {
        self.call(|reply| ProviderCmd::Release { gids, reply })
    }

    pub fn wipe(&self) -> io::Result<()> {
        self.call(|reply| ProviderCmd::Wipe { reply })
    }

    pub fn stats(&self) -> io::Result<LinkStats> {
        let (reply, rx) = mpsc::channel();
        self.tx
            .send(ProviderCmd::Stats { reply })
            .map_err(|_| stopped())?;
        rx.recv().map_err(|_| stopped())
    }

    fn call<T>(&self, make: impl FnOnce(Sender<io::Result<T>>) -> ProviderCmd) -> io::Result<T> {
        let (reply, rx) = mpsc::channel();
        self.tx.send(make(reply)).map_err(|_| stopped())?;
        rx.recv().map_err(|_| stopped())?
    }
}

fn stopped() -> io::Error {
    io::Error::new(io::ErrorKind::NotConnected, "provider stopped")
}

pub struct ProviderRuntime {
    tcp: Option<crate::tcp::TcpServer>,
    channel: Option<NonNull<sys::rdma_event_channel>>,
    listen_id: Option<NonNull<sys::rdma_cm_id>>,
    conns: HashMap<usize, PassiveConnection>,
    rdma: Option<RdmaDeviceContext>,
    pub heartbeat: Arc<HeartbeatPage>,
    pub chunks: Vec<Chunk>,
    pub config: ProviderConfig,
    max_qp: i32,
    cmds: Receiver<ProviderCmd>,
    api: ProviderApi,
    exports: Arc<Mutex<Vec<ChunkExport>>>,
}

const PASSIVE_LISTEN_BACKLOG: i32 = 1024;
const PASSIVE_WR_DEPTH: u32 = 1;

unsafe impl Send for ProviderRuntime {}

impl ProviderRuntime {
    pub fn init(config: &ProviderConfig) -> io::Result<Self> {
        let runtime = match config.transport {
            Transport::Rdma => Self::init_rdma(config)?,
            Transport::Tcp => Self::init_tcp(config)?,
        };
        runtime.refresh_exports();
        Ok(runtime)
    }

    pub fn api(&self) -> ProviderApi {
        self.api.clone()
    }

    pub fn exports(&self) -> Arc<Mutex<Vec<ChunkExport>>> {
        Arc::clone(&self.exports)
    }

    fn init_tcp(config: &ProviderConfig) -> io::Result<Self> {
        unsafe {
            let _ = sys::mlockall(sys::MCL_CURRENT | sys::MCL_FUTURE);
        }
        let boot_id_lo = read_boot_id_lo();
        let chunk_bytes = config
            .chunk_size_mb
            .checked_mul(1 << 20)
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "chunk size overflow"))?;
        let mut used = HashSet::new();
        let hb_key = fresh_rkey(&mut used)?;
        let heartbeat = Arc::new(HeartbeatPage::new_local(
            config.node_epoch,
            boot_id_lo,
            hb_key,
        )?);
        let mut chunks = Vec::with_capacity(config.num_chunks);
        for gid in 0..(config.num_chunks as u32) {
            let rkey = fresh_rkey(&mut used)?;
            chunks.push(Chunk::create_plain(
                &config.mem_dir,
                gid,
                config.node_epoch,
                chunk_bytes,
                rkey,
            )?);
        }
        let mut regions = Vec::with_capacity(chunks.len() + 1);
        regions.push(crate::tcp::Region {
            base: heartbeat.addr(),
            len: crate::chunk::PAGE_SIZE as u64,
            rkey: heartbeat.rkey(),
            ptr: heartbeat.as_ptr(),
        });
        for chunk in &chunks {
            regions.push(crate::tcp::Region {
                base: chunk.addr(),
                len: chunk.len() as u64,
                rkey: chunk.rkey(),
                ptr: chunk.as_ptr(),
            });
        }
        let tcp = crate::tcp::TcpServer::bind(
            std::net::SocketAddr::from(config.listen_addr),
            crate::tcp::TcpMemory::new(regions, config.node_epoch, chunk_bytes),
        )?;
        let (cmds, api, exports) = control_bundle();
        Ok(Self {
            tcp: Some(tcp),
            channel: None,
            listen_id: None,
            conns: HashMap::new(),
            rdma: None,
            heartbeat,
            chunks,
            config: config.clone(),
            max_qp: 0,
            cmds,
            api,
            exports,
        })
    }

    fn init_rdma(config: &ProviderConfig) -> io::Result<Self> {
        unsafe {
            let _ = sys::mlockall(sys::MCL_CURRENT | sys::MCL_FUTURE);
        }

        let rdma = RdmaDeviceContext::open(config.device_name.as_deref())?;
        let listen_addr = listen_addr_on_device(config.listen_addr, &rdma.dev_name)?;
        let boot_id_lo = read_boot_id_lo();
        let heartbeat = Arc::new(HeartbeatPage::new(
            rdma.pd(),
            config.node_epoch,
            boot_id_lo,
        )?);

        let chunk_bytes = config
            .chunk_size_mb
            .checked_mul(1 << 20)
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "chunk size overflow"))?;

        let mut chunks = Vec::with_capacity(config.num_chunks);
        for gid in 0..(config.num_chunks as u32) {
            let chunk = Chunk::create(
                rdma.pd(),
                &config.mem_dir,
                gid,
                config.node_epoch,
                chunk_bytes,
            )?;
            chunks.push(chunk);
        }

        let raw_ch = unsafe { sys::rdma_create_event_channel() };
        let channel = NonNull::new(raw_ch).ok_or_else(io::Error::last_os_error)?;

        let mut raw_listen_id: *mut sys::rdma_cm_id = std::ptr::null_mut();
        let rc = unsafe {
            sys::rdma_create_id(
                channel.as_ptr(),
                &mut raw_listen_id,
                std::ptr::null_mut(),
                sys::RDMA_PS_TCP,
            )
        };
        if rc != 0 || raw_listen_id.is_null() {
            let err = io::Error::last_os_error();
            unsafe { sys::rdma_destroy_event_channel(channel.as_ptr()) };
            return Err(err);
        }
        let listen_id = unsafe { NonNull::new_unchecked(raw_listen_id) };

        let mut sin = sockaddr_from_v4(listen_addr);
        let rc = unsafe {
            sys::rdma_bind_addr(
                listen_id.as_ptr(),
                &mut sin as *mut sys::sockaddr_in as *mut sys::sockaddr,
            )
        };
        if rc != 0 {
            let err = io::Error::last_os_error();
            unsafe {
                let _ = sys::rdma_destroy_id(listen_id.as_ptr());
                sys::rdma_destroy_event_channel(channel.as_ptr());
            }
            return Err(err);
        }

        let rc = unsafe { sys::rdma_listen(listen_id.as_ptr(), PASSIVE_LISTEN_BACKLOG) };
        if rc != 0 {
            let err = io::Error::last_os_error();
            unsafe {
                let _ = sys::rdma_destroy_id(listen_id.as_ptr());
                sys::rdma_destroy_event_channel(channel.as_ptr());
            }
            return Err(err);
        }

        let bound_verbs = unsafe { (*listen_id.as_ptr()).verbs };
        if bound_verbs != rdma.context().as_ptr() {
            unsafe {
                let _ = sys::rdma_destroy_id(listen_id.as_ptr());
                sys::rdma_destroy_event_channel(channel.as_ptr());
            }
            return Err(io::Error::new(
                io::ErrorKind::AddrNotAvailable,
                format!(
                    "listen {listen_addr} is not on RDMA device {}",
                    rdma.dev_name
                ),
            ));
        }

        let max_qp = match unsafe { device_max_qp(rdma.context().as_ptr()) } {
            Ok(n) => n,
            Err(err) => {
                unsafe {
                    let _ = sys::rdma_destroy_id(listen_id.as_ptr());
                    sys::rdma_destroy_event_channel(channel.as_ptr());
                }
                return Err(err);
            }
        };
        let mut config = config.clone();
        config.listen_addr = listen_addr;
        let (cmds, api, exports) = control_bundle();
        Ok(Self {
            tcp: None,
            channel: Some(channel),
            listen_id: Some(listen_id),
            conns: HashMap::new(),
            rdma: Some(rdma),
            heartbeat,
            chunks,
            config,
            max_qp,
            cmds,
            api,
            exports,
        })
    }

    fn refresh_exports(&self) {
        let mut slot = self.exports.lock().unwrap_or_else(|err| err.into_inner());
        *slot = self.exported_chunks();
    }

    fn poll_commands(&mut self) {
        while let Ok(cmd) = self.cmds.try_recv() {
            match cmd {
                ProviderCmd::Grow { total, reply } => {
                    let _ = reply.send(self.grow_to(total));
                }
                ProviderCmd::Release { gids, reply } => {
                    let _ = reply.send(self.release_gids(&gids));
                }
                ProviderCmd::Wipe { reply } => {
                    let gids: Vec<u32> = self.chunks.iter().map(|chunk| chunk.gid).collect();
                    let _ = reply.send(self.release_gids(&gids));
                }
                ProviderCmd::Stats { reply } => {
                    let _ = reply.send(LinkStats {
                        connections: self
                            .tcp
                            .as_ref()
                            .map(|tcp| tcp.connections() as u32)
                            .unwrap_or(self.conns.len() as u32),
                        chunks: self.chunks.len() as u32,
                        transport: match self.config.transport {
                            Transport::Rdma => "rdma".to_string(),
                            Transport::Tcp => "tcp".to_string(),
                        },
                    });
                }
            }
        }
    }

    fn grow_to(&mut self, total: usize) -> io::Result<usize> {
        if total < self.chunks.len() {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "contribution shrinks through release",
            ));
        }
        let chunk_bytes = self
            .config
            .chunk_size_mb
            .checked_mul(1 << 20)
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "chunk size overflow"))?;
        let start = self.chunks.len() as u32;
        for gid in start..(total as u32) {
            if self.tcp.is_some() {
                let mut used = HashSet::new();
                for chunk in &self.chunks {
                    used.insert(chunk.rkey());
                }
                used.insert(self.heartbeat.rkey());
                let rkey = fresh_rkey(&mut used)?;
                let chunk = Chunk::create_plain(
                    &self.config.mem_dir,
                    gid,
                    self.config.node_epoch,
                    chunk_bytes,
                    rkey,
                )?;
                if let Some(tcp) = &self.tcp {
                    tcp.memory().push(crate::tcp::Region {
                        base: chunk.addr(),
                        len: chunk.len() as u64,
                        rkey: chunk.rkey(),
                        ptr: chunk.as_ptr(),
                    });
                }
                self.chunks.push(chunk);
            } else {
                let pd = self
                    .rdma
                    .as_ref()
                    .ok_or_else(|| io::Error::new(io::ErrorKind::NotConnected, "rdma"))?
                    .pd();
                let chunk = Chunk::create(
                    pd,
                    &self.config.mem_dir,
                    gid,
                    self.config.node_epoch,
                    chunk_bytes,
                )?;
                self.chunks.push(chunk);
            }
        }
        self.config.num_chunks = self.chunks.len();
        self.refresh_exports();
        Ok(self.chunks.len())
    }

    fn release_gids(&mut self, gids: &[u32]) -> io::Result<()> {
        let mut kept = Vec::new();
        for chunk in self.chunks.drain(..) {
            if gids.contains(&chunk.gid) {
                chunk.release_and_unlink()?;
            } else {
                kept.push(chunk);
            }
        }
        self.chunks = kept;
        self.config.num_chunks = self.chunks.len();
        self.refresh_exports();
        Ok(())
    }

    pub fn log_summary(&self) {
        match &self.rdma {
            Some(rdma) => info!(
                "provider initialized device={} listen={} epoch={}",
                rdma.dev_name, self.config.listen_addr, self.config.node_epoch
            ),
            None => info!(
                "provider initialized transport=tcp listen={} epoch={}",
                self.config.listen_addr, self.config.node_epoch
            ),
        }
        info!(
            "heartbeat registered raddr=0x{:016x} rkey=0x{:08x} lkey=0x{:08x}",
            self.heartbeat.addr(),
            self.heartbeat.rkey(),
            self.heartbeat.lkey()
        );
        for c in &self.chunks {
            info!(
                "chunk registered gid={} raddr=0x{:016x} len_mb={} rkey=0x{:08x} lkey=0x{:08x} file={}",
                c.gid,
                c.addr(),
                c.len() >> 20,
                c.rkey(),
                c.lkey(),
                c.file_path.display()
            );
        }
    }

    pub fn active_connection_count(&self) -> usize {
        self.conns.len()
    }

    pub fn exported_chunks(&self) -> Vec<ChunkExport> {
        self.chunks
            .iter()
            .map(|chunk| ChunkExport {
                gid: chunk.gid,
                epoch: chunk.epoch,
                raddr: chunk.addr(),
                rkey: chunk.rkey(),
                size_mb: (chunk.len() >> 20) as u32,
            })
            .collect()
    }

    pub fn poll_and_handle_once(&mut self, timeout_ms: i32) -> io::Result<bool> {
        let channel = self.channel.ok_or_else(|| {
            io::Error::new(
                io::ErrorKind::Other,
                "provider has no rdma event channel",
            )
        })?;
        let fd = unsafe { (*channel.as_ptr()).fd };
        let mut pfd = sys::pollfd {
            fd,
            events: sys::POLLIN,
            revents: 0,
        };
        let n = unsafe { sys::poll(&mut pfd, 1, timeout_ms) };
        if n < 0 {
            let err = io::Error::last_os_error();
            if err.kind() == io::ErrorKind::Interrupted {
                return Ok(false);
            }
            return Err(err);
        }
        if n == 0 || (pfd.revents & sys::POLLIN) == 0 {
            return Ok(false);
        }

        let mut raw_ev: *mut sys::rdma_cm_event = std::ptr::null_mut();
        let rc = unsafe { sys::rdma_get_cm_event(channel.as_ptr(), &mut raw_ev) };
        if rc != 0 || raw_ev.is_null() {
            return Err(io::Error::last_os_error());
        }

        let ev = unsafe { snapshot_cm_event(raw_ev) };
        unsafe {
            let _ = sys::rdma_ack_cm_event(raw_ev);
        }

        self.handle_cm_event(ev)?;
        Ok(true)
    }

    fn handle_cm_event(&mut self, ev: CmEventView) -> io::Result<()> {
        match ev.event {
            sys::RDMA_CM_EVENT_CONNECT_REQUEST => {
                let client_id = match NonNull::new(ev.id) {
                    Some(id) => id,
                    None => return Ok(()),
                };
                if let Err(msg) = self.accept_client(client_id, ev.private_data) {
                    warn!("rejected connection: {msg}");
                    unsafe {
                        let _ = sys::rdma_reject(client_id.as_ptr(), std::ptr::null(), 0);
                        let _ = sys::rdma_destroy_id(client_id.as_ptr());
                    }
                }
            }
            sys::RDMA_CM_EVENT_ESTABLISHED => {
                if let Some(conn) = self.conns.get(&(ev.id as usize)) {
                    info!(
                        "connection established purpose={:?} cpu={} node_id={}",
                        conn.purpose, conn.cpu, conn.node_id
                    );
                }
            }
            event if cm_event_drops_connection(event) => {
                self.drop_connection(ev.id as usize);
            }
            _ => {
                debug!("ignored cm event {} status {}", ev.event, ev.status);
            }
        }
        Ok(())
    }

    fn drop_connection(&mut self, key: usize) {
        if let Some(conn) = self.conns.remove(&key) {
            info!(
                "connection dropped purpose={:?} cpu={} node_id={}",
                conn.purpose, conn.cpu, conn.node_id
            );
        }
    }

    fn accept_client(
        &mut self,
        client_id: NonNull<sys::rdma_cm_id>,
        pdata: Option<ConnPrivateData>,
    ) -> Result<(), String> {
        let (pd, cq, dev_name, same_device) = {
            let rdma = self.rdma.as_ref().ok_or("rdma device is not open")?;
            let same_device =
                unsafe { (*client_id.as_ptr()).verbs } == unsafe { (*rdma.pd().as_ptr()).context };
            (rdma.pd(), rdma.shared_cq(), rdma.dev_name.clone(), same_device)
        };
        let screened = screen_private(
            pdata.as_ref(),
            self.config.node_epoch,
            self.chunks.first().map(|chunk| chunk.len()),
        )?;
        let replaced = self.conns.iter().find_map(|(key, conn)| {
            if conn.node_id == screened.node_id
                && conn.cpu == screened.cpu
                && conn.purpose == screened.purpose
            {
                Some(*key)
            } else {
                None
            }
        });
        screen_slot(
            self.conns.len(),
            self.max_qp,
            replaced.is_some(),
            same_device,
            &dev_name,
        )?;
        if let Some(key) = replaced {
            self.drop_connection(key);
        }
        let purpose = screened.purpose;
        let cpu = screened.cpu;
        let node_id = screened.node_id;

        let mut qp_attr = sys::ibv_qp_init_attr {
            qp_context: std::ptr::null_mut(),
            send_cq: cq.as_ptr(),
            recv_cq: cq.as_ptr(),
            srq: std::ptr::null_mut(),
            cap: sys::ibv_qp_cap {
                max_send_wr: PASSIVE_WR_DEPTH,
                max_recv_wr: PASSIVE_WR_DEPTH,
                max_send_sge: 1,
                max_recv_sge: 1,
                max_inline_data: 0,
            },
            qp_type: sys::IBV_QPT_RC,
            sq_sig_all: 0,
        };

        let rc = unsafe {
            sys::rdma_create_qp(client_id.as_ptr(), pd.as_ptr(), &mut qp_attr)
        };
        if rc != 0 {
            return Err(format!(
                "rdma_create_qp failed: {}",
                io::Error::last_os_error()
            ));
        }

        let mut accept_param = sys::rdma_conn_param {
            private_data: std::ptr::null(),
            private_data_len: 0,
            responder_resources: 16,
            initiator_depth: 16,
            flow_control: 1,
            retry_count: 4,
            rnr_retry_count: 3,
            srq: 0,
            qp_num: 0,
        };

        let rc = unsafe { sys::rdma_accept(client_id.as_ptr(), &mut accept_param) };
        if rc != 0 {
            let err = io::Error::last_os_error();
            unsafe { sys::rdma_destroy_qp(client_id.as_ptr()) };
            return Err(format!("rdma_accept failed: {err}"));
        }

        let key = client_id.as_ptr() as usize;
        self.conns.insert(
            key,
            PassiveConnection {
                cm_id: client_id,
                purpose,
                cpu,
                node_id,
            },
        );
        info!("accepted connection purpose={purpose:?} cpu={cpu} node_id={node_id}");
        Ok(())
    }

    pub fn run_until_stopped(&mut self, stop: Arc<AtomicBool>) -> io::Result<()> {
        let hb = Arc::clone(&self.heartbeat);
        let hb_stop = Arc::clone(&stop);
        let hb_handle = thread::spawn(move || {
            while !hb_stop.load(Ordering::Relaxed) {
                hb.tick();
                thread::sleep(Duration::from_millis(10));
            }
        });

        if self.tcp.is_some() {
            while !stop.load(Ordering::Relaxed) {
                self.poll_commands();
                thread::sleep(Duration::from_millis(50));
            }
            let _ = hb_handle.join();
            return Ok(());
        }

        while !stop.load(Ordering::Relaxed) {
            self.poll_commands();
            self.poll_and_handle_once(50)?;
        }

        let _ = hb_handle.join();
        Ok(())
    }
}

impl Drop for ProviderRuntime {
    fn drop(&mut self) {
        self.tcp.take();
        self.conns.clear();
        if let Some(id) = self.listen_id.take() {
            unsafe {
                let _ = sys::rdma_destroy_id(id.as_ptr());
            }
        }
        if let Some(channel) = self.channel.take() {
            unsafe {
                sys::rdma_destroy_event_channel(channel.as_ptr());
            }
        }
    }
}

fn control_bundle() -> (
    Receiver<ProviderCmd>,
    ProviderApi,
    Arc<Mutex<Vec<ChunkExport>>>,
) {
    let (tx, rx) = mpsc::channel();
    (
        rx,
        ProviderApi { tx },
        Arc::new(Mutex::new(Vec::new())),
    )
}

fn fresh_rkey(used: &mut HashSet<u32>) -> io::Result<u32> {
    use std::io::Read;
    for _ in 0..16 {
        let mut bytes = [0u8; 4];
        let mut file = fs::File::open("/dev/urandom")?;
        file.read_exact(&mut bytes)?;
        let key = u32::from_ne_bytes(bytes);
        if key != 0 && used.insert(key) {
            return Ok(key);
        }
    }
    Err(io::Error::new(
        io::ErrorKind::Other,
        "could not allocate a tcp rkey",
    ))
}

#[derive(Debug)]
struct Screened {
    purpose: QpPurpose,
    cpu: u16,
    node_id: u16,
}

fn screen_private(
    pdata: Option<&ConnPrivateData>,
    epoch: u32,
    chunk_bytes: Option<usize>,
) -> Result<Screened, String> {
    let pdata = pdata.ok_or("missing rs_conn_pdata")?;
    let purpose = pdata.validate(Some(epoch)).map_err(|err| err.to_string())?;
    let chunk_bytes = chunk_bytes.ok_or("no chunk exported")?;
    if let Some(reason) = chunk_size_error(pdata.chunk_size_mb(), chunk_bytes) {
        return Err(format!(
            "{reason}: client {} MiB, provider {} MiB",
            pdata.chunk_size_mb(),
            chunk_bytes >> 20
        ));
    }
    Ok(Screened {
        purpose,
        cpu: pdata.cpu(),
        node_id: pdata.node_id(),
    })
}

fn screen_slot(
    active: usize,
    max_qp: i32,
    replacing: bool,
    same_device: bool,
    dev_name: &str,
) -> Result<(), String> {
    if !admit_passive_qp(active, max_qp, replacing) {
        return Err(format!("rdma device QP limit {max_qp} reached"));
    }
    if !same_device {
        return Err(format!(
            "connection arrived on a different RDMA device than {dev_name}"
        ));
    }
    Ok(())
}

fn listen_addr_on_device(listen_addr: SocketAddrV4, dev_name: &str) -> io::Result<SocketAddrV4> {
    if !listen_addr.ip().is_unspecified() {
        return Ok(listen_addr);
    }
    let ip = rdma_dev_ipv4(dev_name).ok_or_else(|| {
        io::Error::new(
            io::ErrorKind::AddrNotAvailable,
            format!("RDMA device {dev_name} has no IPv4 address"),
        )
    })?;
    Ok(SocketAddrV4::new(ip, listen_addr.port()))
}

fn read_boot_id_lo() -> u64 {
    if let Ok(s) = std::env::var("ROSWAP_TEST_BOOT_ID") {
        let hex: String = s
            .chars()
            .filter(|c| c.is_ascii_hexdigit())
            .take(16)
            .collect();
        if let Ok(v) = u64::from_str_radix(&hex, 16) {
            if v != 0 {
                return v;
            }
        }
    }
    if let Ok(s) = fs::read_to_string("/proc/sys/kernel/random/boot_id") {
        let hex: String = s
            .chars()
            .filter(|c| c.is_ascii_hexdigit())
            .take(16)
            .collect();
        if let Ok(v) = u64::from_str_radix(&hex, 16) {
            return v;
        }
    }
    0
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::rdma::QpPurpose;
    use std::ffi::c_void;
    use std::net::Ipv4Addr;
    use std::os::unix::fs::MetadataExt;
    use std::path::Path;

    fn test_dir(name: &str) -> PathBuf {
        let base = std::env::var("ROSWAP_CHUNK_DIR").unwrap_or_else(|_| "/dev/shm".to_string());
        PathBuf::from(base).join(name)
    }

    fn mount_huge_mode(dir: &Path) -> Option<String> {
        let dir = dir.canonicalize().unwrap_or_else(|_| dir.to_path_buf());
        let text = fs::read_to_string("/proc/self/mountinfo").ok()?;
        let mut best: Option<(usize, String)> = None;
        for line in text.lines() {
            let Some((left, right)) = line.split_once(" - ") else {
                continue;
            };
            let mountpoint = left.split_whitespace().nth(4)?;
            let superopts = right.split_whitespace().nth(2).unwrap_or("");
            if !dir.starts_with(mountpoint) {
                continue;
            }
            let Some(mode) = superopts
                .split(',')
                .find_map(|opt| opt.strip_prefix("huge="))
            else {
                continue;
            };
            if best
                .as_ref()
                .map(|(len, _)| mountpoint.len() > *len)
                .unwrap_or(true)
            {
                best = Some((mountpoint.len(), mode.to_string()));
            }
        }
        best.map(|(_, mode)| mode)
    }

    fn expect_huge_pages(dir: &Path) -> bool {
        if let Some(mode) = mount_huge_mode(dir) {
            return matches!(mode.as_str(), "always" | "advise" | "within_size" | "force");
        }
        let enabled = fs::read_to_string("/sys/kernel/mm/transparent_hugepage/shmem_enabled")
            .unwrap_or_default();
        ["[always]", "[advise]", "[within_size]", "[force]"]
            .iter()
            .any(|flag| enabled.contains(flag))
    }

    fn shmem_pmd_mapped_kb(path: &Path) -> u64 {
        let text = fs::read_to_string("/proc/self/smaps").unwrap();
        let needle = path.to_string_lossy();
        let mut in_region = false;
        for line in text.lines() {
            if smaps_header(line) {
                in_region = line.contains(needle.as_ref());
                continue;
            }
            if in_region {
                if let Some(rest) = line.strip_prefix("ShmemPmdMapped:") {
                    return rest.split_whitespace().next().unwrap().parse().unwrap();
                }
            }
        }
        0
    }

    fn smaps_header(line: &str) -> bool {
        let Some(range) = line.split_whitespace().next() else {
            return false;
        };
        let Some((start, end)) = range.split_once('-') else {
            return false;
        };
        !start.is_empty()
            && !end.is_empty()
            && start.chars().all(|c| c.is_ascii_hexdigit())
            && end.chars().all(|c| c.is_ascii_hexdigit())
    }

    fn resident_pages(addr: *const u8, len: usize) -> usize {
        let pages = len / crate::chunk::PAGE_SIZE;
        let mut vec = vec![0u8; pages];
        let rc = unsafe { sys::mincore(addr as *mut _, len, vec.as_mut_ptr()) };
        assert_eq!(rc, 0, "{}", io::Error::last_os_error());
        vec.iter().filter(|b| *b & 1 == 1).count()
    }

    #[test]
    fn connection_screen_rejects_bad_private_data_and_a_full_device() {
        assert_eq!(
            screen_private(None, 1, Some(64 << 20)).unwrap_err(),
            "missing rs_conn_pdata"
        );
        let mut bad = ConnPrivateData::new(QpPurpose::Fault, 0, 1, 1);
        bad.magic_be = 0;
        assert!(screen_private(Some(&bad), 1, Some(64 << 20))
            .unwrap_err()
            .contains("magic"));
        let mut epoch = ConnPrivateData::new(QpPurpose::Fault, 0, 1, 9);
        epoch.set_chunk_size_mb(64);
        assert!(screen_private(Some(&epoch), 1, Some(64 << 20))
            .unwrap_err()
            .contains("epoch"));
        let mut size = ConnPrivateData::new(QpPurpose::Bulk, 2, 4, 1);
        size.set_chunk_size_mb(32);
        assert!(screen_private(Some(&size), 1, Some(64 << 20))
            .unwrap_err()
            .contains("mismatch"));
        assert!(screen_private(Some(&size), 1, None)
            .unwrap_err()
            .contains("no chunk"));
        let mut ok = ConnPrivateData::new(QpPurpose::Heartbeat, 3, 7, 1);
        ok.set_chunk_size_mb(64);
        let screened = screen_private(Some(&ok), 1, Some(64 << 20)).unwrap();
        assert_eq!(screened.purpose, QpPurpose::Heartbeat);
        assert_eq!(screened.cpu, 3);
        assert_eq!(screened.node_id, 7);
        assert!(screen_slot(4, 4, false, true, "rxe0")
            .unwrap_err()
            .contains("QP limit"));
        assert!(screen_slot(4, 4, true, true, "rxe0").is_ok());
        assert!(screen_slot(1, 4, false, false, "rxe0")
            .unwrap_err()
            .contains("different RDMA device"));
    }

    #[test]
    fn test_boot_id_override_rejects_zero_and_garbage() {
        let saved = std::env::var("ROSWAP_TEST_BOOT_ID").ok();
        std::env::set_var("ROSWAP_TEST_BOOT_ID", "00000000000000ab");
        assert_eq!(read_boot_id_lo(), 0xab);
        std::env::set_var("ROSWAP_TEST_BOOT_ID", "0");
        let real = read_boot_id_lo();
        std::env::set_var("ROSWAP_TEST_BOOT_ID", "zz");
        assert_eq!(read_boot_id_lo(), real);
        match saved {
            Some(v) => std::env::set_var("ROSWAP_TEST_BOOT_ID", v),
            None => std::env::remove_var("ROSWAP_TEST_BOOT_ID"),
        }
    }

    #[test]
    fn reopen_rejects_a_different_length() {
        let rdma = RdmaDeviceContext::open(None).expect("open RDMA device");
        let test_dir = test_dir("roswap-test-chunk-len");
        let _ = fs::remove_dir_all(&test_dir);
        {
            let chunk =
                Chunk::create(rdma.pd(), &test_dir, 1, 1, 4 << 20).expect("create 4MB chunk");
            drop(chunk);
        }
        match Chunk::create(rdma.pd(), &test_dir, 1, 1, 8 << 20) {
            Err(err) => assert_eq!(err.kind(), io::ErrorKind::InvalidInput),
            Ok(_) => panic!("different length was accepted"),
        }
        let _ = fs::remove_dir_all(&test_dir);
    }

    #[test]
    fn test_chunk_mr_and_persistence_across_reopen() {
        let rdma = RdmaDeviceContext::open(None).expect("open RDMA device");
        let test_dir = test_dir("roswap-test-chunk");
        let _ = fs::remove_dir_all(&test_dir);

        let rkey_first;
        {
            let mut chunk =
                Chunk::create(rdma.pd(), &test_dir, 7, 1, 4 << 20).expect("create 4MB chunk");
            assert_ne!(chunk.rkey(), 0);
            assert_ne!(chunk.lkey(), 0);
            let blocks = fs::metadata(&chunk.file_path).unwrap().blocks();
            assert!(blocks * 512 >= chunk.len() as u64);
            assert_eq!(
                resident_pages(chunk.as_slice().as_ptr(), chunk.len()),
                chunk.len() / 4096
            );
            if expect_huge_pages(&test_dir) {
                let kb = shmem_pmd_mapped_kb(&chunk.file_path);
                assert!(
                    kb * 1024 >= (2 << 20),
                    "ShmemPmdMapped is {kb} kB; MADV_HUGEPAGE did not allocate a huge page"
                );
            }
            rkey_first = chunk.rkey();
            chunk.as_mut_slice()[0..8].copy_from_slice(b"ROSWAP01");
        }

        let chunk_reopened =
            Chunk::create(rdma.pd(), &test_dir, 7, 1, 4 << 20).expect("reopen chunk");
        assert_eq!(&chunk_reopened.as_slice()[0..8], b"ROSWAP01");
        assert_ne!(chunk_reopened.rkey(), 0);
        let _ = rkey_first;

        chunk_reopened
            .release_and_unlink()
            .expect("unlink chunk file");
        let _ = fs::remove_dir_all(&test_dir);
    }

    #[test]
    fn test_provider_one_sided_rdma_write_and_read_loopback() {
        let listen_addr = SocketAddrV4::new(Ipv4Addr::UNSPECIFIED, 18599);
        let grpc_addr = SocketAddr::from((Ipv4Addr::UNSPECIFIED, 12220));
        let test_dir = test_dir("roswap-test-rdma");
        let _ = fs::remove_dir_all(&test_dir);

        let cfg = ProviderConfig {
            device_name: None,
            listen_addr,
            grpc_addr,
            mem_dir: test_dir.clone(),
            chunk_size_mb: 4,
            num_chunks: 1,
            node_epoch: 3,
            node_id: 1,
            controller_addr: String::new(),
            transport: Transport::Rdma,
            token: String::new(),
            tls_cert: None,
            tls_key: None,
            tls_ca: None,
            tls_name: default_tls_name(),
        };

        let mut provider = ProviderRuntime::init(&cfg).expect("init provider");
        let connect_addr = provider.config.listen_addr;
        let remote_chunk_addr = provider.chunks[0].addr();
        let remote_chunk_rkey = provider.chunks[0].rkey();
        let exported = provider.exported_chunks();
        assert_eq!(exported.len(), 1);
        assert_eq!(exported[0].gid, 0);
        assert_eq!(exported[0].epoch, 3);
        assert_eq!(exported[0].raddr, remote_chunk_addr);
        assert_eq!(exported[0].rkey, remote_chunk_rkey);
        assert_eq!(exported[0].size_mb, 4);
        let remote_hb_addr = provider.heartbeat.addr();
        let remote_hb_rkey = provider.heartbeat.rkey();

        let stop = Arc::new(AtomicBool::new(false));
        let stop_bg = Arc::clone(&stop);

        let server_thread = thread::spawn(move || {
            provider.run_until_stopped(stop_bg).expect("provider loop");
            provider
        });

        unsafe {
            let ch = sys::rdma_create_event_channel();
            assert!(!ch.is_null());

            let mut cid: *mut sys::rdma_cm_id = std::ptr::null_mut();
            assert_eq!(
                sys::rdma_create_id(ch, &mut cid, std::ptr::null_mut(), sys::RDMA_PS_TCP),
                0
            );

            let mut dst = sockaddr_from_v4(connect_addr);
            assert_eq!(
                sys::rdma_resolve_addr(
                    cid,
                    std::ptr::null_mut(),
                    &mut dst as *mut sys::sockaddr_in as *mut sys::sockaddr,
                    2000
                ),
                0
            );

            let mut ev: *mut sys::rdma_cm_event = std::ptr::null_mut();
            assert_eq!(sys::rdma_get_cm_event(ch, &mut ev), 0);
            assert_eq!((*ev).event, sys::RDMA_CM_EVENT_ADDR_RESOLVED);
            sys::rdma_ack_cm_event(ev);

            assert_eq!(sys::rdma_resolve_route(cid, 2000), 0);
            assert_eq!(sys::rdma_get_cm_event(ch, &mut ev), 0);
            assert_eq!((*ev).event, sys::RDMA_CM_EVENT_ROUTE_RESOLVED);
            sys::rdma_ack_cm_event(ev);

            let pd = sys::ibv_alloc_pd((*cid).verbs);
            assert!(!pd.is_null());
            let cq = sys::ibv_create_cq(
                (*cid).verbs,
                32,
                std::ptr::null_mut(),
                std::ptr::null_mut(),
                0,
            );
            assert!(!cq.is_null());

            let mut qp_attr = sys::ibv_qp_init_attr {
                qp_context: std::ptr::null_mut(),
                send_cq: cq,
                recv_cq: cq,
                srq: std::ptr::null_mut(),
                cap: sys::ibv_qp_cap {
                    max_send_wr: 16,
                    max_recv_wr: 16,
                    max_send_sge: 1,
                    max_recv_sge: 1,
                    max_inline_data: 0,
                },
                qp_type: sys::IBV_QPT_RC,
                sq_sig_all: 0,
            };
            assert_eq!(sys::rdma_create_qp(cid, pd, &mut qp_attr), 0);

            let mut pdata = ConnPrivateData::new(QpPurpose::Fault, 0, 1, 3);
            pdata.set_chunk_size_mb(cfg.chunk_size_mb as u32);
            let mut conn_param = sys::rdma_conn_param {
                private_data: &pdata as *const ConnPrivateData as *const c_void,
                private_data_len: std::mem::size_of::<ConnPrivateData>() as u8,
                responder_resources: 16,
                initiator_depth: 16,
                flow_control: 1,
                retry_count: 4,
                rnr_retry_count: 3,
                srq: 0,
                qp_num: 0,
            };
            assert_eq!(sys::rdma_connect(cid, &mut conn_param), 0);
            assert_eq!(sys::rdma_get_cm_event(ch, &mut ev), 0);
            assert_eq!((*ev).event, sys::RDMA_CM_EVENT_ESTABLISHED);
            sys::rdma_ack_cm_event(ev);

            let mut write_buf = vec![0u8; 4096];
            for (i, b) in write_buf.iter_mut().enumerate() {
                *b = ((i * 31 + 7) & 0xFF) as u8;
            }
            let mut read_buf = vec![0u8; 4096];

            let write_mr = sys::ibv_reg_mr(
                pd,
                write_buf.as_mut_ptr() as *mut c_void,
                4096,
                sys::IBV_ACCESS_LOCAL_WRITE,
            );
            let read_mr = sys::ibv_reg_mr(
                pd,
                read_buf.as_mut_ptr() as *mut c_void,
                4096,
                sys::IBV_ACCESS_LOCAL_WRITE,
            );
            assert!(!write_mr.is_null() && !read_mr.is_null());

            let page_offset = 64 * 1024;
            let mut sge_w = sys::ibv_sge {
                addr: write_buf.as_ptr() as u64,
                length: 4096,
                lkey: (*write_mr).lkey,
            };
            let mut wr_w: sys::ibv_send_wr = std::mem::zeroed();
            wr_w.wr_id = 101;
            wr_w.sg_list = &mut sge_w;
            wr_w.num_sge = 1;
            wr_w.opcode = sys::IBV_WR_RDMA_WRITE;
            wr_w.send_flags = sys::IBV_SEND_SIGNALED;
            wr_w.wr.rdma.remote_addr = remote_chunk_addr + page_offset;
            wr_w.wr.rdma.rkey = remote_chunk_rkey;

            let mut bad_wr: *mut sys::ibv_send_wr = std::ptr::null_mut();
            assert_eq!(sys::ibv_post_send((*cid).qp, &mut wr_w, &mut bad_wr), 0);

            let mut wc: sys::ibv_wc = std::mem::zeroed();
            while sys::ibv_poll_cq(cq, 1, &mut wc) == 0 {}
            assert_eq!(wc.status, sys::IBV_WC_SUCCESS);
            assert_eq!(wc.wr_id, 101);

            let mut sge_r = sys::ibv_sge {
                addr: read_buf.as_mut_ptr() as u64,
                length: 4096,
                lkey: (*read_mr).lkey,
            };
            let mut wr_r: sys::ibv_send_wr = std::mem::zeroed();
            wr_r.wr_id = 102;
            wr_r.sg_list = &mut sge_r;
            wr_r.num_sge = 1;
            wr_r.opcode = sys::IBV_WR_RDMA_READ;
            wr_r.send_flags = sys::IBV_SEND_SIGNALED;
            wr_r.wr.rdma.remote_addr = remote_chunk_addr + page_offset;
            wr_r.wr.rdma.rkey = remote_chunk_rkey;

            assert_eq!(sys::ibv_post_send((*cid).qp, &mut wr_r, &mut bad_wr), 0);
            while sys::ibv_poll_cq(cq, 1, &mut wc) == 0 {}
            assert_eq!(wc.status, sys::IBV_WC_SUCCESS);
            assert_eq!(wc.wr_id, 102);
            assert_eq!(write_buf, read_buf);

            let mut hb_sge = sys::ibv_sge {
                addr: read_buf.as_mut_ptr() as u64,
                length: 8,
                lkey: (*read_mr).lkey,
            };
            let mut wr_hb: sys::ibv_send_wr = std::mem::zeroed();
            wr_hb.wr_id = 103;
            wr_hb.sg_list = &mut hb_sge;
            wr_hb.num_sge = 1;
            wr_hb.opcode = sys::IBV_WR_RDMA_READ;
            wr_hb.send_flags = sys::IBV_SEND_SIGNALED;
            wr_hb.wr.rdma.remote_addr = remote_hb_addr;
            wr_hb.wr.rdma.rkey = remote_hb_rkey;

            assert_eq!(sys::ibv_post_send((*cid).qp, &mut wr_hb, &mut bad_wr), 0);
            while sys::ibv_poll_cq(cq, 1, &mut wc) == 0 {}
            assert_eq!(wc.status, sys::IBV_WC_SUCCESS);
            let tick_val = u64::from_ne_bytes(read_buf[0..8].try_into().unwrap());
            assert!(tick_val >= 1);

            let _ = sys::rdma_disconnect(cid);
            let _ = sys::ibv_dereg_mr(write_mr);
            let _ = sys::ibv_dereg_mr(read_mr);
            sys::rdma_destroy_qp(cid);
            let _ = sys::ibv_destroy_cq(cq);
            let _ = sys::ibv_dealloc_pd(pd);
            let _ = sys::rdma_destroy_id(cid);
            sys::rdma_destroy_event_channel(ch);
        }

        stop.store(true, Ordering::Relaxed);
        let mut provider = server_thread.join().expect("join server thread");
        for chunk in provider.chunks.drain(..) {
            let _ = chunk.release_and_unlink();
        }
        let _ = fs::remove_dir_all(&test_dir);
    }
}
