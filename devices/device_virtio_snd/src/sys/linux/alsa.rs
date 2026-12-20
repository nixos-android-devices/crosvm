// Copyright 2026 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Minimal ALSA playback backend for virtio-snd.
//!
//! crosvm's packaged Linux audio backends are CRAS (ChromeOS) and AAudio
//! (Android). This backend writes the guest's playback buffers to the ALSA
//! "default" PCM (PipeWire's ALSA compatibility on a desktop) through
//! libasound directly, so it needs no extra Rust crates or vendored
//! dependencies.

use std::ffi::CStr;
use std::ffi::CString;
use std::os::raw::c_char;
use std::os::raw::c_int;
use std::os::raw::c_long;
use std::os::raw::c_uint;
use std::os::raw::c_ulong;
use std::os::raw::c_void;
use std::task::Poll;
use std::time::Duration;
use std::time::Instant;

use async_trait::async_trait;
use audio_streams::AsyncBufferCommit;
use audio_streams::AsyncPlaybackBuffer;
use audio_streams::AsyncPlaybackBufferStream;
use audio_streams::AudioStreamsExecutor;
use audio_streams::BoxError;
use audio_streams::NoopStreamControl;
use audio_streams::PlaybackBufferStream;
use audio_streams::SampleFormat;
use audio_streams::StreamControl;
use audio_streams::StreamSource;
use audio_streams::StreamSourceGenerator;
use base::error;
use base::info;

#[repr(C)]
struct snd_pcm_t {
    _private: [u8; 0],
}

const SND_PCM_STREAM_PLAYBACK: c_int = 0;
const SND_PCM_ACCESS_RW_INTERLEAVED: c_int = 3;
const SND_PCM_FORMAT_U8: c_int = 1;
const SND_PCM_FORMAT_S16_LE: c_int = 2;
const SND_PCM_FORMAT_S24_LE: c_int = 6;
const SND_PCM_FORMAT_S32_LE: c_int = 10;

#[link(name = "asound")]
extern "C" {
    fn snd_pcm_open(
        pcm: *mut *mut snd_pcm_t,
        name: *const c_char,
        stream: c_int,
        mode: c_int,
    ) -> c_int;
    fn snd_pcm_set_params(
        pcm: *mut snd_pcm_t,
        format: c_int,
        access: c_int,
        channels: c_uint,
        rate: c_uint,
        soft_resample: c_int,
        latency: c_uint,
    ) -> c_int;
    fn snd_pcm_writei(pcm: *mut snd_pcm_t, buf: *const c_void, frames: c_ulong) -> c_long;
    fn snd_pcm_recover(pcm: *mut snd_pcm_t, err: c_int, silent: c_int) -> c_int;
    fn snd_pcm_drain(pcm: *mut snd_pcm_t) -> c_int;
    fn snd_pcm_close(pcm: *mut snd_pcm_t) -> c_int;
    fn snd_strerror(errnum: c_int) -> *const c_char;
}

#[derive(thiserror::Error, Debug)]
pub enum Error {
    #[error("alsa: {0}")]
    Alsa(String),
}

fn error_message(rc: c_int) -> String {
    // SAFETY: snd_strerror returns a valid C string for any error code.
    let message = unsafe {
        let ptr = snd_strerror(rc);
        if ptr.is_null() {
            String::new()
        } else {
            CStr::from_ptr(ptr).to_string_lossy().into_owned()
        }
    };
    if message.is_empty() {
        format!("libasound error {rc}")
    } else {
        message
    }
}

fn alsa_format(format: SampleFormat) -> c_int {
    match format {
        SampleFormat::U8 => SND_PCM_FORMAT_U8,
        SampleFormat::S16LE => SND_PCM_FORMAT_S16_LE,
        SampleFormat::S24LE => SND_PCM_FORMAT_S24_LE,
        SampleFormat::S32LE => SND_PCM_FORMAT_S32_LE,
    }
}

/// Owns the raw PCM handle and closes it on drop.
struct Pcm(*mut snd_pcm_t);

// SAFETY: the handle is only used from the audio stream that owns it.
unsafe impl Send for Pcm {}

impl Drop for Pcm {
    fn drop(&mut self) {
        // SAFETY: self.0 is a PCM handle opened by open_pcm.
        unsafe {
            snd_pcm_drain(self.0);
            snd_pcm_close(self.0);
        }
    }
}

fn open_pcm(num_channels: usize, format: SampleFormat, frame_rate: u32) -> Result<Pcm, Error> {
    let name = CString::new("default").expect("static string");
    let mut pcm = std::ptr::null_mut();
    // SAFETY: pcm is a valid out pointer and name is a valid C string.
    let rc = unsafe { snd_pcm_open(&mut pcm, name.as_ptr(), SND_PCM_STREAM_PLAYBACK, 0) };
    if rc < 0 {
        return Err(Error::Alsa(format!(
            "cannot open the default playback device: {}",
            error_message(rc)
        )));
    }

    let pcm = Pcm(pcm);
    // SAFETY: pcm.0 is an open PCM handle.
    let rc = unsafe {
        snd_pcm_set_params(
            pcm.0,
            alsa_format(format),
            SND_PCM_ACCESS_RW_INTERLEAVED,
            num_channels as c_uint,
            frame_rate,
            1,
            100_000,
        )
    };
    if rc < 0 {
        return Err(Error::Alsa(format!(
            "cannot configure {num_channels}ch {format} {frame_rate}Hz: {}",
            error_message(rc)
        )));
    }

    Ok(pcm)
}

