//! Sound for DeckCraft through the audio service of LikeOS.
//!
//! DeckCraft's own output uses a library that knows the sound systems of other
//! desktops only.  This one takes its place, under the same name: it asks
//! DeckCraft for the next piece of sound whenever the service has room, which
//! also makes the service the clock that a video on a slide follows.
//!
//! Copyright (C) 2026 The LikeOS Project

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, PoisonError};
use std::thread::JoinHandle;

use deckcraft_media::AudioOut;

/// What the mixer of the service runs at in most cases; it converts the rest.
const RATE: u32 = 48_000;
const CHANNELS: usize = 2;
/// The piece of sound DeckCraft is asked for at a time: a hundredth of a second.
const FRAMES: usize = RATE as usize / 100;
/// What the service keeps in advance: as little as plays without gaps, since
/// the picture of a video is ahead of its sound by that much.
const BUFFER_MS: u32 = 40;

/// Why the sound stopped by itself, until DeckCraft asks.
type Reason = Arc<Mutex<Option<String>>>;

#[derive(Default)]
pub struct CpalOut {
    playing: Option<Playing>,
    reason: Reason,
}

struct Playing {
    stop: Arc<AtomicBool>,
    thread: JoinHandle<()>,
}

impl AudioOut for CpalOut {
    fn start(&mut self, mut fill: Box<dyn FnMut(&mut [f32], usize, u32) + Send>) -> Result<(), String> {
        self.stop();
        let mut stream = likeos_audio::Stream::open(c"DeckCraft", RATE, CHANNELS as u32, BUFFER_MS)?;
        let stop = Arc::new(AtomicBool::new(false));
        let (stopped, reason) = (Arc::clone(&stop), Arc::clone(&self.reason));
        let thread = std::thread::Builder::new()
            .name("sound".into())
            .spawn(move || {
                let mut piece = vec![0.0_f32; FRAMES * CHANNELS];
                while !stopped.load(Ordering::Relaxed) {
                    fill(&mut piece, CHANNELS, RATE);
                    // Waits while the service has enough.
                    if let Err(e) = stream.write(&piece) {
                        *reason.lock().unwrap_or_else(PoisonError::into_inner) = Some(e);
                        return;
                    }
                }
                // What is stopped is not heard to its end.
                stream.discard();
            })
            .map_err(|e| e.to_string())?;
        self.playing = Some(Playing { stop, thread });
        Ok(())
    }

    fn stop(&mut self) {
        if let Some(playing) = self.playing.take() {
            playing.stop.store(true, Ordering::Relaxed);
            if playing.thread.join().is_err() {
                log::warn!("the sound ended with a fault");
            }
        }
        if let Some(e) = self.failure() {
            log::warn!("sound: {e}");
        }
    }

    fn failure(&mut self) -> Option<String> {
        self.reason.lock().unwrap_or_else(PoisonError::into_inner).take()
    }
}

impl Drop for CpalOut {
    fn drop(&mut self) {
        self.stop();
    }
}
