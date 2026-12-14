// SPDX-License-Identifier: GPL-2.0
//! Checkpoint of the kernel slot map. The file is replaced by rename after fsync.

use std::fs::{self, File};
use std::io::{self, Write};
use std::path::{Path, PathBuf};

use crate::genl::GenlClient;

pub const MAGIC: u32 = 0x524d_4150;
pub const VERSION: u32 = 1;
pub const HDR: usize = 32;
pub const REC: usize = 276;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct MapFile {
    pub capacity_mb: u32,
    pub prot: u32,
    pub nr_slots: u32,
    pub nr_extents: u32,
    pub records: Vec<u8>,
}

impl MapFile {
    pub fn load(path: &Path) -> io::Result<Self> {
        let bytes = fs::read(path)?;
        if bytes.len() < HDR {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "short map file"));
        }
        let magic = u32::from_le_bytes(bytes[0..4].try_into().unwrap());
        let version = u32::from_le_bytes(bytes[4..8].try_into().unwrap());
        if magic != MAGIC || version != VERSION {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "unrecognized map file",
            ));
        }
        let capacity_mb = u32::from_le_bytes(bytes[8..12].try_into().unwrap());
        let prot = u32::from_le_bytes(bytes[12..16].try_into().unwrap());
        let nr_slots = u32::from_le_bytes(bytes[16..20].try_into().unwrap());
        let nr_extents = u32::from_le_bytes(bytes[20..24].try_into().unwrap());
        let count = u32::from_le_bytes(bytes[24..28].try_into().unwrap()) as usize;
        let crc = u32::from_le_bytes(bytes[28..32].try_into().unwrap());
        let records = bytes[HDR..].to_vec();
        if records.len() != count * REC || crc32(&records) != crc {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "map checksum"));
        }
        Ok(Self {
            capacity_mb,
            prot,
            nr_slots,
            nr_extents,
            records,
        })
    }

    pub fn store(&self, path: &Path) -> io::Result<()> {
        if let Some(parent) = path.parent() {
            if !parent.as_os_str().is_empty() {
                fs::create_dir_all(parent)?;
            }
        }
        let tmp = tmp_path(path);
        let mut bytes = Vec::with_capacity(HDR + self.records.len());
        bytes.extend_from_slice(&MAGIC.to_le_bytes());
        bytes.extend_from_slice(&VERSION.to_le_bytes());
        bytes.extend_from_slice(&self.capacity_mb.to_le_bytes());
        bytes.extend_from_slice(&self.prot.to_le_bytes());
        bytes.extend_from_slice(&self.nr_slots.to_le_bytes());
        bytes.extend_from_slice(&self.nr_extents.to_le_bytes());
        let count = u32::try_from(self.records.len() / REC).unwrap_or(0);
        bytes.extend_from_slice(&count.to_le_bytes());
        bytes.extend_from_slice(&crc32(&self.records).to_le_bytes());
        bytes.extend_from_slice(&self.records);
        let mut file = File::create(&tmp)?;
        file.write_all(&bytes)?;
        file.sync_all()?;
        fs::rename(&tmp, path)?;
        Ok(())
    }
}

fn tmp_path(path: &Path) -> PathBuf {
    let mut name = path
        .file_name()
        .map(|name| name.to_os_string())
        .unwrap_or_default();
    name.push(".tmp");
    path.with_file_name(name)
}

pub fn export(kernel: &mut GenlClient) -> io::Result<MapFile> {
    let stats = kernel.stats()?;
    let mut records = Vec::new();
    let mut cursor = 0u32;
    while cursor < stats.capacity_mb {
        let (next, blob) = kernel.map_read(cursor)?;
        if next <= cursor {
            break;
        }
        records.extend_from_slice(&blob);
        cursor = next;
    }
    Ok(MapFile {
        capacity_mb: stats.capacity_mb,
        prot: stats.protection,
        nr_slots: stats.nr_slots,
        nr_extents: stats.capacity_mb,
        records,
    })
}

pub fn import(kernel: &mut GenlClient, file: &MapFile) -> io::Result<()> {
    kernel.map_begin()?;
    let result = (|| {
        for chunk in file.records.chunks(8 * REC) {
            kernel.map_write(chunk)?;
        }
        Ok(())
    })();
    let finished = kernel.map_finish();
    result.and(finished)
}

/// IEEE CRC-32. The check value of "123456789" is 0xCBF43926.
pub fn crc32(data: &[u8]) -> u32 {
    let mut crc = 0xffff_ffffu32;
    for byte in data {
        crc ^= u32::from(*byte);
        for _ in 0..8 {
            let mask = (crc & 1).wrapping_neg();
            crc = (crc >> 1) ^ (0xedb8_8320 & mask);
        }
    }
    !crc
}

pub fn mark_ready() {
    let _ = fs::create_dir_all("/run/roswap");
    let _ = fs::write("/run/roswap/map.ready", b"ready\n");
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn crc_matches_the_check_value() {
        assert_eq!(crc32(b"123456789"), 0xcbf4_3926);
    }

    #[test]
    fn round_trip_rejects_a_torn_file() {
        let dir = std::env::temp_dir().join(format!("roswap-map-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let path = dir.join("map.bin");
        let file = MapFile {
            capacity_mb: 4,
            prot: 1,
            nr_slots: 1024,
            nr_extents: 4,
            records: vec![7u8; REC],
        };
        file.store(&path).unwrap();
        assert_eq!(MapFile::load(&path).unwrap(), file);
        let mut torn = fs::read(&path).unwrap();
        let last = torn.len() - 1;
        torn[last] ^= 0xff;
        fs::write(&path, torn).unwrap();
        assert!(MapFile::load(&path).is_err());
        let _ = fs::remove_dir_all(&dir);
    }
}
