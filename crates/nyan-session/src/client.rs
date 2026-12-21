//! Controller client session (`RemoteClientSession`) supporting Direct TCP, P2P UDP, and TCP Relay.
//!
//! Low-latency client features:
//! - Dedicated decode worker (`MfH264Decoder` / `TileDeltaDecoder`) publishing latest BGRA frame
//!   + dirty sub-rectangles into `LatestFrameBuffer` for zero-churn GPUI `DynamicTexture` upload.
//! - Sends 200ms `NetworkFeedback (0x0107)` telemetry + 1000ms `Ping` so Host ABR has exact
//!   in-flight, goodput, OWD, and decode-time feedback.
//! - Decodes Opus (with PLC on lost sequence numbers) or IMA-ADPCM into bounded-latency WASAPI player.
//! - Bidirectional clipboard & `FileTransferManager` with progress notifications.

use crate::rendezvous::{HotUpgradeTransport, OutgoingRendezvousTransport, RendezvousClient};
use crate::settings::{AppSettings, TofuCheckResult};
use nyan_codec::{
    decode_ima_adpcm_stereo, OpusStereoDecoder, PixelRect, TileDeltaDecoder, VideoDecoder,
};
use nyan_crypto::{
    build_identity_challenge_message, compute_auth_proof, derive_session_keys,
    hash_password, hash_same_account_token, hash_temp_password, random_bytes,
    verify_ecdsa_p256_challenge, Aes256GcmCipher, EcdhKeyPair,
};
use nyan_transport::{
    perform_path_upgrade_handshake_tcp, perform_path_upgrade_handshake_udp, FileTransferManager,
    NetworkQualityGrade, SecureConnection, SecureReader, SecureWriter, TransferProgress,
};
use nyan_win_input::ClipboardBridge;
use nyan_win_media::{probe_hardware_video_caps, MfVideoDecoder, WasapiAudioPlayer};
use nyan_wire::{
    deserialize_audio_frame, deserialize_auth_result, deserialize_codec_capabilities,
    deserialize_file_list_response, deserialize_file_mkdir_response, deserialize_monitor_list,
    deserialize_ping_payload, deserialize_video_frame, serialize_client_hello,
    serialize_codec_capabilities, serialize_file_list_request, serialize_file_mkdir_request,
    serialize_key_event, serialize_mouse_event, serialize_network_feedback,
    serialize_ping_payload, serialize_session_config, serialize_special_action,
    serialize_switch_monitor, AudioCodecType, ClientHelloMsg, CodecCapabilitiesMsg,
    DynamicQualityMode, FileListResponseMsg, KeyEventMsg, MonitorInfo, MouseEventMsg, MsgType,
    NetworkFeedbackMsg, SessionConfigMsg, SessionPermissions, SpecialKeyAction, VideoCodecType,
    VideoFrameMsg, CODEC_CAP_FLAG_AUTO_SELECT, CODEC_CAP_FLAG_ENABLE_HYBRID_STILL,
    CODEC_CAP_FLAG_ENABLE_UDP_FEC, CODEC_CAP_FLAG_PREFER_444, CODEC_CAP_HYBRID_STILL,
    CODEC_CAP_UDP_MEDIA_DATAGRAM, FEEDBACK_FLAG_DECODER_SLOW, FEEDBACK_FLAG_NEED_KEYFRAME,
    PROTOCOL_VERSION,
};
use parking_lot::{Mutex, RwLock};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};
use tokio::net::TcpStream;
use tokio::sync::mpsc;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ConnectionTarget {
    DirectTcp { host: String, port: u16 },
    DeviceId { device_id: String, prefer_p2p: bool },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ClientConnectionState {
    Connecting(String),
    Authenticating,
    Connected,
    Disconnected(String),
}

#[derive(Debug, Clone)]
pub struct ClientTelemetrySnapshot {
    pub state: ClientConnectionState,
    pub peer_name: String,
    pub peer_device_id: String,
    pub transport_label: String,
    pub active_codec: VideoCodecType,
    pub still_frame_active: bool,
    pub udp_fec_active: bool,
    pub fec_recovered_frames: u64,
    pub peer_encode_caps: u16,
    pub auto_select_codec: bool,
    pub hybrid_still_enabled: bool,
    pub prefer_hevc_444: bool,
    pub udp_fec_enabled: bool,
    pub dynamic_quality_mode: DynamicQualityMode,
    pub render_scale_pct: u8,
    pub network_grade: NetworkQualityGrade,
    pub fps: f32,
    pub rtt_ms: u32,
    pub recv_mbps: f32,
    pub frame_width: u32,
    pub frame_height: u32,
    pub decode_time_ms: u16,
    pub bytes_sent: u64,
    pub bytes_received: u64,
    pub monitors: Vec<MonitorInfo>,
    pub active_monitor: i32,
    pub permissions: SessionPermissions,
    pub muted: bool,
    pub config: SessionConfigMsg,
}

impl Default for ClientTelemetrySnapshot {
    fn default() -> Self {
        Self {
            state: ClientConnectionState::Connecting("正在建立连接...".to_string()),
            peer_name: String::new(),
            peer_device_id: String::new(),
            transport_label: String::new(),
            active_codec: VideoCodecType::H264,
            still_frame_active: false,
            udp_fec_active: false,
            fec_recovered_frames: 0,
            peer_encode_caps: 0,
            auto_select_codec: true,
            hybrid_still_enabled: true,
            prefer_hevc_444: false,
            udp_fec_enabled: true,
            dynamic_quality_mode: DynamicQualityMode::Balanced,
            render_scale_pct: 100,
            network_grade: NetworkQualityGrade::Excellent,
            fps: 0.0,
            rtt_ms: 0,
            recv_mbps: 0.0,
            frame_width: 0,
            frame_height: 0,
            decode_time_ms: 0,
            bytes_sent: 0,
            bytes_received: 0,
            monitors: Vec::new(),
            active_monitor: 0,
            permissions: SessionPermissions::default(),
            muted: false,
            config: SessionConfigMsg::default(),
        }
    }
}

/// Latest decoded BGRA frame shared between the decode thread and GPUI `RemoteCanvas`.
#[derive(Debug, Clone, Default)]
pub struct LatestFrameData {
    pub seq: u64,
    pub width: u32,
    pub height: u32,
    pub bgra: Vec<u8>,
    pub dirty_rects: Vec<PixelRect>,
    pub full_frame: bool,
}

#[derive(Debug, Clone)]
pub enum FileUiEvent {
    RemoteList(FileListResponseMsg),
    RemoteMkdirResult { ok: bool, error: String },
    Progress(TransferProgress),
}

enum ClientCmd {
    Mouse(MouseEventMsg),
    Key(KeyEventMsg),
    Special(SpecialKeyAction),
    UpdateConfig(SessionConfigMsg),
    UpdateCapabilities {
        auto_select: bool,
        hybrid_still: bool,
        prefer_444: bool,
        udp_fec: bool,
        dynamic_quality_mode: DynamicQualityMode,
    },
    SwitchMonitor(i32),
    RequestKeyframe,
    SetMuted(bool),
    RequestRemoteList(String),
    RequestRemoteMkdir { parent: String, name: String },
    StartUpload { local_path: PathBuf, remote_dir: String },
    StartDownload { remote_path: String, local_save_path: PathBuf },
    CancelTransfer(u32),
    Disconnect,
}

#[derive(Clone)]
pub struct RemoteClientSession {
    cmd_tx: mpsc::UnboundedSender<ClientCmd>,
    telemetry: Arc<RwLock<ClientTelemetrySnapshot>>,
    latest_frame: Arc<Mutex<LatestFrameData>>,
    frame_seq: Arc<AtomicU64>,
    file_events: Arc<Mutex<Vec<FileUiEvent>>>,
}

impl RemoteClientSession {
    /// Launches an async remote desktop controller session.
    /// `on_frame_or_state` is invoked whenever a new video frame or state update arrives so the
    /// UI window can schedule an immediate repaint.
    pub fn connect(
        target: ConnectionTarget,
        password: String,
        initial_config: SessionConfigMsg,
        settings: AppSettings,
        rendezvous: Option<RendezvousClient>,
        on_frame_or_state: Option<Arc<dyn Fn() + Send + Sync>>,
    ) -> Self {
        let (cmd_tx, cmd_rx) = mpsc::unbounded_channel();
        let mut init_tel = ClientTelemetrySnapshot::default();
        init_tel.config = initial_config;
        let telemetry = Arc::new(RwLock::new(init_tel));
        let latest_frame = Arc::new(Mutex::new(LatestFrameData::default()));
        let frame_seq = Arc::new(AtomicU64::new(0));
        let file_events = Arc::new(Mutex::new(Vec::new()));

        let t_tel = Arc::clone(&telemetry);
        let t_frame = Arc::clone(&latest_frame);
        let t_seq = Arc::clone(&frame_seq);
        let t_file_ev = Arc::clone(&file_events);

        tokio::spawn(async move {
            run_client_session(
                target,
                password,
                initial_config,
                settings,
                rendezvous,
                cmd_rx,
                t_tel,
                t_frame,
                t_seq,
                t_file_ev,
                on_frame_or_state,
            )
            .await;
        });

        Self {
            cmd_tx,
            telemetry,
            latest_frame,
            frame_seq,
            file_events,
        }
    }

    pub fn telemetry(&self) -> ClientTelemetrySnapshot {
        self.telemetry.read().clone()
    }

    pub fn frame_seq(&self) -> u64 {
        self.frame_seq.load(Ordering::Acquire)
    }

    pub fn with_latest_frame<R>(&self, f: impl FnOnce(&LatestFrameData) -> R) -> R {
        let guard = self.latest_frame.lock();
        f(&guard)
    }

    pub fn take_file_events(&self) -> Vec<FileUiEvent> {
        std::mem::take(&mut *self.file_events.lock())
    }

    pub fn send_mouse(&self, msg: MouseEventMsg) {
        let _ = self.cmd_tx.send(ClientCmd::Mouse(msg));
    }

    pub fn send_key(&self, msg: KeyEventMsg) {
        let _ = self.cmd_tx.send(ClientCmd::Key(msg));
    }

    pub fn send_special_action(&self, action: SpecialKeyAction) {
        let _ = self.cmd_tx.send(ClientCmd::Special(action));
    }

    pub fn update_config(&self, cfg: SessionConfigMsg) {
        let _ = self.cmd_tx.send(ClientCmd::UpdateConfig(cfg));
    }

    pub fn update_capabilities(
        &self,
        auto_select: bool,
        hybrid_still: bool,
        prefer_444: bool,
        udp_fec: bool,
        dynamic_quality_mode: DynamicQualityMode,
    ) {
        let _ = self.cmd_tx.send(ClientCmd::UpdateCapabilities {
            auto_select,
            hybrid_still,
            prefer_444,
            udp_fec,
            dynamic_quality_mode,
        });
    }

    pub fn switch_monitor(&self, monitor_index: i32) {
        let _ = self.cmd_tx.send(ClientCmd::SwitchMonitor(monitor_index));
    }

    pub fn request_keyframe(&self) {
        let _ = self.cmd_tx.send(ClientCmd::RequestKeyframe);
    }

    pub fn set_muted(&self, muted: bool) {
        let _ = self.cmd_tx.send(ClientCmd::SetMuted(muted));
    }

    pub fn request_remote_list(&self, path: String) {
        let _ = self.cmd_tx.send(ClientCmd::RequestRemoteList(path));
    }

    pub fn request_remote_mkdir(&self, parent: String, name: String) {
        let _ = self
            .cmd_tx
            .send(ClientCmd::RequestRemoteMkdir { parent, name });
    }

    pub fn start_upload(&self, local_path: PathBuf, remote_dir: String) {
        let _ = self.cmd_tx.send(ClientCmd::StartUpload {
            local_path,
            remote_dir,
        });
    }

    pub fn start_download(&self, remote_path: String, local_save_path: PathBuf) {
        let _ = self.cmd_tx.send(ClientCmd::StartDownload {
            remote_path,
            local_save_path,
        });
    }

    pub fn cancel_transfer(&self, transfer_id: u32) {
        let _ = self.cmd_tx.send(ClientCmd::CancelTransfer(transfer_id));
    }

    pub fn disconnect(&self) {
        let _ = self.cmd_tx.send(ClientCmd::Disconnect);
    }
}

#[allow(clippy::too_many_arguments)]
async fn run_client_session(
    target: ConnectionTarget,
    password: String,
    mut current_config: SessionConfigMsg,
    settings: AppSettings,
    rendezvous: Option<RendezvousClient>,
    mut cmd_rx: mpsc::UnboundedReceiver<ClientCmd>,
    telemetry: Arc<RwLock<ClientTelemetrySnapshot>>,
    latest_frame: Arc<Mutex<LatestFrameData>>,
    frame_seq: Arc<AtomicU64>,
    file_events: Arc<Mutex<Vec<FileUiEvent>>>,
    notify_ui: Option<Arc<dyn Fn() + Send + Sync>>,
) {
    let ping_ui = || {
        if let Some(cb) = &notify_ui {
            cb();
        }
    };

    let set_disconnected = |reason: String| {
        telemetry.write().state = ClientConnectionState::Disconnected(reason);
        ping_ui();
    };

    // 1. Establish underlying transport (Direct TCP, P2P UDP, P2P TCP, or TCP Relay + background hot-upgrade)
    let (
        mut reader,
        writer,
        transport_label,
        same_account_token,
        mut upgrade_rx,
        record_host,
        record_port,
        expected_device_id,
    ): (
        SecureReader,
        SecureWriter,
        String,
        Option<String>,
        Option<mpsc::UnboundedReceiver<HotUpgradeTransport>>,
        String,
        u16,
        Option<String>,
    ) = match target {
        ConnectionTarget::DirectTcp { host, port } => {
            telemetry.write().state =
                ClientConnectionState::Connecting(format!("正在直连 {host}:{port}..."));
            ping_ui();
            match tokio::time::timeout(Duration::from_secs(8), TcpStream::connect((host.as_str(), port))).await {
                Ok(Ok(tcp)) => match SecureConnection::from_tcp(tcp) {
                    Ok((r, w)) => (r, w, "TCP 直连".to_string(), None, None, host, port, None),
                    Err(e) => {
                        set_disconnected(format!("建立连接失败: {e}"));
                        return;
                    }
                },
                Ok(Err(e)) => {
                    set_disconnected(format!("连接 {host}:{port} 失败: {e}"));
                    return;
                }
                Err(_) => {
                    set_disconnected(format!("连接 {host}:{port} 超时"));
                    return;
                }
            }
        }
        ConnectionTarget::DeviceId {
            device_id,
            prefer_p2p,
        } => {
            let norm_expected: String = device_id
                .chars()
                .filter(|c| c.is_ascii_alphanumeric())
                .collect();
            telemetry.write().state =
                ClientConnectionState::Connecting(format!("正在通过信令协商设备 {device_id}..."));
            ping_ui();
            let Some(rdv) = rendezvous else {
                set_disconnected("中继服务客户端未初始化".to_string());
                return;
            };
            match rdv.connect_device(device_id.clone(), prefer_p2p).await {
                Ok(OutgoingRendezvousTransport::Udp {
                    channel,
                    label,
                    same_account,
                    account_auth_token,
                    ..
                }) => {
                    let (r, w) = SecureConnection::from_udp(channel);
                    let tok = if same_account { account_auth_token } else { None };
                    (r, w, label, tok, None, device_id, 0, Some(norm_expected))
                }
                Ok(OutgoingRendezvousTransport::P2pTcp {
                    stream,
                    label,
                    same_account,
                    account_auth_token,
                    ..
                }) => match SecureConnection::from_tcp(stream) {
                    Ok((r, w)) => {
                        let tok = if same_account { account_auth_token } else { None };
                        (r, w, label, tok, None, device_id, 0, Some(norm_expected))
                    }
                    Err(e) => {
                        set_disconnected(format!("建立 P2P TCP 通道失败: {e}"));
                        return;
                    }
                },
                Ok(OutgoingRendezvousTransport::TcpRelay {
                    stream,
                    same_account,
                    account_auth_token,
                    upgrade_rx,
                    ..
                }) => match SecureConnection::from_tcp(stream) {
                    Ok((r, w)) => {
                        let tok = if same_account { account_auth_token } else { None };
                        let lbl = if upgrade_rx.is_some() {
                            "加密中继 (后台穿透升级中...)".to_string()
                        } else {
                            "加密中继".to_string()
                        };
                        (r, w, lbl, tok, upgrade_rx, device_id, 0, Some(norm_expected))
                    }
                    Err(e) => {
                        set_disconnected(format!("建立中继通道失败: {e}"));
                        return;
                    }
                },
                Err(e) => {
                    set_disconnected(e);
                    return;
                }
            }
        }
    };

    {
        let mut tel = telemetry.write();
        tel.state = ClientConnectionState::Authenticating;
        tel.transport_label = transport_label;
    }
    ping_ui();

    // 2. NyanWire v2 Handshake: Receive ServerHello, verify ECDSA-P256 identity & TOFU
    let sh_frame = match tokio::time::timeout(Duration::from_secs(10), reader.recv_frame()).await {
        Ok(Ok(f)) if f.msg_type == MsgType::ServerHello => f,
        _ => {
            writer.close();
            set_disconnected("握手超时或远端协议不兼容".to_string());
            return;
        }
    };
    let Ok(sh) = nyan_wire::deserialize_server_hello(&sh_frame.payload) else {
        writer.close();
        set_disconnected("ServerHello 解析失败".to_string());
        return;
    };
    if sh.protocol_version != PROTOCOL_VERSION {
        writer.close();
        set_disconnected(format!("不支持的协议版本 v{}", sh.protocol_version));
        return;
    }

    if sh.identity_pub_key.len() != 64 || sh.identity_signature.len() != 64 {
        writer.close();
        set_disconnected("安全警告：远端主机未提供有效的 ECDSA-P256 长期身份签名".to_string());
        return;
    }
    let challenge = build_identity_challenge_message(
        &sh.server_ecdh_pub_key,
        &sh.server_nonce,
        &sh.device_id,
    );
    if !verify_ecdsa_p256_challenge(&sh.identity_pub_key, &challenge, &sh.identity_signature) {
        writer.close();
        set_disconnected("安全警告：远端主机 ECDSA-P256 身份签名校验失败".to_string());
        return;
    }
    let host_key = if let Some(exp_id) = &expected_device_id {
        let norm_srv_id: String = sh
            .device_id
            .chars()
            .filter(|c| c.is_ascii_alphanumeric())
            .collect();
        if !exp_id.is_empty() && norm_srv_id != *exp_id {
            writer.close();
            set_disconnected(format!(
                "安全警告：远端主机设备码 ({}) 与目标设备码 ({}) 不匹配，疑似中间人攻击！",
                sh.device_id, exp_id
            ));
            return;
        }
        exp_id.clone()
    } else {
        record_host.trim().trim_matches(|c| c == '[' || c == ']').to_string()
    };
    if let TofuCheckResult::Mismatch { expected, actual } =
        settings.verify_or_pin_host_fingerprint(&host_key, &sh.identity_pub_key)
    {
        writer.close();
        set_disconnected(format!(
            "安全警告：主机指纹变更 (TOFU 告警)\n预期: {}\n当前: {}\n若主机已重装请在「设置 → 安全」清除受信任主机缓存。",
            &expected[..expected.len().min(23)],
            &actual[..actual.len().min(23)]
        ));
        return;
    }

    // 3. ECDH-P256 key agreement + PBKDF2/HMAC auth proof + AES-256-GCM activation
    let Ok(ecdh) = EcdhKeyPair::generate() else {
        writer.close();
        set_disconnected("密钥交换初始化失败".to_string());
        return;
    };
    let Ok(client_nonce) = random_bytes(32) else {
        writer.close();
        set_disconnected("随机数生成失败".to_string());
        return;
    };
    let client_ecdh_pub = ecdh.public_key_raw64().to_vec();
    let Ok(shared_secret) = ecdh.derive_shared_secret(&sh.server_ecdh_pub_key) else {
        writer.close();
        set_disconnected("ECDH 密钥协商失败".to_string());
        return;
    };
    let Ok(keys) = derive_session_keys(&shared_secret, &sh.server_nonce, &client_nonce) else {
        writer.close();
        set_disconnected("会话密钥派生失败".to_string());
        return;
    };

    let temp_proof = if !password.is_empty() {
        let digest = hash_temp_password(&password, &sh.device_id);
        compute_auth_proof(&keys.auth_key, &digest, &sh.server_nonce, &client_nonce).to_vec()
    } else {
        Vec::new()
    };
    let unattended_proof = if !password.is_empty() && sh.has_unattended_password && !sh.unattended_salt.is_empty() {
        let digest = hash_password(&password, &sh.unattended_salt);
        compute_auth_proof(&keys.auth_key, &digest, &sh.server_nonce, &client_nonce).to_vec()
    } else {
        Vec::new()
    };
    let same_account_proof = if let Some(tok) = &same_account_token {
        if !tok.is_empty() {
            let digest = hash_same_account_token(tok);
            compute_auth_proof(&keys.auth_key, &digest, &sh.server_nonce, &client_nonce).to_vec()
        } else {
            Vec::new()
        }
    } else {
        Vec::new()
    };

    let snap = settings.snapshot();
    let ch = ClientHelloMsg {
        protocol_version: PROTOCOL_VERSION,
        client_name: snap.host_name.clone(),
        device_id: snap.device_id.clone(),
        client_ecdh_pub_key: client_ecdh_pub,
        client_nonce,
        temp_password_proof: temp_proof,
        unattended_proof,
        same_account_proof,
    };
    if writer
        .send_plaintext_frame(MsgType::ClientHello, serialize_client_hello(&ch))
        .is_err()
    {
        writer.close();
        set_disconnected("发送认证消息失败".to_string());
        return;
    }

    let Ok(send_cipher) = Aes256GcmCipher::new(&keys.c2s_key, &keys.c2s_salt) else {
        writer.close();
        set_disconnected("初始化加密通道失败".to_string());
        return;
    };
    let Ok(recv_cipher) = Aes256GcmCipher::new(&keys.s2c_key, &keys.s2c_salt) else {
        writer.close();
        set_disconnected("初始化解密通道失败".to_string());
        return;
    };
    reader.enable_decryption(recv_cipher);
    if writer.enable_encryption(send_cipher).is_err() {
        writer.close();
        set_disconnected("启用加密失败".to_string());
        return;
    }

    // Receive encrypted AuthResult (35s timeout to allow host approval dialog)
    let auth_frame =
        match tokio::time::timeout(Duration::from_secs(35), reader.recv_frame()).await {
            Ok(Ok(f)) if f.msg_type == MsgType::AuthResult => f,
            _ => {
                writer.close();
                set_disconnected("认证应答超时或主机已关闭连接".to_string());
                return;
            }
        };
    let Ok(auth_res) = deserialize_auth_result(&auth_frame.payload) else {
        writer.close();
        set_disconnected("认证响应解析失败".to_string());
        return;
    };
    if !auth_res.accepted {
        writer.close();
        set_disconnected(if auth_res.error_message.is_empty() {
            "远端主机拒绝了连接".to_string()
        } else {
            auth_res.error_message
        });
        return;
    }

    // Record successful connection in history
    if record_port > 0 {
        settings.upsert_connection(&record_host, record_port, &sh.host_name, &sh.device_id);
    }

    // Stage 1 & 4: Advertise client hardware decode/transport capabilities alongside SessionConfig
    let local_hw_caps = probe_hardware_video_caps();
    let mut cap_auto_select = snap.auto_select_codec;
    let mut cap_hybrid_still = snap.hybrid_still_enabled;
    let mut cap_prefer_444 = snap.prefer_hevc_444;
    let mut cap_udp_fec = snap.udp_fec_datagrams_enabled;
    let mut cap_dq_mode = snap.dynamic_quality_mode;
    let mut host_caps: Option<CodecCapabilitiesMsg> = None;

    let build_caps = |auto_sel: bool,
                      hybrid_still: bool,
                      prefer_444: bool,
                      udp_fec: bool,
                      dq_mode: DynamicQualityMode| {
        let mut enc = local_hw_caps.encode_caps;
        let mut dec = local_hw_caps.decode_caps;
        if !hybrid_still {
            enc &= !CODEC_CAP_HYBRID_STILL;
            dec &= !CODEC_CAP_HYBRID_STILL;
        }
        if !udp_fec {
            enc &= !CODEC_CAP_UDP_MEDIA_DATAGRAM;
            dec &= !CODEC_CAP_UDP_MEDIA_DATAGRAM;
        }
        let mut flags = dq_mode.to_cap_flags();
        if auto_sel {
            flags |= CODEC_CAP_FLAG_AUTO_SELECT;
        }
        if prefer_444 {
            flags |= CODEC_CAP_FLAG_PREFER_444;
        }
        if hybrid_still {
            flags |= CODEC_CAP_FLAG_ENABLE_HYBRID_STILL;
        }
        if udp_fec {
            flags |= CODEC_CAP_FLAG_ENABLE_UDP_FEC;
        }
        CodecCapabilitiesMsg {
            encode_caps: enc,
            decode_caps: dec,
            max_width: 3840,
            max_height: 2160,
            max_fps: 120,
            flags,
            reserved: 0,
        }
    };

    let init_caps_msg = build_caps(
        cap_auto_select,
        cap_hybrid_still,
        cap_prefer_444,
        cap_udp_fec,
        cap_dq_mode,
    );
    let _ = writer.send_frame(
        MsgType::CodecCapabilities,
        serialize_codec_capabilities(&init_caps_msg),
    );

    // Send initial SessionConfig
    let _ = writer.send_frame(
        MsgType::SessionConfig,
        serialize_session_config(&current_config),
    );

    {
        let mut tel = telemetry.write();
        tel.state = ClientConnectionState::Connected;
        tel.peer_name = sh.host_name.clone();
        tel.peer_device_id = sh.device_id.clone();
        tel.monitors = auth_res.monitors.clone();
        tel.active_monitor = auth_res.active_monitor;
        tel.permissions = auth_res.permissions;
        tel.auto_select_codec = cap_auto_select;
        tel.hybrid_still_enabled = cap_hybrid_still;
        tel.prefer_hevc_444 = cap_prefer_444;
        tel.udp_fec_enabled = cap_udp_fec;
        tel.dynamic_quality_mode = cap_dq_mode;
    }
    ping_ui();

    // ---- Spawn Dedicated Video Decode Worker Thread ----
    let (vid_tx, mut vid_rx) = mpsc::channel::<(VideoFrameMsg, bool)>(12);
    let dec_latest = Arc::clone(&latest_frame);
    let dec_seq = Arc::clone(&frame_seq);
    let dec_tel = Arc::clone(&telemetry);
    let dec_notify = notify_ui.clone();
    let dec_decoded_frames = Arc::new(AtomicU64::new(0));
    let dec_avg_ms = Arc::new(AtomicU32::new(0));
    let dec_need_key = Arc::new(AtomicBool::new(false));
    let dec_stop = Arc::new(AtomicBool::new(false));

    let t_dec_frames = Arc::clone(&dec_decoded_frames);
    let t_dec_avg = Arc::clone(&dec_avg_ms);
    let t_dec_key = Arc::clone(&dec_need_key);
    let t_dec_stop = Arc::clone(&dec_stop);

    let decode_thread = std::thread::Builder::new()
        .name("nyan-client-decode".to_string())
        .spawn(move || {
            let _timer_guard = crate::HighResTimerGuard::new();
            let mut video_dec = MfVideoDecoder::new(VideoCodecType::H264);
            let mut tile_dec = TileDeltaDecoder::new();

            while !t_dec_stop.load(Ordering::Relaxed) {
                let Some((vf, is_still_frame)) = vid_rx.blocking_recv() else {
                    break;
                };
                let t0 = Instant::now();
                let decoded = if is_still_frame || vf.codec == VideoCodecType::TileDelta {
                    tile_dec.decode(&vf)
                } else {
                    video_dec.decode(&vf)
                };
                let dt_ms = t0.elapsed().as_millis().min(500) as u32;
                let prev = t_dec_avg.load(Ordering::Relaxed);
                let smoothed = if prev == 0 {
                    dt_ms
                } else {
                    (prev * 3 + dt_ms) / 4
                };
                t_dec_avg.store(smoothed, Ordering::Relaxed);

                if let Some(frame) = decoded {
                    let next_seq = dec_seq.fetch_add(1, Ordering::AcqRel) + 1;
                    let recycled = {
                        let mut slot = dec_latest.lock();
                        slot.seq = next_seq;
                        slot.width = frame.width;
                        slot.height = frame.height;
                        let old_bgra = std::mem::replace(&mut slot.bgra, frame.bgra);
                        slot.dirty_rects = frame.dirty_rects;
                        slot.full_frame = frame.full_frame;
                        old_bgra
                    };
                    if !is_still_frame && vf.codec != VideoCodecType::TileDelta {
                        video_dec.recycle_bgra_buf(recycled);
                    }
                    t_dec_frames.fetch_add(1, Ordering::Relaxed);
                    {
                        let mut tel = dec_tel.write();
                        if is_still_frame {
                            tel.still_frame_active = true;
                        } else {
                            tel.active_codec = vf.codec;
                            tel.still_frame_active = false;
                            let native_w = tel
                                .monitors
                                .iter()
                                .find(|m| m.index == tel.active_monitor)
                                .or_else(|| tel.monitors.first())
                                .map(|m| m.width.max(0) as u32)
                                .unwrap_or(0);
                            if native_w >= 320 && frame.width > 0 {
                                tel.render_scale_pct = ((frame.width * 100 + native_w / 2) / native_w)
                                    .clamp(35, 100) as u8;
                            } else {
                                tel.render_scale_pct = 100;
                            }
                        }
                        tel.frame_width = frame.width;
                        tel.frame_height = frame.height;
                        tel.decode_time_ms = smoothed as u16;
                    }
                    if let Some(cb) = &dec_notify {
                        cb();
                    }
                } else if !is_still_frame
                    && vf.codec != VideoCodecType::TileDelta
                    && vf.is_key_frame
                {
                    t_dec_key.store(true, Ordering::Relaxed);
                }
            }
        })
        .ok();

    // ---- Audio Decoder & WASAPI Player (lazy-started when audio enabled) ----
    let mut audio_player = if current_config.audio_enabled {
        Some(WasapiAudioPlayer::start())
    } else {
        None
    };
    let mut opus_dec = OpusStereoDecoder::new();
    let mut last_audio_seq = 0u64;

    // ---- Clipboard & File Transfer ----
    let mut clipboard = ClipboardBridge::new();
    let mut file_mgr = FileTransferManager::new();
    let default_recv_dir = dirs::desktop_dir().unwrap_or_else(|| PathBuf::from("."));
    let mut next_req_id = 1u32;

    // ---- Telemetry & Closed-Loop Feedback Timers ----
    let start_instant = Instant::now();
    let mut feedback_tick = tokio::time::interval(Duration::from_millis(200));
    let mut ping_tick = tokio::time::interval(Duration::from_millis(1000));
    let mut maint_tick = tokio::time::interval(Duration::from_millis(25));

    let mut last_received_frame_id = 0u64;
    let mut last_frame_timestamp_ms = 0i64;
    let mut last_rtt_ms = 0u16;
    let mut prev_bytes_recv = writer.bytes_received();
    let mut prev_decoded_frames = 0u64;
    let mut prev_fb_instant = Instant::now();
    let mut clip_tick_counter = 0u32;
    enum CompletedClientUpgrade {
        Udp {
            udp_rx: nyan_transport::ReliableUdpReader,
            udp_tx: nyan_transport::ReliableUdpWriter,
            leftover: Vec<u8>,
            new_keys: nyan_crypto::SessionKeys,
            label: String,
        },
        Tcp {
            stream: TcpStream,
            new_keys: nyan_crypto::SessionKeys,
            label: String,
        },
        Failed,
    }
    let (completed_upg_tx, mut completed_upg_rx) =
        mpsc::unbounded_channel::<CompletedClientUpgrade>();
    let mut last_rx_at = Instant::now();
    let mut sent_disconnect = false;
    let mut disconnect_reason = "远程会话已断开".to_string();

    loop {
        tokio::select! {
            _ = ping_tick.tick() => {
                let now_ms = start_instant.elapsed().as_millis() as i64;
                let _ = writer.send_frame(
                    MsgType::Ping,
                    serialize_ping_payload(now_ms, last_rtt_ms as u32),
                );
            }
            _ = feedback_tick.tick() => {
                let elapsed_secs = prev_fb_instant.elapsed().as_secs_f64().max(0.05);
                prev_fb_instant = Instant::now();

                let cur_bytes = writer.bytes_received();
                let delta_bytes = cur_bytes.saturating_sub(prev_bytes_recv);
                prev_bytes_recv = cur_bytes;
                let recv_bps = ((delta_bytes as f64 * 8.0) / elapsed_secs).min(u32::MAX as f64) as u32;

                let cur_dec = dec_decoded_frames.load(Ordering::Relaxed);
                let delta_frames = cur_dec.saturating_sub(prev_decoded_frames);
                prev_decoded_frames = cur_dec;
                let fps = (delta_frames as f64 / elapsed_secs) as f32;

                let avg_dec_ms = dec_avg_ms.load(Ordering::Relaxed).min(u16::MAX as u32) as u16;
                let mut flags = 0u8;
                if dec_need_key.swap(false, Ordering::AcqRel) {
                    flags |= FEEDBACK_FLAG_NEED_KEYFRAME;
                }
                if avg_dec_ms > 28 {
                    flags |= FEEDBACK_FLAG_DECODER_SLOW;
                }

                // Prefer direct UDP RTT if available, else Ping RTT
                let rtt_now = writer
                    .transport_telemetry()
                    .map(|t| t.estimated_rtt_ms.min(u16::MAX as u32) as u16)
                    .filter(|&r| r > 0)
                    .unwrap_or(last_rtt_ms);

                if last_received_frame_id > 0 {
                    let fb = NetworkFeedbackMsg {
                        last_received_frame_id,
                        last_frame_timestamp_ms,
                        recv_bitrate_bps: recv_bps,
                        decoded_fps_x10: (fps * 10.0).round().clamp(0.0, 2400.0) as u16,
                        rtt_ms: rtt_now,
                        decode_time_ms: avg_dec_ms,
                        flags,
                    };
                    let _ = writer.send_frame(
                        MsgType::NetworkFeedback,
                        serialize_network_feedback(&fb),
                    );
                }

                {
                    let mut tel = telemetry.write();
                    tel.fps = if tel.fps == 0.0 { fps } else { tel.fps * 0.5 + fps * 0.5 };
                    tel.rtt_ms = rtt_now as u32;
                    tel.recv_mbps = (recv_bps as f32) / 1_000_000.0;
                    tel.bytes_sent = writer.bytes_sent();
                    tel.bytes_received = cur_bytes;
                    tel.fec_recovered_frames = writer.fec_recovered_rx_frames();
                    tel.network_grade = if rtt_now >= 180 || tel.render_scale_pct <= 55 {
                        NetworkQualityGrade::Critical
                    } else if rtt_now >= 110 || tel.render_scale_pct <= 78 || avg_dec_ms > 28 {
                        NetworkQualityGrade::Poor
                    } else if rtt_now >= 60 || tel.render_scale_pct < 95 {
                        NetworkQualityGrade::Fair
                    } else if rtt_now <= 25 {
                        NetworkQualityGrade::Excellent
                    } else {
                        NetworkQualityGrade::Good
                    };
                }
                ping_ui();
            }
            _ = maint_tick.tick() => {
                file_mgr.pump_outgoing(&writer);
                let updates = file_mgr.take_progress_updates();
                if !updates.is_empty() {
                    let mut ev = file_events.lock();
                    for u in updates {
                        ev.push(FileUiEvent::Progress(u));
                    }
                    drop(ev);
                    ping_ui();
                }

                clip_tick_counter = clip_tick_counter.wrapping_add(1);
                if !writer.is_udp() && last_rx_at.elapsed() >= Duration::from_secs(20) {
                    disconnect_reason = "远端主机响应超时，连接已断开".to_string();
                    break;
                }
                if clip_tick_counter % 12 == 0
                    && current_config.clipboard_enabled
                    && telemetry.read().permissions.allow_clipboard
                {
                    if let Some(text) = clipboard.poll_changed_text() {
                        let _ = writer.send_frame(MsgType::ClipboardText, text.into_bytes());
                    }
                }
            }
            maybe_upg = async {
                match upgrade_rx.as_mut() {
                    Some(rx) => rx.recv().await,
                    None => std::future::pending().await,
                }
            } => {
                upgrade_rx = None;
                match maybe_upg {
                    Some(upg) => {
                        let auth_key = keys.auth_key;
                        let done_tx = completed_upg_tx.clone();
                        tokio::spawn(async move {
                            match upg {
                                HotUpgradeTransport::P2pUdp {
                                    channel,
                                    epoch,
                                    session_token,
                                    label,
                                } => {
                                    match perform_path_upgrade_handshake_udp(
                                        channel,
                                        &auth_key,
                                        epoch,
                                        false,
                                        &session_token,
                                        Duration::from_secs(3),
                                    )
                                    .await
                                    {
                                        Ok((udp_rx, udp_tx, leftover, new_keys)) => {
                                            let _ = done_tx.send(CompletedClientUpgrade::Udp {
                                                udp_rx,
                                                udp_tx,
                                                leftover,
                                                new_keys,
                                                label,
                                            });
                                        }
                                        Err(e) => {
                                            tracing::warn!(
                                                error = %e,
                                                "Client P2P UDP hot-upgrade handshake failed; staying on Relay"
                                            );
                                            let _ = done_tx.send(CompletedClientUpgrade::Failed);
                                        }
                                    }
                                }
                                HotUpgradeTransport::P2pTcp {
                                    stream,
                                    epoch,
                                    session_token,
                                    label,
                                } => {
                                    match perform_path_upgrade_handshake_tcp(
                                        stream,
                                        &auth_key,
                                        epoch,
                                        false,
                                        &session_token,
                                        Duration::from_secs(3),
                                    )
                                    .await
                                    {
                                        Ok((stream, new_keys)) => {
                                            let _ = done_tx.send(CompletedClientUpgrade::Tcp {
                                                stream,
                                                new_keys,
                                                label,
                                            });
                                        }
                                        Err(e) => {
                                            tracing::warn!(
                                                error = %e,
                                                "Client P2P TCP hot-upgrade handshake failed; staying on Relay"
                                            );
                                            let _ = done_tx.send(CompletedClientUpgrade::Failed);
                                        }
                                    }
                                }
                            }
                        });
                    }
                    None => {
                        // Background P2P punch finished without upgrading; clean up label
                        let mut tel = telemetry.write();
                        if tel.transport_label.contains("后台穿透") {
                            tel.transport_label = "加密中继".to_string();
                            drop(tel);
                            ping_ui();
                        }
                    }
                }
            }
            Some(done_upg) = completed_upg_rx.recv() => {
                match done_upg {
                    CompletedClientUpgrade::Udp {
                        udp_rx,
                        udp_tx,
                        leftover,
                        new_keys,
                        label,
                    } => {
                        if let (Ok(send_c), Ok(recv_c)) = (
                            Aes256GcmCipher::new(&new_keys.c2s_key, &new_keys.c2s_salt),
                            Aes256GcmCipher::new(&new_keys.s2c_key, &new_keys.s2c_salt),
                        ) {
                            reader.hot_swap_to_udp(
                                udp_rx,
                                udp_tx.clone(),
                                recv_c,
                                leftover,
                            );
                            if writer.hot_swap_to_udp(udp_tx, send_c).is_ok() {
                                let want_fec = cap_udp_fec
                                    && host_caps.is_some_and(|hc| {
                                        (hc.encode_caps & CODEC_CAP_UDP_MEDIA_DATAGRAM) != 0
                                            && (hc.flags & CODEC_CAP_FLAG_ENABLE_UDP_FEC) != 0
                                    });
                                writer.enable_udp_media_datagrams(want_fec);
                                let _ = writer.send_frame(MsgType::RequestKeyframe, Vec::new());
                                {
                                    let mut tel = telemetry.write();
                                    tel.transport_label = format!("{label} · 热升级");
                                    tel.udp_fec_active = writer.udp_media_datagrams_enabled();
                                }
                                ping_ui();
                                tracing::info!(
                                    label = %label,
                                    udp_fec = writer.udp_media_datagrams_enabled(),
                                    "Client seamlessly hot-upgraded Relay -> P2P UDP"
                                );
                            }
                        }
                    }
                    CompletedClientUpgrade::Tcp {
                        stream,
                        new_keys,
                        label,
                    } => {
                        if let (Ok(peer_a), Ok(send_c), Ok(recv_c)) = (
                            stream.peer_addr(),
                            Aes256GcmCipher::new(&new_keys.c2s_key, &new_keys.c2s_salt),
                            Aes256GcmCipher::new(&new_keys.s2c_key, &new_keys.s2c_salt),
                        ) {
                            let (r_half, w_half) = stream.into_split();
                            reader.hot_swap_to_tcp(r_half, recv_c);
                            if writer.hot_swap_to_tcp(w_half, peer_a, send_c).is_ok() {
                                let _ = writer.send_frame(MsgType::RequestKeyframe, Vec::new());
                                {
                                    let mut tel = telemetry.write();
                                    tel.transport_label = format!("{label} · 热升级");
                                    tel.udp_fec_active = false;
                                }
                                ping_ui();
                                tracing::info!(
                                    label = %label,
                                    "Client seamlessly hot-upgraded Relay -> P2P TCP"
                                );
                            }
                        }
                    }
                    CompletedClientUpgrade::Failed => {
                        let mut tel = telemetry.write();
                        if tel.transport_label.contains("后台穿透") {
                            tel.transport_label = "加密中继".to_string();
                            drop(tel);
                            ping_ui();
                        }
                    }
                }
            }
            cmd = cmd_rx.recv() => {
                match cmd {
                    Some(ClientCmd::Disconnect) | None => {
                        let _ = writer.send_frame(
                            MsgType::Disconnect,
                            "主控端主动断开".as_bytes().to_vec(),
                        );
                        sent_disconnect = true;
                        disconnect_reason = "已断开连接".to_string();
                        break;
                    }
                    Some(ClientCmd::Mouse(m)) => {
                        let _ = writer.send_frame(MsgType::MouseEvent, serialize_mouse_event(&m));
                    }
                    Some(ClientCmd::Key(k)) => {
                        let _ = writer.send_frame(MsgType::KeyEvent, serialize_key_event(&k));
                    }
                    Some(ClientCmd::Special(act)) => {
                        let _ = writer.send_frame(MsgType::SpecialAction, serialize_special_action(act));
                    }
                    Some(ClientCmd::UpdateConfig(cfg)) => {
                        current_config = cfg;
                        telemetry.write().config = cfg;
                        let _ = writer.send_frame(MsgType::SessionConfig, serialize_session_config(&cfg));
                        ping_ui();
                    }
                    Some(ClientCmd::UpdateCapabilities {
                        auto_select,
                        hybrid_still,
                        prefer_444,
                        udp_fec,
                        dynamic_quality_mode,
                    }) => {
                        cap_auto_select = auto_select;
                        cap_hybrid_still = hybrid_still;
                        cap_prefer_444 = prefer_444;
                        cap_udp_fec = udp_fec;
                        cap_dq_mode = dynamic_quality_mode;
                        let msg = build_caps(
                            cap_auto_select,
                            cap_hybrid_still,
                            cap_prefer_444,
                            cap_udp_fec,
                            cap_dq_mode,
                        );
                        let _ = writer.send_frame(
                            MsgType::CodecCapabilities,
                            serialize_codec_capabilities(&msg),
                        );
                        let want_fec = writer.is_udp()
                            && cap_udp_fec
                            && host_caps.is_some_and(|hc| {
                                (hc.encode_caps & CODEC_CAP_UDP_MEDIA_DATAGRAM) != 0
                                    && (hc.flags & CODEC_CAP_FLAG_ENABLE_UDP_FEC) != 0
                            });
                        if writer.is_udp() {
                            writer.enable_udp_media_datagrams(want_fec);
                        }
                        {
                            let mut tel = telemetry.write();
                            tel.auto_select_codec = cap_auto_select;
                            tel.hybrid_still_enabled = cap_hybrid_still;
                            tel.prefer_hevc_444 = cap_prefer_444;
                            tel.udp_fec_enabled = cap_udp_fec;
                            tel.dynamic_quality_mode = cap_dq_mode;
                            tel.udp_fec_active = want_fec;
                        }
                        ping_ui();
                    }
                    Some(ClientCmd::SwitchMonitor(idx)) => {
                        telemetry.write().active_monitor = idx;
                        let _ = writer.send_frame(MsgType::SwitchMonitor, serialize_switch_monitor(idx));
                        ping_ui();
                    }
                    Some(ClientCmd::RequestKeyframe) => {
                        let _ = writer.send_frame(MsgType::RequestKeyframe, Vec::new());
                    }
                    Some(ClientCmd::SetMuted(muted)) => {
                        if let Some(p) = &audio_player {
                            p.set_muted(muted);
                        }
                        telemetry.write().muted = muted;
                        ping_ui();
                    }
                    Some(ClientCmd::RequestRemoteList(path)) => {
                        let id = next_req_id;
                        next_req_id = next_req_id.wrapping_add(1).max(1);
                        let _ = writer.send_frame(
                            MsgType::FileListRequest,
                            serialize_file_list_request(id, &path),
                        );
                    }
                    Some(ClientCmd::RequestRemoteMkdir { parent, name }) => {
                        let id = next_req_id;
                        next_req_id = next_req_id.wrapping_add(1).max(1);
                        let _ = writer.send_frame(
                            MsgType::FileMkdirRequest,
                            serialize_file_mkdir_request(id, &parent, &name),
                        );
                    }
                    Some(ClientCmd::StartUpload { local_path, remote_dir }) => {
                        if let Err(err) = file_mgr.start_upload(&local_path, &remote_dir, &writer) {
                            file_events.lock().push(FileUiEvent::RemoteMkdirResult {
                                ok: false,
                                error: err,
                            });
                            ping_ui();
                        }
                    }
                    Some(ClientCmd::StartDownload { remote_path, local_save_path }) => {
                        if let Err(err) = file_mgr.start_download(&remote_path, &local_save_path, &writer) {
                            file_events.lock().push(FileUiEvent::RemoteMkdirResult {
                                ok: false,
                                error: err,
                            });
                            ping_ui();
                        }
                    }
                    Some(ClientCmd::CancelTransfer(id)) => {
                        file_mgr.cancel_transfer(id, "用户取消", &writer);
                    }
                }
            }
            frame_res = reader.recv_frame() => {
                let Ok(frame) = frame_res else {
                    break;
                };
                last_rx_at = Instant::now();
                match frame.msg_type {
                    MsgType::Ping => {
                        if let Ok((ts, last_rtt)) = deserialize_ping_payload(&frame.payload) {
                            let _ = writer
                                .send_frame(MsgType::Pong, serialize_ping_payload(ts, last_rtt));
                        }
                    }
                    MsgType::Pong => {
                        if let Ok((ts, _)) = deserialize_ping_payload(&frame.payload) {
                            let now_ms = start_instant.elapsed().as_millis() as i64;
                            last_rtt_ms = (now_ms - ts).clamp(1, 5000) as u16;
                        }
                    }
                    MsgType::MonitorList => {
                        if let Ok((mons, active)) = deserialize_monitor_list(&frame.payload) {
                            let mut tel = telemetry.write();
                            tel.monitors = mons;
                            tel.active_monitor = active;
                            drop(tel);
                            ping_ui();
                        }
                    }
                    MsgType::CodecCapabilities => {
                        if let Ok(hc) = deserialize_codec_capabilities(&frame.payload) {
                            host_caps = Some(hc);
                            let want_fec = writer.is_udp()
                                && cap_udp_fec
                                && (hc.encode_caps & CODEC_CAP_UDP_MEDIA_DATAGRAM) != 0
                                && (hc.flags & CODEC_CAP_FLAG_ENABLE_UDP_FEC) != 0;
                            if writer.is_udp() {
                                writer.enable_udp_media_datagrams(want_fec);
                            }
                            {
                                let mut tel = telemetry.write();
                                tel.peer_encode_caps = hc.encode_caps;
                                tel.udp_fec_active = want_fec;
                            }
                            ping_ui();
                        }
                    }
                    MsgType::VideoFrame => {
                        if let Ok(vf) = deserialize_video_frame(&frame.payload) {
                            last_received_frame_id = vf.frame_id;
                            last_frame_timestamp_ms = vf.timestamp_ms;
                            if let Err(mpsc::error::TrySendError::Full((vf_full, _))) =
                                vid_tx.try_send((vf, false))
                            {
                                // Only block for keyframes so video DPB never stalls on slow decoders
                                if vf_full.is_key_frame {
                                    let _ = vid_tx.send((vf_full, false)).await;
                                }
                            }
                        }
                    }
                    MsgType::StillFrame => {
                        if let Ok(vf) = deserialize_video_frame(&frame.payload) {
                            last_received_frame_id = vf.frame_id;
                            last_frame_timestamp_ms = vf.timestamp_ms;
                            let _ = vid_tx.send((vf, true)).await;
                        }
                    }
                    MsgType::AudioFrame => {
                        if !telemetry.read().muted {
                            let player = audio_player.get_or_insert_with(WasapiAudioPlayer::start);
                            if !player.is_muted() {
                                if let Ok(af) = deserialize_audio_frame(&frame.payload) {
                                    let codec = AudioCodecType::from_u8(af.codec);
                                    match codec {
                                        AudioCodecType::Opus => {
                                            if let Some(dec) = opus_dec.as_mut() {
                                                // Run Opus PLC if a packet was lost
                                                if last_audio_seq > 0 && af.seq > last_audio_seq + 1
                                                {
                                                    let missed = (af.seq - last_audio_seq - 1).min(3);
                                                    for _ in 0..missed {
                                                        if let Some(plc) = dec.decode_packet(&[]) {
                                                            player.push_pcm_stereo(&plc);
                                                        }
                                                    }
                                                }
                                                last_audio_seq = af.seq;
                                                if let Some(pcm) = dec.decode_packet(&af.payload) {
                                                    player.push_pcm_stereo(&pcm);
                                                }
                                            }
                                        }
                                        AudioCodecType::ImaAdpcm => {
                                            if let Some(pcm) = decode_ima_adpcm_stereo(&af.payload)
                                            {
                                                player.push_pcm_stereo(&pcm);
                                            }
                                        }
                                        AudioCodecType::PcmS16 => {
                                            let samples: Vec<i16> = af
                                                .payload
                                                .chunks_exact(2)
                                                .map(|c| i16::from_le_bytes([c[0], c[1]]))
                                                .collect();
                                            player.push_pcm_stereo(&samples);
                                        }
                                    }
                                }
                            }
                        }
                    }
                    MsgType::ClipboardText => {
                        if current_config.clipboard_enabled {
                            if let Ok(text) = std::str::from_utf8(&frame.payload) {
                                clipboard.set_text(text);
                            }
                        }
                    }
                    MsgType::FileListResponse => {
                        if let Ok(resp) = deserialize_file_list_response(&frame.payload) {
                            file_events.lock().push(FileUiEvent::RemoteList(resp));
                            ping_ui();
                        }
                    }
                    MsgType::FileMkdirResponse => {
                        if let Ok((_, ok, error)) = deserialize_file_mkdir_response(&frame.payload) {
                            file_events.lock().push(FileUiEvent::RemoteMkdirResult { ok, error });
                            ping_ui();
                        }
                    }
                    MsgType::FileTransferOffer => {
                        file_mgr.handle_offer(&frame.payload, &default_recv_dir, &writer);
                    }
                    MsgType::FileTransferAccept => {
                        file_mgr.handle_accept(&frame.payload);
                    }
                    MsgType::FileTransferChunk => {
                        file_mgr.handle_chunk(&frame.payload, &writer);
                    }
                    MsgType::FileTransferComplete => {
                        file_mgr.handle_complete(&frame.payload, &writer);
                    }
                    MsgType::FileTransferCancel => {
                        file_mgr.handle_cancel(&frame.payload);
                    }
                    MsgType::Disconnect => {
                        if let Ok(reason) = std::str::from_utf8(&frame.payload) {
                            if !reason.is_empty() {
                                disconnect_reason = reason.to_string();
                            }
                        }
                        break;
                    }
                    _ => {}
                }
            }
        }
    }

    dec_stop.store(true, Ordering::SeqCst);
    drop(vid_tx);
    if sent_disconnect {
        writer.close_graceful();
        tokio::time::sleep(Duration::from_millis(60)).await;
    } else {
        writer.close();
    }
    let _ = tokio::task::spawn_blocking(move || {
        if let Some(mut ap) = audio_player {
            ap.stop();
        }
        if let Some(h) = decode_thread {
            let _ = h.join();
        }
    })
    .await;
    set_disconnected(disconnect_reason);
}
