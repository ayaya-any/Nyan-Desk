//! Windows hardware/software Media Foundation H.264 codec and WASAPI audio capture/render.

pub mod mf_h264;
pub mod wasapi;

pub use mf_h264::{ensure_mf_initialized, MfH264Decoder, MfH264Encoder};
pub use wasapi::{
    WasapiAudioPlayer, WasapiLoopbackCapturer, FRAME_INTERLEAVED_SAMPLES, FRAME_SAMPLES_PER_CH,
    TARGET_CHANNELS, TARGET_SAMPLE_RATE,
};
