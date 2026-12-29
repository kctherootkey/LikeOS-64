//! Sound through the audio service of LikeOS: playing and recording.
//!
//! The sound library of EffectCraft knows the sound systems of other desktops.
//! This is one more for it, by the client library of the service
//! (<audio/audio.h>).  There is one device to play on and one to record from:
//! which speaker or microphone that is, the settings of the desktop say.  The
//! service also decides who may record.
//!
//! Copyright (C) 2026 The LikeOS Project

use std::ffi::{c_char, c_int, c_void, CStr};
use std::fmt;
use std::mem::{size_of_val, MaybeUninit};
use std::ptr::{null, null_mut, NonNull};
use std::sync::{Arc, Condvar, Mutex, MutexGuard, PoisonError};
use std::thread::JoinHandle;
use std::time::Duration;

use crate::traits::{DeviceTrait, HostTrait, StreamTrait};
use crate::{
    BufferSize, Data, DeviceDescription, DeviceDescriptionBuilder, DeviceDirection, DeviceId,
    DeviceType, Error, ErrorKind, FrameCount, InputCallbackInfo, InputStreamTimestamp,
    OutputCallbackInfo, OutputStreamTimestamp, SampleFormat, StreamConfig, StreamInstant,
    SupportedBufferSize, SupportedStreamConfig, SupportedStreamConfigRange,
};

const AUD_FMT_F32_LE: u32 = 6;
const AUD_ROLE_MUSIC: u32 = 1;
const LA_OPT_NONBLOCK: u32 = 1 << 16;

/// What the settings of the desktop call the program that plays or records.
const PROGRAM: &CStr = c"EffectCraft";

/// Both sides: the service converts what the card does not do itself.
const FORMAT: SampleFormat = SampleFormat::F32;
const MIN_RATE: u32 = 4_000;
const MAX_RATE: u32 = 384_000;
const DEFAULT_RATE: u32 = 48_000;
/// Frames in one piece of sound.
const MIN_FRAMES: u32 = 64;
const MAX_FRAMES: u32 = 8_192;
/// What the service keeps in advance at least, to play without gaps.
const MIN_BUFFER_MS: u32 = 40;
/// How soon a stream that records notices that it shall end.
const WAIT_MS: c_int = 50;

#[repr(C)]
struct Format {
    format: u32,
    rate: u32,
    channels: u32,
}

#[repr(C)]
struct StreamOptions {
    role: u32,
    buffer_ms: u32,
    volume: u32,
    flags: u32,
    app_name: *const c_char,
    stream_name: *const c_char,
}

#[repr(C)]
struct CaptureOptions {
    buffer_ms: u32,
    flags: u32,
    app_name: *const c_char,
    stream_name: *const c_char,
}

/// struct aud_capture_info
#[repr(C)]
struct CaptureInfo {
    present: u32,
    card: u32,
    rate: u32,
    channels: u32,
    format: u32,
    streams: u32,
    running: u32,
    flags: u32,
    card_name: [c_char; 64],
    codec: [c_char; 64],
}

