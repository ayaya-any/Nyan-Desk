//! Backward-compatible H.264 wrapper delegating to `mf_video::MfVideoEncoder` / `MfVideoDecoder`.

pub use crate::mf_video::ensure_mf_initialized;
use crate::mf_video::{MfVideoDecoder, MfVideoEncoder};
use nyan_codec::{CapturedFrame, DecodedVideoFrame, EncodedVideoPacket, VideoDecoder, VideoEncoder};
use nyan_wire::{QualityPreset, VideoCodecType, VideoFrameMsg};

pub struct MfH264Encoder(MfVideoEncoder);

impl Default for MfH264Encoder {
    fn default() -> Self {
        Self::new()
    }
}

impl MfH264Encoder {
    pub fn new() -> Self {
        Self(MfVideoEncoder::new(VideoCodecType::H264))
    }

    pub fn is_hardware(&self) -> bool {
        self.0.is_hardware()
    }

    pub fn encoder_label(&self) -> &str {
        self.0.encoder_label()
    }
}

impl VideoEncoder for MfH264Encoder {
    fn configure(&mut self, width: u32, height: u32, fps: u8, quality: QualityPreset) -> bool {
        self.0.configure(width, height, fps, quality)
    }

    fn encode(
        &mut self,
        frame: &CapturedFrame,
        force_key_frame: bool,
    ) -> Option<EncodedVideoPacket> {
        self.0.encode(frame, force_key_frame)
    }

    fn set_target_bitrate_bps(&mut self, bps: u32) {
        self.0.set_target_bitrate_bps(bps);
    }

    fn set_render_scale(&mut self, scale: f32) {
        self.0.set_render_scale(scale);
    }

    fn set_dynamic_quality(&mut self, quality_level: u8) {
        self.0.set_dynamic_quality(quality_level);
    }

    fn reset(&mut self) {
        self.0.reset();
    }

    fn codec_type(&self) -> VideoCodecType {
        VideoCodecType::H264
    }
}

pub struct MfH264Decoder(MfVideoDecoder);

impl Default for MfH264Decoder {
    fn default() -> Self {
        Self::new()
    }
}

impl MfH264Decoder {
    pub fn new() -> Self {
        Self(MfVideoDecoder::new(VideoCodecType::H264))
    }
}

impl VideoDecoder for MfH264Decoder {
    fn decode(&mut self, frame: &VideoFrameMsg) -> Option<DecodedVideoFrame> {
        self.0.decode(frame)
    }

    fn reset(&mut self) {
        self.0.reset();
    }

    fn codec_type(&self) -> VideoCodecType {
        VideoCodecType::H264
    }
}
