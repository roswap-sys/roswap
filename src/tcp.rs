// SPDX-License-Identifier: GPL-2.0
//! Provider side of the TCP transport. One thread per kernel socket moves
//! pages; the kernel socket is the one marked `SOCK_MEMALLOC`.

use crate::rdma::{chunk_size_error, ConnPrivateData};
use log::info;
use std::io::{self, Read, Write};
use std::net::{SocketAddr, TcpListener};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::Duration;

pub const TCP_MAGIC: u32 = 0x5253_5450;
pub const TCP_VERSION: u16 = 1;
pub const OP_READ: u8 = 1;
pub const OP_WRITE: u8 = 2;
pub const OP_HB: u8 = 3;
pub const ST_OK: u8 = 0;
pub const ST_IO: u8 = 1;
pub const ST_KEY: u8 = 2;
pub const MAX_BYTES: usize = 16 * 4096;

pub struct Region {
    pub base: u64,
    pub len: u64,
    pub rkey: u32,
    pub ptr: *mut u8,
}

unsafe impl Send for Region {}
unsafe impl Sync for Region {}

pub struct TcpMemory {
    regions: Mutex<Vec<Region>>,
    epoch: u32,
    chunk_bytes: usize,
}

unsafe impl Send for TcpMemory {}
unsafe impl Sync for TcpMemory {}

impl TcpMemory {
    pub fn new(regions: Vec<Region>, epoch: u32, chunk_bytes: usize) -> Self {
        Self {
            regions: Mutex::new(regions),
            epoch,
            chunk_bytes,
        }
    }

    pub fn push(&self, region: Region) {
        self.regions
            .lock()
            .unwrap_or_else(|err| err.into_inner())
            .push(region);
    }

    fn resolve(&self, addr: u64, rkey: u32, len: u32) -> Result<*mut u8, u8> {
        let len = len as u64;
        if len == 0 {
            return Err(ST_IO);
        }
        let regions = self
            .regions
            .lock()
            .unwrap_or_else(|err| err.into_inner());
        for region in regions.iter() {
            if region.rkey != rkey || region.ptr.is_null() {
                continue;
            }
            let Some(end) = addr.checked_add(len) else {
                return Err(ST_IO);
            };
            let region_end = match region.base.checked_add(region.len) {
                Some(end) => end,
                None => continue,
            };
            if addr >= region.base && end <= region_end {
                let off = (addr - region.base) as usize;
                return Ok(unsafe { region.ptr.add(off) });
            }
        }
        Err(ST_KEY)
    }
}

pub struct TcpServer {
    local: SocketAddr,
    stop: Arc<AtomicBool>,
    accept: Option<JoinHandle<()>>,
    conns: Arc<Mutex<Vec<JoinHandle<()>>>>,
    memory: Arc<TcpMemory>,
}

impl TcpServer {
    pub fn bind(addr: SocketAddr, memory: TcpMemory) -> io::Result<Self> {
        let listener = TcpListener::bind(addr)?;
        listener.set_nonblocking(true)?;
        let bound = listener.local_addr()?;
        info!("tcp provider listening on {bound}");
        let stop = Arc::new(AtomicBool::new(false));
        let conns = Arc::new(Mutex::new(Vec::new()));
        let memory = Arc::new(memory);
        let accept = {
            let stop = Arc::clone(&stop);
            let conns = Arc::clone(&conns);
            let memory = Arc::clone(&memory);
            thread::spawn(move || accept_loop(listener, memory, stop, conns))
        };
        Ok(Self {
            local: bound,
            stop,
            accept: Some(accept),
            conns,
            memory,
        })
    }

    pub fn memory(&self) -> Arc<TcpMemory> {
        Arc::clone(&self.memory)
    }

    pub fn connections(&self) -> usize {
        self.conns
            .lock()
            .unwrap_or_else(|err| err.into_inner())
            .len()
    }

    pub fn local_addr(&self) -> SocketAddr {
        self.local
    }
}

impl Drop for TcpServer {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
        if let Some(handle) = self.accept.take() {
            let _ = handle.join();
        }
        let handles = std::mem::take(&mut *self.conns.lock().unwrap_or_else(|err| err.into_inner()));
        for handle in handles {
            let _ = handle.join();
        }
    }
}