#[link(name = "audio")]
extern "C" {
    fn la_open(format: *const Format, options: *const StreamOptions, error: *mut c_int) -> *mut c_void;
    fn la_write(stream: *mut c_void, data: *const c_void, bytes: usize) -> isize;
    fn la_pause(stream: *mut c_void) -> c_int;
    fn la_resume(stream: *mut c_void) -> c_int;
    fn la_flush(stream: *mut c_void) -> c_int;
    fn la_close(stream: *mut c_void);
    fn la_capture_open(format: *const Format, options: *const CaptureOptions, error: *mut c_int) -> *mut c_void;
    fn la_capture_start(capture: *mut c_void) -> c_int;
    fn la_capture_stop(capture: *mut c_void) -> c_int;
    fn la_capture_read(capture: *mut c_void, data: *mut c_void, bytes: usize, time: *mut u64) -> isize;
    fn la_capture_fd(capture: *mut c_void) -> c_int;
    fn la_capture_close(capture: *mut c_void);
    fn la_ctl_open(name: *const c_char, error: *mut c_int) -> *mut c_void;
    fn la_ctl_close(control: *mut c_void);
    fn la_get_capture_info(control: *mut c_void, info: *mut CaptureInfo) -> c_int;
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

fn fault(error: c_int) -> Error {
    let kind = match -error {
        libc::EACCES | libc::EPERM => ErrorKind::PermissionDenied,
        libc::ENODEV | libc::EPIPE | libc::ECONNRESET => ErrorKind::DeviceNotAvailable,
        libc::ENOENT | libc::ECONNREFUSED => ErrorKind::HostUnavailable,
        _ => ErrorKind::BackendError,
    };
    Error::with_message(kind, message(error))
}

/// What there is to record from, if anything: its rate and channels.
fn microphone() -> Option<(u32, u16)> {
    let mut info = MaybeUninit::<CaptureInfo>::zeroed();
    // SAFETY: the control connection is used here alone and closed; `info` has
    // the layout of the header, and any bytes are a value of it.
    let info = unsafe {
        let control = la_ctl_open(PROGRAM.as_ptr(), null_mut());
        if control.is_null() {
            return None;
        }
        let result = la_get_capture_info(control, info.as_mut_ptr());
        la_ctl_close(control);
        if result < 0 {
            return None;
        }
        info.assume_init()
    };
    (info.present != 0).then(|| {
        let rate = if (MIN_RATE..=MAX_RATE).contains(&info.rate) { info.rate } else { DEFAULT_RATE };
        (rate, info.channels.clamp(1, 2) as u16)
    })
}

/// An open stream of the service, to play or to record.
struct Handle {
    stream: NonNull<c_void>,
    records: bool,
}

// SAFETY: a stream may be used from any thread, by one at a time; it is moved
// to the thread that plays or records and stays there.
unsafe impl Send for Handle {}

impl Drop for Handle {
    fn drop(&mut self) {
        // SAFETY: the stream is open, and nothing uses it after this.
        unsafe {
            if self.records {
                la_capture_close(self.stream.as_ptr());
            } else {
                la_close(self.stream.as_ptr());
            }
        }
    }
}

#[derive(Debug)]
pub struct Host;

impl Host {
    pub fn new() -> Result<Self, Error> {
        Ok(Host)
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub enum Device {
    Speaker,
    Microphone { rate: u32, channels: u16 },
}

impl Device {
    fn name(&self) -> &'static str {
        match self {
            Device::Speaker => "System output",
            Device::Microphone { .. } => "System microphone",
        }
    }
}

impl fmt::Display for Device {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.name())
    }
}

pub type Devices = std::vec::IntoIter<Device>;
pub type SupportedInputConfigs = std::vec::IntoIter<SupportedStreamConfigRange>;
pub type SupportedOutputConfigs = std::vec::IntoIter<SupportedStreamConfigRange>;

impl HostTrait for Host {
    type Devices = Devices;
    type Device = Device;

    fn is_available() -> bool {
        true
    }

    fn devices(&self) -> Result<Devices, Error> {
        let all: Vec<_> = self.default_output_device().into_iter().chain(self.default_input_device()).collect();
        Ok(all.into_iter())
    }

    fn default_input_device(&self) -> Option<Device> {
        microphone().map(|(rate, channels)| Device::Microphone { rate, channels })
    }

    fn default_output_device(&self) -> Option<Device> {
        Some(Device::Speaker)
    }
}

const BUFFER: SupportedBufferSize = SupportedBufferSize::Range { min: MIN_FRAMES, max: MAX_FRAMES };

/// Every rate, the most usual number of channels first.
fn ranges(usual: u16) -> std::vec::IntoIter<SupportedStreamConfigRange> {
    let range = |channels| SupportedStreamConfigRange::new(channels, MIN_RATE, MAX_RATE, BUFFER, FORMAT);
    vec![range(usual), range(3 - usual)].into_iter()
}

impl DeviceTrait for Device {
    type SupportedInputConfigs = SupportedInputConfigs;
    type SupportedOutputConfigs = SupportedOutputConfigs;
    type Stream = Stream;

