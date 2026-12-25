use crate::adts::{decode_mp4_buffer, DecodedPcm, PackedAdtsDecoder};
use crate::ytm_client::{HlsSegment, ResolvedAudio, TrackInfo, YtmClient};
use rodio::buffer::SamplesBuffer;
use rodio::cpal::traits::{DeviceTrait, HostTrait};
use rodio::{OutputStream, Sink};
use serde::Serialize;
use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, AtomicU8, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

/// C callback registered by the dedicated OBS Audio Mixer source.
/// Receives full-scale decoded PCM (independent of the user's local listening volume/output).
pub type ObsPcmCallback =
    extern "C" fn(samples: *const f32, frames: u32, channels: u16, sample_rate: u32);

/// Sentinel device name meaning local monitoring is muted (audio goes to OBS Audio Mixer only).
pub const OUTPUT_MUTE_SENTINEL: &str = "__mute__";

pub const LOOP_OFF: u8 = 0;
pub const LOOP_ONE: u8 = 1;
pub const LOOP_ALL: u8 = 2;

#[derive(Clone, Debug, Serialize)]
pub struct PlayerSnapshot {
    pub state: String, // "idle" | "loading" | "playing" | "paused" | "error"
    pub track: Option<TrackInfo>,
    pub position_sec: f64,
    pub duration_sec: f64,
    pub volume: f32,
    pub speaker_enabled: bool,
    pub output_device: String,
    pub loop_mode: u8,
    pub queue_len: usize,
    pub queue_rev: u64,
    pub last_error: String,
}

enum Command {
    PlayTrack {
        track: TrackInfo,
        generation: u64,
    },
    Seek,
    Stop,
    Shutdown,
}

struct SharedRuntime {
    state: Mutex<String>,
    track: Mutex<Option<TrackInfo>>,
    queue: Mutex<VecDeque<TrackInfo>>,
    history: Mutex<Vec<TrackInfo>>,
    last_error: Mutex<String>,
    output_device: Mutex<String>,
    output_device_rev: AtomicU64,
    queue_rev: AtomicU64,
    position_ms: AtomicU64,
    duration_ms: AtomicU64,
    paused: AtomicBool,
    speaker_enabled: AtomicBool,
    loop_mode: AtomicU8,
    volume_bits: AtomicU32,
    generation: AtomicU64,
    seek_target_ms: AtomicU64, // u64::MAX when no seek pending
    obs_cb: Mutex<Option<ObsPcmCallback>>,
    stop_flag: AtomicBool,
}

impl SharedRuntime {
    fn new() -> Self {
        Self {
            state: Mutex::new("idle".to_string()),
            track: Mutex::new(None),
            queue: Mutex::new(VecDeque::new()),
            history: Mutex::new(Vec::new()),
            last_error: Mutex::new(String::new()),
            output_device: Mutex::new(String::new()), // "" = system default
            output_device_rev: AtomicU64::new(1),
            queue_rev: AtomicU64::new(1),
            position_ms: AtomicU64::new(0),
            duration_ms: AtomicU64::new(0),
            paused: AtomicBool::new(false),
            speaker_enabled: AtomicBool::new(true),
            loop_mode: AtomicU8::new(LOOP_OFF),
            volume_bits: AtomicU32::new(0.70f32.to_bits()),
            generation: AtomicU64::new(0),
            seek_target_ms: AtomicU64::new(u64::MAX),
            obs_cb: Mutex::new(None),
            stop_flag: AtomicBool::new(false),
        }
    }

    fn set_state(&self, st: &str) {
        if let Ok(mut g) = self.state.lock() {
            *g = st.to_string();
        }
    }

    fn set_error(&self, msg: impl Into<String>) {
        if let Ok(mut g) = self.last_error.lock() {
            *g = msg.into();
        }
        self.set_state("error");
    }

    fn clear_error(&self) {
        if let Ok(mut g) = self.last_error.lock() {
            g.clear();
        }
    }

    fn volume(&self) -> f32 {
        f32::from_bits(self.volume_bits.load(Ordering::Relaxed)).clamp(0.0, 1.0)
    }

    fn selected_output_device(&self) -> String {
        self.output_device
            .lock()
            .map(|g| g.clone())
            .unwrap_or_default()
    }

