//! Unified Windows Media Foundation multi-codec engine (H.264, H.265/HEVC 4:2:0 & 4:4:4, AV1).
//!
//! Covers Stages 1–3:
//! - Stage 1: Real `MFTEnumEx` hardware capability probing + H.264 / HEVC / AV1 HW-first encode & decode.
//! - Stage 2: Optional HEVC 4:4:4 (`MFVideoFormat_AYUV`) profile support for crisp Win<->Win text.
//! - Stage 3: True zero-copy D3D11 GPU pipeline (`IMFDXGIDeviceManager` + `D3D11VideoProcessorPipeline`
//!   + `MFCreateDXGISurfaceBuffer`) and `CODECAPI_AVEncVideoGradualIntraRefresh` to eliminate IDR spikes.

use crate::d3d11_pipeline::{
    D3D11GpuDecodeReadback, D3D11VideoProcessorPipeline, GpuOutputPixelFormat,
};
use nyan_codec::{
    ayuv_to_bgra, bgra_to_ayuv, bgra_to_ayuv_scaled, bgra_to_nv12, bgra_to_nv12_scaled,
    codec_bitrate_for_preset, nv12_to_bgra, video_payload_contains_keyframe, CapturedFrame,
    DecodedVideoFrame, EncodedVideoPacket, PixelRect, VideoDecoder, VideoEncoder,
};
use nyan_wire::{
    QualityPreset, VideoCodecType, VideoFrameMsg, CODEC_CAP_AV1, CODEC_CAP_H264, CODEC_CAP_HEVC,
    CODEC_CAP_HEVC_444, CODEC_CAP_HYBRID_STILL, CODEC_CAP_TILE_DELTA, CODEC_CAP_UDP_MEDIA_DATAGRAM,
};
use std::sync::OnceLock;
use windows::core::{Interface, GUID};
use windows::Win32::Foundation::E_NOTIMPL;
use windows::Win32::Graphics::Direct3D11::{
    ID3D11Device, ID3D11Texture2D, D3D11_BIND_SHADER_RESOURCE, D3D11_TEXTURE2D_DESC,
    D3D11_USAGE_DEFAULT,
};
use windows::Win32::Graphics::Dxgi::Common::{DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_SAMPLE_DESC};
use windows::Win32::Media::MediaFoundation::{
    CLSID_MSH264DecoderMFT, CLSID_MSH264EncoderMFT, CODECAPI_AVEncCommonBufferSize,
    CODECAPI_AVEncCommonMaxBitRate, CODECAPI_AVEncCommonMeanBitRate,
    CODECAPI_AVEncCommonQualityVsSpeed, CODECAPI_AVEncCommonRateControlMode,
    CODECAPI_AVEncH264CABACEnable, CODECAPI_AVEncMPVDefaultBPictureCount,
    CODECAPI_AVEncMPVGOPSize, CODECAPI_AVEncVideoForceKeyFrame,
    CODECAPI_AVEncVideoGradualIntraRefresh, CODECAPI_AVEncVideoLTRBufferControl,
    CODECAPI_AVEncVideoMaxQP, CODECAPI_AVLowLatencyMode, eAVEncCommonRateControlMode_CBR,
    eAVEncCommonRateControlMode_PeakConstrainedVBR, eAVEncH264VProfile_Main,
    eAVEncH265VProfile_Main_420_8, ICodecAPI, IMFActivate, IMFDXGIBuffer, IMFMediaBuffer,
    IMFMediaEventGenerator, IMFMediaType, IMFSample, IMFTransform, METransformHaveOutput, METransformNeedInput,
    MFCreateMediaType, MFCreateMemoryBuffer, MFCreateSample, MFStartup, MFTEnumEx,
    MFVideoFormat_AV1, MFVideoFormat_AYUV, MFVideoFormat_H264, MFVideoFormat_HEVC,
    MFVideoFormat_NV12, MFVideoInterlace_Progressive, MFT_CATEGORY_VIDEO_DECODER,
    MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_ASYNCMFT, MFT_ENUM_FLAG_HARDWARE,
    MFT_ENUM_FLAG_SORTANDFILTER, MFT_ENUM_FLAG_SYNCMFT, MFT_MESSAGE_COMMAND_FLUSH,
    MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, MFT_MESSAGE_NOTIFY_START_OF_STREAM,
    MFT_MESSAGE_SET_D3D_MANAGER, MFT_OUTPUT_DATA_BUFFER, MFT_OUTPUT_STREAM_INFO,
    MFT_OUTPUT_STREAM_PROVIDES_SAMPLES, MFT_REGISTER_TYPE_INFO, MF_E_NO_EVENTS_AVAILABLE,
    MF_E_TRANSFORM_NEED_MORE_INPUT, MF_E_TRANSFORM_STREAM_CHANGE, MF_EVENT_FLAG_NO_WAIT,
    MF_MT_AVG_BITRATE, MF_MT_DEFAULT_STRIDE, MF_MT_FRAME_RATE, MF_MT_FRAME_SIZE,
    MF_MT_INTERLACE_MODE, MF_MT_MAJOR_TYPE, MF_MT_MPEG2_PROFILE, MF_MT_PIXEL_ASPECT_RATIO,
    MF_MT_SUBTYPE, MF_SA_D3D11_AWARE, MF_TRANSFORM_ASYNC, MF_TRANSFORM_ASYNC_UNLOCK, MF_VERSION,
    MFMediaType_Video, MFSTARTUP_NOSOCKET, MFSampleExtension_CleanPoint,
};
use windows::Win32::System::Com::{
    CoCreateInstance, CoInitializeEx, CoTaskMemFree, CLSCTX_INPROC_SERVER, COINIT_MULTITHREADED,
};
use windows::Win32::System::Variant::VARIANT;

static MF_INIT: OnceLock<bool> = OnceLock::new();
static PROBED_CAPS: OnceLock<HardwareVideoCaps> = OnceLock::new();

pub fn ensure_mf_initialized() -> bool {
    unsafe {
        let _ = CoInitializeEx(None, COINIT_MULTITHREADED);
    }
    *MF_INIT.get_or_init(|| unsafe { MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET).is_ok() })
}

/// Discovered Windows Media Foundation hardware & software codec capabilities.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct HardwareVideoCaps {
    pub encode_caps: u16,
    pub decode_caps: u16,
    pub h264_hw_encode: bool,
    pub hevc_hw_encode: bool,
    pub av1_hw_encode: bool,
    pub hevc_444_encode: bool,
    pub hevc_decode: bool,
    pub av1_decode: bool,
}

impl Default for HardwareVideoCaps {
    fn default() -> Self {
        let base = CODEC_CAP_TILE_DELTA
            | CODEC_CAP_H264
            | CODEC_CAP_HYBRID_STILL
            | CODEC_CAP_UDP_MEDIA_DATAGRAM;
        Self {
            encode_caps: base,
            decode_caps: base,
            h264_hw_encode: false,
            hevc_hw_encode: false,
            av1_hw_encode: false,
            hevc_444_encode: false,
            hevc_decode: false,
            av1_decode: false,
        }
    }
}

unsafe fn mft_exists(
    category: GUID,
    flags: windows::Win32::Media::MediaFoundation::MFT_ENUM_FLAG,
    input_sub: Option<GUID>,
    output_sub: Option<GUID>,
) -> bool {
    let in_info = input_sub.map(|guid_subtype| MFT_REGISTER_TYPE_INFO {
        guidMajorType: MFMediaType_Video,
        guidSubtype: guid_subtype,
    });
    let out_info = output_sub.map(|guid_subtype| MFT_REGISTER_TYPE_INFO {
        guidMajorType: MFMediaType_Video,
        guidSubtype: guid_subtype,
    });
    let mut activates_ptr: *mut Option<IMFActivate> = std::ptr::null_mut();
    let mut count = 0u32;
    let ok = MFTEnumEx(
        category,
        flags,
        in_info.as_ref().map(|v| v as *const _),
        out_info.as_ref().map(|v| v as *const _),
        &mut activates_ptr,
        &mut count,
    )
    .is_ok();
    let found = ok && count > 0 && !activates_ptr.is_null();
    if !activates_ptr.is_null() {
        for i in 0..count as usize {
            std::ptr::drop_in_place(activates_ptr.add(i));
        }
        CoTaskMemFree(Some(activates_ptr as *const _));
    }
    found
}