fn accept_loop(
    listener: TcpListener,
    memory: Arc<TcpMemory>,
    stop: Arc<AtomicBool>,
    conns: Arc<Mutex<Vec<JoinHandle<()>>>>,
) {
    while !stop.load(Ordering::Relaxed) {
        match listener.accept() {
            Ok((mut stream, _)) => {
                let _ = stream.set_nodelay(true);
                let _ = stream.set_nonblocking(false);
                let _ = stream.set_read_timeout(Some(Duration::from_millis(200)));
                let _ = stream.set_write_timeout(Some(Duration::from_secs(30)));
                let memory = Arc::clone(&memory);
                let stop = Arc::clone(&stop);
                let handle = thread::spawn(move || {
                    if let Err(err) = serve_socket(&mut stream, &memory, &stop) {
                        if err.kind() != io::ErrorKind::UnexpectedEof {
                            log::debug!("tcp connection closed: {err}");
                        }
                    }
                });
                conns
                    .lock()
                    .unwrap_or_else(|err| err.into_inner())
                    .push(handle);
            }
            Err(err) if timed_out(&err) => {
                thread::sleep(Duration::from_millis(50));
                continue;
            }
            Err(err) => {
                if !stop.load(Ordering::Relaxed) {
                    log::warn!("tcp accept failed: {err}");
                }
                break;
            }
        }
    }
}

fn timed_out(err: &io::Error) -> bool {
    err.kind() == io::ErrorKind::TimedOut || err.kind() == io::ErrorKind::WouldBlock
}

pub fn serve_socket<S: Read + Write>(
    sock: &mut S,
    memory: &TcpMemory,
    stop: &AtomicBool,
) -> io::Result<()> {
    if !handshake(sock, memory)? {
        return Ok(());
    }
    let mut scratch = vec![0u8; MAX_BYTES];
    while !stop.load(Ordering::Relaxed) {
        let hdr = match read_hdr(sock) {
            Ok(hdr) => hdr,
            Err(err) if timed_out(&err) => continue,
            Err(err) if err.kind() == io::ErrorKind::UnexpectedEof => return Ok(()),
            Err(err) => return Err(err),
        };
        if hdr.magic != TCP_MAGIC || hdr.version != TCP_VERSION {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "bad tcp request header",
            ));
        }
        if hdr.len as usize > MAX_BYTES {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "tcp request is larger than 64KiB",
            ));
        }
        match hdr.op {
            OP_WRITE => {
                if !page_len(hdr.len) {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "tcp write length is not a multiple of 4KiB",
                    ));
                }
                read_full(sock, &mut scratch[..hdr.len as usize])?;
                let status = match memory.resolve(hdr.addr, hdr.rkey, hdr.len) {
                    Ok(dst) => {
                        unsafe {
                            std::ptr::copy_nonoverlapping(
                                scratch.as_ptr(),
                                dst,
                                hdr.len as usize,
                            );
                        }
                        ST_OK
                    }
                    Err(status) => status,
                };
                write_hdr(sock, &hdr, status, hdr.len)?;
            }
            OP_READ | OP_HB => {
                if hdr.op == OP_READ && !page_len(hdr.len) {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "tcp read length is not a multiple of 4KiB",
                    ));
                }
                if hdr.op == OP_HB && (hdr.len == 0 || hdr.len as usize > 4096) {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "tcp heartbeat length is invalid",
                    ));
                }
                match memory.resolve(hdr.addr, hdr.rkey, hdr.len) {
                    Ok(src) => {
                        unsafe {
                            std::ptr::copy_nonoverlapping(
                                src,
                                scratch.as_mut_ptr(),
                                hdr.len as usize,
                            );
                        }
                        write_hdr(sock, &hdr, ST_OK, hdr.len)?;
                        write_full(sock, &scratch[..hdr.len as usize])?;
                    }
                    Err(status) => write_hdr(sock, &hdr, status, 0)?,
                }
            }
            _ => {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "unknown tcp opcode",
                ))
            }
        }
    }
    Ok(())
}

fn page_len(len: u32) -> bool {
    len > 0 && len as usize <= MAX_BYTES && len.is_multiple_of(4096)
}

fn handshake<S: Read + Write>(sock: &mut S, memory: &TcpMemory) -> io::Result<bool> {
    let mut buf = [0u8; 48];
    read_full(sock, &mut buf)?;
    if std::mem::size_of::<ConnPrivateData>() != 48 {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "rs_conn_pdata is not 48 bytes",
        ));
    }
    let pdata = unsafe { std::ptr::read_unaligned(buf.as_ptr() as *const ConnPrivateData) };
    let ok = pdata.validate(Some(memory.epoch)).is_ok()
        && chunk_size_error(pdata.chunk_size_mb(), memory.chunk_bytes).is_none();
    let status: u32 = if ok { 0 } else { 1 };
    write_full(sock, &status.to_le_bytes())?;
    Ok(ok)
}

