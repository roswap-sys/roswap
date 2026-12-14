// SPDX-License-Identifier: GPL-2.0
//! Reclaim pages a forked child swapped back in.
//!
//! Those pages are mapped only in the child, and they are clean copies of
//! slots that already exist, so `MADV_PAGEOUT` does not write them again.
//! Pages still shared with the parent have mapcount 2 and the kernel leaves
//! them alone.

use serde::Deserialize;
use std::fs;
use std::io::{self, ErrorKind};
use std::os::raw::{c_int, c_long, c_void};
use std::path::Path;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;
use std::time::{Duration, Instant};

const MADV_COLD: c_int = 20;
const MADV_PAGEOUT: c_int = 21;
const SYS_PIDFD_OPEN: c_long = 434;
const SYS_PROCESS_MADVISE: c_long = 440;
const UIO_MAXIOV: usize = 1024;

#[derive(Clone, Debug, Deserialize, PartialEq, Eq)]
#[serde(deny_unknown_fields)]
pub struct ForkReclaimConfig {
    pub target: String,
    #[serde(default = "default_interval")]
    pub interval_ms: u64,
    #[serde(default = "default_advice")]
    pub advice: String,
}

fn default_interval() -> u64 {
    100
}

fn default_advice() -> String {
    "pageout".to_string()
}

impl ForkReclaimConfig {
    pub fn validate(&self) -> io::Result<()> {
        if self.target.is_empty() {
            return Err(io::Error::new(
                ErrorKind::InvalidData,
                "fork_reclaim.target is empty",
            ));
        }
        advice_of(&self.advice)?;
        if self.interval_ms == 0 {
            return Err(io::Error::new(
                ErrorKind::InvalidData,
                "fork_reclaim.interval_ms must be non-zero",
            ));
        }
        Ok(())
    }
}

