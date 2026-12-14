//! Windows WASAPI Loopback audio capture (with silence suppression + resampling to 48kHz stereo S16)
//! and low-latency WASAPI render player with bounded jitter buffer.

use parking_lot::Mutex;
use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use std::sync::Arc;
use std::thread::{self, JoinHandle};
use std::time::Duration;
use windows::Win32::Media::Audio::{
    eConsole, eRender, IAudioCaptureClient, IAudioClient, IAudioRenderClient, IMMDeviceEnumerator,
    MMDeviceEnumerator, AUDCLNT_BUFFERFLAGS_SILENT, AUDCLNT_SHAREMODE_SHARED,
    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, AUDCLNT_STREAMFLAGS_LOOPBACK,
    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, WAVEFORMATEX, WAVEFORMATEXTENSIBLE,
    WAVE_FORMAT_PCM,
};
use windows::core::GUID;
use windows::Win32::Media::KernelStreaming::{
    KSDATAFORMAT_SUBTYPE_PCM, WAVE_FORMAT_EXTENSIBLE,
};
const KSDATAFORMAT_SUBTYPE_IEEE_FLOAT: GUID =
    GUID::from_u128(0x00000003_0000_0010_8000_00aa00389b71);
use windows::Win32::Media::Multimedia::WAVE_FORMAT_IEEE_FLOAT;
use windows::Win32::System::Com::{
    CoCreateInstance, CoInitializeEx, CoTaskMemFree, CoUninitialize, CLSCTX_ALL,
    COINIT_MULTITHREADED,
};

pub const TARGET_SAMPLE_RATE: u32 = 48_000;
pub const TARGET_CHANNELS: u16 = 2;
/// 20ms stereo frame at 48 kHz = 960 frames = 1920 interleaved i16 samples.
pub const FRAME_SAMPLES_PER_CH: usize = 960;
pub const FRAME_INTERLEAVED_SAMPLES: usize = FRAME_SAMPLES_PER_CH * 2;

/// Background WASAPI loopback capturer emitting 20ms stereo 48kHz S16 frames via callback.
pub struct WasapiLoopbackCapturer {
    running: Arc<AtomicBool>,
    handle: Option<JoinHandle<()>>,
}

impl WasapiLoopbackCapturer {
    pub fn start<F>(on_pcm_frame: F) -> Self
    where
        F: FnMut(&[i16]) + Send + 'static,
    {
        let running = Arc::new(AtomicBool::new(true));
        let flag = Arc::clone(&running);
        let handle = thread::Builder::new()
            .name("nyan-wasapi-capture".to_string())
            .spawn(move || {
                capture_thread_main(flag, on_pcm_frame);
            })
            .ok();
        Self { running, handle }
    }

    pub fn stop(&mut self) {
        self.running.store(false, Ordering::SeqCst);
        if let Some(h) = self.handle.take() {
            let _ = h.join();
        }
    }
}

impl Drop for WasapiLoopbackCapturer {
    fn drop(&mut self) {
        self.stop();
    }
}