    fn emit_obs_pcm(&self, samples: &[f32], channels: u16, sample_rate: u32) {
        let cb = self.obs_cb.lock().ok().and_then(|g| *g);
        if let Some(cb) = cb {
            let frames = (samples.len() / channels.max(1) as usize) as u32;
            if frames > 0 {
                cb(samples.as_ptr(), frames, channels, sample_rate);
            }
        }
    }
}

/// Enumerate available Windows audio playback (output) device names for user monitoring.
pub fn list_output_devices() -> Vec<String> {
    let host = rodio::cpal::default_host();
    let mut names = Vec::new();
    if let Ok(devices) = host.output_devices() {
        for dev in devices {
            if let Ok(name) = dev.name() {
                let trimmed = name.trim().to_string();
                if !trimmed.is_empty() && !names.contains(&trimmed) {
                    names.push(trimmed);
                }
            }
        }
    }
    names
}

pub struct MusicPlayerEngine {
    ytm: Arc<YtmClient>,
    rt: Arc<SharedRuntime>,
    tx: Mutex<std::sync::mpsc::Sender<Command>>,
    worker: Mutex<Option<JoinHandle<()>>>,
}

impl MusicPlayerEngine {
    pub fn new() -> Self {
        let ytm = Arc::new(YtmClient::new());
        let rt = Arc::new(SharedRuntime::new());
        let (tx, rx) = std::sync::mpsc::channel::<Command>();

        let ytm_w = Arc::clone(&ytm);
        let rt_w = Arc::clone(&rt);
        let handle = thread::Builder::new()
            .name("obs-music-player".to_string())
            .spawn(move || playback_worker(ytm_w, rt_w, rx))
            .expect("spawn music playback worker");

        Self {
            ytm,
            rt,
            tx: Mutex::new(tx),
            worker: Mutex::new(Some(handle)),
        }
    }

    pub fn search(&self, query: &str) -> Result<Vec<TrackInfo>, String> {
        self.ytm.search_songs(query)
    }

    pub fn set_obs_pcm_callback(&self, cb: Option<ObsPcmCallback>) {
        if let Ok(mut g) = self.rt.obs_cb.lock() {
            *g = cb;
        }
    }

    pub fn set_output_device(&self, device_name: &str) {
        let trimmed = device_name.trim().to_string();
        if trimmed == OUTPUT_MUTE_SENTINEL {
            self.rt.speaker_enabled.store(false, Ordering::SeqCst);
        } else {
            self.rt.speaker_enabled.store(true, Ordering::SeqCst);
        }
        if let Ok(mut g) = self.rt.output_device.lock() {
            *g = trimmed;
        }
        self.rt.output_device_rev.fetch_add(1, Ordering::SeqCst);
    }

    pub fn play_track(&self, track: TrackInfo) {
        if let Ok(cur) = self.rt.track.lock() {
            if let Some(prev) = cur.as_ref() {
                if prev.video_id != track.video_id {
                    if let Ok(mut hist) = self.rt.history.lock() {
                        hist.push(prev.clone());
                        if hist.len() > 50 {
                            hist.remove(0);
                        }
                    }
                }
            }
        }

        let gen = self.rt.generation.fetch_add(1, Ordering::SeqCst) + 1;
        self.rt.paused.store(false, Ordering::SeqCst);
        self.rt.seek_target_ms.store(u64::MAX, Ordering::SeqCst);
        self.rt.position_ms.store(0, Ordering::SeqCst);
        self.rt
            .duration_ms
            .store(track.duration_sec * 1000, Ordering::SeqCst);
        self.rt.clear_error();
        if let Ok(mut t) = self.rt.track.lock() {
            *t = Some(track.clone());
        }
        self.rt.set_state("loading");

        if let Ok(tx) = self.tx.lock() {
            let _ = tx.send(Command::PlayTrack {
                track,
                generation: gen,
            });
        }
    }

    pub fn enqueue(&self, track: TrackInfo) {
        let should_start = {
            let state = self.rt.state.lock().map(|g| g.clone()).unwrap_or_default();
            state == "idle" || state == "error"
        };
        if should_start {
            self.play_track(track);
        } else if let Ok(mut q) = self.rt.queue.lock() {
            q.push_back(track);
            self.rt.queue_rev.fetch_add(1, Ordering::SeqCst);
        }
    }

