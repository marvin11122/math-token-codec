//! Safe Rust bindings for the `math-token-codec` C++20 core.
//!
//! The C++ side is built as a static library by `build_rust.sh`; `build.rs` only
//! emits link directives, so this crate has no third-party dependencies and
//! builds offline.
//!
//! Every call is checked: the C++ boundary returns a status code and the Rust
//! side turns a non-zero status into `Err`. No pointer is ever dereferenced
//! unless the C++ side reported success.

use std::ffi::CStr;
use std::fmt;
use std::os::raw::{c_char, c_int, c_uchar};
use std::ptr;

extern "C" {
    fn mlc_compress(
        input: *const c_uchar,
        input_len: usize,
        out: *mut *mut c_uchar,
        out_len: *mut usize,
    ) -> c_int;

    fn mlc_decompress(
        input: *const c_uchar,
        input_len: usize,
        out: *mut *mut c_uchar,
        out_len: *mut usize,
    ) -> c_int;

    fn mlc_stream_compress(
        input: *const c_uchar,
        input_len: usize,
        block_size: usize,
        out: *mut *mut c_uchar,
        out_len: *mut usize,
    ) -> c_int;

    fn mlc_stream_decompress(
        input: *const c_uchar,
        input_len: usize,
        out: *mut *mut c_uchar,
        out_len: *mut usize,
    ) -> c_int;

    fn mlc_free(p: *mut c_uchar);

    fn mlc_version() -> *const c_char;
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CodecError {
    /// The core rejected the input (bad container, corrupt stream, ...).
    Rejected,
    /// The core could not allocate output memory.
    Allocation,
    /// The core returned a status this binding does not know.
    UnknownStatus(c_int),
}

impl fmt::Display for CodecError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            CodecError::Rejected => write!(f, "codec rejected the input"),
            CodecError::Allocation => write!(f, "codec could not allocate output"),
            CodecError::UnknownStatus(s) => write!(f, "codec returned unknown status {s}"),
        }
    }
}

impl std::error::Error for CodecError {}

/// Takes ownership of a buffer produced by the C core.
///
/// # Safety
/// `ptr` must be either null or a pointer returned by one of the `mlc_*`
/// functions, and `len` must be the length that function reported.
unsafe fn take_buffer(ptr: *mut c_uchar, len: usize) -> Vec<u8> {
    if ptr.is_null() {
        return Vec::new();
    }
    let v = std::slice::from_raw_parts(ptr, len).to_vec();
    mlc_free(ptr);
    v
}

fn status(code: c_int) -> Result<(), CodecError> {
    match code {
        0 => Ok(()),
        -1 => Err(CodecError::Rejected),
        -2 => Err(CodecError::Allocation),
        other => Err(CodecError::UnknownStatus(other)),
    }
}

/// Version string reported by the linked C++ core.
pub fn version() -> String {
    unsafe {
        let p = mlc_version();
        if p.is_null() {
            return String::from("<unknown>");
        }
        CStr::from_ptr(p).to_string_lossy().into_owned()
    }
}

/// One-shot lossless compression (LZ77 + adaptive range coder).
pub fn compress(data: &[u8]) -> Result<Vec<u8>, CodecError> {
    let mut out: *mut c_uchar = ptr::null_mut();
    let mut out_len: usize = 0;
    let code = unsafe {
        mlc_compress(data.as_ptr(), data.len(), &mut out, &mut out_len)
    };
    status(code)?;
    Ok(unsafe { take_buffer(out, out_len) })
}

/// Exact inverse of [`compress`].
pub fn decompress(data: &[u8]) -> Result<Vec<u8>, CodecError> {
    let mut out: *mut c_uchar = ptr::null_mut();
    let mut out_len: usize = 0;
    let code = unsafe {
        mlc_decompress(data.as_ptr(), data.len(), &mut out, &mut out_len)
    };
    status(code)?;
    Ok(unsafe { take_buffer(out, out_len) })
}

/// Block-framed streaming compression. Memory use is bounded by `block_size`.
pub fn stream_compress(data: &[u8], block_size: usize) -> Result<Vec<u8>, CodecError> {
    let mut out: *mut c_uchar = ptr::null_mut();
    let mut out_len: usize = 0;
    let code = unsafe {
        mlc_stream_compress(data.as_ptr(), data.len(), block_size, &mut out, &mut out_len)
    };
    status(code)?;
    Ok(unsafe { take_buffer(out, out_len) })
}

/// Exact inverse of [`stream_compress`]. Rejects truncated/corrupt streams.
pub fn stream_decompress(data: &[u8]) -> Result<Vec<u8>, CodecError> {
    let mut out: *mut c_uchar = ptr::null_mut();
    let mut out_len: usize = 0;
    let code = unsafe {
        mlc_stream_decompress(data.as_ptr(), data.len(), &mut out, &mut out_len)
    };
    status(code)?;
    Ok(unsafe { take_buffer(out, out_len) })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn smoke_roundtrip() {
        let data = b"f(x) = a*x^2 + b*x + c; f(x) = a*x^2 + b*x + c";
        let packed = compress(data).expect("compress");
        assert!(packed.len() < data.len());
        assert_eq!(decompress(&packed).expect("decompress"), data);
    }

    #[test]
    fn rejects_garbage() {
        assert!(decompress(b"not a container").is_err());
        assert!(stream_decompress(b"not a stream").is_err());
    }

    #[test]
    fn empty_is_valid() {
        let packed = compress(b"").expect("compress empty");
        assert_eq!(decompress(&packed).expect("decompress empty"), b"");
    }

    #[test]
    fn version_is_reported() {
        assert!(version().contains("math-token-codec"));
    }
}