struct Hdr {
    magic: u32,
    len: u32,
    addr: u64,
    rkey: u32,
    version: u16,
    op: u8,
    status: u8,
}

fn read_hdr<S: Read>(sock: &mut S) -> io::Result<Hdr> {
    let mut buf = [0u8; 24];
    read_full(sock, &mut buf)?;
    Ok(decode_hdr(&buf))
}

fn write_hdr<S: Write>(sock: &mut S, req: &Hdr, status: u8, len: u32) -> io::Result<()> {
    let bytes = encode_hdr(&Hdr {
        magic: TCP_MAGIC,
        len,
        addr: req.addr,
        rkey: req.rkey,
        version: TCP_VERSION,
        op: req.op,
        status,
    });
    write_full(sock, &bytes)
}

fn encode_hdr(hdr: &Hdr) -> [u8; 24] {
    let mut buf = [0u8; 24];
    buf[0..4].copy_from_slice(&hdr.magic.to_le_bytes());
    buf[4..8].copy_from_slice(&hdr.len.to_le_bytes());
    buf[8..16].copy_from_slice(&hdr.addr.to_le_bytes());
    buf[16..20].copy_from_slice(&hdr.rkey.to_le_bytes());
    buf[20..22].copy_from_slice(&hdr.version.to_le_bytes());
    buf[22] = hdr.op;
    buf[23] = hdr.status;
    buf
}

fn decode_hdr(buf: &[u8; 24]) -> Hdr {
    Hdr {
        magic: u32::from_le_bytes(buf[0..4].try_into().unwrap()),
        len: u32::from_le_bytes(buf[4..8].try_into().unwrap()),
        addr: u64::from_le_bytes(buf[8..16].try_into().unwrap()),
        rkey: u32::from_le_bytes(buf[16..20].try_into().unwrap()),
        version: u16::from_le_bytes(buf[20..22].try_into().unwrap()),
        op: buf[22],
        status: buf[23],
    }
}

fn read_full<S: Read>(sock: &mut S, buf: &mut [u8]) -> io::Result<()> {
    let mut off = 0;
    while off < buf.len() {
        match sock.read(&mut buf[off..]) {
            Ok(0) => {
                return Err(io::Error::new(
                    io::ErrorKind::UnexpectedEof,
                    "short tcp read",
                ))
            }
            Ok(n) => off += n,
            Err(err) if err.kind() == io::ErrorKind::Interrupted => continue,
            Err(err) => return Err(err),
        }
    }
    Ok(())
}

