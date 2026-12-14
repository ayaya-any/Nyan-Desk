//! DXGI Desktop Duplication capturer with dirty-rect forwarding and hardware pointer compositing.

use crate::CaptureOutcome;
use nyan_codec::{CapturedFrame, PixelRect};
use nyan_wire::MonitorInfo;
use windows::core::Interface;
use windows::Win32::Foundation::RECT;
use windows::Win32::Graphics::Direct3D::{D3D_DRIVER_TYPE_UNKNOWN, D3D_FEATURE_LEVEL_11_0};
use windows::Win32::Graphics::Direct3D11::{
    D3D11CreateDevice, ID3D11Device, ID3D11DeviceContext, ID3D11Texture2D,
    D3D11_CPU_ACCESS_READ, D3D11_CREATE_DEVICE_BGRA_SUPPORT, D3D11_MAPPED_SUBRESOURCE,
    D3D11_MAP_READ, D3D11_SDK_VERSION, D3D11_TEXTURE2D_DESC, D3D11_USAGE_STAGING,
};
use windows::Win32::Graphics::Dxgi::Common::{DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_SAMPLE_DESC};
use windows::Win32::Graphics::Dxgi::{
    CreateDXGIFactory1, IDXGIAdapter1, IDXGIFactory1, IDXGIOutput1, IDXGIOutputDuplication,
    DXGI_ERROR_ACCESS_LOST, DXGI_ERROR_WAIT_TIMEOUT, DXGI_OUTDUPL_FRAME_INFO,
    DXGI_OUTDUPL_MOVE_RECT, DXGI_OUTDUPL_POINTER_SHAPE_INFO, DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR,
    DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR, DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME,
};

pub struct DxgiCapturer {
    device: ID3D11Device,
    context: ID3D11DeviceContext,
    duplication: IDXGIOutputDuplication,
    staging: Option<ID3D11Texture2D>,
    monitor: MonitorInfo,
    width: u32,
    height: u32,
    base_bgra: Vec<u8>,
    has_base_frame: bool,

    // Hardware cursor state
    cursor_shape: Vec<u8>,
    cursor_info: DXGI_OUTDUPL_POINTER_SHAPE_INFO,
    cursor_visible: bool,
    cursor_x: i32,
    cursor_y: i32,
    prev_cursor_rect: Option<PixelRect>,
}

// DXGI interfaces live on the dedicated host capture thread.
unsafe impl Send for DxgiCapturer {}

impl DxgiCapturer {
    pub fn open(monitor: &MonitorInfo) -> Result<Self, String> {
        unsafe {
            let factory: IDXGIFactory1 =
                CreateDXGIFactory1().map_err(|e| format!("CreateDXGIFactory1 failed: {e}"))?;

            let mut adapter_idx = 0u32;
            while let Ok(adapter) = factory.EnumAdapters1(adapter_idx) {
                adapter_idx += 1;
                let mut output_idx = 0u32;
                while let Ok(output) = adapter.EnumOutputs(output_idx) {
                    output_idx += 1;
                    let Ok(desc) = output.GetDesc() else {
                        continue;
                    };
                    let r = desc.DesktopCoordinates;
                    let ow = (r.right - r.left).max(1);
                    let oh = (r.bottom - r.top).max(1);
                    let matches =
                        r.left == monitor.x && r.top == monitor.y && ow == monitor.width && oh == monitor.height;
                    if !matches {
                        continue;
                    }

                    let (device, context) = create_d3d_device(&adapter)?;
                    let output1: IDXGIOutput1 = output
                        .cast()
                        .map_err(|e| format!("IDXGIOutput1 cast failed: {e}"))?;
                    let duplication = output1
                        .DuplicateOutput(&device)
                        .map_err(|e| format!("DuplicateOutput failed: {e}"))?;

                    return Ok(Self {
                        device,
                        context,
                        duplication,
                        staging: None,
                        monitor: monitor.clone(),
                        width: ow as u32,
                        height: oh as u32,
                        base_bgra: Vec::new(),
                        has_base_frame: false,
                        cursor_shape: Vec::new(),
                        cursor_info: std::mem::zeroed(),
                        cursor_visible: false,
                        cursor_x: 0,
                        cursor_y: 0,
                        prev_cursor_rect: None,
                    });
                }
            }
            Err("未找到匹配该显示器的 DXGI Output".to_string())
        }
    }