    fn description(&self) -> Result<DeviceDescription, Error> {
        let (kind, direction) = match self {
            Device::Speaker => (DeviceType::Speaker, DeviceDirection::Output),
            Device::Microphone { .. } => (DeviceType::Microphone, DeviceDirection::Input),
        };
        Ok(DeviceDescriptionBuilder::new(self.name()).device_type(kind).direction(direction).build())
    }

    fn id(&self) -> Result<DeviceId, Error> {
        let id = match self {
            Device::Speaker => "output",
            Device::Microphone { .. } => "microphone",
        };
        Ok(DeviceId::new(crate::platform::HostId::Likeos, id))
    }

    fn supported_input_configs(&self) -> Result<SupportedInputConfigs, Error> {
        Ok(match self {
            Device::Speaker => Vec::new().into_iter(),
            Device::Microphone { channels, .. } => ranges(*channels),
        })
    }

    fn supported_output_configs(&self) -> Result<SupportedOutputConfigs, Error> {
        Ok(match self {
            Device::Speaker => ranges(2),
            Device::Microphone { .. } => Vec::new().into_iter(),
        })
    }

    fn default_input_config(&self) -> Result<SupportedStreamConfig, Error> {
        match self {
            Device::Speaker => Err(ErrorKind::UnsupportedOperation.into()),
            Device::Microphone { rate, channels } => Ok(SupportedStreamConfig::new(*channels, *rate, BUFFER, FORMAT)),
        }
    }

    fn default_output_config(&self) -> Result<SupportedStreamConfig, Error> {
        match self {
            Device::Speaker => Ok(SupportedStreamConfig::new(2, DEFAULT_RATE, BUFFER, FORMAT)),
            Device::Microphone { .. } => Err(ErrorKind::UnsupportedOperation.into()),
        }
    }

    fn build_input_stream_raw<D, E>(
        &self,
        config: StreamConfig,
        sample_format: SampleFormat,
        mut data_callback: D,
        error_callback: E,
        _timeout: Option<Duration>,
    ) -> Result<Stream, Error>
    where
        D: FnMut(&Data, &InputCallbackInfo) + Send + 'static,
        E: FnMut(Error) + Send + 'static,
    {
        if *self == Device::Speaker {
            return Err(ErrorKind::UnsupportedConfig.into());
        }
        let (format, frames) = wanted(&config, sample_format)?;
        let options = CaptureOptions { buffer_ms: 0, flags: LA_OPT_NONBLOCK, app_name: PROGRAM.as_ptr(), stream_name: null() };
        let mut error = 0;
        // SAFETY: both structures have the layout of the header and outlive
        // the call, which keeps none of the pointers.
        let stream = unsafe { la_capture_open(&format, &options, &mut error) };
        let handle = Handle { stream: NonNull::new(stream).ok_or_else(|| fault(error))?, records: true };
        let channels = usize::from(config.channels);
        let mut piece = vec![0.0_f32; frames as usize * channels];
        Stream::start(handle, frames, error_callback, move |handle| {
            let capture = handle.stream.as_ptr();
            // SAFETY: the stream is open.
            let mut ready = libc::pollfd { fd: unsafe { la_capture_fd(capture) }, events: libc::POLLIN, revents: 0 };
            // SAFETY: one structure, which is there for the call.
            unsafe { libc::poll(&mut ready, 1, WAIT_MS) };
            let mut time = 0;
            // SAFETY: the stream is open and the memory is that of `piece`.
            let read = unsafe { la_capture_read(capture, piece.as_mut_ptr().cast(), size_of_val(&piece[..]), &mut time) };
            if read == -(libc::EAGAIN as isize) {
                return Ok(());
            }
            if read < 0 {
                return Err(read as c_int);
            }
            let samples = read as usize / size_of::<f32>();
            if samples == 0 {
                return Ok(());
            }
            // SAFETY: that many samples were just written there.
            let data = unsafe { Data::from_parts(piece.as_mut_ptr().cast(), samples, FORMAT) };
            let timestamp = InputStreamTimestamp { callback: now(), capture: instant(time) };
            data_callback(&data, &InputCallbackInfo { timestamp });
            Ok(())
        })
    }