    pub fn list_queue(&self) -> Vec<TrackInfo> {
        self.rt
            .queue
            .lock()
            .map(|q| q.iter().cloned().collect())
            .unwrap_or_default()
    }

    pub fn queue_remove(&self, index: usize) -> bool {
        if let Ok(mut q) = self.rt.queue.lock() {
            if index < q.len() {
                q.remove(index);
                self.rt.queue_rev.fetch_add(1, Ordering::SeqCst);
                return true;
            }
        }
        false
    }

    pub fn queue_move(&self, from_index: usize, to_index: usize) -> bool {
        if let Ok(mut q) = self.rt.queue.lock() {
            let len = q.len();
            if from_index >= len || to_index >= len || from_index == to_index {
                return false;
            }
            if let Some(item) = q.remove(from_index) {
                q.insert(to_index, item);
                self.rt.queue_rev.fetch_add(1, Ordering::SeqCst);
                return true;
            }
        }
        false
    }

    pub fn queue_play_index(&self, index: usize) -> bool {
        let picked = self.rt.queue.lock().ok().and_then(|mut q| {
            if index < q.len() {
                let item = q.remove(index);
                if item.is_some() {
                    self.rt.queue_rev.fetch_add(1, Ordering::SeqCst);
                }
                item
            } else {
                None
            }
        });
        if let Some(track) = picked {
            self.play_track(track);
            true
        } else {
            false
        }
    }

    pub fn queue_clear(&self) {
        if let Ok(mut q) = self.rt.queue.lock() {
            if !q.is_empty() {
                q.clear();
                self.rt.queue_rev.fetch_add(1, Ordering::SeqCst);
            }
        }
    }

    pub fn next_track(&self) -> bool {
        let next = self.rt.queue.lock().ok().and_then(|mut q| {
            let item = q.pop_front();
            if item.is_some() {
                self.rt.queue_rev.fetch_add(1, Ordering::SeqCst);
            }
            item
        });
        if let Some(track) = next {
            self.play_track(track);
            true
        } else {
            false
        }
    }

    pub fn prev_track(&self) -> bool {
        let pos_ms = self.rt.position_ms.load(Ordering::Relaxed);
        if pos_ms > 4000 {
            self.seek(0.0);
            return true;
        }
        let prev = self.rt.history.lock().ok().and_then(|mut h| h.pop());
        if let Some(track) = prev {
            let gen = self.rt.generation.fetch_add(1, Ordering::SeqCst) + 1;
            self.rt.paused.store(false, Ordering::SeqCst);
            self.rt.seek_target_ms.store(u64::MAX, Ordering::SeqCst);
            self.rt.position_ms.store(0, Ordering::SeqCst);
            self.rt
                .duration_ms
                .store(track.duration_sec * 1000, Ordering::SeqCst);
            self.rt.clear_error();
            if let Ok(mut t) = self.rt.track.lock() {
                *t = Some(track.clone());
            }
            self.rt.set_state("loading");
            if let Ok(tx) = self.tx.lock() {
                let _ = tx.send(Command::PlayTrack {
                    track,
                    generation: gen,
                });
            }
            true
        } else {
            self.seek(0.0);
            false
        }
    }

    pub fn toggle_pause(&self) {
        let st = self.rt.state.lock().map(|g| g.clone()).unwrap_or_default();
        if st == "playing" {
            self.rt.paused.store(true, Ordering::SeqCst);
            self.rt.set_state("paused");
        } else if st == "paused" {
            self.rt.paused.store(false, Ordering::SeqCst);
            self.rt.set_state("playing");
        }
    }

    pub fn stop(&self) {
        self.rt.generation.fetch_add(1, Ordering::SeqCst);
        self.rt.paused.store(false, Ordering::SeqCst);
        self.rt.seek_target_ms.store(u64::MAX, Ordering::SeqCst);
        self.rt.position_ms.store(0, Ordering::SeqCst);
        self.rt.clear_error();
        self.rt.set_state("idle");
        if let Ok(tx) = self.tx.lock() {
            let _ = tx.send(Command::Stop);
        }
    }

    pub fn seek(&self, target_sec: f64) {
        let clamped_ms = (target_sec.max(0.0) * 1000.0) as u64;
        self.rt.seek_target_ms.store(clamped_ms, Ordering::SeqCst);
        self.rt.position_ms.store(clamped_ms, Ordering::SeqCst);
        if let Ok(tx) = self.tx.lock() {
            let _ = tx.send(Command::Seek);
        }
    }