    pub fn capture(&mut self, timeout_ms: u32, timestamp_ms: i64) -> CaptureOutcome {
        unsafe {
            let mut frame_info = DXGI_OUTDUPL_FRAME_INFO::default();
            let mut resource = None;
            let hr = self
                .duplication
                .AcquireNextFrame(timeout_ms, &mut frame_info, &mut resource);

            if let Err(err) = hr {
                let code = err.code();
                if code == DXGI_ERROR_WAIT_TIMEOUT {
                    return CaptureOutcome::Unchanged;
                }
                if code == DXGI_ERROR_ACCESS_LOST {
                    return CaptureOutcome::Lost("DXGI_ERROR_ACCESS_LOST".to_string());
                }
                return CaptureOutcome::Lost(format!("AcquireNextFrame failed: {err}"));
            }

            let desktop_updated = frame_info.LastPresentTime != 0 || !self.has_base_frame;
            let pointer_updated = frame_info.LastMouseUpdateTime != 0;

            let mut dirty_rects: Vec<PixelRect> = Vec::new();
            let mut full_dirty = !self.has_base_frame;

            // 1. Update cursor position & shape if changed.
            if pointer_updated {
                self.cursor_visible = frame_info.PointerPosition.Visible.as_bool();
                self.cursor_x = frame_info.PointerPosition.Position.x;
                self.cursor_y = frame_info.PointerPosition.Position.y;

                if frame_info.PointerShapeBufferSize > 0 {
                    let needed = frame_info.PointerShapeBufferSize as usize;
                    if self.cursor_shape.len() < needed {
                        self.cursor_shape.resize(needed, 0);
                    }
                    let mut req_size = 0u32;
                    let mut shape_info = DXGI_OUTDUPL_POINTER_SHAPE_INFO::default();
                    if self
                        .duplication
                        .GetFramePointerShape(
                            self.cursor_shape.len() as u32,
                            self.cursor_shape.as_mut_ptr() as *mut _,
                            &mut req_size,
                            &mut shape_info,
                        )
                        .is_ok()
                    {
                        self.cursor_info = shape_info;
                    }
                }
            }

            // 2. Copy updated desktop pixels into our persistent base_bgra buffer.
            if desktop_updated {
                // Gather dirty & move rects for TileDelta optimization.
                if frame_info.TotalMetadataBufferSize > 0 && self.has_base_frame {
                    let mut move_buf = vec![DXGI_OUTDUPL_MOVE_RECT::default(); 64];
                    let mut move_bytes = 0u32;
                    if self
                        .duplication
                        .GetFrameMoveRects(
                            (move_buf.len() * std::mem::size_of::<DXGI_OUTDUPL_MOVE_RECT>()) as u32,
                            move_buf.as_mut_ptr(),
                            &mut move_bytes,
                        )
                        .is_ok()
                    {
                        let count =
                            move_bytes as usize / std::mem::size_of::<DXGI_OUTDUPL_MOVE_RECT>();
                        for mv in &move_buf[..count.min(move_buf.len())] {
                            if let Some(r) = clamp_rect(mv.DestinationRect, self.width, self.height)
                            {
                                dirty_rects.push(r);
                            }
                        }
                    }

                    let mut dirty_buf = vec![RECT::default(); 128];
                    let mut dirty_bytes = 0u32;
                    if self
                        .duplication
                        .GetFrameDirtyRects(
                            (dirty_buf.len() * std::mem::size_of::<RECT>()) as u32,
                            dirty_buf.as_mut_ptr(),
                            &mut dirty_bytes,
                        )
                        .is_ok()
                    {
                        let count = dirty_bytes as usize / std::mem::size_of::<RECT>();
                        for &dr in &dirty_buf[..count.min(dirty_buf.len())] {
                            if let Some(r) = clamp_rect(dr, self.width, self.height) {
                                dirty_rects.push(r);
                            }
                        }
                    }
                } else {
                    full_dirty = true;
                }

                if let Some(res) = resource {
                    if let Ok(tex) = res.cast::<ID3D11Texture2D>() {
                        let mut desc = D3D11_TEXTURE2D_DESC::default();
                        tex.GetDesc(&mut desc);
                        let w = desc.Width;
                        let h = desc.Height;
                        if w != self.width || h != self.height || self.staging.is_none() {
                            self.width = w;
                            self.height = h;
                            self.staging = create_staging_texture(&self.device, w, h).ok();
                            self.base_bgra.resize((w * h * 4) as usize, 0);
                            full_dirty = true;
                        }

                        if let Some(staging) = &self.staging {
                            self.context.CopyResource(staging, &tex);
                            let mut mapped = D3D11_MAPPED_SUBRESOURCE::default();
                            if self
                                .context
                                .Map(staging, 0, D3D11_MAP_READ, 0, Some(&mut mapped))
                                .is_ok()
                            {
                                let dst_stride = (w * 4) as usize;
                                let src_stride = mapped.RowPitch as usize;
                                let src_base = mapped.pData as *const u8;
                                if self.base_bgra.len() != dst_stride * h as usize {
                                    self.base_bgra.resize(dst_stride * h as usize, 0);
                                }
                                if src_stride == dst_stride {
                                    std::ptr::copy_nonoverlapping(
                                        src_base,
                                        self.base_bgra.as_mut_ptr(),
                                        dst_stride * h as usize,
                                    );
                                } else {
                                    for row in 0..h as usize {
                                        std::ptr::copy_nonoverlapping(
                                            src_base.add(row * src_stride),
                                            self.base_bgra.as_mut_ptr().add(row * dst_stride),
                                            dst_stride,
                                        );
                                    }
                                }
                                self.context.Unmap(staging, 0);
                                self.has_base_frame = true;
                            }
                        }
                    }
                }
            }

            let _ = self.duplication.ReleaseFrame();

            if !self.has_base_frame || (!desktop_updated && !pointer_updated) {
                return CaptureOutcome::Unchanged;
            }

            // Always include previous cursor rect so cursor movement erases cleanly in TileDelta.
            if let Some(prev_r) = self.prev_cursor_rect.take() {
                dirty_rects.push(prev_r);
            }

            // Produce output BGRA frame and composite hardware cursor on top.
            let mut out_bgra = self.base_bgra.clone();
            if self.cursor_visible && !self.cursor_shape.is_empty() && self.cursor_info.Width > 0 {
                if let Some(cur_rect) = self.composite_cursor(&mut out_bgra) {
                    dirty_rects.push(cur_rect);
                    self.prev_cursor_rect = Some(cur_rect);
                }
            }

            if dirty_rects.is_empty() {
                full_dirty = true;
            }

            CaptureOutcome::Frame(CapturedFrame {
                width: self.width,
                height: self.height,
                stride: self.width * 4,
                monitor_index: self.monitor.index,
                timestamp_ms,
                bgra: out_bgra,
                dirty_rects,
                full_dirty,
            })
        }
    }