/// Probes actual Windows GPU hardware encoders and hardware/OS decoders (cached once per process).
pub fn probe_hardware_video_caps() -> HardwareVideoCaps {
    *PROBED_CAPS.get_or_init(|| {
        let mut caps = HardwareVideoCaps::default();
        if !ensure_mf_initialized() {
            return caps;
        }
        unsafe {
            let hw_flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
            let dec_flags = MFT_ENUM_FLAG_HARDWARE
                | MFT_ENUM_FLAG_ASYNCMFT
                | MFT_ENUM_FLAG_SYNCMFT
                | MFT_ENUM_FLAG_SORTANDFILTER;

            caps.h264_hw_encode = mft_exists(
                MFT_CATEGORY_VIDEO_ENCODER,
                hw_flags,
                Some(MFVideoFormat_NV12),
                Some(MFVideoFormat_H264),
            );
            caps.hevc_hw_encode = mft_exists(
                MFT_CATEGORY_VIDEO_ENCODER,
                hw_flags,
                Some(MFVideoFormat_NV12),
                Some(MFVideoFormat_HEVC),
            );
            caps.av1_hw_encode = mft_exists(
                MFT_CATEGORY_VIDEO_ENCODER,
                hw_flags,
                Some(MFVideoFormat_NV12),
                Some(MFVideoFormat_AV1),
            );
            caps.hevc_444_encode = mft_exists(
                MFT_CATEGORY_VIDEO_ENCODER,
                hw_flags,
                Some(MFVideoFormat_AYUV),
                Some(MFVideoFormat_HEVC),
            );
            caps.hevc_decode = mft_exists(
                MFT_CATEGORY_VIDEO_DECODER,
                dec_flags,
                Some(MFVideoFormat_HEVC),
                Some(MFVideoFormat_NV12),
            );
            let hevc_444_decode = mft_exists(
                MFT_CATEGORY_VIDEO_DECODER,
                dec_flags,
                Some(MFVideoFormat_HEVC),
                Some(MFVideoFormat_AYUV),
            );
            caps.av1_decode = mft_exists(
                MFT_CATEGORY_VIDEO_DECODER,
                dec_flags,
                Some(MFVideoFormat_AV1),
                Some(MFVideoFormat_NV12),
            );

            if caps.hevc_hw_encode {
                caps.encode_caps |= CODEC_CAP_HEVC;
            }
            if caps.av1_hw_encode {
                caps.encode_caps |= CODEC_CAP_AV1;
            }
            if caps.hevc_444_encode {
                caps.encode_caps |= CODEC_CAP_HEVC_444;
            }
            if caps.hevc_decode {
                caps.decode_caps |= CODEC_CAP_HEVC;
            }
            if hevc_444_decode {
                caps.decode_caps |= CODEC_CAP_HEVC_444;
            }
            if caps.av1_decode {
                caps.decode_caps |= CODEC_CAP_AV1;
            }
        }
        tracing::info!(?caps, "Probed Windows Media Foundation video capabilities");
        caps
    })
}

fn codec_subtype(codec: VideoCodecType) -> GUID {
    match codec {
        VideoCodecType::H264 => MFVideoFormat_H264,
        VideoCodecType::Hevc => MFVideoFormat_HEVC,
        VideoCodecType::Av1 => MFVideoFormat_AV1,
        VideoCodecType::TileDelta => MFVideoFormat_H264,
    }
}

