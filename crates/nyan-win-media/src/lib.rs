//! Windows hardware/software Media Foundation multi-codec engine (H.264, H.265/HEVC, AV1)
//! with Stage 3 D3D11 zero-copy GPU pipeline, Intra Refresh, and WASAPI loopback audio.

pub mod d3d11_pipeline;
pub mod mf_h264;
pub mod mf_video;
pub mod wasapi;

pub use d3d11_pipeline::{D3D11VideoProcessorPipeline, GpuOutputPixelFormat};
pub use mf_h264::{MfH264Decoder, MfH264Encoder};
pub use mf_video::{
    ensure_mf_initialized, probe_hardware_video_caps, HardwareVideoCaps, MfVideoDecoder,
    MfVideoEncoder,
};
pub use wasapi::{
    WasapiAudioPlayer, WasapiLoopbackCapturer, FRAME_INTERLEAVED_SAMPLES, FRAME_SAMPLES_PER_CH,
    TARGET_CHANNELS, TARGET_SAMPLE_RATE,
};