fn capture_thread_main<F: FnMut(&[i16])>(running: Arc<AtomicBool>, mut on_pcm_frame: F) {
    unsafe {
        let _ = CoInitializeEx(None, COINIT_MULTITHREADED);

        let result: Result<(), String> = (|| {
            let enumerator: IMMDeviceEnumerator =
                CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_ALL)
                    .map_err(|e| format!("MMDeviceEnumerator: {e}"))?;
            let device = enumerator
                .GetDefaultAudioEndpoint(eRender, eConsole)
                .map_err(|e| format!("GetDefaultAudioEndpoint: {e}"))?;
            let client: IAudioClient = device
                .Activate(CLSCTX_ALL, None)
                .map_err(|e| format!("Activate IAudioClient: {e}"))?;

            let mix_ptr = client
                .GetMixFormat()
                .map_err(|e| format!("GetMixFormat: {e}"))?;
            let mix = *mix_ptr;
            let src_rate = mix.nSamplesPerSec.max(8_000);
            let src_ch = mix.nChannels.max(1) as usize;
            let bits = mix.wBitsPerSample;

            let is_float = if mix.wFormatTag as u32 == WAVE_FORMAT_IEEE_FLOAT {
                true
            } else if mix.wFormatTag as u32 == WAVE_FORMAT_EXTENSIBLE {
                let ext = *(mix_ptr as *const WAVEFORMATEXTENSIBLE);
                let sub = std::ptr::addr_of!(ext.SubFormat).read_unaligned();
                sub == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
            } else {
                false
            };

            let is_pcm16 = !is_float
                && bits == 16
                && (mix.wFormatTag as u32 == WAVE_FORMAT_PCM || {
                    if mix.wFormatTag as u32 == WAVE_FORMAT_EXTENSIBLE {
                        let ext = *(mix_ptr as *const WAVEFORMATEXTENSIBLE);
                        let sub = std::ptr::addr_of!(ext.SubFormat).read_unaligned();
                        sub == KSDATAFORMAT_SUBTYPE_PCM
                    } else {
                        false
                    }
                });

            // 40ms buffer duration (in 100ns units)
            client
                .Initialize(
                    AUDCLNT_SHAREMODE_SHARED,
                    AUDCLNT_STREAMFLAGS_LOOPBACK,
                    400_000,
                    0,
                    mix_ptr,
                    None,
                )
                .map_err(|e| {
                    CoTaskMemFree(Some(mix_ptr as *const _));
                    format!("IAudioClient::Initialize: {e}")
                })?;
            CoTaskMemFree(Some(mix_ptr as *const _));

            let capture: IAudioCaptureClient = client
                .GetService()
                .map_err(|e| format!("GetService IAudioCaptureClient: {e}"))?;
            client
                .Start()
                .map_err(|e| format!("IAudioClient::Start: {e}"))?;

            let mut accum: Vec<i16> = Vec::with_capacity(FRAME_INTERLEAVED_SAMPLES * 4);
            let mut silent_frames_streak: u32 = 0;

            while running.load(Ordering::Relaxed) {
                let mut pkt_len = capture.GetNextPacketSize().unwrap_or(0);
                if pkt_len == 0 {
                    thread::sleep(Duration::from_millis(8));
                    continue;
                }
                while pkt_len > 0 && running.load(Ordering::Relaxed) {
                    let mut data_ptr: *mut u8 = std::ptr::null_mut();
                    let mut num_frames = 0u32;
                    let mut flags = 0u32;
                    if capture
                        .GetBuffer(&mut data_ptr, &mut num_frames, &mut flags, None, None)
                        .is_err()
                    {
                        break;
                    }

                    let silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT.0 as u32) != 0 || data_ptr.is_null();
                    if silent {
                        // Emit short tail of silence then suppress completely to save bandwidth!
                        if silent_frames_streak < 25 {
                            let out_frames = if src_rate == TARGET_SAMPLE_RATE {
                                num_frames as usize
                            } else {
                                ((num_frames as u64 * TARGET_SAMPLE_RATE as u64) / src_rate as u64)
                                    as usize
                            };
                            accum.resize(accum.len() + out_frames * 2, 0);
                        }
                        silent_frames_streak = silent_frames_streak.saturating_add(1);
                    } else {
                        let mut stereo_src: Vec<i16> = Vec::with_capacity(num_frames as usize * 2);
                        let mut peak = 0i32;

                        if is_float && bits == 32 {
                            let floats = std::slice::from_raw_parts(
                                data_ptr as *const f32,
                                num_frames as usize * src_ch,
                            );
                            for f in 0..num_frames as usize {
                                let l = floats[f * src_ch].clamp(-1.0, 1.0);
                                let r = if src_ch >= 2 {
                                    floats[f * src_ch + 1].clamp(-1.0, 1.0)
                                } else {
                                    l
                                };
                                let il = (l * 32767.0) as i16;
                                let ir = (r * 32767.0) as i16;
                                peak = peak.max((il as i32).abs()).max((ir as i32).abs());
                                stereo_src.push(il);
                                stereo_src.push(ir);
                            }
                        } else if is_pcm16 {
                            let pcm = std::slice::from_raw_parts(
                                data_ptr as *const i16,
                                num_frames as usize * src_ch,
                            );
                            for f in 0..num_frames as usize {
                                let il = pcm[f * src_ch];
                                let ir = if src_ch >= 2 { pcm[f * src_ch + 1] } else { il };
                                peak = peak.max((il as i32).abs()).max((ir as i32).abs());
                                stereo_src.push(il);
                                stereo_src.push(ir);
                            }
                        }

                        if peak < 16 {
                            silent_frames_streak = silent_frames_streak.saturating_add(1);
                        } else {
                            silent_frames_streak = 0;
                        }

                        if silent_frames_streak < 25 && !stereo_src.is_empty() {
                            if src_rate == TARGET_SAMPLE_RATE {
                                accum.extend_from_slice(&stereo_src);
                            } else {
                                linear_resample_stereo(
                                    &stereo_src,
                                    src_rate,
                                    TARGET_SAMPLE_RATE,
                                    &mut accum,
                                );
                            }
                        }
                    }

                    let _ = capture.ReleaseBuffer(num_frames);

                    while accum.len() >= FRAME_INTERLEAVED_SAMPLES {
                        on_pcm_frame(&accum[..FRAME_INTERLEAVED_SAMPLES]);
                        accum.drain(..FRAME_INTERLEAVED_SAMPLES);
                    }

                    pkt_len = capture.GetNextPacketSize().unwrap_or(0);
                }
            }

            let _ = client.Stop();
            Ok(())
        })();

        if let Err(e) = result {
            tracing::warn!(error = %e, "WASAPI loopback capture unavailable");
        }
        CoUninitialize();
    }
}