    pub fn set_volume(&self, vol: f32) {
        let clamped = vol.clamp(0.0, 1.0);
        self.rt
            .volume_bits
            .store(clamped.to_bits(), Ordering::Relaxed);
    }

    pub fn set_speaker_enabled(&self, enabled: bool) {
        self.rt.speaker_enabled.store(enabled, Ordering::SeqCst);
    }

    pub fn set_loop_mode(&self, mode: u8) {
        let clamped = if mode <= LOOP_ALL { mode } else { LOOP_OFF };
        self.rt.loop_mode.store(clamped, Ordering::SeqCst);
    }

    pub fn snapshot(&self) -> PlayerSnapshot {
        let state = self
            .rt
            .state
            .lock()
            .map(|g| g.clone())
            .unwrap_or_else(|_| "idle".to_string());
        let track = self.rt.track.lock().ok().and_then(|g| g.clone());
        let queue_len = self.rt.queue.lock().map(|g| g.len()).unwrap_or(0);
        let last_error = self
            .rt
            .last_error
            .lock()
            .map(|g| g.clone())
            .unwrap_or_default();

        PlayerSnapshot {
            state,
            track,
            position_sec: self.rt.position_ms.load(Ordering::Relaxed) as f64 / 1000.0,
            duration_sec: self.rt.duration_ms.load(Ordering::Relaxed) as f64 / 1000.0,
            volume: self.rt.volume(),
            speaker_enabled: self.rt.speaker_enabled.load(Ordering::Relaxed),
            output_device: self.rt.selected_output_device(),
            loop_mode: self.rt.loop_mode.load(Ordering::Relaxed),
            queue_len,
            queue_rev: self.rt.queue_rev.load(Ordering::Relaxed),
            last_error,
        }
    }

    pub fn shutdown(&self) {
        self.rt.stop_flag.store(true, Ordering::SeqCst);
        self.rt.generation.fetch_add(1, Ordering::SeqCst);
        if let Ok(tx) = self.tx.lock() {
            let _ = tx.send(Command::Shutdown);
        }
        if let Ok(mut w) = self.worker.lock() {
            if let Some(handle) = w.take() {
                let _ = handle.join();
            }
        }
    }
}

impl Drop for MusicPlayerEngine {
    fn drop(&mut self) {
        self.shutdown();
    }
}

struct AudioOutput {
    sink: Option<Sink>,
    _stream: Option<OutputStream>,
    loaded_rev: u64,
}

impl AudioOutput {
    fn open_for_device(device_name: &str, rev: u64) -> Self {
        if device_name == OUTPUT_MUTE_SENTINEL {
            return Self {
                sink: None,
                _stream: None,
                loaded_rev: rev,
            };
        }

        let opened = if !device_name.is_empty() {
            let host = rodio::cpal::default_host();
            let matched = host.output_devices().ok().and_then(|mut devs| {
                devs.find(|d| d.name().ok().is_some_and(|n| n.trim() == device_name))
            });
            match matched {
                Some(dev) => OutputStream::try_from_device(&dev),
                None => Err(rodio::StreamError::NoDevice),
            }
        } else {
            OutputStream::try_default()
        };

        match opened {
            Ok((stream, handle)) => match Sink::try_new(&handle) {
                Ok(sink) => Self {
                    sink: Some(sink),
                    _stream: Some(stream),
                    loaded_rev: rev,
                },
                Err(_) => Self {
                    sink: None,
                    _stream: None,
                    loaded_rev: rev,
                },
            },
            Err(_) => Self {
                sink: None,
                _stream: None,
                loaded_rev: rev,
            },
        }
    }

    fn reload_if_changed(&mut self, rt: &SharedRuntime) {
        let rev = rt.output_device_rev.load(Ordering::SeqCst);
        if rev == self.loaded_rev {
            return;
        }
        self.clear();
        let dev = rt.selected_output_device();
        *self = Self::open_for_device(&dev, rev);
        self.sync_controls(rt);
    }

    fn clear(&self) {
        if let Some(sink) = &self.sink {
            sink.clear();
            sink.play();
        }
    }