    fn composite_cursor(&self, bgra: &mut [u8]) -> Option<PixelRect> {
        let cw = self.cursor_info.Width as i32;
        let shape_type = self.cursor_info.Type;
        let ch = if shape_type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME.0 as u32 {
            (self.cursor_info.Height / 2) as i32
        } else {
            self.cursor_info.Height as i32
        };
        if cw <= 0 || ch <= 0 {
            return None;
        }

        let pitch = self.cursor_info.Pitch as usize;
        let frame_w = self.width as i32;
        let frame_h = self.height as i32;
        let stride = (self.width * 4) as usize;

        let x0 = self.cursor_x.max(0);
        let y0 = self.cursor_y.max(0);
        let x1 = (self.cursor_x + cw).min(frame_w);
        let y1 = (self.cursor_y + ch).min(frame_h);
        if x1 <= x0 || y1 <= y0 {
            return None;
        }

        if shape_type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR.0 as u32 {
            for y in y0..y1 {
                let sy = (y - self.cursor_y) as usize;
                for x in x0..x1 {
                    let sx = (x - self.cursor_x) as usize;
                    let src_idx = sy * pitch + sx * 4;
                    if src_idx + 4 > self.cursor_shape.len() {
                        continue;
                    }
                    let sb = self.cursor_shape[src_idx] as u32;
                    let sg = self.cursor_shape[src_idx + 1] as u32;
                    let sr = self.cursor_shape[src_idx + 2] as u32;
                    let sa = self.cursor_shape[src_idx + 3] as u32;
                    if sa == 0 {
                        continue;
                    }
                    let dst_idx = (y as usize) * stride + (x as usize) * 4;
                    if sa == 255 {
                        bgra[dst_idx] = sb as u8;
                        bgra[dst_idx + 1] = sg as u8;
                        bgra[dst_idx + 2] = sr as u8;
                        bgra[dst_idx + 3] = 255;
                    } else {
                        let inv = 255 - sa;
                        bgra[dst_idx] = ((sb * sa + bgra[dst_idx] as u32 * inv) / 255) as u8;
                        bgra[dst_idx + 1] =
                            ((sg * sa + bgra[dst_idx + 1] as u32 * inv) / 255) as u8;
                        bgra[dst_idx + 2] =
                            ((sr * sa + bgra[dst_idx + 2] as u32 * inv) / 255) as u8;
                        bgra[dst_idx + 3] = 255;
                    }
                }
            }
        } else if shape_type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR.0 as u32 {
            for y in y0..y1 {
                let sy = (y - self.cursor_y) as usize;
                for x in x0..x1 {
                    let sx = (x - self.cursor_x) as usize;
                    let src_idx = sy * pitch + sx * 4;
                    if src_idx + 4 > self.cursor_shape.len() {
                        continue;
                    }
                    let sb = self.cursor_shape[src_idx];
                    let sg = self.cursor_shape[src_idx + 1];
                    let sr = self.cursor_shape[src_idx + 2];
                    let mask = self.cursor_shape[src_idx + 3];
                    let dst_idx = (y as usize) * stride + (x as usize) * 4;
                    if mask == 0 {
                        bgra[dst_idx] = sb;
                        bgra[dst_idx + 1] = sg;
                        bgra[dst_idx + 2] = sr;
                        bgra[dst_idx + 3] = 255;
                    } else {
                        bgra[dst_idx] ^= sb;
                        bgra[dst_idx + 1] ^= sg;
                        bgra[dst_idx + 2] ^= sr;
                    }
                }
            }
        } else if shape_type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME.0 as u32 {
            let xor_offset = (ch as usize) * pitch;
            for y in y0..y1 {
                let sy = (y - self.cursor_y) as usize;
                for x in x0..x1 {
                    let sx = (x - self.cursor_x) as usize;
                    let byte_idx = sy * pitch + (sx / 8);
                    let bit = 0x80u8 >> (sx & 7);
                    if xor_offset + byte_idx >= self.cursor_shape.len() {
                        continue;
                    }
                    let and_bit = (self.cursor_shape[byte_idx] & bit) != 0;
                    let xor_bit = (self.cursor_shape[xor_offset + byte_idx] & bit) != 0;
                    let dst_idx = (y as usize) * stride + (x as usize) * 4;
                    match (and_bit, xor_bit) {
                        (false, false) => {
                            bgra[dst_idx] = 0;
                            bgra[dst_idx + 1] = 0;
                            bgra[dst_idx + 2] = 0;
                        }
                        (false, true) => {
                            bgra[dst_idx] = 255;
                            bgra[dst_idx + 1] = 255;
                            bgra[dst_idx + 2] = 255;
                        }
                        (true, true) => {
                            bgra[dst_idx] ^= 255;
                            bgra[dst_idx + 1] ^= 255;
                            bgra[dst_idx + 2] ^= 255;
                        }
                        (true, false) => {}
                    }
                }
            }
        }

        Some(PixelRect::new(
            x0 as u32,
            y0 as u32,
            (x1 - x0) as u32,
            (y1 - y0) as u32,
        ))
    }
}

