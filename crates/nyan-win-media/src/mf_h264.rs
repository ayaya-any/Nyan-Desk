//! Low-bandwidth, low-latency Windows Media Foundation H.264 encoder & decoder.
//!
//! Upgrades over naive CPU-only MF usage:
//! - Hardware MFT discovery (`MFTEnumEx` with `MFT_ENUM_FLAG_HARDWARE`, supporting both async
//!   and sync GPU encoders) with seamless automatic fallback to `CLSID_CMSH264EncoderMFT`.
//! - Low-bandwidth rate control: PeakConstrainedVBR (1.25x max ceiling), compact 0.5s VBV buffer,
//!   10s GOP, CABAC enabled, zero B-frames, `AVLowLatencyMode = TRUE`, dynamic bitrate down to 150 kbps.
//! - Dynamic Resolution Scaling (DRS) via single-pass `nyan_codec::bgra_to_nv12_scaled` with
//!   seamless mid-stream decoder reconfiguration on `MF_E_TRANSFORM_STREAM_CHANGE`.
//! - Reusable `nv12_buf` + reusable `IMFSample` / `IMFMediaBuffer` (zero 3 MB per-frame allocs).

use nyan_codec::{
    bgra_to_nv12, bgra_to_nv12_scaled, h264_bitrate_for_preset, nv12_to_bgra, CapturedFrame,
    DecodedVideoFrame, EncodedVideoPacket, PixelRect, VideoDecoder, VideoEncoder,
};
use nyan_wire::{QualityPreset, VideoCodecType, VideoFrameMsg};
use std::sync::OnceLock;
use windows::core::{Interface, GUID};
use windows::Win32::Foundation::E_NOTIMPL;
use windows::Win32::Media::MediaFoundation::{
    CLSID_MSH264DecoderMFT, CLSID_MSH264EncoderMFT, CODECAPI_AVEncCommonBufferSize,
    CODECAPI_AVEncCommonMaxBitRate, CODECAPI_AVEncCommonMeanBitRate,
    CODECAPI_AVEncCommonQualityVsSpeed, CODECAPI_AVEncCommonRateControlMode,
    CODECAPI_AVEncH264CABACEnable, CODECAPI_AVEncMPVDefaultBPictureCount,
    CODECAPI_AVEncMPVGOPSize, CODECAPI_AVEncVideoForceKeyFrame, CODECAPI_AVLowLatencyMode,
    eAVEncCommonRateControlMode_CBR, eAVEncCommonRateControlMode_PeakConstrainedVBR,
    eAVEncH264VProfile_Main, ICodecAPI, IMFActivate, IMFMediaBuffer, IMFMediaEventGenerator,
    IMFMediaType,
    IMFSample, IMFTransform, METransformHaveOutput, METransformNeedInput, MFCreateMediaType,
    MFCreateMemoryBuffer, MFCreateSample, MFStartup, MFTEnumEx, MFVideoFormat_H264,
    MFVideoFormat_NV12, MFVideoInterlace_Progressive, MFT_CATEGORY_VIDEO_ENCODER,
    MFT_ENUM_FLAG_HARDWARE, MFT_ENUM_FLAG_SORTANDFILTER, MFT_MESSAGE_COMMAND_FLUSH,
    MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, MFT_MESSAGE_NOTIFY_START_OF_STREAM, MFT_OUTPUT_DATA_BUFFER,
    MFT_OUTPUT_STREAM_INFO, MFT_OUTPUT_STREAM_PROVIDES_SAMPLES, MFT_REGISTER_TYPE_INFO,
    MF_E_NO_EVENTS_AVAILABLE, MF_E_TRANSFORM_NEED_MORE_INPUT, MF_E_TRANSFORM_STREAM_CHANGE,
    MF_EVENT_FLAG_NO_WAIT, MF_MT_AVG_BITRATE, MF_MT_DEFAULT_STRIDE, MF_MT_FRAME_RATE,
    MF_MT_FRAME_SIZE, MF_MT_INTERLACE_MODE, MF_MT_MAJOR_TYPE, MF_MT_MPEG2_PROFILE,
    MF_MT_PIXEL_ASPECT_RATIO, MF_MT_SUBTYPE, MF_TRANSFORM_ASYNC, MF_TRANSFORM_ASYNC_UNLOCK,
    MF_VERSION, MFMediaType_Video, MFSTARTUP_NOSOCKET, MFSampleExtension_CleanPoint,
};
use windows::Win32::System::Com::{
    CoCreateInstance, CoInitializeEx, CoTaskMemFree, CLSCTX_INPROC_SERVER,
    COINIT_MULTITHREADED,
};
use windows::Win32::System::Variant::VARIANT;

static MF_INIT: OnceLock<bool> = OnceLock::new();

pub fn ensure_mf_initialized() -> bool {
    unsafe {
        let _ = CoInitializeEx(None, COINIT_MULTITHREADED);
    }
    *MF_INIT.get_or_init(|| unsafe { MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET).is_ok() })
}

#[inline]
fn pack_u64_attr(hi: u32, lo: u32) -> u64 {
    ((hi as u64) << 32) | (lo as u64)
}

#[inline]
fn unpack_u64_attr(v: u64) -> (u32, u32) {
    ((v >> 32) as u32, (v & 0xFFFF_FFFF) as u32)
}