    fn sync_controls(&self, rt: &SharedRuntime) {
        if let Some(sink) = &self.sink {
            let vol = if rt.speaker_enabled.load(Ordering::Relaxed) {
                rt.volume()
            } else {
                0.0
            };
            sink.set_volume(vol);
            if rt.paused.load(Ordering::Relaxed) {
                if !sink.is_paused() {
                    sink.pause();
                }
            } else if sink.is_paused() {
                sink.play();
            }
        }
    }
}

fn playback_worker(
    ytm: Arc<YtmClient>,
    rt: Arc<SharedRuntime>,
    rx: std::sync::mpsc::Receiver<Command>,
) {
    let init_rev = rt.output_device_rev.load(Ordering::SeqCst);
    let mut audio = AudioOutput::open_for_device(&rt.selected_output_device(), init_rev);

    loop {
        let cmd = match rx.recv() {
            Ok(c) => c,
            Err(_) => break,
        };

        match cmd {
            Command::Shutdown => break,
            Command::Stop => {
                audio.clear();
            }
            Command::Seek => {}
            Command::PlayTrack {
                track: initial_track,
                generation: initial_gen,
            } => {
                let mut cur_track = initial_track;
                let mut cur_gen = initial_gen;

                loop {
                    if rt.generation.load(Ordering::SeqCst) != cur_gen
                        || rt.stop_flag.load(Ordering::Relaxed)
                    {
                        break;
                    }
                    audio.reload_if_changed(&rt);
                    audio.clear();
                    if audio.sink.is_none() && rt.selected_output_device() != OUTPUT_MUTE_SENTINEL {
                        let rev = rt.output_device_rev.load(Ordering::SeqCst);
                        audio = AudioOutput::open_for_device(&rt.selected_output_device(), rev);
                    }

                    let mut resolved = match ytm.resolve_audio(&cur_track.video_id) {
                        Ok(r) => r,
                        Err(e) => {
                            if rt.generation.load(Ordering::SeqCst) == cur_gen {
                                rt.set_error(e);
                            }
                            break;
                        }
                    };

                    if rt.generation.load(Ordering::SeqCst) != cur_gen {
                        break;
                    }

                    let dur_sec = match &resolved {
                        ResolvedAudio::Hls { duration_sec, .. }
                        | ResolvedAudio::DirectMp4 { duration_sec, .. } => *duration_sec,
                    };
                    if dur_sec > 0.0 {
                        rt.duration_ms
                            .store((dur_sec * 1000.0) as u64, Ordering::SeqCst);
                    }

                    rt.set_state(if rt.paused.load(Ordering::Relaxed) {
                        "paused"
                    } else {
                        "playing"
                    });

                    // Inner loop handles instant Loop 1 without re-querying YouTube when URLs are still fresh.
                    let mut finished_naturally;
                    loop {
                        finished_naturally = match &resolved {
                            ResolvedAudio::Hls {
                                segments,
                                user_agent,
                                ..
                            } => stream_hls_segments(
                                &ytm,
                                &rt,
                                &mut audio,
                                cur_gen,
                                segments,
                                user_agent,
                            ),
                            ResolvedAudio::DirectMp4 {
                                url, user_agent, ..
                            } => stream_direct_mp4(&ytm, &rt, &mut audio, cur_gen, url, user_agent),
                        };

                        if !finished_naturally
                            || rt.generation.load(Ordering::SeqCst) != cur_gen
                            || rt.stop_flag.load(Ordering::Relaxed)
                        {
                            break;
                        }

                        if rt.loop_mode.load(Ordering::SeqCst) == LOOP_ONE {
                            rt.position_ms.store(0, Ordering::SeqCst);
                            rt.seek_target_ms.store(u64::MAX, Ordering::SeqCst);
                            audio.clear();
                            // If a cached URL ever expired during a very long loop session, re-resolve seamlessly.
                            if let Ok(fresh) = ytm.resolve_audio(&cur_track.video_id) {
                                resolved = fresh;
                            }
                            if rt.generation.load(Ordering::SeqCst) != cur_gen
                                || rt.stop_flag.load(Ordering::Relaxed)
                            {
                                break;
                            }
                            rt.set_state(if rt.paused.load(Ordering::Relaxed) {
                                "paused"
                            } else {
                                "playing"
                            });
                            continue;
                        }
                        break;
                    }

                    if !finished_naturally
                        || rt.generation.load(Ordering::SeqCst) != cur_gen
                        || rt.stop_flag.load(Ordering::Relaxed)
                    {
                        break;
                    }

                    let loop_mode = rt.loop_mode.load(Ordering::SeqCst);
                    if loop_mode == LOOP_ALL {
                        // Push finished track to back of queue so the entire playlist loops cleanly
                        if let Ok(mut q) = rt.queue.lock() {
                            q.push_back(cur_track.clone());
                            rt.queue_rev.fetch_add(1, Ordering::SeqCst);
                        }
                    }

                    // Auto-advance seamlessly through every song in the queue
                    let next = rt.queue.lock().ok().and_then(|mut q| {
                        let item = q.pop_front();
                        if item.is_some() {
                            rt.queue_rev.fetch_add(1, Ordering::SeqCst);
                        }
                        item
                    });

                    if let Some(next_track) = next {
                        if let Ok(mut cur) = rt.track.lock() {
                            if let Some(prev) = cur.as_ref() {
                                if let Ok(mut hist) = rt.history.lock() {
                                    hist.push(prev.clone());
                                    if hist.len() > 50 {
                                        hist.remove(0);
                                    }
                                }
                            }
                            *cur = Some(next_track.clone());
                        }
                        cur_gen = rt.generation.fetch_add(1, Ordering::SeqCst) + 1;
                        rt.paused.store(false, Ordering::SeqCst);
                        rt.seek_target_ms.store(u64::MAX, Ordering::SeqCst);
                        rt.position_ms.store(0, Ordering::SeqCst);
                        rt.duration_ms
                            .store(next_track.duration_sec * 1000, Ordering::SeqCst);
                        rt.clear_error();
                        rt.set_state("loading");
                        cur_track = next_track;
                        continue;
                    }

                    if rt.generation.load(Ordering::SeqCst) == cur_gen {
                        rt.set_state("idle");
                        rt.position_ms.store(0, Ordering::SeqCst);
                    }
                    break;
                }
            }
        }
    }

    audio.clear();
}