fn write_full<S: Write>(sock: &mut S, buf: &[u8]) -> io::Result<()> {
    let mut off = 0;
    while off < buf.len() {
        match sock.write(&buf[off..]) {
            Ok(0) => {
                return Err(io::Error::new(
                    io::ErrorKind::WriteZero,
                    "short tcp write",
                ))
            }
            Ok(n) => off += n,
            Err(err) if err.kind() == io::ErrorKind::Interrupted => continue,
            Err(err) => return Err(err),
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::rdma::{ConnPrivateData, QpPurpose};
    use std::net::TcpStream;

    #[test]
    fn header_roundtrip_is_24_bytes() {
        let hdr = Hdr {
            magic: TCP_MAGIC,
            len: 4096,
            addr: 0x1000,
            rkey: 7,
            version: TCP_VERSION,
            op: OP_READ,
            status: ST_OK,
        };
        let bytes = encode_hdr(&hdr);
        assert_eq!(bytes.len(), 24);
        let back = decode_hdr(&bytes);
        assert_eq!(back.magic, TCP_MAGIC);
        assert_eq!(back.len, 4096);
        assert_eq!(back.addr, 0x1000);
        assert_eq!(back.rkey, 7);
        assert_eq!(back.version, TCP_VERSION);
        assert_eq!(back.op, OP_READ);
        assert_eq!(back.status, ST_OK);
        assert_eq!(std::mem::size_of::<ConnPrivateData>(), 48);
    }

    fn exchange(
        sock: &mut TcpStream,
        op: u8,
        addr: u64,
        rkey: u32,
        payload: &[u8],
    ) -> io::Result<Vec<u8>> {
        let len = if op == OP_WRITE {
            payload.len() as u32
        } else {
            4096
        };
        let hdr = encode_hdr(&Hdr {
            magic: TCP_MAGIC,
            len,
            addr,
            rkey,
            version: TCP_VERSION,
            op,
            status: ST_OK,
        });
        sock.write_all(&hdr)?;
        if op == OP_WRITE {
            sock.write_all(payload)?;
        }
        let mut raw = [0u8; 24];
        sock.read_exact(&mut raw)?;
        let rsp = decode_hdr(&raw);
        if rsp.status == ST_KEY {
            return Err(io::Error::new(io::ErrorKind::PermissionDenied, "rkey"));
        }
        if rsp.status != ST_OK {
            return Err(io::Error::new(io::ErrorKind::Other, "tcp status"));
        }
        if op == OP_WRITE {
            return Ok(Vec::new());
        }
        let mut body = vec![0u8; rsp.len as usize];
        sock.read_exact(&mut body)?;
        Ok(body)
    }

    #[test]
    fn loopback_uses_an_ephemeral_port() {
        let mut backing = vec![0u8; 4096];
        let base = backing.as_mut_ptr() as u64;
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let memory = Arc::new(TcpMemory::new(
            vec![Region {
                base,
                len: 4096,
                rkey: 4,
                ptr: backing.as_mut_ptr(),
            }],
            1,
            1 << 20,
        ));
        let stop = Arc::new(AtomicBool::new(false));
        let server = {
            let memory = Arc::clone(&memory);
            let stop = Arc::clone(&stop);
            thread::spawn(move || {
                let (mut stream, _) = listener.accept().unwrap();
                let _ = serve_socket(&mut stream, &memory, &stop);
            })
        };
        let mut client = TcpStream::connect(addr).unwrap();
        client.set_read_timeout(Some(Duration::from_secs(2))).unwrap();
        let mut pdata = ConnPrivateData::new(QpPurpose::Bulk, 1, 1, 1);
        pdata.set_chunk_size_mb(1);
        let raw = unsafe {
            std::slice::from_raw_parts(
                &pdata as *const ConnPrivateData as *const u8,
                48,
            )
        };
        client.write_all(raw).unwrap();
        let mut status = [0u8; 4];
        client.read_exact(&mut status).unwrap();
        assert_eq!(u32::from_le_bytes(status), 0);
        let pattern = vec![7u8; 4096];
        exchange(&mut client, OP_WRITE, base, 4, &pattern).unwrap();
        assert_eq!(
            exchange(&mut client, OP_READ, base, 4, &[]).unwrap(),
            pattern
        );
        assert!(exchange(&mut client, OP_READ, base, 5, &[]).is_err());
        drop(client);
        stop.store(true, Ordering::Relaxed);
        let _ = server.join();
        assert_eq!(backing[0], 7);
    }

    #[test]
    fn server_accepts_a_page_and_rejects_the_wrong_key() {
        let mut backing = vec![0u8; 8192];
        let base = backing.as_mut_ptr() as u64;
        let server = TcpServer::bind(
            "127.0.0.1:0".parse().unwrap(),
            TcpMemory::new(
                vec![Region {
                    base,
                    len: backing.len() as u64,
                    rkey: 9,
                    ptr: backing.as_mut_ptr(),
                }],
                3,
                1 << 20,
            ),
        )
        .unwrap();
        let mut client = TcpStream::connect(server.local_addr()).unwrap();
        client
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();
        let mut pdata = ConnPrivateData::new(QpPurpose::Fault, 0, 1, 3);
        pdata.set_chunk_size_mb(1);
        let raw = unsafe {
            std::slice::from_raw_parts(&pdata as *const ConnPrivateData as *const u8, 48)
        };
        client.write_all(raw).unwrap();
        let mut status = [0u8; 4];
        client.read_exact(&mut status).unwrap();
        assert_eq!(u32::from_le_bytes(status), 0);
        let mut page = vec![0x5au8; 4096];
        page[0] = 0x11;
        page[4095] = 0x22;
        exchange(&mut client, OP_WRITE, base, 9, &page).unwrap();
        assert_eq!(exchange(&mut client, OP_READ, base, 9, &[]).unwrap(), page);
        assert!(exchange(&mut client, OP_READ, base, 8, &[]).is_err());
        assert_eq!(
            exchange(&mut client, OP_READ, base + 4096, 9, &[]).unwrap(),
            vec![0u8; 4096]
        );
        drop(client);
        drop(server);
        assert_eq!(backing[0], 0x11);
        assert_eq!(backing[4095], 0x22);
    }
}