    fn build_output_stream_raw<D, E>(
        &self,
        config: StreamConfig,
        sample_format: SampleFormat,
        mut data_callback: D,
        error_callback: E,
        _timeout: Option<Duration>,
    ) -> Result<Stream, Error>
    where
        D: FnMut(&mut Data, &OutputCallbackInfo) + Send + 'static,
        E: FnMut(Error) + Send + 'static,
    {
        if *self != Device::Speaker {
            return Err(ErrorKind::UnsupportedConfig.into());
        }
        let (format, frames) = wanted(&config, sample_format)?;
        // One piece plays while the next is made, and one is spare.
        let buffer_ms = (frames * 3 * 1000).div_ceil(format.rate).max(MIN_BUFFER_MS);
        let options =
            StreamOptions { role: AUD_ROLE_MUSIC, buffer_ms, volume: 0, flags: 0, app_name: PROGRAM.as_ptr(), stream_name: null() };
        let mut error = 0;
        // SAFETY: both structures have the layout of the header and outlive
        // the call, which keeps none of the pointers.
        let stream = unsafe { la_open(&format, &options, &mut error) };
        let handle = Handle { stream: NonNull::new(stream).ok_or_else(|| fault(error))?, records: false };
        let mut piece = vec![0.0_f32; frames as usize * usize::from(config.channels)];
        let ahead = Duration::from_millis(u64::from(buffer_ms));
        Stream::start(handle, frames, error_callback, move |handle| {
            piece.fill(0.0);
            // SAFETY: the memory is that of `piece`.
            let mut data = unsafe { Data::from_parts(piece.as_mut_ptr().cast(), piece.len(), FORMAT) };
            let callback = now();
            let playback = callback + ahead;
            data_callback(&mut data, &OutputCallbackInfo { timestamp: OutputStreamTimestamp { callback, playback } });
            // Waits while the service has enough, which makes it the clock.
            // SAFETY: the stream is open and the memory is that of `piece`.
            let done = unsafe { la_write(handle.stream.as_ptr(), piece.as_ptr().cast(), size_of_val(&piece[..])) };
            if done < 0 {
                Err(done as c_int)
            } else {
                Ok(())
            }
        })
    }
}

/// The format of a stream, and the frames in one piece of it.
fn wanted(config: &StreamConfig, format: SampleFormat) -> Result<(Format, u32), Error> {
    let rate = config.sample_rate;
    if format != FORMAT || !(1..=2).contains(&config.channels) || !(MIN_RATE..=MAX_RATE).contains(&rate) {
        return Err(ErrorKind::UnsupportedConfig.into());
    }
    let frames = match config.buffer_size {
        BufferSize::Default => (rate / 100).clamp(MIN_FRAMES, MAX_FRAMES),
        BufferSize::Fixed(frames) if (MIN_FRAMES..=MAX_FRAMES).contains(&frames) => frames,
        BufferSize::Fixed(_) => return Err(ErrorKind::UnsupportedConfig.into()),
    };
    Ok((Format { format: AUD_FMT_F32_LE, rate, channels: u32::from(config.channels) }, frames))
}

fn instant(ns: u64) -> StreamInstant {
    StreamInstant::from_nanos(ns)
}

/// The clock the service gives its times in.
fn now() -> StreamInstant {
    let mut time = libc::timespec { tv_sec: 0, tv_nsec: 0 };
    // SAFETY: one structure, which is there for the call.
    unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut time) };
    StreamInstant::new(time.tv_sec as u64, time.tv_nsec as u32)
}

#[derive(Clone, Copy, Default, PartialEq, Eq)]
enum State {
    #[default]
    Paused,
    Running,
    Ended,
}

#[derive(Default)]
struct Course {
    /// What the owner of the stream wants.
    state: State,
    /// How the last start went: 0, or the error.  None before it is tried.
    started: Option<c_int>,
}

#[derive(Default)]
struct Shared {
    course: Mutex<Course>,
    changed: Condvar,
}