unsafe fn create_d3d_device(
    adapter: &IDXGIAdapter1,
) -> Result<(ID3D11Device, ID3D11DeviceContext), String> {
    let levels = [D3D_FEATURE_LEVEL_11_0];
    let mut device: Option<ID3D11Device> = None;
    let mut context: Option<ID3D11DeviceContext> = None;
    D3D11CreateDevice(
        adapter,
        D3D_DRIVER_TYPE_UNKNOWN,
        Default::default(),
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        Some(&levels),
        D3D11_SDK_VERSION,
        Some(&mut device),
        None,
        Some(&mut context),
    )
    .map_err(|e| format!("D3D11CreateDevice failed: {e}"))?;
    Ok((
        device.ok_or("null D3D11 device")?,
        context.ok_or("null D3D11 context")?,
    ))
}

unsafe fn create_staging_texture(
    device: &ID3D11Device,
    width: u32,
    height: u32,
) -> Result<ID3D11Texture2D, String> {
    let desc = D3D11_TEXTURE2D_DESC {
        Width: width,
        Height: height,
        MipLevels: 1,
        ArraySize: 1,
        Format: DXGI_FORMAT_B8G8R8A8_UNORM,
        SampleDesc: DXGI_SAMPLE_DESC {
            Count: 1,
            Quality: 0,
        },
        Usage: D3D11_USAGE_STAGING,
        BindFlags: 0,
        CPUAccessFlags: D3D11_CPU_ACCESS_READ.0 as u32,
        MiscFlags: 0,
    };
    let mut tex = None;
    device
        .CreateTexture2D(&desc, None, Some(&mut tex))
        .map_err(|e| format!("CreateTexture2D staging failed: {e}"))?;
    tex.ok_or_else(|| "null staging texture".to_string())
}

fn clamp_rect(r: RECT, width: u32, height: u32) -> Option<PixelRect> {
    let x0 = r.left.clamp(0, width as i32) as u32;
    let y0 = r.top.clamp(0, height as i32) as u32;
    let x1 = r.right.clamp(0, width as i32) as u32;
    let y1 = r.bottom.clamp(0, height as i32) as u32;
    if x1 > x0 && y1 > y0 {
        Some(PixelRect::new(x0, y0, x1 - x0, y1 - y0))
    } else {
        None
    }
}
