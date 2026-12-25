//! Playing sound through the audio service of LikeOS: the few calls of its
//! client library (<audio/audio.h>) that DeckCraft needs.
//!
//! DeckCraft's own crates have no `unsafe` code, hence this one.
//!
//! Copyright (C) 2026 The LikeOS Project

use std::ffi::{CStr, c_char, c_int, c_void};
use std::ptr::{self, NonNull};

const AUD_FMT_F32_LE: u32 = 6;
const AUD_ROLE_VIDEO: u32 = 2;

#[repr(C)]
struct Format {
    format: u32,
    rate: u32,
    channels: u32,
}

#[repr(C)]
struct Options {
    role: u32,
    buffer_ms: u32,
    volume: u32,
    flags: u32,
    app_name: *const c_char,
    stream_name: *const c_char,
}

#[link(name = "audio")]
unsafe extern "C" {
    fn la_open(format: *const Format, options: *const Options, error: *mut c_int) -> *mut c_void;
    fn la_write(stream: *mut c_void, data: *const c_void, bytes: usize) -> isize;
    fn la_flush(stream: *mut c_void) -> c_int;
    fn la_close(stream: *mut c_void);
    fn la_strerror(error: c_int) -> *const c_char;
}

fn message(error: c_int) -> String {
    // SAFETY: the library returns a string that ends with 0 and stays, or null.
    let text = unsafe { la_strerror(error) };
    if text.is_null() {
        return format!("error {error}");
    }
    // SAFETY: as above, and it is not null.
    unsafe { CStr::from_ptr(text) }.to_string_lossy().into_owned()
}

/// A stream of 32-bit float samples, one for each channel in turn.
pub struct Stream(NonNull<c_void>);

// SAFETY: a stream may be used from any thread, by one at a time; every call
// here takes it `&mut`.
unsafe impl Send for Stream {}

impl Stream {
    /// Opens a stream that plays what is written to it.
    pub fn open(name: &'static CStr, rate: u32, channels: u32, buffer_ms: u32) -> Result<Self, String> {
        let format = Format { format: AUD_FMT_F32_LE, rate, channels };
        let options = Options { role: AUD_ROLE_VIDEO, buffer_ms, volume: 0, flags: 0, app_name: name.as_ptr(), stream_name: ptr::null() };
        let mut error = 0;
        // SAFETY: both structures have the layout of the header and outlive
        // the call, which keeps none of the pointers.
        let stream = unsafe { la_open(&format, &options, &mut error) };
        NonNull::new(stream).map(Self).ok_or_else(|| message(error))
    }

    /// Plays `samples` after what was written before; waits for room.
    pub fn write(&mut self, samples: &[f32]) -> Result<(), String> {
        // SAFETY: the stream is open and the memory is that of `samples`.
        let done = unsafe { la_write(self.0.as_ptr(), samples.as_ptr().cast(), size_of_val(samples)) };
        if done < 0 { Err(message(done as c_int)) } else { Ok(()) }
    }

    /// Drops what was written and not heard yet.
    pub fn discard(&mut self) {
        // SAFETY: the stream is open.  When this fails the rest is heard.
        let _ = unsafe { la_flush(self.0.as_ptr()) };
    }
}

impl Drop for Stream {
    fn drop(&mut self) {
        // SAFETY: the stream is open, and nothing uses it after this.
        unsafe { la_close(self.0.as_ptr()) };
    }
}