/// Emit decoded PCM chunk:
/// 1) Full-scale PCM -> dedicated OBS Audio Mixer source (stream volume controlled by OBS Audio Mixer)
/// 2) Local WASAPI monitoring sink -> user-selected output device & listen volume (for user's ears only)
fn emit_paced_chunk(
    rt: &SharedRuntime,
    audio: &mut AudioOutput,
    generation: u64,
    pcm: DecodedPcm,
    pacer_next: &mut Instant,
    pos_ms_acc: &mut f64,
) -> bool {
    while rt.paused.load(Ordering::SeqCst) {
        if rt.generation.load(Ordering::SeqCst) != generation
            || rt.stop_flag.load(Ordering::Relaxed)
        {
            audio.clear();
            return false;
        }
        if rt.seek_target_ms.load(Ordering::SeqCst) != u64::MAX {
            audio.clear();
            return false;
        }
        audio.reload_if_changed(rt);
        audio.sync_controls(rt);
        thread::sleep(Duration::from_millis(25));
        *pacer_next = Instant::now();
    }

    if rt.generation.load(Ordering::SeqCst) != generation
        || rt.stop_flag.load(Ordering::Relaxed)
        || rt.seek_target_ms.load(Ordering::SeqCst) != u64::MAX
    {
        audio.clear();
        return false;
    }

    // Live-switch local output device if the user picked another headphone/speaker in the dock
    audio.reload_if_changed(rt);
    audio.sync_controls(rt);

    let frames = pcm.samples.len() / pcm.channels.max(1) as usize;
    if frames == 0 || pcm.sample_rate == 0 {
        return true;
    }
    let chunk_dur = Duration::from_secs_f64(frames as f64 / pcm.sample_rate as f64);

    // 1. Send unattenuated PCM directly to dedicated OBS Audio Mixer track
    rt.emit_obs_pcm(&pcm.samples, pcm.channels, pcm.sample_rate);

    // 2. Send to user's selected local listening output (headphones/speaker) if not muted
    if rt.speaker_enabled.load(Ordering::Relaxed) {
        if let Some(sink) = &audio.sink {
            while sink.len() > 6 {
                if rt.generation.load(Ordering::SeqCst) != generation
                    || rt.stop_flag.load(Ordering::Relaxed)
                    || rt.seek_target_ms.load(Ordering::SeqCst) != u64::MAX
                {
                    audio.clear();
                    return false;
                }
                if rt.output_device_rev.load(Ordering::SeqCst) != audio.loaded_rev {
                    break;
                }
                audio.sync_controls(rt);
                if rt.paused.load(Ordering::Relaxed) {
                    break;
                }
                thread::sleep(Duration::from_millis(10));
            }
            let buf = SamplesBuffer::new(pcm.channels, pcm.sample_rate, pcm.samples);
            sink.append(buf);
        }
    }

    // Pace to real-time so OBS Audio Mixer stays smooth even when local output is muted
    let now = Instant::now();
    if *pacer_next > now {
        let wait = (*pacer_next - now).min(Duration::from_millis(80));
        if wait > Duration::from_millis(2) {
            thread::sleep(wait);
        }
    } else if now.saturating_duration_since(*pacer_next) > Duration::from_millis(250) {
        *pacer_next = now;
    }
    *pacer_next += chunk_dur;

    *pos_ms_acc += chunk_dur.as_secs_f64() * 1000.0;
    rt.position_ms
        .store(*pos_ms_acc as u64, Ordering::Relaxed);
    true
}