fn linear_resample_stereo(src: &[i16], src_rate: u32, dst_rate: u32, out: &mut Vec<i16>) {
    let src_frames = src.len() / 2;
    if src_frames == 0 {
        return;
    }
    let dst_frames = ((src_frames as u64 * dst_rate as u64) / src_rate.max(1) as u64).max(1) as usize;
    let ratio = (src_frames as f64) / (dst_frames as f64);
    for i in 0..dst_frames {
        let pos = i as f64 * ratio;
        let idx = (pos as usize).min(src_frames - 1);
        let next = (idx + 1).min(src_frames - 1);
        let frac = pos - idx as f64;
        let l = src[idx * 2] as f64 * (1.0 - frac) + src[next * 2] as f64 * frac;
        let r = src[idx * 2 + 1] as f64 * (1.0 - frac) + src[next * 2 + 1] as f64 * frac;
        out.push(l.round().clamp(-32768.0, 32767.0) as i16);
        out.push(r.round().clamp(-32768.0, 32767.0) as i16);
    }
}

/// Low-latency WASAPI render player with bounded jitter buffer (<= 120ms max latency).
pub struct WasapiAudioPlayer {
    running: Arc<AtomicBool>,
    muted: Arc<AtomicBool>,
    volume_pct: Arc<AtomicU32>,
    queue: Arc<Mutex<VecDeque<i16>>>,
    handle: Option<JoinHandle<()>>,
}

/// Max queued interleaved samples (~120ms at 48kHz stereo = 11,520 samples).
const MAX_PLAYBACK_QUEUE_SAMPLES: usize = (TARGET_SAMPLE_RATE as usize * 2 * 120) / 1000;

impl WasapiAudioPlayer {
    pub fn start() -> Self {
        let running = Arc::new(AtomicBool::new(true));
        let muted = Arc::new(AtomicBool::new(false));
        let volume_pct = Arc::new(AtomicU32::new(100));
        let queue = Arc::new(Mutex::new(VecDeque::with_capacity(
            MAX_PLAYBACK_QUEUE_SAMPLES,
        )));

        let r_flag = Arc::clone(&running);
        let r_muted = Arc::clone(&muted);
        let r_vol = Arc::clone(&volume_pct);
        let r_q = Arc::clone(&queue);

        let handle = thread::Builder::new()
            .name("nyan-wasapi-player".to_string())
            .spawn(move || {
                player_thread_main(r_flag, r_muted, r_vol, r_q);
            })
            .ok();

        Self {
            running,
            muted,
            volume_pct,
            queue,
            handle,
        }
    }

    pub fn push_pcm_stereo(&self, samples: &[i16]) {
        if samples.is_empty() || self.muted.load(Ordering::Relaxed) {
            return;
        }
        let mut q = self.queue.lock();
        // Bound latency strictly: drop oldest samples if jitter queue exceeds 120ms.
        let excess = (q.len() + samples.len()).saturating_sub(MAX_PLAYBACK_QUEUE_SAMPLES);
        if excess > 0 {
            let drop_n = (excess + 1) & !1; // keep L/R alignment
            let actual = drop_n.min(q.len());
            q.drain(..actual);
        }
        q.extend(samples.iter().copied());
    }

