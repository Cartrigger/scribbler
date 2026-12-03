//! ext2/ext3/ext4 file systems read and written in a file - or in a partition of a disk image -
//! without the kernel, without root and without e2fsprogs: on Linux, macOS and Windows alike.
//!
//! - [`Fs`]: opens a file system; lists directories, reads files, links and nodes; stores and
//!   replaces files, makes directories, links and device nodes, removes files and trees, changes
//!   modes and owners. Bitmaps, counts and every checksum the file system has are kept right.
//! - [`jbd2::replay`]: puts a journal in its place, as Linux does at a mount ([`Fs::open`] for
//!   writing does it first: a file system with a pending journal is never written to as it is).
//! - [`mkfs::make`]: an empty ext4 file system.
//!
//! What it does not know it refuses, naming the feature (see the README). The file system must
//! not be mounted anywhere while it is written to.

mod bytes;
pub mod crc;
mod dir;
mod fs;
pub mod jbd2;
mod map;
pub mod mkfs;
mod ops;
mod unclean;

pub use fs::{Fs, Info};
pub use ops::{DirEntry, Kind as FileKind, Stat};

use std::fs::File;
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::path::Path;

/// What went wrong, roughly: callers that script many steps tell "not there" from "damaged".
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ErrorKind {
    /// no such file or directory
    NotFound,
    /// the name is taken
    Exists,
    /// a part of the path is not a directory
    NotDir,
    /// the name is a directory's, where a file's was wanted
    IsDir,
    /// a directory to remove that has entries
    NotEmpty,
    /// a feature of the file system (or of this file) that is not known here: nothing was changed
    Unsupported,
    /// the file system is not as it must be (a checksum, a number out of range ...)
    Corrupt,
    /// no free blocks or inodes
    NoSpace,
    /// reading or writing the image failed
    Io,
    /// the journal could not be put in place
    Journal,
    /// a name or a number that cannot be stored
    Invalid,
    /// opened for reading only
    ReadOnly,
}

#[derive(Debug)]
pub struct Error {
    pub kind: ErrorKind,
    pub message: String,
}

impl Error {
    pub fn new(kind: ErrorKind, message: impl Into<String>) -> Error {
        Error { kind, message: message.into() }
    }
}

impl std::fmt::Display for Error {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.message)
    }
}

impl std::error::Error for Error {}

impl From<io::Error> for Error {
    fn from(e: io::Error) -> Error {
        Error::new(ErrorKind::Io, e.to_string())
    }
}

pub type Result<T> = std::result::Result<T, Error>;

/// `return Err(..)` with a kind and a formatted message.
macro_rules! fail {
    ($kind:ident, $($arg:tt)*) => {
        return Err($crate::Error::new($crate::ErrorKind::$kind, format!($($arg)*)))
    };
}
pub(crate) use fail;

/// Where a file system's bytes are: a file, a partition of an image, memory.
pub trait Storage {
    fn read_at(&mut self, at: u64, buf: &mut [u8]) -> io::Result<()>;
    fn write_at(&mut self, at: u64, data: &[u8]) -> io::Result<()>;
    /// What was written is on the medium.
    fn sync(&mut self) -> io::Result<()>;
    /// How many bytes there are, when that is known.
    fn len(&self) -> Option<u64> {
        None
    }
}

/// A file, or a part of one: a partition of a disk image by its byte offset and length.
pub struct Part {
    file: File,
    offset: u64,
    len: Option<u64>,
}

impl Part {
    /// `len` None: to the end of the file.
    pub fn new(file: File, offset: u64, len: Option<u64>) -> Part {
        Part { file, offset, len }
    }

    pub fn open(path: &Path, offset: u64, len: Option<u64>, write: bool) -> io::Result<Part> {
        let file = std::fs::OpenOptions::new().read(true).write(write).open(path)?;
        Ok(Part { file, offset, len })
    }

    fn check(&self, at: u64, n: usize) -> io::Result<()> {
        match self.len {
            Some(len) if at.checked_add(n as u64).is_none_or(|end| end > len) => Err(io::Error::new(io::ErrorKind::UnexpectedEof, "beyond the end of the partition")),
            _ => Ok(()),
        }
    }
}

impl Storage for Part {
    fn read_at(&mut self, at: u64, buf: &mut [u8]) -> io::Result<()> {
        self.check(at, buf.len())?;
        self.file.seek(SeekFrom::Start(self.offset + at))?;
        self.file.read_exact(buf)
    }
    fn write_at(&mut self, at: u64, data: &[u8]) -> io::Result<()> {
        self.check(at, data.len())?;
        self.file.seek(SeekFrom::Start(self.offset + at))?;
        self.file.write_all(data)
    }
    fn sync(&mut self) -> io::Result<()> {
        self.file.sync_data()
    }
    fn len(&self) -> Option<u64> {
        match self.len {
            Some(l) => Some(l),
            None => self.file.metadata().ok().map(|m| m.len().saturating_sub(self.offset)),
        }
    }
}

/// A file system in memory (tests, small images).
impl Storage for Vec<u8> {
    fn read_at(&mut self, at: u64, buf: &mut [u8]) -> io::Result<()> {
        let at = at as usize;
        match self.get(at..at.saturating_add(buf.len())) {
            Some(s) => {
                buf.copy_from_slice(s);
                Ok(())
            }
            None => Err(io::Error::new(io::ErrorKind::UnexpectedEof, "beyond the end")),
        }
    }
    fn write_at(&mut self, at: u64, data: &[u8]) -> io::Result<()> {
        let at = at as usize;
        match self.get_mut(at..at.saturating_add(data.len())) {
            Some(s) => {
                s.copy_from_slice(data);
                Ok(())
            }
            None => Err(io::Error::new(io::ErrorKind::UnexpectedEof, "beyond the end")),
        }
    }
    fn sync(&mut self) -> io::Result<()> {
        Ok(())
    }
    fn len(&self) -> Option<u64> {
        Some(Vec::len(self) as u64)
    }
}