fn fetch_segment_bytes(
    ytm: &YtmClient,
    url: &str,
    user_agent: &str,
) -> Result<Vec<u8>, String> {
    let mut last_err = String::new();
    for attempt in 0..3 {
        match ytm
            .http()
            .get(url)
            .header("User-Agent", user_agent)
            .send()
            .and_then(|r| r.error_for_status())
            .and_then(|r| r.bytes())
        {
            Ok(b) => return Ok(b.to_vec()),
            Err(e) => {
                last_err = format!("Segment fetch failed: {e}");
                if attempt < 2 {
                    thread::sleep(Duration::from_millis(200 * (attempt as u64 + 1)));
                }
            }
        }
    }
    Err(last_err)
}

fn stream_hls_segments(
    ytm: &Arc<YtmClient>,
    rt: &SharedRuntime,
    audio: &mut AudioOutput,
    generation: u64,
    segments: &[HlsSegment],
    user_agent: &str,
) -> bool {
    let mut decoder = PackedAdtsDecoder::new();
    let mut idx = 0usize;
    let mut pos_ms_acc = 0.0f64;
    let mut pacer_next = Instant::now();
    let mut prefetched: Option<(usize, JoinHandle<Result<Vec<u8>, String>>)> = None;

    while idx < segments.len() {
        if rt.generation.load(Ordering::SeqCst) != generation
            || rt.stop_flag.load(Ordering::Relaxed)
        {
            audio.clear();
            return false;
        }

        let seek_ms = rt.seek_target_ms.swap(u64::MAX, Ordering::SeqCst);
        if seek_ms != u64::MAX {
            let target_sec = seek_ms as f64 / 1000.0;
            idx = segments
                .partition_point(|s| s.start_sec + s.duration_sec <= target_sec)
                .min(segments.len().saturating_sub(1));
            pos_ms_acc = segments[idx].start_sec * 1000.0;
            rt.position_ms
                .store(pos_ms_acc as u64, Ordering::Relaxed);
            audio.clear();
            decoder.reset();
            prefetched = None;
            pacer_next = Instant::now();
        }

        let seg_bytes = if let Some((p_idx, handle)) = prefetched.take() {
            if p_idx == idx {
                handle
                    .join()
                    .unwrap_or_else(|_| Err("Prefetch thread panicked".to_string()))
            } else {
                fetch_segment_bytes(ytm, &segments[idx].url, user_agent)
            }
        } else {
            fetch_segment_bytes(ytm, &segments[idx].url, user_agent)
        };

        if idx + 1 < segments.len() {
            let ytm_p = Arc::clone(ytm);
            let next_url = segments[idx + 1].url.clone();
            let ua_p = user_agent.to_string();
            let next_idx = idx + 1;
            if let Ok(h) = thread::Builder::new()
                .name("obs-music-prefetch".to_string())
                .spawn(move || fetch_segment_bytes(&ytm_p, &next_url, &ua_p))
            {
                prefetched = Some((next_idx, h));
            }
        }

        let bytes = match seg_bytes {
            Ok(b) => b,
            Err(e) => {
                if rt.generation.load(Ordering::SeqCst) == generation {
                    rt.set_error(e);
                }
                return false;
            }
        };

        let mut aborted = false;
        let dec_res = decoder.decode_segment(&bytes, |pcm| {
            let cont = emit_paced_chunk(
                rt,
                audio,
                generation,
                pcm,
                &mut pacer_next,
                &mut pos_ms_acc,
            );
            if !cont {
                aborted = true;
            }
            cont
        });

        if let Err(e) = dec_res {
            if rt.generation.load(Ordering::SeqCst) == generation {
                rt.set_error(e);
            }
            return false;
        }

        if aborted {
            if rt.seek_target_ms.load(Ordering::SeqCst) != u64::MAX
                && rt.generation.load(Ordering::SeqCst) == generation
            {
                continue;
            }
            return false;
        }

        idx += 1;
    }

    if let Some(sink) = &audio.sink {
        while !sink.empty() {
            if rt.generation.load(Ordering::SeqCst) != generation
                || rt.stop_flag.load(Ordering::Relaxed)
            {
                audio.clear();
                return false;
            }
            thread::sleep(Duration::from_millis(20));
        }
    }

    true
}

