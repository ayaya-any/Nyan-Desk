//! High-FPS GPU video surface powered by GPUI Fast's native D3D11 `DynamicTexture`.
//!
//! Zero sprite-atlas churn, native BGRA8 upload with partial dirty-rectangle sub-region updates
//! for Tile-Delta frames and full-frame updates for H.264 frames.

use gpui_kit::{
    point, px, size, App, Bounds, DevicePixels, Element, ElementId, GlobalElementId,
    InspectorElementId, LayoutId, Pixels, Style, Window,
};
use nyan_session::RemoteClientSession;
use parking_lot::Mutex;
use std::sync::Arc;

/// Retained GPU texture & video coordinate geometry shared between `RemoteCanvasElement` and pointer handlers.
#[derive(Default)]
pub struct RemoteCanvasState {
    texture: Option<gpui_kit::DynamicTexture>,
    tex_width: u32,
    tex_height: u32,
    last_uploaded_seq: u64,
    last_video_bounds: Bounds<Pixels>,
    rect_scratch: Vec<u8>,
}

impl RemoteCanvasState {
    /// Converts a window-space pointer position into normalized `[0.0, 1.0]` remote monitor coordinates.
    pub fn window_pos_to_norm(&self, pos: gpui_kit::Point<Pixels>) -> Option<(f64, f64)> {
        let b = self.last_video_bounds;
        let w = f32::from(b.size.width);
        let h = f32::from(b.size.height);
        if w <= 1.0 || h <= 1.0 {
            return None;
        }
        let nx = ((f32::from(pos.x) - f32::from(b.origin.x)) / w).clamp(0.0, 1.0) as f64;
        let ny = ((f32::from(pos.y) - f32::from(b.origin.y)) / h).clamp(0.0, 1.0) as f64;
        Some((nx, ny))
    }

    pub fn release_texture(&mut self) {
        if let Some(tex) = self.texture.take() {
            tex.remove();
        }
        self.tex_width = 0;
        self.tex_height = 0;
        self.last_uploaded_seq = 0;
    }
}

impl Drop for RemoteCanvasState {
    fn drop(&mut self) {
        self.release_texture();
    }
}

/// Custom GPUI Element that uploads BGRA frames directly into a D3D11 `DynamicTexture`
/// and paints them with aspect-preserving fit-to-window or 1:1 original scaling.
pub struct RemoteCanvasElement {
    session: RemoteClientSession,
    state: Arc<Mutex<RemoteCanvasState>>,
    fit_to_window: bool,
}

impl RemoteCanvasElement {
    pub fn new(
        session: RemoteClientSession,
        state: Arc<Mutex<RemoteCanvasState>>,
        fit_to_window: bool,
    ) -> Self {
        Self {
            session,
            state,
            fit_to_window,
        }
    }
}

impl Element for RemoteCanvasElement {
    type RequestLayoutState = ();
    type PrepaintState = ();

    fn id(&self) -> Option<ElementId> {
        Some(ElementId::Name("remote-video-canvas".into()))
    }

    fn source_location(&self) -> Option<&'static core::panic::Location<'static>> {
        None
    }

    fn request_layout(
        &mut self,
        _id: Option<&GlobalElementId>,
        _inspector_id: Option<&InspectorElementId>,
        window: &mut Window,
        cx: &mut App,
    ) -> (LayoutId, Self::RequestLayoutState) {
        let mut style = Style::default();
        style.size.width = gpui_kit::relative(1.0).into();
        style.size.height = gpui_kit::relative(1.0).into();
        (window.request_layout(style, [], cx), ())
    }

    fn prepaint(
        &mut self,
        _id: Option<&GlobalElementId>,
        _inspector_id: Option<&InspectorElementId>,
        _bounds: Bounds<Pixels>,
        _request_layout: &mut Self::RequestLayoutState,
        _window: &mut Window,
        _cx: &mut App,
    ) -> Self::PrepaintState {
    }