unsafe fn set_codec_u32(api: &ICodecAPI, key: *const GUID, val: u32) {
    let var = VARIANT::from(val);
    let _ = api.SetValue(key, &var);
}

unsafe fn set_codec_bool(api: &ICodecAPI, key: *const GUID, val: bool) {
    let var = VARIANT::from(val);
    let _ = api.SetValue(key, &var);
}

fn contains_h264_idr(annex_b: &[u8]) -> bool {
    let mut i = 0usize;
    while i + 4 < annex_b.len() {
        if annex_b[i] == 0 && annex_b[i + 1] == 0 {
            let nal_pos = if annex_b[i + 2] == 1 {
                Some(i + 3)
            } else if i + 4 < annex_b.len() && annex_b[i + 2] == 0 && annex_b[i + 3] == 1 {
                Some(i + 4)
            } else {
                None
            };
            if let Some(p) = nal_pos {
                if p < annex_b.len() {
                    let nal_type = annex_b[p] & 0x1F;
                    if nal_type == 5 || nal_type == 7 {
                        return true;
                    }
                    i = p + 1;
                    continue;
                }
            }
        }
        i += 1;
    }
    false
}

/// Low-bandwidth, hardware-accelerated (with CPU fallback) Media Foundation H.264 encoder.
pub struct MfH264Encoder {
    mft: Option<IMFTransform>,
    codec_api: Option<ICodecAPI>,
    event_gen: Option<IMFMediaEventGenerator>,
    is_async: bool,
    async_need_input: u32,
    hw_empty_streak: u32,
    hardware_disabled: bool,
    is_hardware: bool,
    encoder_label: &'static str,

    src_width: u32,
    src_height: u32,
    enc_width: u32,
    enc_height: u32,
    fps: u8,
    quality: QualityPreset,
    render_scale: f32,
    target_bitrate_bps: u32,
    applied_bitrate_bps: u32,
    last_timestamp_ms: i64,
    frame_counter: u64,

    // Pre-allocated reusable buffers (eliminates multi-MB per-frame allocs)
    nv12_buf: Vec<u8>,
    input_sample: Option<IMFSample>,
    input_buffer: Option<IMFMediaBuffer>,
    output_sample: Option<IMFSample>,
    output_provides_samples: bool,
    configured: bool,
}

unsafe impl Send for MfH264Encoder {}

impl Default for MfH264Encoder {
    fn default() -> Self {
        Self::new()
    }
}

impl MfH264Encoder {
    pub fn new() -> Self {
        Self {
            mft: None,
            codec_api: None,
            event_gen: None,
            is_async: false,
            async_need_input: 0,
            hw_empty_streak: 0,
            hardware_disabled: false,
            is_hardware: false,
            encoder_label: "MF-H264",
            src_width: 0,
            src_height: 0,
            enc_width: 0,
            enc_height: 0,
            fps: 30,
            quality: QualityPreset::Balanced,
            render_scale: 1.0,
            target_bitrate_bps: 3_000_000,
            applied_bitrate_bps: 0,
            last_timestamp_ms: 0,
            frame_counter: 0,
            nv12_buf: Vec::new(),
            input_sample: None,
            input_buffer: None,
            output_sample: None,
            output_provides_samples: false,
            configured: false,
        }
    }

    pub fn is_hardware(&self) -> bool {
        self.is_hardware
    }