fn advice_of(name: &str) -> io::Result<c_int> {
    match name {
        "pageout" => Ok(MADV_PAGEOUT),
        "cold" => Ok(MADV_COLD),
        other => Err(io::Error::new(
            ErrorKind::InvalidData,
            format!("fork_reclaim.advice must be pageout or cold, got {other}"),
        )),
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MapRange {
    pub start: u64,
    pub end: u64,
}

/// Private anonymous writable ranges. File mappings and special kernel
/// regions stay resident.
pub fn anonymous_ranges(maps: &str) -> Vec<MapRange> {
    let mut out = Vec::new();
    for line in maps.lines() {
        let mut parts = line.split_whitespace();
        let Some(addrs) = parts.next() else { continue };
        let Some(perms) = parts.next() else { continue };
        if !perms.starts_with("rw") || !perms.contains('p') {
            continue;
        }
        let Some(_offset) = parts.next() else {
            continue;
        };
        let Some(_dev) = parts.next() else { continue };
        let Some(inode) = parts.next() else { continue };
        if inode != "0" {
            continue;
        }
        let path = parts.next().unwrap_or("");
        if path.starts_with('/') || path == "[vdso]" || path == "[vvar]" || path == "[vsyscall]" {
            continue;
        }
        let Some((start, end)) = addrs.split_once('-') else {
            continue;
        };
        let Ok(start) = u64::from_str_radix(start, 16) else {
            continue;
        };
        let Ok(end) = u64::from_str_radix(end, 16) else {
            continue;
        };
        if end > start {
            out.push(MapRange { start, end });
        }
    }
    out
}

pub fn parse_children(text: &str) -> Vec<i32> {
    text.split_whitespace()
        .filter_map(|tok| tok.parse().ok())
        .filter(|pid| *pid > 0)
        .collect()
}

pub fn run(cfg: ForkReclaimConfig, stop: std::sync::Arc<AtomicBool>) {
    let advice = match advice_of(&cfg.advice) {
        Ok(advice) => advice,
        Err(err) => {
            log::error!("{err}");
            return;
        }
    };
    let interval = Duration::from_millis(cfg.interval_ms);
    log::info!(
        "fork reclaim watching {} every {} ms ({})",
        cfg.target,
        cfg.interval_ms,
        cfg.advice
    );
    while !stop.load(Ordering::Relaxed) {
        if let Err(err) = reclaim_once(&cfg.target, advice) {
            log::debug!("fork reclaim: {err}");
        }
        let deadline = Instant::now() + interval;
        while !stop.load(Ordering::Relaxed) && Instant::now() < deadline {
            thread::sleep(Duration::from_millis(cfg.interval_ms.min(50)));
        }
    }
}

fn reclaim_once(target: &str, advice: c_int) -> io::Result<()> {
    for pid in target_pids(target)? {
        let children =
            fs::read_to_string(format!("/proc/{pid}/task/{pid}/children")).unwrap_or_default();
        for child in parse_children(&children) {
            if let Err(err) = advise_pid(child, advice) {
                log::debug!("fork reclaim pid {child}: {err}");
            }
        }
    }
    Ok(())
}

fn target_pids(target: &str) -> io::Result<Vec<i32>> {
    if let Ok(pid) = target.parse::<i32>() {
        if Path::new(&format!("/proc/{pid}")).exists() {
            return Ok(vec![pid]);
        }
        return Ok(Vec::new());
    }
    let mut pids = Vec::new();
    for ent in fs::read_dir("/proc")? {
        let ent = ent?;
        let name = ent.file_name();
        let Some(text) = name.to_str() else { continue };
        let Ok(pid) = text.parse::<i32>() else {
            continue;
        };
        let comm = fs::read_to_string(format!("/proc/{pid}/comm")).unwrap_or_default();
        let comm = comm.trim();
        let want = if target.len() > 15 {
            &target[..15]
        } else {
            target
        };
        if comm == want {
            pids.push(pid);
        }
    }
    Ok(pids)
}

#[repr(C)]
struct IoVec {
    base: *mut c_void,
    len: usize,
}

fn advise_pid(pid: i32, advice: c_int) -> io::Result<()> {
    let maps = fs::read_to_string(format!("/proc/{pid}/maps"))?;
    let ranges = anonymous_ranges(&maps);
    if ranges.is_empty() {
        return Ok(());
    }
    let fd = unsafe { syscall(SYS_PIDFD_OPEN, pid as c_long, 0) };
    if fd < 0 {
        return Err(io::Error::last_os_error());
    }
    let result = advise_ranges(fd as c_int, &ranges, advice);
    unsafe {
        close(fd as c_int);
    }
    result
}

fn advise_ranges(pidfd: c_int, ranges: &[MapRange], advice: c_int) -> io::Result<()> {
    let mut iov = Vec::with_capacity(ranges.len().min(UIO_MAXIOV));
    for chunk in ranges.chunks(UIO_MAXIOV) {
        iov.clear();
        for range in chunk {
            iov.push(IoVec {
                base: range.start as *mut c_void,
                len: (range.end - range.start) as usize,
            });
        }
        let rc = unsafe {
            syscall(
                SYS_PROCESS_MADVISE,
                pidfd as c_long,
                iov.as_ptr() as c_long,
                iov.len() as c_long,
                advice as c_long,
                0,
            )
        };
        if rc < 0 {
            let err = io::Error::last_os_error();
            // ESRCH: the child exited between the scan and the advise.
            if err.raw_os_error() == Some(3) {
                return Ok(());
            }
            return Err(err);
        }
    }
    Ok(())
}

extern "C" {
    fn syscall(num: c_long, ...) -> c_long;
    fn close(fd: c_int) -> c_int;
}

#[cfg(test)]
extern "C" {
    fn geteuid() -> u32;
}

#[cfg(test)]
fn euid() -> u32 {
    unsafe { geteuid() }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn anonymous_ranges_skip_file_and_special_mappings() {
        let maps = "\
00400000-00401000 r-xp 00000000 08:01 1 /usr/bin/app
00600000-00621000 rw-p 00000000 00:00 0 [heap]
7f0000000000-7f0000001000 rw-p 00000000 00:00 0
7f1000000000-7f1000001000 rw-s 00000000 00:01 9 /dev/shm/x
7fff00000000-7fff00001000 r--p 00000000 00:00 0 [vvar]
7fff00001000-7fff00002000 r-xp 00000000 00:00 0 [vdso]
7ffffff00000-7ffffff21000 rw-p 00000000 00:00 0 [stack]
";
        let ranges = anonymous_ranges(maps);
        assert_eq!(
            ranges,
            vec![
                MapRange {
                    start: 0x600000,
                    end: 0x621000
                },
                MapRange {
                    start: 0x7f0000000000,
                    end: 0x7f0000001000
                },
                MapRange {
                    start: 0x7ffffff00000,
                    end: 0x7ffffff21000
                },
            ]
        );
    }

    #[test]
    fn children_list_parses_pids() {
        assert_eq!(parse_children("12 34\n"), vec![12, 34]);
        assert!(parse_children("").is_empty());
        assert_eq!(parse_children("nope 8"), vec![8]);
    }

    #[test]
    fn pageout_a_live_child() {
        let mut child = std::process::Command::new("sleep")
            .arg("30")
            .spawn()
            .expect("sleep");
        let result = advise_pid(child.id() as i32, MADV_PAGEOUT);
        let _ = child.kill();
        let _ = child.wait();
        match result {
            Ok(()) => {}
            // yama ptrace_scope denies an unprivileged caller. The controller
            // that hosts this agent can open the generic netlink socket.
            Err(err) if err.raw_os_error() == Some(1) && euid() != 0 => {}
            Err(err) => panic!("process_madvise on our own child: {err}"),
        }
    }

    #[test]
    fn advice_names() {
        assert!(advice_of("pageout").is_ok());
        assert!(advice_of("cold").is_ok());
        assert!(advice_of("drop").is_err());
        ForkReclaimConfig {
            target: "memhold".into(),
            interval_ms: 100,
            advice: "pageout".into(),
        }
        .validate()
        .unwrap();
    }
}