    fn paint(
        &mut self,
        _id: Option<&GlobalElementId>,
        _inspector_id: Option<&InspectorElementId>,
        bounds: Bounds<Pixels>,
        _request_layout: &mut Self::RequestLayoutState,
        _prepaint: &mut Self::PrepaintState,
        window: &mut Window,
        _cx: &mut App,
    ) {
        let mut st = self.state.lock();

        // Sync GPU DynamicTexture with latest decoded BGRA frame (supports partial dirty rect uploads!)
        let latest_seq = self.session.frame_seq();
        if latest_seq > 0 && latest_seq != st.last_uploaded_seq {
            self.session.with_latest_frame(|frame| {
                if frame.width == 0 || frame.height == 0 || frame.bgra.is_empty() {
                    return;
                }
                let stride = frame.width * 4;
                let expected_len = (frame.width as usize) * (frame.height as usize) * 4;
                if frame.bgra.len() < expected_len {
                    return;
                }

                let size_changed =
                    st.texture.is_none() || st.tex_width != frame.width || st.tex_height != frame.height;

                if size_changed {
                    if let Some(old) = st.texture.take() {
                        window.remove_dynamic_texture(old);
                    }
                    let tex_size = size(
                        DevicePixels(frame.width as i32),
                        DevicePixels(frame.height as i32),
                    );
                    if let Ok(tex) = window.create_dynamic_texture(tex_size, &frame.bgra, stride) {
                        st.texture = Some(tex);
                        st.tex_width = frame.width;
                        st.tex_height = frame.height;
                        st.last_uploaded_seq = frame.seq;
                    }
                } else if let Some(tex) = st.texture {
                    // Use partial sub-region GPU uploads ONLY when no intermediate delta frame was skipped
                    let use_partial = !frame.full_frame
                        && frame.seq == st.last_uploaded_seq.saturating_add(1)
                        && !frame.dirty_rects.is_empty()
                        && frame.dirty_rects.len() <= 24;
                    if use_partial {
                        let full_stride = (frame.width * 4) as usize;
                        for r in &frame.dirty_rects {
                            if r.width == 0
                                || r.height == 0
                                || r.right() > frame.width
                                || r.bottom() > frame.height
                            {
                                continue;
                            }
                            let row_bytes = (r.width * 4) as usize;
                            let need = row_bytes * (r.height as usize);
                            st.rect_scratch.resize(need, 0);
                            for row in 0..r.height as usize {
                                let src_off = ((r.y as usize + row) * full_stride)
                                    + (r.x as usize * 4);
                                let dst_off = row * row_bytes;
                                st.rect_scratch[dst_off..dst_off + row_bytes]
                                    .copy_from_slice(&frame.bgra[src_off..src_off + row_bytes]);
                            }
                            let sub_bounds = Bounds {
                                origin: point(
                                    DevicePixels(r.x as i32),
                                    DevicePixels(r.y as i32),
                                ),
                                size: size(
                                    DevicePixels(r.width as i32),
                                    DevicePixels(r.height as i32),
                                ),
                            };
                            let _ = window.update_dynamic_texture(
                                tex,
                                sub_bounds,
                                &st.rect_scratch[..need],
                                row_bytes as u32,
                            );
                        }
                        st.last_uploaded_seq = frame.seq;
                    } else {
                        let full_bounds = Bounds {
                            origin: point(DevicePixels(0), DevicePixels(0)),
                            size: size(
                                DevicePixels(frame.width as i32),
                                DevicePixels(frame.height as i32),
                            ),
                        };
                        if window
                            .update_dynamic_texture(tex, full_bounds, &frame.bgra, stride)
                            .is_ok()
                        {
                            st.last_uploaded_seq = frame.seq;
                        }
                    }
                }
            });
        }

        if let Some(tex) = st.texture {
            let avail_w = f32::from(bounds.size.width).max(1.0);
            let avail_h = f32::from(bounds.size.height).max(1.0);
            let fw = st.tex_width.max(1) as f32;
            let fh = st.tex_height.max(1) as f32;

            let (draw_w, draw_h) = if self.fit_to_window {
                let scale = (avail_w / fw).min(avail_h / fh);
                (fw * scale, fh * scale)
            } else {
                let dpr = window.scale_factor().max(1.0);
                (fw / dpr, fh / dpr)
            };

            let off_x = f32::from(bounds.origin.x) + (avail_w - draw_w) * 0.5;
            let off_y = f32::from(bounds.origin.y) + (avail_h - draw_h) * 0.5;
            let dest_bounds = Bounds {
                origin: point(px(off_x), px(off_y)),
                size: size(px(draw_w), px(draw_h)),
            };
            st.last_video_bounds = dest_bounds;
            let _ = window.paint_dynamic_texture(dest_bounds, tex);
        }
    }
}