    pub fn encoder_label(&self) -> &'static str {
        self.encoder_label
    }

    fn compute_scaled_even(w: u32, h: u32, scale: f32) -> (u32, u32) {
        let s = scale.clamp(0.50, 1.0);
        let ew = (((w as f32 * s).round() as u32) & !1).max(320).min(w & !1).max(16);
        let eh = (((h as f32 * s).round() as u32) & !1).max(180).min(h & !1).max(16);
        (ew, eh)
    }

    fn rebuild_pipeline(&mut self) -> bool {
        if !ensure_mf_initialized() || self.src_width < 16 || self.src_height < 16 {
            return false;
        }
        self.teardown();

        let (ew, eh) = Self::compute_scaled_even(self.src_width, self.src_height, self.render_scale);
        self.enc_width = ew;
        self.enc_height = eh;

        // 1. Try hardware H.264 MFT first (NVENC / QSV / AMF), then fallback to software MSH264EncoderMFT.
        if !self.hardware_disabled && self.try_init_hardware_mft(ew, eh) {
            self.configured = true;
            return true;
        }
        if self.try_init_software_mft(ew, eh) {
            self.configured = true;
            return true;
        }
        false
    }

    fn try_init_hardware_mft(&mut self, w: u32, h: u32) -> bool {
        unsafe {
            let input_info = MFT_REGISTER_TYPE_INFO {
                guidMajorType: MFMediaType_Video,
                guidSubtype: MFVideoFormat_NV12,
            };
            let output_info = MFT_REGISTER_TYPE_INFO {
                guidMajorType: MFMediaType_Video,
                guidSubtype: MFVideoFormat_H264,
            };
            let mut activates_ptr: *mut Option<IMFActivate> = std::ptr::null_mut();
            let mut count = 0u32;
            if MFTEnumEx(
                MFT_CATEGORY_VIDEO_ENCODER,
                MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                Some(&input_info),
                Some(&output_info),
                &mut activates_ptr,
                &mut count,
            )
            .is_err()
                || count == 0
                || activates_ptr.is_null()
            {
                return false;
            }

            let activates = std::slice::from_raw_parts(activates_ptr, count as usize);
            let mut initialized = false;
            for act_opt in activates {
                if let Some(act) = act_opt {
                    if let Ok(mft) = act.ActivateObject::<IMFTransform>() {
                        if self.configure_mft_instance(mft, w, h, true) {
                            initialized = true;
                            break;
                        }
                    }
                }
            }

            for i in 0..count as usize {
                std::ptr::drop_in_place(activates_ptr.add(i));
            }
            CoTaskMemFree(Some(activates_ptr as *const _));
            initialized
        }
    }

    fn try_init_software_mft(&mut self, w: u32, h: u32) -> bool {
        unsafe {
            let Ok(mft) =
                CoCreateInstance::<_, IMFTransform>(&CLSID_MSH264EncoderMFT, None, CLSCTX_INPROC_SERVER)
            else {
                return false;
            };
            self.configure_mft_instance(mft, w, h, false)
        }
    }

    unsafe fn configure_mft_instance(
        &mut self,
        mft: IMFTransform,
        w: u32,
        h: u32,
        hardware: bool,
    ) -> bool {
        let mut is_async = false;
        if let Ok(attrs) = mft.GetAttributes() {
            if attrs.GetUINT32(&MF_TRANSFORM_ASYNC).unwrap_or(0) != 0 {
                if attrs.SetUINT32(&MF_TRANSFORM_ASYNC_UNLOCK, 1).is_err() {
                    return false;
                }
                is_async = true;
            }
        }

        let event_gen = if is_async {
            match mft.cast::<IMFMediaEventGenerator>() {
                Ok(eg) => Some(eg),
                Err(_) => return false,
            }
        } else {
            None
        };

        let bitrate = self.target_bitrate_bps.clamp(150_000, 28_000_000);
        let fps = self.fps.clamp(10, 60) as u32;

        // 1. Configure Output Media Type (H.264 Main Profile Annex-B)
        let Ok(out_type) = MFCreateMediaType() else {
            return false;
        };
        let _ = out_type.SetGUID(&MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        let _ = out_type.SetGUID(&MF_MT_SUBTYPE, &MFVideoFormat_H264);
        let _ = out_type.SetUINT32(&MF_MT_AVG_BITRATE, bitrate);
        let _ = out_type.SetUINT32(&MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive.0 as u32);
        let _ = out_type.SetUINT64(&MF_MT_FRAME_SIZE, pack_u64_attr(w, h));
        let _ = out_type.SetUINT64(&MF_MT_FRAME_RATE, pack_u64_attr(fps, 1));
        let _ = out_type.SetUINT64(&MF_MT_PIXEL_ASPECT_RATIO, pack_u64_attr(1, 1));
        let _ = out_type.SetUINT32(&MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main.0 as u32);
        if mft.SetOutputType(0, &out_type, 0).is_err() {
            return false;
        }

        // 2. Configure Input Media Type (NV12)
        let Ok(in_type) = MFCreateMediaType() else {
            return false;
        };
        let _ = in_type.SetGUID(&MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        let _ = in_type.SetGUID(&MF_MT_SUBTYPE, &MFVideoFormat_NV12);
        let _ = in_type.SetUINT32(&MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive.0 as u32);
        let _ = in_type.SetUINT64(&MF_MT_FRAME_SIZE, pack_u64_attr(w, h));
        let _ = in_type.SetUINT64(&MF_MT_FRAME_RATE, pack_u64_attr(fps, 1));
        let _ = in_type.SetUINT64(&MF_MT_PIXEL_ASPECT_RATIO, pack_u64_attr(1, 1));
        let _ = in_type.SetUINT32(&MF_MT_DEFAULT_STRIDE, w);
        if mft.SetInputType(0, &in_type, 0).is_err() {
            return false;
        }

        // 3. Tune ICodecAPI for low-bandwidth + zero-B-frame low-latency remote desktop
        let codec_api = mft.cast::<ICodecAPI>().ok();
        if let Some(api) = &codec_api {
            set_codec_bool(api, &CODECAPI_AVLowLatencyMode, true);
            // PeakConstrainedVBR caps bursts while letting static desktop scenes save bits
            let vbr_mode = VARIANT::from(eAVEncCommonRateControlMode_PeakConstrainedVBR.0 as u32);
            if api.SetValue(&CODECAPI_AVEncCommonRateControlMode, &vbr_mode).is_err() {
                set_codec_u32(
                    api,
                    &CODECAPI_AVEncCommonRateControlMode,
                    eAVEncCommonRateControlMode_CBR.0 as u32,
                );
            }
            set_codec_u32(api, &CODECAPI_AVEncCommonMeanBitRate, bitrate);
            let max_br = ((bitrate as u64 * 5) / 4).max(bitrate as u64 + 80_000).min(30_000_000) as u32;
            set_codec_u32(api, &CODECAPI_AVEncCommonMaxBitRate, max_br);
            let vbv_bytes = ((bitrate / 8) / 2).clamp(32 * 1024, 512 * 1024);
            set_codec_u32(api, &CODECAPI_AVEncCommonBufferSize, vbv_bytes);
            // 10-second GOP reduces periodic keyframe bandwidth overhead by 30-50%
            set_codec_u32(api, &CODECAPI_AVEncMPVGOPSize, (fps * 10).clamp(60, 600));
            set_codec_u32(api, &CODECAPI_AVEncMPVDefaultBPictureCount, 0);
            set_codec_bool(api, &CODECAPI_AVEncH264CABACEnable, true);
            set_codec_u32(api, &CODECAPI_AVEncCommonQualityVsSpeed, 30);
        }

        let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        let out_info: MFT_OUTPUT_STREAM_INFO = mft.GetOutputStreamInfo(0).unwrap_or_default();
        let provides_samples = (out_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES.0 as u32) != 0;

        let nv12_len = (w as usize) * (h as usize) * 3 / 2;
        self.nv12_buf.resize(nv12_len, 0);

        let Ok(in_sample) = MFCreateSample() else {
            return false;
        };
        let Ok(in_buf) = MFCreateMemoryBuffer(nv12_len as u32) else {
            return false;
        };
        if in_sample.AddBuffer(&in_buf).is_err() {
            return false;
        }

        let out_sample = if !provides_samples {
            let alloc_sz = out_info.cbSize.max((w * h).max(256 * 1024));
            match (MFCreateSample(), MFCreateMemoryBuffer(alloc_sz)) {
                (Ok(s), Ok(b)) => {
                    let _ = s.AddBuffer(&b);
                    Some(s)
                }
                _ => return false,
            }
        } else {
            None
        };

        self.mft = Some(mft);
        self.codec_api = codec_api;
        self.event_gen = event_gen;
        self.is_async = is_async;
        self.async_need_input = 0;
        self.hw_empty_streak = 0;
        self.is_hardware = hardware;
        self.encoder_label = if hardware { "MF-H264-HW" } else { "MF-H264-SW" };
        self.applied_bitrate_bps = bitrate;
        self.input_sample = Some(in_sample);
        self.input_buffer = Some(in_buf);
        self.output_sample = out_sample;
        self.output_provides_samples = provides_samples;
        self.frame_counter = 0;

        tracing::info!(
            label = self.encoder_label,
            is_async,
            w,
            h,
            fps,
            bitrate,
            "MF H.264 encoder initialized"
        );
        true
    }

    fn teardown(&mut self) {
        self.mft = None;
        self.codec_api = None;
        self.event_gen = None;
        self.input_sample = None;
        self.input_buffer = None;
        self.output_sample = None;
        self.configured = false;
    }

    fn apply_dynamic_bitrate(&mut self) {
        let target = self.target_bitrate_bps.clamp(150_000, 28_000_000);
        if self.applied_bitrate_bps.abs_diff(target) < 25_000 {
            return;
        }
        if let Some(api) = &self.codec_api {
            unsafe {
                set_codec_u32(api, &CODECAPI_AVEncCommonMeanBitRate, target);
                let max_br = ((target as u64 * 5) / 4).max(target as u64 + 80_000).min(30_000_000) as u32;
                set_codec_u32(api, &CODECAPI_AVEncCommonMaxBitRate, max_br);
                let vbv = ((target / 8) / 2).clamp(32 * 1024, 512 * 1024);
                set_codec_u32(api, &CODECAPI_AVEncCommonBufferSize, vbv);
            }
            self.applied_bitrate_bps = target;
        }
    }

    fn pull_output_sample(&mut self, mft: &IMFTransform) -> Option<(Vec<u8>, bool)> {
        unsafe {
            for attempt in 0..2 {
                let sample_for_call = if self.output_provides_samples {
                    None
                } else {
                    if let Some(s) = &self.output_sample {
                        if let Ok(b) = s.GetBufferByIndex(0) {
                            let _ = b.SetCurrentLength(0);
                        }
                    }
                    self.output_sample.clone()
                };

                let mut out_buf = [MFT_OUTPUT_DATA_BUFFER {
                    dwStreamID: 0,
                    pSample: std::mem::ManuallyDrop::new(sample_for_call),
                    dwStatus: 0,
                    pEvents: std::mem::ManuallyDrop::new(None),
                }];
                let mut status = 0u32;
                let hr = mft.ProcessOutput(0, &mut out_buf, &mut status);

                // Always reclaim ManuallyDrop COM references safely
                let produced_sample = std::mem::ManuallyDrop::take(&mut out_buf[0].pSample);
                let _events = std::mem::ManuallyDrop::take(&mut out_buf[0].pEvents);

                match hr {
                    Ok(()) => {
                        let sample = produced_sample?;
                        let buf = sample.ConvertToContiguousBuffer().ok()?;
                        let mut data_ptr: *mut u8 = std::ptr::null_mut();
                        let mut cur_len = 0u32;
                        if buf.Lock(&mut data_ptr, None, Some(&mut cur_len)).is_err() {
                            return None;
                        }
                        let bytes = if cur_len > 0 && !data_ptr.is_null() {
                            std::slice::from_raw_parts(data_ptr, cur_len as usize).to_vec()
                        } else {
                            Vec::new()
                        };
                        let _ = buf.Unlock();
                        if bytes.is_empty() {
                            return None;
                        }

                        let clean_point = sample
                            .GetUINT32(&MFSampleExtension_CleanPoint)
                            .unwrap_or(0)
                            != 0;
                        let is_key = clean_point || contains_h264_idr(&bytes);
                        return Some((bytes, is_key));
                    }
                    Err(e) if e.code() == MF_E_TRANSFORM_STREAM_CHANGE && attempt == 0 => {
                        // Hardware GPU MFTs (NVENC/QSV/AMF) emit STREAM_CHANGE once before the first IDR
                        // to publish the updated H.264 output type (including SPS/PPS sequence header).
                        if let Ok(new_type) = mft.GetOutputAvailableType(0, 0) {
                            let _ = mft.SetOutputType(0, &new_type, 0);
                        }
                        let out_info = mft.GetOutputStreamInfo(0).unwrap_or_default();
                        self.output_provides_samples =
                            (out_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES.0 as u32) != 0;
                        if !self.output_provides_samples && self.output_sample.is_none() {
                            let alloc_sz = out_info
                                .cbSize
                                .max((self.enc_width * self.enc_height).max(256 * 1024));
                            if let (Ok(s), Ok(b)) = (MFCreateSample(), MFCreateMemoryBuffer(alloc_sz))
                            {
                                let _ = s.AddBuffer(&b);
                                self.output_sample = Some(s);
                            }
                        }
                        continue;
                    }
                    Err(_) => return None,
                }
            }
            None
        }
    }
}

impl VideoEncoder for MfH264Encoder {
    fn configure(&mut self, width: u32, height: u32, fps: u8, quality: QualityPreset) -> bool {
        let even_w = (width & !1).max(16);
        let even_h = (height & !1).max(16);
        let fps = fps.clamp(10, 60);

        let needs_rebuild = !self.configured
            || self.src_width != even_w
            || self.src_height != even_h
            || self.fps != fps;

        self.src_width = even_w;
        self.src_height = even_h;
        self.fps = fps;
        self.quality = quality;
        self.target_bitrate_bps = h264_bitrate_for_preset(quality, even_w, even_h, fps);

        if needs_rebuild {
            self.rebuild_pipeline()
        } else {
            self.apply_dynamic_bitrate();
            true
        }
    }

    fn set_target_bitrate_bps(&mut self, bps: u32) {
        self.target_bitrate_bps = bps.clamp(150_000, 28_000_000);
        if self.configured {
            self.apply_dynamic_bitrate();
        }
    }

    fn set_render_scale(&mut self, scale: f32) {
        let clamped = scale.clamp(0.50, 1.0);
        if (clamped - self.render_scale).abs() >= 0.08 {
            self.render_scale = clamped;
            if self.configured {
                let (new_w, new_h) =
                    Self::compute_scaled_even(self.src_width, self.src_height, self.render_scale);
                if new_w != self.enc_width || new_h != self.enc_height {
                    let _ = self.rebuild_pipeline();
                }
            }
        }
    }

    fn encode(&mut self, frame: &CapturedFrame, force_key_frame: bool) -> Option<EncodedVideoPacket> {
        let src_even_w = (frame.width & !1).max(16);
        let src_even_h = (frame.height & !1).max(16);
        if !self.configured || src_even_w != self.src_width || src_even_h != self.src_height {
            if !self.configure(src_even_w, src_even_h, self.fps, self.quality) {
                return None;
            }
        }
        self.apply_dynamic_bitrate();

        let ew = self.enc_width;
        let eh = self.enc_height;
        if ew == self.src_width && eh == self.src_height {
            bgra_to_nv12(
                &frame.bgra,
                frame.stride as usize,
                ew as usize,
                eh as usize,
                &mut self.nv12_buf,
                ew as usize,
            );
        } else {
            bgra_to_nv12_scaled(
                &frame.bgra,
                frame.stride as usize,
                frame.width as usize,
                frame.height as usize,
                ew as usize,
                eh as usize,
                &mut self.nv12_buf,
                ew as usize,
            );
        }

        let mft = self.mft.as_ref()?.clone();
        let in_sample = self.input_sample.as_ref()?.clone();
        let in_buf = self.input_buffer.as_ref()?.clone();

        unsafe {
            // Fill pre-allocated input buffer without reallocating
            let mut dst_ptr: *mut u8 = std::ptr::null_mut();
            in_buf.Lock(&mut dst_ptr, None, None).ok()?;
            std::ptr::copy_nonoverlapping(self.nv12_buf.as_ptr(), dst_ptr, self.nv12_buf.len());
            let _ = in_buf.Unlock();
            in_buf.SetCurrentLength(self.nv12_buf.len() as u32).ok()?;

            // Real monotonic 100ns timestamp so MF rate control tracks true bps even with static skips
            let frame_dur_hns = 10_000_000i64 / (self.fps.max(1) as i64);
            let ts_hns = if frame.timestamp_ms > 0 {
                let candidate = frame.timestamp_ms * 10_000;
                if candidate > self.last_timestamp_ms {
                    self.last_timestamp_ms = candidate;
                    candidate
                } else {
                    self.last_timestamp_ms += frame_dur_hns;
                    self.last_timestamp_ms
                }
            } else {
                let t = (self.frame_counter as i64) * frame_dur_hns;
                self.last_timestamp_ms = t;
                t
            };
            self.frame_counter += 1;

            let _ = in_sample.SetSampleTime(ts_hns);
            let _ = in_sample.SetSampleDuration(frame_dur_hns);

            if force_key_frame {
                if let Some(api) = &self.codec_api {
                    set_codec_u32(api, &CODECAPI_AVEncVideoForceKeyFrame, 1);
                }
            }

            if self.is_async {
                let eg = self.event_gen.as_ref()?.clone();
                let mut collected = Vec::new();
                let mut is_key = false;

                let mut need_input = self.async_need_input;
                let drain_once = |this: &mut Self,
                                  need_input: &mut u32,
                                  collected: &mut Vec<u8>,
                                  is_key: &mut bool| {
                    for _ in 0..16 {
                        match eg.GetEvent(MF_EVENT_FLAG_NO_WAIT) {
                            Ok(ev) => {
                                if let Ok(ev_type) = ev.GetType() {
                                    if ev_type == METransformNeedInput.0 as u32 {
                                        *need_input += 1;
                                    } else if ev_type == METransformHaveOutput.0 as u32 {
                                        if let Some((bytes, key)) = this.pull_output_sample(&mft) {
                                            collected.extend_from_slice(&bytes);
                                            *is_key |= key;
                                        }
                                    }
                                }
                            }
                            Err(e) if e.code() == MF_E_NO_EVENTS_AVAILABLE => break,
                            Err(_) => break,
                        }
                    }
                };

                drain_once(self, &mut need_input, &mut collected, &mut is_key);

                let wait_start = std::time::Instant::now();
                while need_input == 0 && wait_start.elapsed() < std::time::Duration::from_millis(40)
                {
                    std::thread::sleep(std::time::Duration::from_millis(1));
                    drain_once(self, &mut need_input, &mut collected, &mut is_key);
                }

                let mut input_failed = false;
                if need_input > 0 {
                    match mft.ProcessInput(0, &in_sample, 0) {
                        Ok(()) => {
                            need_input -= 1;
                        }
                        Err(e) => {
                            tracing::warn!(error = %e, "HW MFT ProcessInput failed; falling back to software H.264");
                            input_failed = true;
                        }
                    }
                } else {
                    input_failed = true;
                }

                if !input_failed {
                    let out_start = std::time::Instant::now();
                    while collected.is_empty()
                        && out_start.elapsed() < std::time::Duration::from_millis(25)
                    {
                        drain_once(self, &mut need_input, &mut collected, &mut is_key);
                        if !collected.is_empty() || need_input > 0 {
                            break;
                        }
                        std::thread::sleep(std::time::Duration::from_millis(1));
                    }
                }
                self.async_need_input = need_input;

                if !collected.is_empty() {
                    self.hw_empty_streak = 0;
                    return Some(EncodedVideoPacket {
                        codec: VideoCodecType::H264,
                        width: ew,
                        height: eh,
                        is_key_frame: is_key,
                        payload: collected,
                    });
                }

                self.hw_empty_streak += 1;
                if input_failed || self.hw_empty_streak >= 4 {
                    tracing::warn!(
                        streak = self.hw_empty_streak,
                        "Hardware H.264 MFT produced no output; automatically falling back to MSH264EncoderMFT"
                    );
                    self.hardware_disabled = true;
                    if self.rebuild_pipeline() {
                        return self.encode(frame, true);
                    }
                }
                return None;
            } else {
                if mft.ProcessInput(0, &in_sample, 0).is_err() {
                    // Drain any pending output and retry once
                    let _ = self.pull_output_sample(&mft);
                    mft.ProcessInput(0, &in_sample, 0).ok()?;
                }

                let mut collected = Vec::new();
                let mut is_key = false;
                for _ in 0..8 {
                    match self.pull_output_sample(&mft) {
                        Some((bytes, key)) => {
                            collected.extend_from_slice(&bytes);
                            is_key |= key;
                        }
                        None => break,
                    }
                }
                if collected.is_empty() {
                    return None;
                }
                Some(EncodedVideoPacket {
                    codec: VideoCodecType::H264,
                    width: ew,
                    height: eh,
                    is_key_frame: is_key,
                    payload: collected,
                })
            }
        }
    }

    fn reset(&mut self) {
        if let Some(mft) = &self.mft {
            unsafe {
                let _ = mft.ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            }
        }
    }

    fn codec_type(&self) -> VideoCodecType {
        VideoCodecType::H264
    }
}

/// Low-latency Windows Media Foundation H.264 decoder with seamless DRS resolution change handling.
pub struct MfH264Decoder {
    mft: Option<IMFTransform>,
    width: u32,
    height: u32,
    stride: u32,
    bgra_canvas: Vec<u8>,
    output_sample: Option<IMFSample>,
    output_provides_samples: bool,
    initialized: bool,
}

unsafe impl Send for MfH264Decoder {}

impl Default for MfH264Decoder {
    fn default() -> Self {
        Self::new()
    }
}

impl MfH264Decoder {
    pub fn new() -> Self {
        Self {
            mft: None,
            width: 0,
            height: 0,
            stride: 0,
            bgra_canvas: Vec::new(),
            output_sample: None,
            output_provides_samples: false,
            initialized: false,
        }
    }

    fn init_decoder(&mut self, w: u32, h: u32) -> bool {
        if !ensure_mf_initialized() {
            return false;
        }
        self.mft = None;
        self.output_sample = None;
        self.initialized = false;

        unsafe {
            let Ok(mft) =
                CoCreateInstance::<_, IMFTransform>(&CLSID_MSH264DecoderMFT, None, CLSCTX_INPROC_SERVER)
            else {
                return false;
            };

            if let Ok(attrs) = mft.GetAttributes() {
                let _ = attrs.SetUINT32(&CODECAPI_AVLowLatencyMode, 1);
            }
            if let Ok(api) = mft.cast::<ICodecAPI>() {
                set_codec_bool(&api, &CODECAPI_AVLowLatencyMode, true);
            }

            let Ok(in_type) = MFCreateMediaType() else {
                return false;
            };
            let _ = in_type.SetGUID(&MF_MT_MAJOR_TYPE, &MFMediaType_Video);
            let _ = in_type.SetGUID(&MF_MT_SUBTYPE, &MFVideoFormat_H264);
            let _ = in_type.SetUINT64(&MF_MT_FRAME_SIZE, pack_u64_attr(w.max(16), h.max(16)));
            let _ = in_type.SetUINT32(&MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive.0 as u32);
            if mft.SetInputType(0, &in_type, 0).is_err() {
                return false;
            }

            if !self.negotiate_nv12_output(&mft) {
                return false;
            }

            let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
            let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

            self.mft = Some(mft);
            self.initialized = true;
            true
        }
    }

    unsafe fn negotiate_nv12_output(&mut self, mft: &IMFTransform) -> bool {
        let mut idx = 0u32;
        let mut chosen: Option<IMFMediaType> = None;
        while let Ok(mt) = mft.GetOutputAvailableType(0, idx) {
            idx += 1;
            if let Ok(sub) = mt.GetGUID(&MF_MT_SUBTYPE) {
                if sub == MFVideoFormat_NV12 {
                    chosen = Some(mt);
                    break;
                }
            }
        }
        let Some(out_type) = chosen else {
            return false;
        };
        if mft.SetOutputType(0, &out_type, 0).is_err() {
            return false;
        }

        if let Ok(sz) = out_type.GetUINT64(&MF_MT_FRAME_SIZE) {
            let (w, h) = unpack_u64_attr(sz);
            if w > 0 && h > 0 {
                self.width = w;
                self.height = h;
            }
        }
        self.stride = out_type
            .GetUINT32(&MF_MT_DEFAULT_STRIDE)
            .ok()
            .filter(|&s| s >= self.width)
            .unwrap_or(self.width);

        let info = mft.GetOutputStreamInfo(0).unwrap_or_default();
        self.output_provides_samples =
            (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES.0 as u32) != 0;

        if !self.output_provides_samples {
            let need = info
                .cbSize
                .max(self.stride.max(self.width) * self.height.max(16) * 3 / 2);
            if let (Ok(s), Ok(b)) = (MFCreateSample(), MFCreateMemoryBuffer(need)) {
                let _ = s.AddBuffer(&b);
                self.output_sample = Some(s);
            }
        } else {
            self.output_sample = None;
        }
        true
    }
}

impl VideoDecoder for MfH264Decoder {
    fn decode(&mut self, frame: &VideoFrameMsg) -> Option<DecodedVideoFrame> {
        if frame.payload.is_empty() {
            return None;
        }
        let req_w = (frame.width as u32).max(16);
        let req_h = (frame.height as u32).max(16);
        if !self.initialized {
            if !self.init_decoder(req_w, req_h) {
                return None;
            }
        }

        let mft = self.mft.as_ref()?.clone();
        unsafe {
            let sample = MFCreateSample().ok()?;
            let buf = MFCreateMemoryBuffer(frame.payload.len() as u32).ok()?;
            let mut dst: *mut u8 = std::ptr::null_mut();
            buf.Lock(&mut dst, None, None).ok()?;
            std::ptr::copy_nonoverlapping(frame.payload.as_ptr(), dst, frame.payload.len());
            let _ = buf.Unlock();
            buf.SetCurrentLength(frame.payload.len() as u32).ok()?;
            sample.AddBuffer(&buf).ok()?;
            let _ = sample.SetSampleTime(frame.timestamp_ms * 10_000);
            if frame.is_key_frame {
                let _ = sample.SetUINT32(&MFSampleExtension_CleanPoint, 1);
            }

            if mft.ProcessInput(0, &sample, 0).is_err() {
                // Drain output and retry once
                let _ = mft.ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
                mft.ProcessInput(0, &sample, 0).ok()?;
            }

            // Drain all ready outputs and return the latest decoded frame (minimizes latency!)
            let mut latest_nv12: Option<Vec<u8>> = None;
            for _ in 0..8 {
                let sample_for_call = if self.output_provides_samples {
                    None
                } else {
                    if let Some(s) = &self.output_sample {
                        if let Ok(b) = s.GetBufferByIndex(0) {
                            let _ = b.SetCurrentLength(0);
                        }
                    }
                    self.output_sample.clone()
                };
                let mut out_buf = [MFT_OUTPUT_DATA_BUFFER {
                    dwStreamID: 0,
                    pSample: std::mem::ManuallyDrop::new(sample_for_call),
                    dwStatus: 0,
                    pEvents: std::mem::ManuallyDrop::new(None),
                }];
                let mut status = 0u32;
                let hr = mft.ProcessOutput(0, &mut out_buf, &mut status);
                let produced = std::mem::ManuallyDrop::take(&mut out_buf[0].pSample);
                let _ev = std::mem::ManuallyDrop::take(&mut out_buf[0].pEvents);

                match hr {
                    Ok(()) => {
                        if let Some(out_s) = produced {
                            if let Ok(contig) = out_s.ConvertToContiguousBuffer() {
                                let mut ptr: *mut u8 = std::ptr::null_mut();
                                let mut len = 0u32;
                                if contig.Lock(&mut ptr, None, Some(&mut len)).is_ok() {
                                    if len > 0 && !ptr.is_null() {
                                        latest_nv12 = Some(
                                            std::slice::from_raw_parts(ptr, len as usize).to_vec(),
                                        );
                                    }
                                    let _ = contig.Unlock();
                                }
                            }
                        }
                    }
                    Err(e) if e.code() == MF_E_TRANSFORM_STREAM_CHANGE => {
                        if !self.negotiate_nv12_output(&mft) {
                            return None;
                        }
                    }
                    Err(e) if e.code() == MF_E_TRANSFORM_NEED_MORE_INPUT || e.code() == E_NOTIMPL => {
                        break;
                    }
                    Err(_) => break,
                }
            }

            let nv12 = latest_nv12?;
            let coded_w = self.width.max(req_w) as usize;
            let coded_h = self.height.max(req_h) as usize;
            let vis_w = (req_w as usize).min(coded_w);
            let vis_h = (req_h as usize).min(coded_h);
            let y_stride = (self.stride as usize).max(coded_w);
            let plane_h = if nv12.len() >= y_stride * coded_h + y_stride * (coded_h / 2) {
                coded_h
            } else {
                vis_h
            };
            if nv12.len() < y_stride * plane_h + y_stride * (plane_h / 2) {
                return None;
            }
            self.bgra_canvas.resize(vis_w * vis_h * 4, 255);
            nv12_to_bgra(
                &nv12,
                y_stride,
                plane_h,
                vis_w,
                vis_h,
                &mut self.bgra_canvas,
                vis_w * 4,
            );

            Some(DecodedVideoFrame {
                width: vis_w as u32,
                height: vis_h as u32,
                bgra: self.bgra_canvas.clone(),
                dirty_rects: vec![PixelRect::new(0, 0, vis_w as u32, vis_h as u32)],
                full_frame: true,
            })
        }
    }

    fn reset(&mut self) {
        if let Some(mft) = &self.mft {
            unsafe {
                let _ = mft.ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            }
        }
    }

    fn codec_type(&self) -> VideoCodecType {
        VideoCodecType::H264
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn mf_h264_encode_decode_with_low_bitrate_and_drs_scale_switch() {
        let mut enc = MfH264Encoder::new();
        assert!(enc.configure(640, 360, 30, QualityPreset::Balanced));
        let mut dec = MfH264Decoder::new();

        let make_frame = |w: u32, h: u32, idx: u32| -> CapturedFrame {
            let mut bgra = vec![0u8; (w * h * 4) as usize];
            for y in 0..h {
                for x in 0..w {
                    let i = ((y * w + x) * 4) as usize;
                    bgra[i] = ((x + idx * 17) & 0xFF) as u8;
                    bgra[i + 1] = ((y + idx * 9) & 0xFF) as u8;
                    bgra[i + 2] = 160;
                    bgra[i + 3] = 255;
                }
            }
            CapturedFrame {
                width: w,
                height: h,
                stride: w * 4,
                monitor_index: 0,
                timestamp_ms: (idx as i64 + 1) * 33,
                bgra,
                dirty_rects: Vec::new(),
                full_dirty: true,
            }
        };

        let mut decoded_full = 0usize;
        for i in 0..8u32 {
            let frame = make_frame(640, 360, i);
            if let Some(pkt) = enc.encode(&frame, i == 0) {
                assert_eq!(pkt.width, 640);
                assert_eq!(pkt.height, 360);
                let msg = VideoFrameMsg {
                    frame_id: i as u64 + 1,
                    timestamp_ms: frame.timestamp_ms,
                    codec: VideoCodecType::H264,
                    width: pkt.width as u16,
                    height: pkt.height as u16,
                    monitor_index: 0,
                    is_key_frame: pkt.is_key_frame,
                    payload: pkt.payload,
                };
                if let Some(out) = dec.decode(&msg) {
                    assert_eq!(out.width, 640);
                    assert_eq!(out.height, 360);
                    decoded_full += 1;
                }
            }
        }
        assert!(decoded_full > 0, "expected at least one decoded 640x360 frame");

        // Now simulate low-bandwidth DRS downscale (0.75 -> 480x270) & 300 kbps bitrate
        enc.set_target_bitrate_bps(300_000);
        enc.set_render_scale(0.75);
        let mut decoded_scaled = 0usize;
        for i in 6..14u32 {
            let frame = make_frame(640, 360, i);
            if let Some(pkt) = enc.encode(&frame, i == 6) {
                assert_eq!(pkt.width, 480);
                assert_eq!(pkt.height, 270);
                let msg = VideoFrameMsg {
                    frame_id: i as u64 + 1,
                    timestamp_ms: frame.timestamp_ms,
                    codec: VideoCodecType::H264,
                    width: pkt.width as u16,
                    height: pkt.height as u16,
                    monitor_index: 0,
                    is_key_frame: pkt.is_key_frame,
                    payload: pkt.payload,
                };
                if let Some(out) = dec.decode(&msg) {
                    if out.width == 480 && out.height == 270 {
                        decoded_scaled += 1;
                    }
                }
            }
        }
        assert!(decoded_scaled > 0, "expected mid-stream DRS 480x270 decode");
    }
}