impl Shared {
    fn course(&self) -> MutexGuard<'_, Course> {
        self.course.lock().unwrap_or_else(PoisonError::into_inner)
    }

    fn state(&self) -> State {
        self.course().state
    }

    /// What has ended stays so.
    fn set(&self, state: State) {
        let mut course = self.course();
        if course.state != State::Ended {
            course.state = state;
        }
        drop(course);
        self.changed.notify_all();
    }

    fn started(&self, result: c_int) {
        self.course().started = Some(result);
        self.changed.notify_all();
    }

    fn wait_while(&self, condition: impl FnMut(&mut Course) -> bool) -> MutexGuard<'_, Course> {
        self.changed.wait_while(self.course(), condition).unwrap_or_else(PoisonError::into_inner)
    }
}

/// A thread that plays or records, paused until play().
pub struct Stream {
    shared: Arc<Shared>,
    thread: Option<JoinHandle<()>>,
    /// In one piece.
    frames: FrameCount,
}

crate::assert_stream_send!(Stream);
crate::assert_stream_sync!(Stream);

impl Stream {
    /// `step` plays or records one piece and waits as long as that takes.
    fn start(
        handle: Handle,
        frames: FrameCount,
        mut error_callback: impl FnMut(Error) + Send + 'static,
        mut step: impl FnMut(&Handle) -> Result<(), c_int> + Send + 'static,
    ) -> Result<Stream, Error> {
        let shared = Arc::new(Shared::default());
        let of_thread = Arc::clone(&shared);
        let run = move || {
            let result = drive(&handle, &of_thread, &mut step);
            of_thread.set(State::Ended);
            if let Err(error) = result {
                error_callback(fault(error));
            }
        };
        let thread = std::thread::Builder::new()
            .name("sound".to_owned())
            .spawn(run)
            .map_err(|e| Error::with_message(ErrorKind::ResourceExhausted, e.to_string()))?;
        Ok(Stream { shared, thread: Some(thread), frames })
    }
}

/// Runs `step` while the stream is not paused, until it ends or fails.
fn drive(handle: &Handle, shared: &Shared, step: &mut impl FnMut(&Handle) -> Result<(), c_int>) -> Result<(), c_int> {
    let stream = handle.stream.as_ptr();
    let mut paused = false;
    while shared.wait_while(|c| c.state == State::Paused).state == State::Running {
        // SAFETY, here and below: the stream is open and of that kind.
        let started = unsafe {
            match (handle.records, paused) {
                (true, _) => la_capture_start(stream),
                (false, true) => la_resume(stream),
                (false, false) => 0,
            }
        };
        shared.started(started);
        if started < 0 {
            // play() says so.
            return Ok(());
        }
        while shared.state() == State::Running {
            step(handle)?;
        }
        if shared.state() == State::Paused {
            paused = true;
            let stopped = unsafe { if handle.records { la_capture_stop(stream) } else { la_pause(stream) } };
            if stopped < 0 {
                return Err(stopped);
            }
        }
    }
    if !handle.records {
        // What is stopped is not heard to its end.
        unsafe { la_flush(stream) };
    }
    Ok(())
}

impl StreamTrait for Stream {
    fn play(&self) -> Result<(), Error> {
        {
            let mut course = self.shared.course();
            match course.state {
                State::Running => return Ok(()),
                State::Ended => return Err(ErrorKind::DeviceNotAvailable.into()),
                State::Paused => {}
            }
            *course = Course { state: State::Running, started: None };
        }
        self.shared.changed.notify_all();
        // The service may refuse, to somebody who may not record for one.
        match self.shared.wait_while(|c| c.started.is_none() && c.state == State::Running).started {
            Some(error) if error < 0 => Err(fault(error)),
            _ => Ok(()),
        }
    }

    fn pause(&self) -> Result<(), Error> {
        self.shared.set(State::Paused);
        Ok(())
    }

    fn buffer_size(&self) -> Result<FrameCount, Error> {
        Ok(self.frames)
    }

    fn now(&self) -> StreamInstant {
        now()
    }
}

impl Drop for Stream {
    fn drop(&mut self) {
        self.shared.set(State::Ended);
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}