    pub fn set_muted(&self, muted: bool) {
        self.muted.store(muted, Ordering::Relaxed);
        if muted {
            self.queue.lock().clear();
        }
    }

    pub fn is_muted(&self) -> bool {
        self.muted.load(Ordering::Relaxed)
    }

    pub fn set_volume_percent(&self, pct: u32) {
        self.volume_pct.store(pct.min(100), Ordering::Relaxed);
    }

    pub fn stop(&mut self) {
        self.running.store(false, Ordering::SeqCst);
        if let Some(h) = self.handle.take() {
            let _ = h.join();
        }
    }
}

impl Drop for WasapiAudioPlayer {
    fn drop(&mut self) {
        self.stop();
    }
}

fn player_thread_main(
    running: Arc<AtomicBool>,
    muted: Arc<AtomicBool>,
    volume_pct: Arc<AtomicU32>,
    queue: Arc<Mutex<VecDeque<i16>>>,
) {
    unsafe {
        let _ = CoInitializeEx(None, COINIT_MULTITHREADED);
        let res: Result<(), String> = (|| {
            let enumerator: IMMDeviceEnumerator =
                CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_ALL)
                    .map_err(|e| format!("MMDeviceEnumerator: {e}"))?;
            let device = enumerator
                .GetDefaultAudioEndpoint(eRender, eConsole)
                .map_err(|e| format!("GetDefaultAudioEndpoint: {e}"))?;
            let client: IAudioClient = device
                .Activate(CLSCTX_ALL, None)
                .map_err(|e| format!("Activate IAudioClient: {e}"))?;

            let wf = WAVEFORMATEX {
                wFormatTag: WAVE_FORMAT_PCM as u16,
                nChannels: TARGET_CHANNELS,
                nSamplesPerSec: TARGET_SAMPLE_RATE,
                nAvgBytesPerSec: TARGET_SAMPLE_RATE * 4,
                nBlockAlign: 4,
                wBitsPerSample: 16,
                cbSize: 0,
            };

            // 60ms low-latency shared render buffer with OS sample-rate conversion
            client
                .Initialize(
                    AUDCLNT_SHAREMODE_SHARED,
                    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                    600_000,
                    0,
                    &wf,
                    None,
                )
                .map_err(|e| format!("IAudioClient render init: {e}"))?;

            let buf_frames = client.GetBufferSize().map_err(|e| format!("GetBufferSize: {e}"))?;
            let render: IAudioRenderClient = client
                .GetService()
                .map_err(|e| format!("GetService IAudioRenderClient: {e}"))?;
            client.Start().map_err(|e| format!("render Start: {e}"))?;

            while running.load(Ordering::Relaxed) {
                let padding = client.GetCurrentPadding().unwrap_or(buf_frames);
                let avail_frames = buf_frames.saturating_sub(padding);
                if avail_frames < 240 {
                    thread::sleep(Duration::from_millis(5));
                    continue;
                }

                let mut q = queue.lock();
                let queued_frames = q.len() / 2;
                let write_frames = (avail_frames as usize).min(queued_frames);
                if write_frames == 0 {
                    drop(q);
                    thread::sleep(Duration::from_millis(6));
                    continue;
                }

                let mut dst_ptr: *mut u8 = std::ptr::null_mut();
                if let Ok(ptr) = render.GetBuffer(write_frames as u32) {
                    dst_ptr = ptr;
                }
                if dst_ptr.is_null() {
                    drop(q);
                    thread::sleep(Duration::from_millis(5));
                    continue;
                }

                let is_muted = muted.load(Ordering::Relaxed);
                let vol = (volume_pct.load(Ordering::Relaxed) as i32).clamp(0, 100);
                let out_slice =
                    std::slice::from_raw_parts_mut(dst_ptr as *mut i16, write_frames * 2);
                for slot in out_slice.iter_mut() {
                    let s = q.pop_front().unwrap_or(0);
                    *slot = if is_muted {
                        0
                    } else if vol == 100 {
                        s
                    } else {
                        ((s as i32 * vol) / 100) as i16
                    };
                }
                drop(q);

                let _ = render.ReleaseBuffer(write_frames as u32, 0);
            }

            let _ = client.Stop();
            Ok(())
        })();

        if let Err(e) = res {
            tracing::warn!(error = %e, "WASAPI audio player unavailable");
        }
        CoUninitialize();
    }
}