fn write_frames(pcm: *mut snd_pcm_t, data: *const u8, frames: usize, frame_size: usize) {
    let mut written = 0;
    while written < frames {
        // SAFETY: data points to at least frames * frame_size valid bytes.
        let ret = unsafe {
            snd_pcm_writei(
                pcm,
                data.add(written * frame_size).cast(),
                (frames - written) as c_ulong,
            )
        };
        if ret < 0 {
            // SAFETY: pcm is an open PCM handle.
            let rc = unsafe { snd_pcm_recover(pcm, ret as c_int, 1) };
            if rc < 0 {
                error!("alsa: playback write failed: {}", error_message(rc));
                return;
            }
            continue;
        }
        written += ret as usize;
    }
}

struct AlsaBufferCommit {
    pcm: *mut snd_pcm_t,
    data: *mut u8,
    frame_size: usize,
}

// SAFETY: the pointers belong to the ALSA stream that owns this commit.
unsafe impl Send for AlsaBufferCommit {}

#[async_trait(?Send)]
impl AsyncBufferCommit for AlsaBufferCommit {
    async fn commit(&mut self, nframes: usize) {
        write_frames(self.pcm, self.data, nframes, self.frame_size);
    }
}

/// Yield once to the executor without depending on a timer completing.
///
/// `next_playback_buffer()` is awaited inside a loop on the single-threaded
/// `v_snd_common` executor. If it returns `Ready` repeatedly without ever
/// suspending, the executor cannot poll the virtqueue handlers, control
/// requests, or the worker stop event while the playback loop keeps writing
/// to ALSA.
async fn yield_now() {
    let mut yielded = false;
    futures::future::poll_fn(|cx| {
        if yielded {
            Poll::Ready(())
        } else {
            yielded = true;
            cx.waker().wake_by_ref();
            Poll::Pending
        }
    })
    .await;
}

struct AlsaStream {
    pcm: Pcm,
    frame_size: usize,
    buffer: Vec<u8>,
    interval: Duration,
    next_frame: Duration,
    start_time: Option<Instant>,
    commit: AlsaBufferCommit,
}

#[async_trait(?Send)]
impl AsyncPlaybackBufferStream for AlsaStream {
    async fn next_playback_buffer<'a>(
        &'a mut self,
        ex: &dyn AudioStreamsExecutor,
    ) -> Result<AsyncPlaybackBuffer<'a>, BoxError> {
        if let Some(start_time) = self.start_time {
            let elapsed = start_time.elapsed();
            if elapsed < self.next_frame {
                ex.delay(self.next_frame - elapsed).await?;
                self.next_frame += self.interval;
            } else {
                // A host stall (for example the VM being stopped) or the host
                // PCM's own period being longer than the guest period puts us
                // behind schedule. Re-anchor the deadline to the current time.
                // If the deadline stayed in the past, `ex.delay` would be
                // skipped forever while the blocking `snd_pcm_writei()` keeps
                // the loop near real-time pace; the playback future would then
                // never suspend and starve the rest of the executor.
                self.start_time = Some(Instant::now());
                self.next_frame = self.interval;
            }
        } else {
            self.start_time = Some(Instant::now());
            self.next_frame = self.interval;
        }

        // Even if the delay above is skipped or the timer completes
        // synchronously, give the executor a chance to service other tasks
        // once per period.
        yield_now().await;

        self.commit.data = self.buffer.as_mut_ptr();
        Ok(AsyncPlaybackBuffer::new(
            self.frame_size,
            &mut self.buffer,
            &mut self.commit,
        )?)
    }
}

pub struct AlsaStreamSource;

impl StreamSource for AlsaStreamSource {
    fn new_playback_stream(
        &mut self,
        _num_channels: usize,
        _format: SampleFormat,
        _frame_rate: u32,
        _buffer_size: usize,
    ) -> Result<(Box<dyn StreamControl>, Box<dyn PlaybackBufferStream>), BoxError> {
        Err(Box::new(audio_streams::Error::Unimplemented))
    }

    fn new_async_playback_stream(
        &mut self,
        num_channels: usize,
        format: SampleFormat,
        frame_rate: u32,
        buffer_size: usize,
        _ex: &dyn AudioStreamsExecutor,
    ) -> Result<(Box<dyn StreamControl>, Box<dyn AsyncPlaybackBufferStream>), BoxError> {
        let frame_size = format.sample_bytes() * num_channels;
        let buffer_bytes = buffer_size * frame_size;
        info!(
        "alsa: opening {num_channels}ch {format} {frame_rate}Hz ({} frames per period)",
        buffer_size
    );
    let pcm = open_pcm(num_channels, format, frame_rate)?;
    info!("alsa: playback stream opened");
        let pcm_ptr = pcm.0;
        let interval = Duration::from_nanos(buffer_size as u64 * 1_000_000_000 / frame_rate as u64);

        Ok((
            Box::new(NoopStreamControl::new()),
            Box::new(AlsaStream {
                commit: AlsaBufferCommit {
                    pcm: pcm_ptr,
                    data: std::ptr::null_mut(),
                    frame_size,
                },
                pcm,
                frame_size,
                buffer: vec![0; buffer_bytes],
                interval,
                next_frame: interval,
                start_time: None,
            }),
        ))
    }
}

pub struct AlsaStreamSourceGenerator;

impl AlsaStreamSourceGenerator {
    pub fn new() -> Self {
        Self
    }
}

impl StreamSourceGenerator for AlsaStreamSourceGenerator {
    fn generate(&self) -> Result<Box<dyn StreamSource>, BoxError> {
        Ok(Box::new(AlsaStreamSource))
    }
}