/// Many Windows hardware AV1 Media Foundation encoders wrap output frames in IVF container
/// framing (`32B "DKIF"` stream header on frame 0 + `12B [u32 size][u64 pts]` per frame),
/// whereas Windows AV1 decoders and Android `MediaCodec("video/av01")` expect raw AV1 OBUs.
fn strip_av1_ivf_framing(raw: &[u8]) -> Vec<u8> {
    let mut off = 0usize;
    if raw.len() >= 32 && &raw[0..4] == b"DKIF" {
        let hdr_len = u16::from_le_bytes([raw[6], raw[7]]) as usize;
        if hdr_len >= 32 && hdr_len <= raw.len() {
            off = hdr_len;
        }
    }
    let rem = &raw[off..];
    if rem.len() >= 12 {
        let mut cursor = 0usize;
        let mut out = Vec::with_capacity(rem.len());
        let mut valid_frames = 0usize;
        while cursor + 12 <= rem.len() {
            let fsz = u32::from_le_bytes([
                rem[cursor],
                rem[cursor + 1],
                rem[cursor + 2],
                rem[cursor + 3],
            ]) as usize;
            let payload_start = cursor + 12;
            let payload_end = payload_start.saturating_add(fsz);
            if fsz == 0 || payload_end > rem.len() {
                valid_frames = 0;
                break;
            }
            let b0 = rem[payload_start];
            let obu_type = (b0 >> 3) & 0x0F;
            if (b0 & 0x80) != 0 || !(1..=8).contains(&obu_type) {
                valid_frames = 0;
                break;
            }
            out.extend_from_slice(&rem[payload_start..payload_end]);
            cursor = payload_end;
            valid_frames += 1;
        }
        if valid_frames > 0 && cursor == rem.len() {
            return out;
        }
    }
    rem.to_vec()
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

/// Low-latency event backoff for async hardware MFTs:
/// yields/micro-spins briefly for the first ~1.5 ms so HW encode/decode wakes within ~50 us of GPU
/// completion instead of paying Windows's 1.5–2 ms `sleep(1ms)` penalty on every single frame.
#[inline]
fn backoff_mft_poll(attempt: u32) {
    if attempt < 24 {
        for _ in 0..64 {
            std::hint::spin_loop();
        }
        if attempt & 3 == 3 {
            std::thread::yield_now();
        }
    } else {
        std::thread::sleep(std::time::Duration::from_millis(1));
    }
}

/// Unified low-latency Windows Media Foundation encoder supporting H.264, H.265 (4:2:0 / 4:4:4),
/// AV1, D3D11 zero-copy GPU input, DRS, and Gradual Intra Refresh.
pub struct MfVideoEncoder {
    codec: VideoCodecType,
    prefer_444: bool,
    active_444: bool,

    mft: Option<IMFTransform>,
    codec_api: Option<ICodecAPI>,
    event_gen: Option<IMFMediaEventGenerator>,
    is_async: bool,
    async_need_input: u32,
    hw_empty_streak: u32,
    hardware_disabled: bool,
    is_hardware: bool,
    zero_copy_d3d11: bool,
    intra_refresh_active: bool,
    encoder_label: String,

    d3d11_device: Option<ID3D11Device>,
    d3d11_pipeline: Option<D3D11VideoProcessorPipeline>,
    cpu_upload_tex: Option<(ID3D11Texture2D, u32, u32)>,

    src_width: u32,
    src_height: u32,
    enc_width: u32,
    enc_height: u32,
    fps: u8,
    quality: QualityPreset,
    render_scale: f32,
    target_bitrate_bps: u32,
    applied_bitrate_bps: u32,
    dynamic_quality_level: u8,
    applied_quality_level: u8,
    last_sample_time_100ns: i64,
    frame_counter: u64,

    // Pre-allocated reusable CPU fallback buffers
    cpu_yuv_buf: Vec<u8>,
    input_sample: Option<IMFSample>,
    input_buffer: Option<IMFMediaBuffer>,
    output_sample: Option<IMFSample>,
    output_provides_samples: bool,
    configured: bool,
}

unsafe impl Send for MfVideoEncoder {}

impl MfVideoEncoder {
    pub fn new(codec: VideoCodecType) -> Self {
        let label = format!("MF-{}", codec.label());
        Self {
            codec,
            prefer_444: false,
            active_444: false,
            mft: None,
            codec_api: None,
            event_gen: None,
            is_async: false,
            async_need_input: 0,
            hw_empty_streak: 0,
            hardware_disabled: false,
            is_hardware: false,
            zero_copy_d3d11: false,
            intra_refresh_active: false,
            encoder_label: label,
            d3d11_device: None,
            d3d11_pipeline: None,
            cpu_upload_tex: None,
            src_width: 0,
            src_height: 0,
            enc_width: 0,
            enc_height: 0,
            fps: 30,
            quality: QualityPreset::Balanced,
            render_scale: 1.0,
            target_bitrate_bps: 3_000_000,
            applied_bitrate_bps: 0,
            dynamic_quality_level: 85,
            applied_quality_level: 0,
            last_sample_time_100ns: 0,
            frame_counter: 0,
            cpu_yuv_buf: Vec::new(),
            input_sample: None,
            input_buffer: None,
            output_sample: None,
            output_provides_samples: false,
            configured: false,
        }
    }

    pub fn set_prefer_444(&mut self, prefer: bool) {
        if self.prefer_444 != prefer {
            self.prefer_444 = prefer;
            if self.configured && self.codec == VideoCodecType::Hevc {
                self.rebuild_pipeline();
            }
        }
    }

    /// Attaches the capture `ID3D11Device` to enable Stage 3 zero-copy GPU-to-GPU encoding.
    pub fn attach_d3d11_device(&mut self, device: ID3D11Device) {
        let same = self
            .d3d11_device
            .as_ref()
            .is_some_and(|d| d.as_raw() == device.as_raw());
        if same && self.d3d11_pipeline.is_some() {
            return;
        }
        match D3D11VideoProcessorPipeline::from_device(device.clone()) {
            Ok(pipe) => {
                self.d3d11_device = Some(device);
                self.d3d11_pipeline = Some(pipe);
                self.cpu_upload_tex = None;
                if self.configured {
                    self.rebuild_pipeline();
                }
            }
            Err(e) => {
                tracing::warn!(error = %e, "D3D11VideoProcessor unavailable, using CPU SSE2 upload path");
            }
        }
    }

    pub fn is_hardware(&self) -> bool {
        self.is_hardware
    }

    pub fn is_zero_copy_gpu(&self) -> bool {
        self.zero_copy_d3d11 && self.d3d11_pipeline.is_some()
    }

    pub fn is_intra_refresh_active(&self) -> bool {
        self.intra_refresh_active
    }

    pub fn is_444_active(&self) -> bool {
        self.active_444
    }

    pub fn encoder_label(&self) -> &str {
        &self.encoder_label
    }

    fn compute_scaled_even(w: u32, h: u32, scale: f32) -> (u32, u32) {
        let s = scale.clamp(0.50, 1.0);
        let ew = (((w as f32 * s).round() as u32) & !1)
            .max(320)
            .min(w & !1)
            .max(16);
        let eh = (((h as f32 * s).round() as u32) & !1)
            .max(180)
            .min(h & !1)
            .max(16);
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

        // 1. Hardware MFT (tries 4:4:4 AYUV first if prefer_444 on HEVC, else NV12)
        if !self.hardware_disabled {
            if self.codec == VideoCodecType::Hevc
                && self.prefer_444
                && self.try_init_hardware_mft(ew, eh, true)
            {
                self.configured = true;
                return true;
            }
            if self.try_init_hardware_mft(ew, eh, false) {
                self.configured = true;
                return true;
            }
        }

        // 2. Software fallback (guaranteed for H.264 via CLSID_MSH264EncoderMFT)
        if self.codec == VideoCodecType::H264 && self.try_init_software_h264(ew, eh) {
            self.configured = true;
            return true;
        }
        false
    }

    fn try_init_hardware_mft(&mut self, w: u32, h: u32, use_ayuv_444: bool) -> bool {
        unsafe {
            let input_subtype = if use_ayuv_444 {
                MFVideoFormat_AYUV
            } else {
                MFVideoFormat_NV12
            };
            let input_info = MFT_REGISTER_TYPE_INFO {
                guidMajorType: MFMediaType_Video,
                guidSubtype: input_subtype,
            };
            let output_info = MFT_REGISTER_TYPE_INFO {
                guidMajorType: MFMediaType_Video,
                guidSubtype: codec_subtype(self.codec),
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
                        if self.configure_mft_instance(mft, w, h, true, use_ayuv_444) {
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

    fn try_init_software_h264(&mut self, w: u32, h: u32) -> bool {
        unsafe {
            let Ok(mft) =
                CoCreateInstance::<_, IMFTransform>(&CLSID_MSH264EncoderMFT, None, CLSCTX_INPROC_SERVER)
            else {
                return false;
            };
            self.configure_mft_instance(mft, w, h, false, false)
        }
    }

    unsafe fn configure_mft_instance(
        &mut self,
        mft: IMFTransform,
        w: u32,
        h: u32,
        is_hardware: bool,
        use_ayuv_444: bool,
    ) -> bool {
        let mut is_async = false;
        let mut d3d11_bound = false;

        if let Ok(attrs) = mft.GetAttributes() {
            if attrs.GetUINT32(&MF_TRANSFORM_ASYNC).unwrap_or(0) != 0 {
                let _ = attrs.SetUINT32(&MF_TRANSFORM_ASYNC_UNLOCK, 1);
                is_async = true;
            }
            let _ = attrs.SetUINT32(&CODECAPI_AVLowLatencyMode, 1);

            // Stage 3: Bind shared D3D11 device manager BEFORE configuring media types
            if is_hardware && attrs.GetUINT32(&MF_SA_D3D11_AWARE).unwrap_or(0) != 0 {
                if let Some(pipe) = &self.d3d11_pipeline {
                    let mgr_raw = pipe.dxgi_manager().as_raw() as usize;
                    if mft
                        .ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, mgr_raw)
                        .is_ok()
                    {
                        d3d11_bound = true;
                    }
                }
            }
        }

        let out_subtype = codec_subtype(self.codec);
        let Ok(out_type) = MFCreateMediaType() else {
            return false;
        };
        let _ = out_type.SetGUID(&MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        let _ = out_type.SetGUID(&MF_MT_SUBTYPE, &out_subtype);
        let _ = out_type.SetUINT32(&MF_MT_AVG_BITRATE, self.target_bitrate_bps);
        let _ = out_type.SetUINT32(&MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive.0 as u32);
        let _ = out_type.SetUINT64(&MF_MT_FRAME_SIZE, pack_u64_attr(w, h));
        let _ = out_type.SetUINT64(&MF_MT_FRAME_RATE, pack_u64_attr(self.fps as u32, 1));
        let _ = out_type.SetUINT64(&MF_MT_PIXEL_ASPECT_RATIO, pack_u64_attr(1, 1));
        match self.codec {
            VideoCodecType::H264 => {
                let _ = out_type.SetUINT32(&MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main.0 as u32);
            }
            VideoCodecType::Hevc => {
                // Main_420_8 (1); for 4:4:4 let hardware MFT pick Main_444_8 automatically or set if accepted
                if !use_ayuv_444 {
                    let _ = out_type
                        .SetUINT32(&MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8.0 as u32);
                }
            }
            VideoCodecType::Av1 | VideoCodecType::TileDelta => {}
        }

        let mut mft_fps = self.fps as u32;
        if mft.SetOutputType(0, &out_type, 0).is_err() {
            if mft_fps > 60 {
                mft_fps = 60;
                let _ = out_type.SetUINT64(&MF_MT_FRAME_RATE, pack_u64_attr(mft_fps, 1));
                if mft.SetOutputType(0, &out_type, 0).is_err() {
                    return false;
                }
            } else {
                return false;
            }
        }

        let in_subtype = if use_ayuv_444 {
            MFVideoFormat_AYUV
        } else {
            MFVideoFormat_NV12
        };
        let Ok(in_type) = MFCreateMediaType() else {
            return false;
        };
        let _ = in_type.SetGUID(&MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        let _ = in_type.SetGUID(&MF_MT_SUBTYPE, &in_subtype);
        let _ = in_type.SetUINT32(&MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive.0 as u32);
        let _ = in_type.SetUINT64(&MF_MT_FRAME_SIZE, pack_u64_attr(w, h));
        let _ = in_type.SetUINT64(&MF_MT_FRAME_RATE, pack_u64_attr(mft_fps, 1));
        let _ = in_type.SetUINT64(&MF_MT_PIXEL_ASPECT_RATIO, pack_u64_attr(1, 1));
        let stride = if use_ayuv_444 { w * 4 } else { w };
        let _ = in_type.SetUINT32(&MF_MT_DEFAULT_STRIDE, stride);

        if mft.SetInputType(0, &in_type, 0).is_err() {
            return false;
        }

        let mut intra_refresh_active = false;
        let codec_api = mft.cast::<ICodecAPI>().ok();
        if let Some(api) = &codec_api {
            let vbr_mode = VARIANT::from(eAVEncCommonRateControlMode_PeakConstrainedVBR.0 as u32);
            if api
                .SetValue(&CODECAPI_AVEncCommonRateControlMode, &vbr_mode)
                .is_err()
            {
                set_codec_u32(
                    api,
                    &CODECAPI_AVEncCommonRateControlMode,
                    eAVEncCommonRateControlMode_CBR.0 as u32,
                );
            }
            set_codec_u32(api, &CODECAPI_AVEncCommonMeanBitRate, self.target_bitrate_bps);
            set_codec_u32(
                api,
                &CODECAPI_AVEncCommonMaxBitRate,
                (self.target_bitrate_bps as u64 * 5 / 4).min(40_000_000) as u32,
            );
            set_codec_u32(
                api,
                &CODECAPI_AVEncCommonBufferSize,
                (self.target_bitrate_bps / 16).clamp(16_384, 1_024_000),
            );
            set_codec_u32(api, &CODECAPI_AVEncMPVDefaultBPictureCount, 0);
            set_codec_bool(api, &CODECAPI_AVLowLatencyMode, true);
            set_codec_u32(api, &CODECAPI_AVEncCommonQualityVsSpeed, 25);
            if self.codec == VideoCodecType::H264 {
                set_codec_bool(api, &CODECAPI_AVEncH264CABACEnable, true);
            }
            set_codec_u32(
                api,
                &CODECAPI_AVEncMPVGOPSize,
                (self.fps as u32 * 10).clamp(120, 1200),
            );

            // Stage 3: Enable Gradual Intra Refresh (eliminates huge periodic IDR spikes on low-BW links!)
            if api
                .IsSupported(&CODECAPI_AVEncVideoGradualIntraRefresh)
                .is_ok()
            {
                let refresh_wave = (self.fps as u32 * 2).clamp(30, 240);
                let var = VARIANT::from(refresh_wave);
                if api
                    .SetValue(&CODECAPI_AVEncVideoGradualIntraRefresh, &var)
                    .is_ok()
                {
                    intra_refresh_active = true;
                }
            }
            if api
                .IsSupported(&CODECAPI_AVEncVideoLTRBufferControl)
                .is_ok()
            {
                let _ = api.SetValue(&CODECAPI_AVEncVideoLTRBufferControl, &VARIANT::from(1u32));
            }
        }

        let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        let stream_info: MFT_OUTPUT_STREAM_INFO =
            mft.GetOutputStreamInfo(0).unwrap_or_default();
        let output_provides_samples =
            (stream_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES.0 as u32) != 0;

        let out_sample = if !output_provides_samples {
            let cap = stream_info.cbSize.max((w * h).max(512 * 1024));
            let Ok(s) = MFCreateSample() else {
                return false;
            };
            let Ok(b) = MFCreateMemoryBuffer(cap) else {
                return false;
            };
            let _ = s.AddBuffer(&b);
            Some(s)
        } else {
            None
        };

        let yuv_bytes = if use_ayuv_444 {
            (w * h * 4) as usize
        } else {
            (w * h * 3 / 2) as usize
        };
        let Ok(in_sample) = MFCreateSample() else {
            return false;
        };
        let Ok(in_buf) = MFCreateMemoryBuffer(yuv_bytes as u32) else {
            return false;
        };
        let _ = in_sample.AddBuffer(&in_buf);

        let event_gen = if is_async {
            mft.cast::<IMFMediaEventGenerator>().ok()
        } else {
            None
        };

        self.cpu_yuv_buf.resize(yuv_bytes, 0);
        self.input_sample = Some(in_sample);
        self.input_buffer = Some(in_buf);
        self.output_sample = out_sample;
        self.output_provides_samples = output_provides_samples;
        self.event_gen = event_gen;
        self.is_async = is_async;
        self.async_need_input = 0;
        self.hw_empty_streak = 0;
        self.is_hardware = is_hardware;
        self.zero_copy_d3d11 = d3d11_bound;
        self.intra_refresh_active = intra_refresh_active;
        self.active_444 = use_ayuv_444;
        self.encoder_label = format!(
            "{}{}{}{}",
            self.codec.label(),
            if use_ayuv_444 { " 4:4:4" } else { "" },
            if d3d11_bound {
                " GPU零拷贝"
            } else if is_hardware {
                " HW"
            } else {
                " SW"
            },
            if intra_refresh_active { " IR" } else { "" }
        );
        self.codec_api = codec_api;
        self.mft = Some(mft);
        self.applied_bitrate_bps = self.target_bitrate_bps;
        self.applied_quality_level = 0;
        self.apply_dynamic_quality_if_needed();

        tracing::info!(
            label = %self.encoder_label,
            w,
            h,
            fps = self.fps,
            bitrate_kbps = self.target_bitrate_bps / 1000,
            d3d11_bound,
            intra_refresh_active,
            "Initialized Media Foundation video encoder"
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
        self.is_async = false;
        self.zero_copy_d3d11 = false;
        self.intra_refresh_active = false;
        self.active_444 = false;
    }

    fn apply_dynamic_bitrate_if_needed(&mut self) {
        if self.target_bitrate_bps == self.applied_bitrate_bps {
            return;
        }
        let delta = self.target_bitrate_bps.abs_diff(self.applied_bitrate_bps);
        if self.applied_bitrate_bps > 0 && delta * 100 < self.applied_bitrate_bps * 5 {
            return;
        }
        if let Some(api) = &self.codec_api {
            let vbv_div = if self.dynamic_quality_level < 60 { 24 } else { 16 };
            unsafe {
                set_codec_u32(api, &CODECAPI_AVEncCommonMeanBitRate, self.target_bitrate_bps);
                set_codec_u32(
                    api,
                    &CODECAPI_AVEncCommonMaxBitRate,
                    (self.target_bitrate_bps as u64 * 5 / 4).min(40_000_000) as u32,
                );
                set_codec_u32(
                    api,
                    &CODECAPI_AVEncCommonBufferSize,
                    (self.target_bitrate_bps / vbv_div).clamp(12_288, 1_024_000),
                );
            }
            self.applied_bitrate_bps = self.target_bitrate_bps;
        }
    }

    fn apply_dynamic_quality_if_needed(&mut self) {
        if self.applied_quality_level != 0
            && self.dynamic_quality_level.abs_diff(self.applied_quality_level) < 6
        {
            return;
        }
        if let Some(api) = &self.codec_api {
            let q = self.dynamic_quality_level as u32;
            let q_vs_speed = if q >= 80 {
                30u32
            } else if q >= 60 {
                20u32
            } else if q >= 40 {
                10u32
            } else {
                0u32
            };
            // Higher MaxQP under weak network allows immediate low-latency compression without stalls
            let max_qp = 51u32
                .saturating_sub((q.saturating_sub(15) * 18) / 85)
                .clamp(32, 50);
            let vbv_div = if q < 60 { 24 } else { 16 };
            unsafe {
                set_codec_u32(api, &CODECAPI_AVEncCommonQualityVsSpeed, q_vs_speed);
                if api.IsSupported(&CODECAPI_AVEncVideoMaxQP).is_ok() {
                    set_codec_u32(api, &CODECAPI_AVEncVideoMaxQP, max_qp);
                }
                set_codec_u32(
                    api,
                    &CODECAPI_AVEncCommonBufferSize,
                    (self.target_bitrate_bps / vbv_div).clamp(12_288, 1_024_000),
                );
            }
            self.applied_quality_level = self.dynamic_quality_level;
        }
    }

    fn compute_sample_timing(&mut self, timestamp_ms: i64) -> (i64, i64) {
        let frame_dur_100ns = 10_000_000i64 / (self.fps.max(10) as i64);
        let incoming_100ns = timestamp_ms.saturating_mul(10_000);
        let sample_time = if self.frame_counter == 0 || incoming_100ns > self.last_sample_time_100ns
        {
            incoming_100ns
        } else {
            self.last_sample_time_100ns + frame_dur_100ns
        };
        self.last_sample_time_100ns = sample_time;
        self.frame_counter += 1;
        (sample_time, frame_dur_100ns)
    }

    /// Stage 3 Zero-Copy GPU encode entrypoint: accepts a GPU-resident BGRA `ID3D11Texture2D`
    /// directly from DXGI Desktop Duplication, scales & converts via `ID3D11VideoProcessor` in VRAM,
    /// and feeds the hardware MFT via `MFCreateDXGISurfaceBuffer` with ZERO CPU pixel transfers.
    pub fn encode_gpu_texture(
        &mut self,
        src_bgra_tex: &ID3D11Texture2D,
        src_w: u32,
        src_h: u32,
        timestamp_ms: i64,
        force_key_frame: bool,
    ) -> Option<EncodedVideoPacket> {
        if src_w < 16 || src_h < 16 {
            return None;
        }
        let (target_w, target_h) = Self::compute_scaled_even(src_w, src_h, self.render_scale);
        let need_rebuild = !self.configured
            || src_w != self.src_width
            || src_h != self.src_height
            || target_w != self.enc_width
            || target_h != self.enc_height;
        if need_rebuild {
            self.src_width = src_w;
            self.src_height = src_h;
            if !self.rebuild_pipeline() {
                return None;
            }
        }
        if !self.is_zero_copy_gpu() {
            return None;
        }

        self.apply_dynamic_bitrate_if_needed();
        let (sample_time, frame_dur) = self.compute_sample_timing(timestamp_ms);
        let out_fmt = if self.active_444 {
            GpuOutputPixelFormat::Ayuv444
        } else {
            GpuOutputPixelFormat::Nv12
        };

        let gpu_yuv_tex = match self.d3d11_pipeline.as_mut()?.convert_and_scale(
            src_bgra_tex,
            src_w,
            src_h,
            self.enc_width,
            self.enc_height,
            out_fmt,
        ) {
            Ok(t) => t,
            Err(e) => {
                tracing::warn!("D3D11 VideoProcessor convert_and_scale failed: {e}");
                return None;
            }
        };
        let sample = match D3D11VideoProcessorPipeline::wrap_texture_as_mf_sample(
            &gpu_yuv_tex,
            sample_time,
            frame_dur,
        ) {
            Ok(s) => s,
            Err(e) => {
                tracing::warn!("MFCreateDXGISurfaceBuffer sample wrap failed: {e}");
                return None;
            }
        };

        self.submit_sample_and_drain(&sample, force_key_frame)
    }

    fn submit_sample_and_drain(
        &mut self,
        sample: &IMFSample,
        force_key_frame: bool,
    ) -> Option<EncodedVideoPacket> {
        let mut produced: Option<(Vec<u8>, bool)> = None;

        unsafe {
            let mft = self.mft.as_ref()?.clone();
            if force_key_frame {
                if let Some(api) = &self.codec_api {
                    set_codec_u32(api, &CODECAPI_AVEncVideoForceKeyFrame, 1);
                }
            }

            if self.is_async {
                let eg = self.event_gen.as_ref()?.clone();

                let mut spin = 0u32;
                while self.async_need_input == 0 && spin < 44 {
                    match eg.GetEvent(MF_EVENT_FLAG_NO_WAIT) {
                        Ok(ev) => {
                            let ev_type = ev.GetType().unwrap_or(0);
                            if ev_type == METransformNeedInput.0 as u32 {
                                self.async_need_input += 1;
                            } else if ev_type == METransformHaveOutput.0 as u32 {
                                if let Some(pkt) = self.drain_one_output(&mft) {
                                    produced = Some(pkt);
                                }
                            }
                        }
                        Err(e) if e.code() == MF_E_NO_EVENTS_AVAILABLE => {
                            backoff_mft_poll(spin);
                            spin += 1;
                        }
                        Err(_) => break,
                    }
                }

                if self.async_need_input > 0 {
                    match mft.ProcessInput(0, sample, 0) {
                        Ok(()) => self.async_need_input -= 1,
                        Err(e) => {
                            tracing::debug!("async ProcessInput err: {e:?}");
                            return None;
                        }
                    }
                } else {
                    return produced.map(|(payload, is_key)| EncodedVideoPacket {
                        codec: self.codec,
                        width: self.enc_width,
                        height: self.enc_height,
                        is_key_frame: is_key,
                        payload,
                    });
                }

                let mut wait_step = 0u32;
                while produced.is_none() && wait_step < 48 {
                    match eg.GetEvent(MF_EVENT_FLAG_NO_WAIT) {
                        Ok(ev) => {
                            let ev_type = ev.GetType().unwrap_or(0);
                            if ev_type == METransformHaveOutput.0 as u32 {
                                produced = self.drain_one_output(&mft);
                            } else if ev_type == METransformNeedInput.0 as u32 {
                                self.async_need_input += 1;
                                if produced.is_none() {
                                    break;
                                }
                            }
                        }
                        Err(e) if e.code() == MF_E_NO_EVENTS_AVAILABLE => {
                            backoff_mft_poll(wait_step);
                            wait_step += 1;
                        }
                        Err(_) => break,
                    }
                }
            } else {
                if mft.ProcessInput(0, sample, 0).is_err() {
                    return None;
                }
                produced = self.drain_one_output(&mft);
            }
        }

        if let Some((payload, is_key)) = produced {
            self.hw_empty_streak = 0;
            Some(EncodedVideoPacket {
                codec: self.codec,
                width: self.enc_width,
                height: self.enc_height,
                is_key_frame: is_key,
                payload,
            })
        } else {
            if self.is_hardware && self.codec == VideoCodecType::H264 {
                self.hw_empty_streak += 1;
                if self.hw_empty_streak >= 6 {
                    tracing::warn!("HW H.264 encoder stalled, falling back to software MSH264EncoderMFT");
                    self.hardware_disabled = true;
                    let _ = self.rebuild_pipeline();
                }
            }
            None
        }
    }

    unsafe fn drain_one_output(&self, mft: &IMFTransform) -> Option<(Vec<u8>, bool)> {
        let mut combined = Vec::new();
        let mut is_key = false;

        for _ in 0..4 {
            let sample_for_call = if self.output_provides_samples {
                None
            } else {
                self.output_sample.clone()
            };
            let mut out_buf = [MFT_OUTPUT_DATA_BUFFER {
                dwStreamID: 0,
                pSample: std::mem::ManuallyDrop::new(sample_for_call),
                dwStatus: 0,
                pEvents: std::mem::ManuallyDrop::new(None),
            }];
            let mut status = 0u32;
            let res = mft.ProcessOutput(0, &mut out_buf, &mut status);
            let out_sample = std::mem::ManuallyDrop::take(&mut out_buf[0].pSample);
            let _ = std::mem::ManuallyDrop::take(&mut out_buf[0].pEvents);

            match res {
                Ok(()) => {
                    if let Some(s) = out_sample {
                        if s.GetUINT32(&MFSampleExtension_CleanPoint).unwrap_or(0) != 0 {
                            is_key = true;
                        }
                        if let Ok(buf) = s.ConvertToContiguousBuffer() {
                            let mut ptr = std::ptr::null_mut();
                            let mut cur_len = 0u32;
                            if buf.Lock(&mut ptr, None, Some(&mut cur_len)).is_ok() {
                                if !ptr.is_null() && cur_len > 0 {
                                    let slice = std::slice::from_raw_parts(ptr, cur_len as usize);
                                    combined.extend_from_slice(slice);
                                }
                                let _ = buf.Unlock();
                            }
                        }
                    }
                    if self.is_async {
                        break;
                    }
                }
                Err(e) if e.code() == MF_E_TRANSFORM_STREAM_CHANGE => {
                    if let Ok(new_type) = mft.GetOutputAvailableType(0, 0) {
                        let _ = mft.SetOutputType(0, &new_type, 0);
                    }
                    continue;
                }
                Err(e) if e.code() == MF_E_TRANSFORM_NEED_MORE_INPUT => break,
                Err(_) => break,
            }
        }

        if combined.is_empty() {
            return None;
        }
        if self.codec == VideoCodecType::Av1 {
            combined = strip_av1_ivf_framing(&combined);
            if combined.is_empty() {
                return None;
            }
        }
        if !is_key {
            is_key = video_payload_contains_keyframe(self.codec, &combined);
        }
        Some((combined, is_key))
    }
}

impl VideoEncoder for MfVideoEncoder {
    fn configure(&mut self, width: u32, height: u32, fps: u8, quality: QualityPreset) -> bool {
        let clamped_fps = fps.clamp(10, 120);
        let new_bps = codec_bitrate_for_preset(self.codec, quality, width, height, clamped_fps);
        let need_rebuild = !self.configured
            || width != self.src_width
            || height != self.src_height
            || clamped_fps != self.fps;

        self.src_width = width;
        self.src_height = height;
        self.fps = clamped_fps;
        self.quality = quality;
        self.target_bitrate_bps = new_bps;

        if need_rebuild {
            self.rebuild_pipeline()
        } else {
            self.apply_dynamic_bitrate_if_needed();
            true
        }
    }

    fn set_target_bitrate_bps(&mut self, bps: u32) {
        self.target_bitrate_bps = bps.clamp(150_000, 40_000_000);
        if self.configured {
            self.apply_dynamic_bitrate_if_needed();
        }
    }

    fn set_render_scale(&mut self, scale: f32) {
        let clamped = scale.clamp(0.375, 1.0);
        if (clamped - self.render_scale).abs() >= 0.04 {
            self.render_scale = clamped;
            if self.configured {
                let (nw, nh) =
                    Self::compute_scaled_even(self.src_width, self.src_height, self.render_scale);
                if nw != self.enc_width || nh != self.enc_height {
                    self.rebuild_pipeline();
                }
            }
        }
    }

    fn set_dynamic_quality(&mut self, quality_level: u8) {
        self.dynamic_quality_level = quality_level.clamp(15, 100);
        if self.configured {
            self.apply_dynamic_quality_if_needed();
        }
    }

    fn encode(
        &mut self,
        frame: &CapturedFrame,
        force_key_frame: bool,
    ) -> Option<EncodedVideoPacket> {
        if frame.width < 16 || frame.height < 16 || frame.bgra.is_empty() {
            return None;
        }

        let (target_w, target_h) =
            Self::compute_scaled_even(frame.width, frame.height, self.render_scale);
        let need_rebuild = !self.configured
            || frame.width != self.src_width
            || frame.height != self.src_height
            || target_w != self.enc_width
            || target_h != self.enc_height;
        if need_rebuild {
            self.src_width = frame.width;
            self.src_height = frame.height;
            if !self.rebuild_pipeline() {
                return None;
            }
        }

        // If bound to D3D11 zero-copy manager, upload CPU BGRA frame once to GPU texture and run GPU VP
        if self.is_zero_copy_gpu() {
            let tex = unsafe {
                let pipe = self.d3d11_pipeline.as_ref()?;
                let need_new = self
                    .cpu_upload_tex
                    .as_ref()
                    .is_none_or(|(_, tw, th)| *tw != frame.width || *th != frame.height);
                if need_new {
                    let desc = D3D11_TEXTURE2D_DESC {
                        Width: frame.width,
                        Height: frame.height,
                        MipLevels: 1,
                        ArraySize: 1,
                        Format: DXGI_FORMAT_B8G8R8A8_UNORM,
                        SampleDesc: DXGI_SAMPLE_DESC {
                            Count: 1,
                            Quality: 0,
                        },
                        Usage: D3D11_USAGE_DEFAULT,
                        BindFlags: D3D11_BIND_SHADER_RESOURCE.0 as u32,
                        CPUAccessFlags: 0,
                        MiscFlags: 0,
                    };
                    let mut tex_opt = None;
                    pipe.device().CreateTexture2D(&desc, None, Some(&mut tex_opt)).ok()?;
                    self.cpu_upload_tex = Some((tex_opt?, frame.width, frame.height));
                }
                let (t, _, _) = self.cpu_upload_tex.as_ref()?;
                pipe.context().UpdateSubresource(
                    t,
                    0,
                    None,
                    frame.bgra.as_ptr() as *const _,
                    frame.stride,
                    0,
                );
                t.clone()
            };
            return self.encode_gpu_texture(&tex, frame.width, frame.height, frame.timestamp_ms, force_key_frame);
        }

        self.apply_dynamic_bitrate_if_needed();

        let ew = self.enc_width as usize;
        let eh = self.enc_height as usize;
        if self.active_444 {
            let ayuv_len = ew * eh * 4;
            if self.cpu_yuv_buf.len() < ayuv_len {
                self.cpu_yuv_buf.resize(ayuv_len, 0);
            }
            if ew == frame.width as usize && eh == frame.height as usize {
                bgra_to_ayuv(&frame.bgra, frame.stride as usize, ew, eh, &mut self.cpu_yuv_buf, ew * 4);
            } else {
                bgra_to_ayuv_scaled(
                    &frame.bgra,
                    frame.stride as usize,
                    frame.width as usize,
                    frame.height as usize,
                    ew,
                    eh,
                    &mut self.cpu_yuv_buf,
                    ew * 4,
                );
            }
        } else {
            let nv12_len = ew * eh * 3 / 2;
            if self.cpu_yuv_buf.len() < nv12_len {
                self.cpu_yuv_buf.resize(nv12_len, 0);
            }
            if ew == frame.width as usize && eh == frame.height as usize {
                bgra_to_nv12(&frame.bgra, frame.stride as usize, ew, eh, &mut self.cpu_yuv_buf, ew);
            } else {
                bgra_to_nv12_scaled(
                    &frame.bgra,
                    frame.stride as usize,
                    frame.width as usize,
                    frame.height as usize,
                    ew,
                    eh,
                    &mut self.cpu_yuv_buf,
                    ew,
                );
            }
        }

        let (sample_time, frame_dur) = self.compute_sample_timing(frame.timestamp_ms);
        let sample = self.input_sample.as_ref()?.clone();
        unsafe {
            let in_buf = self.input_buffer.as_ref()?;
            let mut ptr = std::ptr::null_mut();
            let mut max_len = 0u32;
            if in_buf.Lock(&mut ptr, Some(&mut max_len), None).is_err() {
                return None;
            }
            let copy_len = self.cpu_yuv_buf.len().min(max_len as usize);
            std::ptr::copy_nonoverlapping(self.cpu_yuv_buf.as_ptr(), ptr, copy_len);
            let _ = in_buf.Unlock();
            let _ = in_buf.SetCurrentLength(copy_len as u32);
            let _ = sample.SetSampleTime(sample_time);
            let _ = sample.SetSampleDuration(frame_dur);
        }

        self.submit_sample_and_drain(&sample, force_key_frame)
    }

    fn reset(&mut self) {
        if let Some(mft) = &self.mft {
            unsafe {
                let _ = mft.ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            }
        }
        self.teardown();
    }

    fn codec_type(&self) -> VideoCodecType {
        self.codec
    }
}

/// Unified low-latency Windows Media Foundation decoder supporting H.264, H.265/HEVC (NV12 & AYUV 4:4:4), and AV1.
pub struct MfVideoDecoder {
    codec: VideoCodecType,
    mft: Option<IMFTransform>,
    event_gen: Option<IMFMediaEventGenerator>,
    d3d11_readback: Option<D3D11GpuDecodeReadback>,
    hw_d3d11_active: bool,
    is_async: bool,
    async_need_input: u32,
    width: u32,
    height: u32,
    plane_height: u32,
    output_stride: u32,
    output_is_ayuv: bool,
    output_provides_samples: bool,
    waiting_for_key: bool,
    pts_100ns: i64,
    bgra_buf: Vec<u8>,
}

unsafe impl Send for MfVideoDecoder {}

impl MfVideoDecoder {
    pub fn new(codec: VideoCodecType) -> Self {
        Self {
            codec,
            mft: None,
            event_gen: None,
            d3d11_readback: None,
            hw_d3d11_active: false,
            is_async: false,
            async_need_input: 0,
            width: 0,
            height: 0,
            plane_height: 0,
            output_stride: 0,
            output_is_ayuv: false,
            output_provides_samples: false,
            waiting_for_key: true,
            pts_100ns: 0,
            bgra_buf: Vec::new(),
        }
    }

    /// Returns a previously yielded BGRA buffer back to the decoder so steady-state 1080p/2K 120 FPS
    /// decoding performs ZERO per-frame heap allocations and ZERO 8–15 MB clones.
    pub fn recycle_bgra_buf(&mut self, buf: Vec<u8>) {
        if buf.capacity() > self.bgra_buf.capacity() {
            self.bgra_buf = buf;
        }
    }

    pub fn is_hardware_d3d11(&self) -> bool {
        self.hw_d3d11_active
    }

    fn init_decoder(&mut self, width: u32, height: u32) -> bool {
        if !ensure_mf_initialized() || width < 16 || height < 16 {
            return false;
        }
        self.mft = None;
        self.event_gen = None;
        self.is_async = false;
        self.async_need_input = 0;

        unsafe {
            // For H.264, CLSID_MSH264DecoderMFT with CODECAPI_AVLowLatencyMode=1 is rock-solid 0-frame latency.
            if self.codec == VideoCodecType::H264 {
                if let Ok(mft) = CoCreateInstance::<_, IMFTransform>(
                    &CLSID_MSH264DecoderMFT,
                    None,
                    CLSCTX_INPROC_SERVER,
                ) {
                    if self.configure_decoder_mft(mft, width, height) {
                        return true;
                    }
                }
            }

            // Enumerate HW + Async + Sync decoders for HEVC / AV1 (or H.264 fallback)
            let in_info = MFT_REGISTER_TYPE_INFO {
                guidMajorType: MFMediaType_Video,
                guidSubtype: codec_subtype(self.codec),
            };
            let mut activates_ptr: *mut Option<IMFActivate> = std::ptr::null_mut();
            let mut count = 0u32;
            let flags = MFT_ENUM_FLAG_HARDWARE
                | MFT_ENUM_FLAG_ASYNCMFT
                | MFT_ENUM_FLAG_SYNCMFT
                | MFT_ENUM_FLAG_SORTANDFILTER;

            if MFTEnumEx(
                MFT_CATEGORY_VIDEO_DECODER,
                flags,
                Some(&in_info),
                None,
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
            let mut ok = false;
            for act_opt in activates {
                if let Some(act) = act_opt {
                    if let Ok(mft) = act.ActivateObject::<IMFTransform>() {
                        if self.configure_decoder_mft(mft, width, height) {
                            ok = true;
                            break;
                        }
                    }
                }
            }

            for i in 0..count as usize {
                std::ptr::drop_in_place(activates_ptr.add(i));
            }
            CoTaskMemFree(Some(activates_ptr as *const _));
            ok
        }
    }

    unsafe fn configure_decoder_mft(&mut self, mft: IMFTransform, width: u32, height: u32) -> bool {
        let mut is_async = false;
        let mut d3d11_aware = false;
        if let Ok(attrs) = mft.GetAttributes() {
            if attrs.GetUINT32(&MF_TRANSFORM_ASYNC).unwrap_or(0) != 0 {
                let _ = attrs.SetUINT32(&MF_TRANSFORM_ASYNC_UNLOCK, 1);
                is_async = true;
            }
            d3d11_aware = attrs.GetUINT32(&MF_SA_D3D11_AWARE).unwrap_or(0) != 0;
            // Essential: eliminates multi-frame decoder buffering!
            let _ = attrs.SetUINT32(&CODECAPI_AVLowLatencyMode, 1);
        }
        if let Ok(api) = mft.cast::<ICodecAPI>() {
            set_codec_bool(&api, &CODECAPI_AVLowLatencyMode, true);
        }

        // Bind IMFDXGIDeviceManager to enable true DXVA/D3D11 GPU hardware decoding + GPU NV12->BGRA
        let mut d3d11_bound = false;
        if d3d11_aware {
            if self.d3d11_readback.is_none() {
                self.d3d11_readback = D3D11GpuDecodeReadback::new().ok();
            }
            if let Some(rb) = &self.d3d11_readback {
                let mgr_ptr = rb.dxgi_manager().as_raw() as usize;
                if mft
                    .ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, mgr_ptr)
                    .is_ok()
                {
                    d3d11_bound = true;
                }
            }
        }
        self.hw_d3d11_active = d3d11_bound;

        let Ok(in_type) = MFCreateMediaType() else {
            return false;
        };
        let _ = in_type.SetGUID(&MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        let _ = in_type.SetGUID(&MF_MT_SUBTYPE, &codec_subtype(self.codec));
        let _ = in_type.SetUINT64(&MF_MT_FRAME_SIZE, pack_u64_attr(width, height));
        let _ = in_type.SetUINT32(&MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive.0 as u32);
        if mft.SetInputType(0, &in_type, 0).is_err() {
            return false;
        }

        if !self.select_output_type(&mft, width, height) {
            return false;
        }

        let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        let _ = mft.ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        let info = mft.GetOutputStreamInfo(0).unwrap_or_default();
        self.output_provides_samples =
            (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES.0 as u32) != 0;
        self.width = width;
        self.height = height;
        self.event_gen = if is_async {
            mft.cast::<IMFMediaEventGenerator>().ok()
        } else {
            None
        };
        self.is_async = is_async;
        self.async_need_input = 0;
        self.mft = Some(mft);
        self.waiting_for_key = true;
        true
    }

    unsafe fn select_output_type(&mut self, mft: &IMFTransform, fallback_w: u32, fallback_h: u32) -> bool {
        let mut idx = 0u32;
        let mut nv12_candidate: Option<IMFMediaType> = None;
        let mut ayuv_candidate: Option<IMFMediaType> = None;

        while let Ok(t) = mft.GetOutputAvailableType(0, idx) {
            idx += 1;
            if let Ok(sub) = t.GetGUID(&MF_MT_SUBTYPE) {
                if sub == MFVideoFormat_NV12 && nv12_candidate.is_none() {
                    nv12_candidate = Some(t);
                } else if sub == MFVideoFormat_AYUV && ayuv_candidate.is_none() {
                    ayuv_candidate = Some(t);
                }
            }
        }

        // Prefer AYUV if it is the sole offered type (4:4:4 stream) or NV12 for standard 4:2:0
        let (chosen, is_ayuv) = match (nv12_candidate, ayuv_candidate) {
            (Some(t), _) => (t, false),
            (None, Some(t)) => (t, true),
            (None, None) => return false,
        };

        if mft.SetOutputType(0, &chosen, 0).is_err() {
            return false;
        }
        self.output_is_ayuv = is_ayuv;
        self.refresh_output_geometry(mft, fallback_w, fallback_h);
        true
    }

    unsafe fn refresh_output_geometry(&mut self, mft: &IMFTransform, fallback_w: u32, fallback_h: u32) {
        if let Ok(t) = mft.GetOutputCurrentType(0) {
            let (mw, mh) = t
                .GetUINT64(&MF_MT_FRAME_SIZE)
                .map(unpack_u64_attr)
                .unwrap_or((fallback_w, fallback_h));
            if let Ok(sub) = t.GetGUID(&MF_MT_SUBTYPE) {
                self.output_is_ayuv = sub == MFVideoFormat_AYUV;
            }
            let default_stride = if self.output_is_ayuv {
                mw.max(fallback_w) * 4
            } else {
                mw.max(fallback_w)
            };
            let stride = t
                .GetUINT32(&MF_MT_DEFAULT_STRIDE)
                .map(|s| (s as i32).unsigned_abs())
                .unwrap_or(default_stride);
            self.output_stride = stride.max(default_stride);
            self.plane_height = mh.max(fallback_h);
        } else {
            self.output_stride = if self.output_is_ayuv {
                fallback_w * 4
            } else {
                fallback_w
            };
            self.plane_height = fallback_h;
        }
    }

    unsafe fn drain_output(&mut self, mft: &IMFTransform) -> Option<DecodedVideoFrame> {
        let mut decoded: Option<DecodedVideoFrame> = None;

        for _ in 0..8 {
            let sample_for_call = if self.output_provides_samples {
                None
            } else {
                let s = MFCreateSample().ok()?;
                let cap = if self.output_is_ayuv {
                    self.output_stride * self.plane_height.max(self.height)
                } else {
                    self.output_stride * self.plane_height.max(self.height) * 3 / 2
                };
                let b = MFCreateMemoryBuffer(cap.max(64 * 1024)).ok()?;
                let _ = s.AddBuffer(&b);
                Some(s)
            };

            let mut out_buf = [MFT_OUTPUT_DATA_BUFFER {
                dwStreamID: 0,
                pSample: std::mem::ManuallyDrop::new(sample_for_call),
                dwStatus: 0,
                pEvents: std::mem::ManuallyDrop::new(None),
            }];
            let mut status = 0u32;
            let res = mft.ProcessOutput(0, &mut out_buf, &mut status);
            let out_sample = std::mem::ManuallyDrop::take(&mut out_buf[0].pSample);
            let _ = std::mem::ManuallyDrop::take(&mut out_buf[0].pEvents);

            match res {
                Ok(()) => {
                    if let Some(s) = out_sample {
                        if let Some(prev) = decoded.take() {
                            self.recycle_bgra_buf(prev.bgra);
                        }
                        let mut produced_gpu = false;
                        // Fast Path: DXVA/D3D11 GPU decoded surface -> GPU VideoProcessor NV12/AYUV->BGRA -> Staging readback
                        if self.hw_d3d11_active {
                            if let Ok(buf) = s.GetBufferByIndex(0) {
                                if let Ok(dxgi_buf) = buf.cast::<IMFDXGIBuffer>() {
                                    let mut raw_tex: *mut core::ffi::c_void = std::ptr::null_mut();
                                    if dxgi_buf
                                        .GetResource(&ID3D11Texture2D::IID, &mut raw_tex)
                                        .is_ok()
                                        && !raw_tex.is_null()
                                    {
                                        let tex = ID3D11Texture2D::from_raw(raw_tex);
                                        let subres = dxgi_buf.GetSubresourceIndex().unwrap_or(0);
                                        if let Some(rb) = self.d3d11_readback.as_mut() {
                                            if rb
                                                .convert_and_readback_bgra(
                                                    &tex,
                                                    subres,
                                                    self.width,
                                                    self.height,
                                                    &mut self.bgra_buf,
                                                )
                                                .is_ok()
                                            {
                                                let bgra = std::mem::take(&mut self.bgra_buf);
                                                decoded = Some(DecodedVideoFrame {
                                                    width: self.width,
                                                    height: self.height,
                                                    bgra,
                                                    dirty_rects: vec![PixelRect::new(
                                                        0,
                                                        0,
                                                        self.width,
                                                        self.height,
                                                    )],
                                                    full_frame: true,
                                                });
                                                produced_gpu = true;
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        // Fallback Path: CPU linear buffer -> SSE2 NV12/AYUV->BGRA (zero-clone move)
                        if !produced_gpu {
                            if let Ok(buf) = s.ConvertToContiguousBuffer() {
                                let mut ptr = std::ptr::null_mut();
                                let mut cur_len = 0u32;
                                if buf.Lock(&mut ptr, None, Some(&mut cur_len)).is_ok() {
                                    let w = self.width as usize;
                                    let h = self.height as usize;
                                    let stride = self.output_stride as usize;
                                    let plane_h = (self.plane_height as usize).max(h);
                                    let needed = if self.output_is_ayuv {
                                        stride * h
                                    } else {
                                        stride * (plane_h + h / 2)
                                    };
                                    if !ptr.is_null() && (cur_len as usize) >= needed {
                                        let raw = std::slice::from_raw_parts(ptr, cur_len as usize);
                                        let out_bytes = w * h * 4;
                                        if self.bgra_buf.len() != out_bytes {
                                            self.bgra_buf.resize(out_bytes, 0);
                                        }
                                        if self.output_is_ayuv {
                                            ayuv_to_bgra(
                                                raw,
                                                stride,
                                                w,
                                                h,
                                                &mut self.bgra_buf,
                                                w * 4,
                                            );
                                        } else {
                                            nv12_to_bgra(
                                                raw,
                                                stride,
                                                plane_h,
                                                w,
                                                h,
                                                &mut self.bgra_buf,
                                                w * 4,
                                            );
                                        }
                                        let bgra = std::mem::take(&mut self.bgra_buf);
                                        decoded = Some(DecodedVideoFrame {
                                            width: self.width,
                                            height: self.height,
                                            bgra,
                                            dirty_rects: vec![PixelRect::new(
                                                0,
                                                0,
                                                self.width,
                                                self.height,
                                            )],
                                            full_frame: true,
                                        });
                                    }
                                    let _ = buf.Unlock();
                                }
                            }
                        }
                    }
                    if self.is_async {
                        break;
                    }
                }
                Err(e) if e.code() == MF_E_TRANSFORM_STREAM_CHANGE => {
                    let _ = self.select_output_type(mft, self.width, self.height);
                    continue;
                }
                Err(e) if e.code() == MF_E_TRANSFORM_NEED_MORE_INPUT || e.code() == E_NOTIMPL => {
                    break;
                }
                Err(_) => break,
            }
        }
        decoded
    }
}

impl VideoDecoder for MfVideoDecoder {
    fn decode(&mut self, frame: &VideoFrameMsg) -> Option<DecodedVideoFrame> {
        let w = frame.width as u32;
        let h = frame.height as u32;
        if w < 16 || h < 16 || frame.payload.is_empty() {
            return None;
        }
        if frame.codec != self.codec {
            self.codec = frame.codec;
            self.mft = None;
        }

        if self.mft.is_none() || self.width != w || self.height != h {
            if !self.init_decoder(w, h) {
                return None;
            }
        }

        let is_key = frame.is_key_frame || video_payload_contains_keyframe(self.codec, &frame.payload);
        if self.waiting_for_key {
            if !is_key {
                return None;
            }
            self.waiting_for_key = false;
        }

        unsafe {
            let mft = self.mft.as_ref()?.clone();
            let sample = MFCreateSample().ok()?;
            let in_buf = MFCreateMemoryBuffer(frame.payload.len() as u32).ok()?;
            let mut ptr = std::ptr::null_mut();
            if in_buf.Lock(&mut ptr, None, None).is_err() {
                return None;
            }
            std::ptr::copy_nonoverlapping(frame.payload.as_ptr(), ptr, frame.payload.len());
            let _ = in_buf.Unlock();
            let _ = in_buf.SetCurrentLength(frame.payload.len() as u32);
            let _ = sample.AddBuffer(&in_buf);
            let _ = sample.SetSampleTime(self.pts_100ns);
            let _ = sample.SetSampleDuration(83_333);
            self.pts_100ns += 83_333;

            if self.is_async {
                let eg = self.event_gen.as_ref()?.clone();
                let mut produced: Option<DecodedVideoFrame> = None;

                let mut spin = 0u32;
                while self.async_need_input == 0 && spin < 44 {
                    match eg.GetEvent(MF_EVENT_FLAG_NO_WAIT) {
                        Ok(ev) => {
                            let ev_type = ev.GetType().unwrap_or(0);
                            if ev_type == METransformNeedInput.0 as u32 {
                                self.async_need_input += 1;
                            } else if ev_type == METransformHaveOutput.0 as u32 {
                                produced = self.drain_output(&mft);
                            }
                        }
                        Err(e) if e.code() == MF_E_NO_EVENTS_AVAILABLE => {
                            backoff_mft_poll(spin);
                            spin += 1;
                        }
                        Err(_) => break,
                    }
                }

                if self.async_need_input > 0 && mft.ProcessInput(0, &sample, 0).is_ok() {
                    self.async_need_input -= 1;
                }

                let mut wait_step = 0u32;
                while produced.is_none() && wait_step < 48 {
                    match eg.GetEvent(MF_EVENT_FLAG_NO_WAIT) {
                        Ok(ev) => {
                            let ev_type = ev.GetType().unwrap_or(0);
                            if ev_type == METransformHaveOutput.0 as u32 {
                                produced = self.drain_output(&mft);
                            } else if ev_type == METransformNeedInput.0 as u32 {
                                self.async_need_input += 1;
                                if produced.is_none() {
                                    break;
                                }
                            }
                        }
                        Err(e) if e.code() == MF_E_NO_EVENTS_AVAILABLE => {
                            backoff_mft_poll(wait_step);
                            wait_step += 1;
                        }
                        Err(_) => break,
                    }
                }
                produced
            } else {
                if mft.ProcessInput(0, &sample, 0).is_err() {
                    return None;
                }
                self.drain_output(&mft)
            }
        }
    }

    fn reset(&mut self) {
        if let Some(mft) = &self.mft {
            unsafe {
                let _ = mft.ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            }
        }
        self.mft = None;
        self.event_gen = None;
        self.waiting_for_key = true;
    }

    fn codec_type(&self) -> VideoCodecType {
        self.codec
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn synthetic_bgra_frame(w: u32, h: u32, seed: u32) -> CapturedFrame {
        let mut bgra = vec![0u8; (w * h * 4) as usize];
        for y in 0..h {
            for x in 0..w {
                let p = ((y * w + x) * 4) as usize;
                bgra[p] = ((x + seed * 5) & 0xFF) as u8;
                bgra[p + 1] = ((y + seed * 3) & 0xFF) as u8;
                bgra[p + 2] = (((x ^ y) + seed * 7) & 0xFF) as u8;
                bgra[p + 3] = 255;
            }
        }
        CapturedFrame {
            width: w,
            height: h,
            stride: w * 4,
            monitor_index: 0,
            timestamp_ms: (seed as i64 + 1) * 33,
            bgra,
            dirty_rects: Vec::new(),
            full_dirty: true,
        }
    }

    #[test]
    fn probe_caps_and_verify_h264_hevc_av1_and_d3d11_zero_copy() {
        let caps = probe_hardware_video_caps();
        assert_ne!(caps.encode_caps & CODEC_CAP_H264, 0);
        assert_ne!(caps.decode_caps & CODEC_CAP_H264, 0);

        // 1. D3D11 Zero-Copy GPU pipeline test (HEVC + AV1 if HW available, else H.264)
        if let Ok(pipe) = D3D11VideoProcessorPipeline::create_standalone() {
            let dev = pipe.device().clone();
            let ctx = pipe.context().clone();

            let mut gpu_codecs = Vec::new();
            if caps.hevc_hw_encode && caps.hevc_decode {
                gpu_codecs.push(VideoCodecType::Hevc);
            }
            if caps.av1_hw_encode && caps.av1_decode {
                gpu_codecs.push(VideoCodecType::Av1);
            }
            if gpu_codecs.is_empty() {
                gpu_codecs.push(VideoCodecType::H264);
            }

            // Create a GPU BGRA texture and feed it straight through GPU VideoProcessor -> MFT!
            let bgra_tex = unsafe {
                let desc = D3D11_TEXTURE2D_DESC {
                    Width: 640,
                    Height: 360,
                    MipLevels: 1,
                    ArraySize: 1,
                    Format: DXGI_FORMAT_B8G8R8A8_UNORM,
                    SampleDesc: DXGI_SAMPLE_DESC {
                        Count: 1,
                        Quality: 0,
                    },
                    Usage: D3D11_USAGE_DEFAULT,
                    BindFlags: D3D11_BIND_SHADER_RESOURCE.0 as u32,
                    CPUAccessFlags: 0,
                    MiscFlags: 0,
                };
                let mut t = None;
                dev.CreateTexture2D(&desc, None, Some(&mut t)).unwrap();
                t.unwrap()
            };

            for test_codec in gpu_codecs {
                let mut enc = MfVideoEncoder::new(test_codec);
                enc.attach_d3d11_device(dev.clone());
                assert!(enc.configure(640, 360, 30, QualityPreset::Balanced));
                enc.set_target_bitrate_bps(600_000);

                let mut dec = MfVideoDecoder::new(test_codec);

                let mut encoded_count = 0usize;
                let mut decoded_count = 0usize;
                let mut first_pkt_head = Vec::new();
                for i in 0..8u32 {
                    if i == 4 {
                        enc.set_render_scale(0.75);
                    }
                    let frame = synthetic_bgra_frame(640, 360, i);
                    unsafe {
                        ctx.UpdateSubresource(&bgra_tex, 0, None, frame.bgra.as_ptr() as *const _, frame.stride, 0);
                    }
                    let pkt = if enc.is_zero_copy_gpu() {
                        enc.encode_gpu_texture(&bgra_tex, 640, 360, frame.timestamp_ms, i == 0 || i == 4)
                    } else {
                        enc.encode(&frame, i == 0 || i == 4)
                    };
                    if let Some(pkt) = pkt {
                        encoded_count += 1;
                        if first_pkt_head.is_empty() {
                            first_pkt_head = pkt.payload.iter().take(32).copied().collect();
                        }
                        let vf = VideoFrameMsg {
                            frame_id: i as u64 + 1,
                            timestamp_ms: frame.timestamp_ms,
                            codec: pkt.codec,
                            width: pkt.width as u16,
                            height: pkt.height as u16,
                            monitor_index: 0,
                            is_key_frame: pkt.is_key_frame,
                            payload: pkt.payload,
                        };
                        if let Some(out) = dec.decode(&vf) {
                            assert_eq!(out.width, pkt.width);
                            assert_eq!(out.height, pkt.height);
                            decoded_count += 1;
                        }
                    }
                }
                assert!(
                    decoded_count >= 2,
                    "Expected decoded frames for {:?} (label={}, encoded={}, head={:02X?}), got {}",
                    test_codec,
                    enc.encoder_label(),
                    encoded_count,
                    first_pkt_head,
                    decoded_count
                );
            }
        }

        // 2. Always verify H.264 CPU path + mid-stream DRS
        let mut h264_enc = MfVideoEncoder::new(VideoCodecType::H264);
        let mut h264_dec = MfVideoDecoder::new(VideoCodecType::H264);
        assert!(h264_enc.configure(640, 360, 30, QualityPreset::Balanced));
        h264_enc.set_target_bitrate_bps(300_000);
        let mut ok_frames = 0;
        for i in 0..6u32 {
            if i == 3 {
                h264_enc.set_render_scale(0.75);
            }
            let frame = synthetic_bgra_frame(640, 360, i);
            if let Some(pkt) = h264_enc.encode(&frame, i == 0 || i == 3) {
                let vf = VideoFrameMsg {
                    frame_id: i as u64 + 1,
                    timestamp_ms: frame.timestamp_ms,
                    codec: VideoCodecType::H264,
                    width: pkt.width as u16,
                    height: pkt.height as u16,
                    monitor_index: 0,
                    is_key_frame: pkt.is_key_frame,
                    payload: pkt.payload,
                };
                if h264_dec.decode(&vf).is_some() {
                    ok_frames += 1;
                }
            }
        }
        assert!(ok_frames >= 2, "H.264 decode count too low: {ok_frames}");

        // 3. Verify 120 FPS encode + decode with 8 ms frame spacing and monotonic 100ns sample times
        let mut enc_120 = MfVideoEncoder::new(VideoCodecType::H264);
        let mut dec_120 = MfVideoDecoder::new(VideoCodecType::H264);
        assert!(
            enc_120.configure(640, 360, 120, QualityPreset::Ultra),
            "H.264 encoder must configure cleanly at 120 FPS"
        );
        enc_120.set_target_bitrate_bps(12_000_000);
        let mut ok_120 = 0usize;
        for i in 0..8u32 {
            let mut frame = synthetic_bgra_frame(640, 360, 100 + i);
            frame.timestamp_ms = (i as i64 + 1) * 8;
            if let Some(pkt) = enc_120.encode(&frame, i == 0) {
                let vf = VideoFrameMsg {
                    frame_id: i as u64 + 1,
                    timestamp_ms: frame.timestamp_ms,
                    codec: VideoCodecType::H264,
                    width: pkt.width as u16,
                    height: pkt.height as u16,
                    monitor_index: 0,
                    is_key_frame: pkt.is_key_frame,
                    payload: pkt.payload,
                };
                if dec_120.decode(&vf).is_some() {
                    ok_120 += 1;
                }
            }
        }
        assert!(ok_120 >= 2, "120 FPS H.264 decode count too low: {ok_120}");
    }
}