fn stream_direct_mp4(
    ytm: &YtmClient,
    rt: &SharedRuntime,
    audio: &mut AudioOutput,
    generation: u64,
    url: &str,
    user_agent: &str,
) -> bool {
    let bytes = match fetch_segment_bytes(ytm, url, user_agent) {
        Ok(b) => b,
        Err(e) => {
            if rt.generation.load(Ordering::SeqCst) == generation {
                rt.set_error(e);
            }
            return false;
        }
    };

    let mut start_sec = 0.0f64;
    loop {
        let mut pos_ms_acc = start_sec * 1000.0;
        let mut pacer_next = Instant::now();
        let mut aborted = false;

        let res = decode_mp4_buffer(bytes.clone(), start_sec, |pcm| {
            let cont = emit_paced_chunk(
                rt,
                audio,
                generation,
                pcm,
                &mut pacer_next,
                &mut pos_ms_acc,
            );
            if !cont {
                aborted = true;
            }
            cont
        });

        if let Err(e) = res {
            if rt.generation.load(Ordering::SeqCst) == generation {
                rt.set_error(e);
            }
            return false;
        }

        if aborted {
            let seek_ms = rt.seek_target_ms.swap(u64::MAX, Ordering::SeqCst);
            if seek_ms != u64::MAX && rt.generation.load(Ordering::SeqCst) == generation {
                start_sec = seek_ms as f64 / 1000.0;
                audio.clear();
                continue;
            }
            return false;
        }

        return true;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn mk(id: &str) -> TrackInfo {
        TrackInfo {
            video_id: id.to_string(),
            title: format!("Song {id}"),
            artist: "Artist".to_string(),
            duration_text: "3:00".to_string(),
            duration_sec: 180,
            thumbnail_url: String::new(),
        }
    }

    #[test]
    fn queue_reorder_remove_and_clear_work_cleanly() {
        let rt = SharedRuntime::new();
        {
            let mut q = rt.queue.lock().unwrap();
            q.push_back(mk("a"));
            q.push_back(mk("b"));
            q.push_back(mk("c"));
        }

        // Move "c" (index 2) up to index 1
        {
            let mut q = rt.queue.lock().unwrap();
            let item = q.remove(2).unwrap();
            q.insert(1, item);
            let ids: Vec<String> = q.iter().map(|t| t.video_id.clone()).collect();
            assert_eq!(ids, vec!["a", "c", "b"]);
        }

        // Move "a" (index 0) down to index 1
        {
            let mut q = rt.queue.lock().unwrap();
            let item = q.remove(0).unwrap();
            q.insert(1, item);
            let ids: Vec<String> = q.iter().map(|t| t.video_id.clone()).collect();
            assert_eq!(ids, vec!["c", "a", "b"]);
        }

        // Remove middle item "a"
        {
            let mut q = rt.queue.lock().unwrap();
            q.remove(1);
            let ids: Vec<String> = q.iter().map(|t| t.video_id.clone()).collect();
            assert_eq!(ids, vec!["c", "b"]);
        }
    }
}
