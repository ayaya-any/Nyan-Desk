//! Host server (`RemoteHostServer`) accepting Direct TCP, P2P ReliableUDP, and TCP Relay clients.
//!
//! Runs a closed-loop `AdaptiveBitrateController` per client session with DXGI/GDI capture,
//! Media Foundation H.264 (HW-first + DRS) or TileDelta v2, dynamic-bitrate Opus / ADPCM audio,
//! Win32 SendInput + Clipboard, and bidirectional FileTransferManager.

use crate::rendezvous::{HotUpgradeTransport, IncomingRendezvousTransport};
use crate::settings::AppSettings;
use chrono::Utc;
use nyan_codec::{
    encode_ima_adpcm_stereo, OpusStereoEncoder, TileDeltaEncoder, VideoEncoder,
};
use nyan_crypto::{
    build_identity_challenge_message, compute_auth_proof, constant_time_equal,
    derive_session_keys, hash_same_account_token, hash_temp_password, random_bytes,
    Aes256GcmCipher, EcdhKeyPair,
};
use nyan_transport::{
    perform_path_upgrade_handshake_tcp, perform_path_upgrade_handshake_udp,
    AdaptiveBitrateController, FileTransferManager, NetworkQualityGrade, ReliableUdpChannel,
    SecureConnection, SecureReader, SecureWriter,
};
use nyan_win_capture::{enumerate_monitors, CaptureBackendMode, ScreenCaptureManager};
use nyan_win_input::{ClipboardBridge, InputInjector};
use nyan_win_media::{probe_hardware_video_caps, MfVideoEncoder, WasapiLoopbackCapturer};
use nyan_wire::{
    deserialize_client_hello, deserialize_codec_capabilities, deserialize_key_event,
    deserialize_mouse_event, deserialize_network_feedback, deserialize_ping_payload,
    deserialize_session_config, deserialize_special_action, deserialize_switch_monitor,
    negotiate_video_codec_for_fps, serialize_audio_frame, serialize_auth_result,
    serialize_codec_capabilities, serialize_monitor_list, serialize_ping_payload,
    serialize_server_hello, serialize_video_frame, AudioCodecType, AudioFrameMsg, AuthResultMsg,
    CodecCapabilitiesMsg, DynamicQualityMode, MonitorInfo, MsgType, QualityPreset, ServerHelloMsg,
    SessionConfigMsg, SessionPermissions, VideoCodecType, VideoFrameMsg,
    CODEC_CAP_AV1, CODEC_CAP_FLAG_AUTO_SELECT, CODEC_CAP_FLAG_ENABLE_HYBRID_STILL,
    CODEC_CAP_FLAG_ENABLE_UDP_FEC, CODEC_CAP_FLAG_PREFER_444, CODEC_CAP_H264, CODEC_CAP_HEVC,
    CODEC_CAP_HEVC_444, CODEC_CAP_HYBRID_STILL, CODEC_CAP_UDP_MEDIA_DATAGRAM,
    FEEDBACK_FLAG_NEED_KEYFRAME, PROTOCOL_VERSION,
};
use parking_lot::{Mutex, RwLock};
use std::collections::HashMap;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicU32, AtomicU64, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{mpsc, oneshot, watch};

#[derive(Debug, Clone)]
pub struct HostSessionInfo {
    pub session_id: u64,
    pub client_name: String,
    pub peer_ip: String,
    pub transport_label: String,
    pub active_codec: VideoCodecType,
    pub active_backend: String,
    pub encoder_label: String,
    pub zero_copy_gpu: bool,
    pub udp_fec_active: bool,
    pub fec_recovered_frames: u64,
    pub bytes_sent: u64,
    pub bytes_received: u64,
    pub connected_at_secs: i64,
    pub permissions: SessionPermissions,
    pub current_fps: u8,
    pub current_bitrate_kbps: u32,
    pub render_scale: f32,
    pub dynamic_quality_mode: DynamicQualityMode,
    pub effective_quality: QualityPreset,
    pub quality_level: u8,
    pub network_grade: NetworkQualityGrade,
}

pub struct ApprovalRequest {
    pub session_id: u64,
    pub client_name: String,
    pub peer_ip: String,
    pub default_permissions: SessionPermissions,
    pub responder: oneshot::Sender<(bool, SessionPermissions)>,
}

struct ActiveSessionEntry {
    info: Arc<RwLock<HostSessionInfo>>,
    permissions: Arc<RwLock<SessionPermissions>>,
    shutdown_tx: watch::Sender<bool>,
}

#[derive(Debug, Clone)]
pub struct HostServerStatus {
    pub listening: bool,
    pub listen_port: u16,
    pub error: Option<String>,
}

#[derive(Clone)]
pub struct RemoteHostServer {
    settings: AppSettings,
    status: Arc<RwLock<HostServerStatus>>,
    sessions: Arc<RwLock<HashMap<u64, ActiveSessionEntry>>>,
    next_session_id: Arc<AtomicU64>,
    approval_tx: mpsc::UnboundedSender<ApprovalRequest>,
    rebind_tx: mpsc::UnboundedSender<()>,
    stopped: Arc<AtomicBool>,
}

impl RemoteHostServer {
    /// Starts the host server (TCP listener + incoming Rendezvous P2P/Relay consumer).
    /// Returns `(server_handle, approval_receiver)` so the UI can display incoming approval dialogs.
    pub fn start(
        settings: AppSettings,
        mut incoming_rendezvous_rx: mpsc::UnboundedReceiver<IncomingRendezvousTransport>,
    ) -> (Self, mpsc::UnboundedReceiver<ApprovalRequest>) {
        let (approval_tx, approval_rx) = mpsc::unbounded_channel();
        let (rebind_tx, mut rebind_rx) = mpsc::unbounded_channel();
        let status = Arc::new(RwLock::new(HostServerStatus {
            listening: false,
            listen_port: settings.snapshot().listen_port,
            error: None,
        }));
        let sessions = Arc::new(RwLock::new(HashMap::new()));
        let next_session_id = Arc::new(AtomicU64::new(1));
        let stopped = Arc::new(AtomicBool::new(false));

        let server = Self {
            settings: settings.clone(),
            status: Arc::clone(&status),
            sessions: Arc::clone(&sessions),
            next_session_id: Arc::clone(&next_session_id),
            approval_tx,
            rebind_tx,
            stopped: Arc::clone(&stopped),
        };

        // Task 1: Direct TCP Listener
        let srv_tcp = server.clone();
        tokio::spawn(async move {
            loop {
                if srv_tcp.stopped.load(Ordering::Relaxed) {
                    return;
                }
                let snap = srv_tcp.settings.snapshot();
                if !snap.host_enabled {
                    *srv_tcp.status.write() = HostServerStatus {
                        listening: false,
                        listen_port: snap.listen_port,
                        error: None,
                    };
                    if rebind_rx.recv().await.is_none() {
                        return;
                    }
                    continue;
                }

                let bind_res = (|| -> std::io::Result<TcpListener> {
                    if let Ok(sock) = socket2::Socket::new(
                        socket2::Domain::IPV6,
                        socket2::Type::STREAM,
                        Some(socket2::Protocol::TCP),
                    ) {
                        let _ = sock.set_only_v6(false);
                        let _ = sock.set_reuse_address(true);
                        let v6_addr = std::net::SocketAddr::from((
                            std::net::Ipv6Addr::UNSPECIFIED,
                            snap.listen_port,
                        ));
                        if sock.bind(&v6_addr.into()).is_ok() && sock.listen(128).is_ok() {
                            sock.set_nonblocking(true)?;
                            let std_listener: std::net::TcpListener = sock.into();
                            return TcpListener::from_std(std_listener);
                        }
                    }
                    let std_listener =
                        std::net::TcpListener::bind(format!("0.0.0.0:{}", snap.listen_port))?;
                    std_listener.set_nonblocking(true)?;
                    TcpListener::from_std(std_listener)
                })();
                match bind_res {
                    Ok(listener) => {
                        let actual_port = listener
                            .local_addr()
                            .map(|a| a.port())
                            .unwrap_or(snap.listen_port);
                        *srv_tcp.status.write() = HostServerStatus {
                            listening: true,
                            listen_port: actual_port,
                            error: None,
                        };
                        tracing::info!(port = actual_port, "Nyan-Desk Host TCP listening (dual-stack)");

                        loop {
                            tokio::select! {
                                _ = rebind_rx.recv() => {
                                    break;
                                }
                                accept_res = listener.accept() => {
                                    match accept_res {
                                        Ok((stream, addr)) => {
                                            if srv_tcp.settings.snapshot().host_enabled {
                                                srv_tcp.spawn_tcp_session(
                                                    stream,
                                                    addr.ip().to_canonical().to_string(),
                                                    "TCP 直连".to_string(),
                                                    None,
                                                    None,
                                                );
                                            }
                                        }
                                        Err(e) => {
                                            tracing::warn!(error = %e, "Host accept error");
                                            tokio::time::sleep(Duration::from_millis(100)).await;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    Err(e) => {
                        *srv_tcp.status.write() = HostServerStatus {
                            listening: false,
                            listen_port: snap.listen_port,
                            error: Some(format!("端口 {} 监听失败: {e}", snap.listen_port)),
                        };
                        tokio::select! {
                            _ = rebind_rx.recv() => {}
                            _ = tokio::time::sleep(Duration::from_secs(3)) => {}
                        }
                    }
                }
            }
        });

        // Task 2: Incoming P2P / Relay connections from RendezvousClient
        let srv_rdv = server.clone();
        tokio::spawn(async move {
            while let Some(incoming) = incoming_rendezvous_rx.recv().await {
                if srv_rdv.stopped.load(Ordering::Relaxed) || !srv_rdv.settings.snapshot().host_enabled
                {
                    continue;
                }
                match incoming {
                    IncomingRendezvousTransport::Udp {
                        channel,
                        label,
                        same_account,
                        account_auth_token,
                        ..
                    } => {
                        let peer_ip = channel.peer_addr().ip().to_string();
                        let auth_tok = if same_account {
                            account_auth_token
                        } else {
                            None
                        };
                        srv_rdv.spawn_udp_session(channel, peer_ip, label, auth_tok);
                    }
                    IncomingRendezvousTransport::P2pTcp {
                        stream,
                        label,
                        same_account,
                        account_auth_token,
                        ..
                    } => {
                        let peer_ip = stream
                            .peer_addr()
                            .map(|a| a.ip().to_string())
                            .unwrap_or_else(|_| "P2P".to_string());
                        let auth_tok = if same_account {
                            account_auth_token
                        } else {
                            None
                        };
                        srv_rdv.spawn_tcp_session(stream, peer_ip, label, auth_tok, None);
                    }
                    IncomingRendezvousTransport::TcpRelay {
                        stream,
                        same_account,
                        account_auth_token,
                        upgrade_rx,
                        ..
                    } => {
                        let peer_ip = stream
                            .peer_addr()
                            .map(|a| a.ip().to_string())
                            .unwrap_or_else(|_| "Relay".to_string());
                        let auth_tok = if same_account {
                            account_auth_token
                        } else {
                            None
                        };
                        srv_rdv.spawn_tcp_session(
                            stream,
                            peer_ip,
                            "加密中继".to_string(),
                            auth_tok,
                            upgrade_rx,
                        );
                    }
                }
            }
        });

        (server, approval_rx)
    }

    pub fn notify_config_changed(&self) {
        let _ = self.rebind_tx.send(());
    }

    pub fn status(&self) -> HostServerStatus {
        self.status.read().clone()
    }

    pub fn active_sessions(&self) -> Vec<HostSessionInfo> {
        self.sessions
            .read()
            .values()
            .map(|e| e.info.read().clone())
            .collect()
    }

    pub fn update_session_permissions(&self, session_id: u64, perms: SessionPermissions) {
        if let Some(entry) = self.sessions.read().get(&session_id) {
            *entry.permissions.write() = perms;
            entry.info.write().permissions = perms;
        }
    }

    pub fn disconnect_session(&self, session_id: u64) {
        if let Some(entry) = self.sessions.read().get(&session_id) {
            let _ = entry.shutdown_tx.send(true);
        }
    }

    pub fn stop(&self) {
        self.stopped.store(true, Ordering::SeqCst);
        let _ = self.rebind_tx.send(());
        let ids: Vec<u64> = self.sessions.read().keys().copied().collect();
        for id in ids {
            self.disconnect_session(id);
        }
    }

    fn spawn_tcp_session(
        &self,
        stream: TcpStream,
        peer_ip: String,
        transport_label: String,
        same_account_token: Option<String>,
        upgrade_rx: Option<mpsc::UnboundedReceiver<HotUpgradeTransport>>,
    ) {
        let Ok((reader, writer)) = SecureConnection::from_tcp(stream) else {
            return;
        };
        self.spawn_session(
            reader,
            writer,
            peer_ip,
            transport_label,
            same_account_token,
            upgrade_rx,
        );
    }

    fn spawn_udp_session(
        &self,
        channel: ReliableUdpChannel,
        peer_ip: String,
        transport_label: String,
        same_account_token: Option<String>,
    ) {
        let (reader, writer) = SecureConnection::from_udp(channel);
        self.spawn_session(
            reader,
            writer,
            peer_ip,
            transport_label,
            same_account_token,
            None,
        );
    }

    fn spawn_session(
        &self,
        reader: SecureReader,
        writer: SecureWriter,
        peer_ip: String,
        transport_label: String,
        same_account_token: Option<String>,
        upgrade_rx: Option<mpsc::UnboundedReceiver<HotUpgradeTransport>>,
    ) {
        let session_id = self.next_session_id.fetch_add(1, Ordering::Relaxed);
        let settings = self.settings.clone();
        let sessions = Arc::clone(&self.sessions);
        let approval_tx = self.approval_tx.clone();

        tokio::spawn(async move {
            run_host_client_session(
                session_id,
                reader,
                writer,
                peer_ip,
                transport_label,
                same_account_token,
                upgrade_rx,
                settings,
                sessions,
                approval_tx,
            )
            .await;
        });
    }
}

#[allow(clippy::too_many_arguments)]
async fn run_host_client_session(
    session_id: u64,
    mut reader: SecureReader,
    writer: SecureWriter,
    peer_ip: String,
    transport_label: String,
    same_account_token: Option<String>,
    mut upgrade_rx: Option<mpsc::UnboundedReceiver<HotUpgradeTransport>>,
    settings: AppSettings,
    sessions: Arc<RwLock<HashMap<u64, ActiveSessionEntry>>>,
    approval_tx: mpsc::UnboundedSender<ApprovalRequest>,
) {
    let snap = settings.snapshot();
    let ecdh = match EcdhKeyPair::generate() {
        Ok(k) => k,
        Err(_) => return,
    };
    let server_nonce = match random_bytes(32) {
        Ok(n) => n,
        Err(_) => return,
    };
    let unattended_creds = settings.unattended_credentials();
    let unattended_salt = unattended_creds
        .as_ref()
        .map(|(s, _)| s.clone())
        .unwrap_or_default();

    let id_kp = settings.identity_keypair();
    let challenge =
        build_identity_challenge_message(ecdh.public_key_raw64(), &server_nonce, &snap.device_id);
    let Ok(identity_sig) = id_kp.sign_challenge_message(&challenge) else {
        return;
    };

    let server_hello = ServerHelloMsg {
        protocol_version: PROTOCOL_VERSION,
        host_name: snap.host_name.clone(),
        device_id: snap.device_id.clone(),
        server_ecdh_pub_key: ecdh.public_key_raw64().to_vec(),
        server_nonce: server_nonce.clone(),
        unattended_salt,
        has_unattended_password: unattended_creds.is_some(),
        identity_pub_key: id_kp.public_key_raw64().to_vec(),
        identity_signature: identity_sig.to_vec(),
    };
    if writer
        .send_plaintext_frame(MsgType::ServerHello, serialize_server_hello(&server_hello))
        .is_err()
    {
        return;
    }

    // Receive ClientHello (10s handshake timeout)
    let client_hello_frame =
        match tokio::time::timeout(Duration::from_secs(10), reader.recv_frame()).await {
            Ok(Ok(f)) if f.msg_type == MsgType::ClientHello => f,
            _ => {
                writer.close();
                return;
            }
        };
    let Ok(client_hello) = deserialize_client_hello(&client_hello_frame.payload) else {
        writer.close();
        return;
    };
    if client_hello.protocol_version != PROTOCOL_VERSION {
        writer.close();
        return;
    }

    let Ok(shared_secret) = ecdh.derive_shared_secret(&client_hello.client_ecdh_pub_key) else {
        writer.close();
        return;
    };
    let Ok(keys) = derive_session_keys(&shared_secret, &server_nonce, &client_hello.client_nonce)
    else {
        writer.close();
        return;
    };

    let Ok(send_cipher) = Aes256GcmCipher::new(&keys.s2c_key, &keys.s2c_salt) else {
        writer.close();
        return;
    };
    let Ok(recv_cipher) = Aes256GcmCipher::new(&keys.c2s_key, &keys.c2s_salt) else {
        writer.close();
        return;
    };

    // Upgrade connection to AES-256-GCM immediately before sending AuthResult
    reader.enable_decryption(recv_cipher);
    if writer.enable_encryption(send_cipher).is_err() {
        writer.close();
        return;
    }

    // Verify authentication proofs: temp password, unattended password, or same-account zero-auth token
    let temp_digest = hash_temp_password(&settings.temp_password(), &snap.device_id);
    let expected_temp_proof = compute_auth_proof(
        &keys.auth_key,
        &temp_digest,
        &server_nonce,
        &client_hello.client_nonce,
    );
    let mut auth_ok = !client_hello.temp_password_proof.is_empty()
        && constant_time_equal(&client_hello.temp_password_proof, &expected_temp_proof);

    if !auth_ok {
        if let Some((_, unatt_hash)) = &unattended_creds {
            let expected_unatt = compute_auth_proof(
                &keys.auth_key,
                unatt_hash,
                &server_nonce,
                &client_hello.client_nonce,
            );
            if !client_hello.unattended_proof.is_empty()
                && constant_time_equal(&client_hello.unattended_proof, &expected_unatt)
            {
                auth_ok = true;
            }
        }
    }

    let mut via_same_account = false;
    if let Some(acct_tok) = &same_account_token {
        if !acct_tok.is_empty() && !client_hello.same_account_proof.is_empty() {
            let acct_digest = hash_same_account_token(acct_tok);
            let expected_acct = compute_auth_proof(
                &keys.auth_key,
                &acct_digest,
                &server_nonce,
                &client_hello.client_nonce,
            );
            if constant_time_equal(&client_hello.same_account_proof, &expected_acct) {
                auth_ok = true;
                via_same_account = true;
            }
        }
    }

    let mut permissions = snap.default_permissions;
    let mut reject_reason = String::new();

    if !auth_ok {
        reject_reason = "访问密码错误".to_string();
    } else if snap.require_approval && !via_same_account {
        let (tx, rx) = oneshot::channel();
        let req = ApprovalRequest {
            session_id,
            client_name: client_hello.client_name.clone(),
            peer_ip: peer_ip.clone(),
            default_permissions: permissions,
            responder: tx,
        };
        if approval_tx.send(req).is_ok() {
            match tokio::time::timeout(Duration::from_secs(32), rx).await {
                Ok(Ok((true, granted))) => {
                    permissions = granted;
                }
                Ok(Ok((false, _))) => {
                    auth_ok = false;
                    reject_reason = "远端主机拒绝了本次控制请求".to_string();
                }
                _ => {
                    auth_ok = false;
                    reject_reason = "等待主机人工确认超时".to_string();
                }
            }
        }
    }

    let monitors = enumerate_monitors();
    let auth_res = AuthResultMsg {
        accepted: auth_ok,
        error_message: reject_reason,
        permissions,
        monitors: monitors.clone(),
        active_monitor: monitors.first().map(|m| m.index).unwrap_or(0),
    };
    let _ = writer.send_frame(MsgType::AuthResult, serialize_auth_result(&auth_res));
    if !auth_ok {
        tokio::time::sleep(Duration::from_millis(200)).await;
        writer.close();
        return;
    }

    // Stage 1 & 4: Advertise host hardware codec & transport capabilities right after AuthResult
    let local_hw_caps = probe_hardware_video_caps();
    let mut host_encode_caps = local_hw_caps.encode_caps;
    let mut host_decode_caps = local_hw_caps.decode_caps;
    if !snap.hybrid_still_enabled {
        host_encode_caps &= !CODEC_CAP_HYBRID_STILL;
        host_decode_caps &= !CODEC_CAP_HYBRID_STILL;
    }
    if !snap.udp_fec_datagrams_enabled {
        host_encode_caps &= !CODEC_CAP_UDP_MEDIA_DATAGRAM;
        host_decode_caps &= !CODEC_CAP_UDP_MEDIA_DATAGRAM;
    }
    let mut host_cap_flags = 0u8;
    if snap.auto_select_codec {
        host_cap_flags |= CODEC_CAP_FLAG_AUTO_SELECT;
    }
    if snap.prefer_hevc_444 {
        host_cap_flags |= CODEC_CAP_FLAG_PREFER_444;
    }
    if snap.hybrid_still_enabled {
        host_cap_flags |= CODEC_CAP_FLAG_ENABLE_HYBRID_STILL;
    }
    if snap.udp_fec_datagrams_enabled {
        host_cap_flags |= CODEC_CAP_FLAG_ENABLE_UDP_FEC;
    }
    host_cap_flags |= snap.dynamic_quality_mode.to_cap_flags();
    let host_caps_msg = CodecCapabilitiesMsg {
        encode_caps: host_encode_caps,
        decode_caps: host_decode_caps,
        max_width: 3840,
        max_height: 2160,
        max_fps: 120,
        flags: host_cap_flags,
        reserved: 0,
    };
    let _ = writer.send_frame(
        MsgType::CodecCapabilities,
        serialize_codec_capabilities(&host_caps_msg),
    );

    // Register active session
    let (shutdown_tx, mut shutdown_rx) = watch::channel(false);
    let perms_arc = Arc::new(RwLock::new(permissions));
    let info_arc = Arc::new(RwLock::new(HostSessionInfo {
        session_id,
        client_name: client_hello.client_name.clone(),
        peer_ip: peer_ip.clone(),
        transport_label: transport_label.clone(),
        active_codec: snap.preferred_codec,
        active_backend: "初始化中".to_string(),
        encoder_label: "初始化中".to_string(),
        zero_copy_gpu: false,
        udp_fec_active: false,
        fec_recovered_frames: 0,
        bytes_sent: 0,
        bytes_received: 0,
        connected_at_secs: Utc::now().timestamp(),
        permissions,
        current_fps: snap.target_fps,
        current_bitrate_kbps: 0,
        render_scale: 1.0,
        dynamic_quality_mode: snap.dynamic_quality_mode,
        effective_quality: snap.default_quality,
        quality_level: 75,
        network_grade: NetworkQualityGrade::Excellent,
    }));

    sessions.write().insert(
        session_id,
        ActiveSessionEntry {
            info: Arc::clone(&info_arc),
            permissions: Arc::clone(&perms_arc),
            shutdown_tx: shutdown_tx.clone(),
        },
    );

    // Shared real-time streaming controls between async network loop and capture/audio threads
    let active_config = Arc::new(RwLock::new(SessionConfigMsg {
        preferred_codec: snap.preferred_codec,
        quality: snap.default_quality,
        target_fps: snap.target_fps,
        audio_enabled: snap.audio_enabled,
        clipboard_enabled: snap.clipboard_sync_enabled,
        preferred_audio_codec: snap.preferred_audio_codec,
    }));
    let active_monitor_idx = Arc::new(AtomicI32::new(auth_res.active_monitor));
    let active_monitors = Arc::new(RwLock::new(monitors));
    let force_keyframe = Arc::new(AtomicBool::new(true));
    let config_dirty = Arc::new(AtomicBool::new(true));
    let stop_flag = Arc::new(AtomicBool::new(false));
    let target_audio_bps = Arc::new(AtomicU32::new(48_000));
    let peer_caps = Arc::new(RwLock::new(None::<CodecCapabilitiesMsg>));
    let udp_fec_active = Arc::new(AtomicBool::new(false));

    let init_mon = active_monitors
        .read()
        .first()
        .cloned()
        .unwrap_or_default();
    let abr = Arc::new(Mutex::new(AdaptiveBitrateController::new(
        snap.default_quality,
        snap.target_fps,
        init_mon.width.max(640) as u32,
        init_mon.height.max(360) as u32,
        snap.audio_enabled,
    )));

    let start_instant = Instant::now();

    // ---- Spawn Capture & Adaptive Encode Worker Thread ----
    let cap_writer = writer.clone();
    let cap_stop = Arc::clone(&stop_flag);
    let cap_cfg = Arc::clone(&active_config);
    let cap_mon_idx = Arc::clone(&active_monitor_idx);
    let cap_monitors = Arc::clone(&active_monitors);
    let cap_force_key = Arc::clone(&force_keyframe);
    let cap_cfg_dirty = Arc::clone(&config_dirty);
    let cap_abr = Arc::clone(&abr);
    let cap_info = Arc::clone(&info_arc);
    let cap_audio_bps = Arc::clone(&target_audio_bps);
    let cap_peer_caps = Arc::clone(&peer_caps);
    let cap_udp_fec = Arc::clone(&udp_fec_active);
    let cap_mode: CaptureBackendMode = snap.capture_backend.into();
    let host_hybrid_still_allowed = snap.hybrid_still_enabled;
    let host_default_dq_mode = snap.dynamic_quality_mode;

    let capture_thread = std::thread::Builder::new()
        .name(format!("nyan-host-cap-{session_id}"))
        .spawn(move || {
            let _timer_guard = crate::HighResTimerGuard::new();
            let mut capturer = ScreenCaptureManager::new(cap_mode);
            // Initialize DXGI early so its ID3D11Device can be shared with MfVideoEncoder (Stage 3)
            let _ = capturer.ensure_initialized();
            let mut mf_enc: Option<MfVideoEncoder> = None;
            let mut tile_enc = TileDeltaEncoder::new();
            let mut cur_codec = VideoCodecType::H264;
            let mut use_444 = false;
            let mut hybrid_still_active = false;
            let mut cur_monitor = cap_mon_idx.load(Ordering::Relaxed);
            let mut d3d11_device_changed = false;
            let mut frame_id: u64 = 0;
            let mut last_frame_sent_at = Instant::now();
            let mut last_change_at = Instant::now();
            let mut still_frame_sent = true;

            while !cap_stop.load(Ordering::Relaxed) && !cap_writer.is_closed() {
                let loop_start = Instant::now();
                let now_ms = start_instant.elapsed().as_millis() as i64;

                // Feed UDP telemetry into ABR if running over ReliableUDP
                if let Some(udp_tel) = cap_writer.transport_telemetry() {
                    cap_abr.lock().on_transport_telemetry(&udp_tel, now_ms);
                }

                // Check monitor switch
                let req_mon = cap_mon_idx.load(Ordering::Relaxed);
                if req_mon != cur_monitor {
                    if capturer.select_monitor(req_mon) {
                        let _ = capturer.ensure_initialized();
                        cur_monitor = capturer.active_monitor_index();
                        *cap_monitors.write() = capturer.monitors().to_vec();
                        d3d11_device_changed = true;
                        cap_force_key.store(true, Ordering::Relaxed);
                        cap_cfg_dirty.store(true, Ordering::Relaxed);
                    } else {
                        // Requested monitor no longer exists; reconcile atomic to actual monitor
                        cap_mon_idx.store(cur_monitor, Ordering::Relaxed);
                    }
                }

                // Apply SessionConfig / CodecCapabilities changes (Stage 1, 2 & 3)
                let cfg_snap = *cap_cfg.read();
                if cap_cfg_dirty.swap(false, Ordering::AcqRel) {
                    if d3d11_device_changed {
                        // Force fresh MfVideoEncoder bound to the newly created ID3D11Device so
                        // GPU CopyResource never crosses mismatched D3D11 devices.
                        mf_enc = None;
                        d3d11_device_changed = false;
                    }
                    let peer_caps_opt = *cap_peer_caps.read();
                    cur_codec = if let Some(pc) = peer_caps_opt {
                        let auto_sel = (pc.flags & CODEC_CAP_FLAG_AUTO_SELECT) != 0;
                        negotiate_video_codec_for_fps(
                            host_encode_caps,
                            pc.decode_caps,
                            cfg_snap.preferred_codec,
                            auto_sel,
                            cfg_snap.target_fps,
                        )
                    } else if cfg_snap.preferred_codec == VideoCodecType::TileDelta {
                        VideoCodecType::TileDelta
                    } else {
                        VideoCodecType::H264
                    };

                    use_444 = cur_codec == VideoCodecType::Hevc
                        && (host_encode_caps & CODEC_CAP_HEVC_444) != 0
                        && peer_caps_opt.is_some_and(|pc| {
                            (pc.decode_caps & CODEC_CAP_HEVC_444) != 0
                                && (pc.flags & CODEC_CAP_FLAG_PREFER_444) != 0
                        });

                    hybrid_still_active = host_hybrid_still_allowed
                        && peer_caps_opt.is_some_and(|pc| {
                            (pc.decode_caps & CODEC_CAP_HYBRID_STILL) != 0
                                && (pc.flags & CODEC_CAP_FLAG_ENABLE_HYBRID_STILL) != 0
                        });

                    let active_dq_mode = peer_caps_opt
                        .map(|pc| DynamicQualityMode::from_cap_flags(pc.flags))
                        .unwrap_or(host_default_dq_mode);

                    let mon = capturer.active_monitor();
                    let init_w = mon.width.max(320) as u32;
                    let init_h = mon.height.max(240) as u32;
                    {
                        let mut abr_guard = cap_abr.lock();
                        abr_guard.set_config(
                            cfg_snap.quality,
                            cfg_snap.target_fps,
                            mon.width.max(640) as u32,
                            mon.height.max(360) as u32,
                            cfg_snap.audio_enabled,
                        );
                        abr_guard.set_dynamic_quality_mode(active_dq_mode);
                    }

                    if cur_codec != VideoCodecType::TileDelta {
                        // Try requested/negotiated codec, cascading ONLY through codecs the client
                        // actually declared decode support for (so we never push HEVC to a non-HEVC client).
                        let raw_order: Vec<VideoCodecType> = match cur_codec {
                            VideoCodecType::Av1 => {
                                vec![VideoCodecType::Av1, VideoCodecType::Hevc, VideoCodecType::H264]
                            }
                            VideoCodecType::Hevc => {
                                vec![VideoCodecType::Hevc, VideoCodecType::H264]
                            }
                            _ => vec![VideoCodecType::H264],
                        };
                        let fallback_order: Vec<VideoCodecType> = raw_order
                            .into_iter()
                            .filter(|c| match peer_caps_opt {
                                Some(pc) => {
                                    let bit = match c {
                                        VideoCodecType::Av1 => CODEC_CAP_AV1,
                                        VideoCodecType::Hevc => CODEC_CAP_HEVC,
                                        VideoCodecType::H264 => CODEC_CAP_H264,
                                        _ => 0,
                                    };
                                    (pc.decode_caps & bit) != 0
                                }
                                None => true,
                            })
                            .collect();
                        let mut initialized = false;
                        for candidate in fallback_order {
                            let need_new = mf_enc
                                .as_ref()
                                .is_none_or(|e| e.codec_type() != candidate);
                            if need_new {
                                let mut fresh = MfVideoEncoder::new(candidate);
                                fresh.set_prefer_444(
                                    candidate == VideoCodecType::Hevc && use_444,
                                );
                                if let Some(dev) = capturer.d3d11_device() {
                                    fresh.attach_d3d11_device(dev.clone());
                                }
                                mf_enc = Some(fresh);
                            } else if let Some(enc) = mf_enc.as_mut() {
                                enc.set_prefer_444(candidate == VideoCodecType::Hevc && use_444);
                            }

                            if let Some(enc) = mf_enc.as_mut() {
                                if enc.configure(
                                    init_w,
                                    init_h,
                                    cfg_snap.target_fps,
                                    cfg_snap.quality,
                                ) {
                                    cur_codec = candidate;
                                    initialized = true;
                                    break;
                                }
                            }
                            mf_enc = None;
                        }
                        if !initialized {
                            tracing::warn!("All MF video encoders unavailable, falling back to Tile-Delta");
                            cur_codec = VideoCodecType::TileDelta;
                        }
                    } else {
                        mf_enc = None;
                    }

                    cap_abr.lock().set_video_codec(cur_codec);
                    tile_enc.configure(
                        init_w,
                        init_h,
                        cfg_snap.target_fps,
                        cfg_snap.quality,
                    );
                    still_frame_sent = false;
                    cap_force_key.store(true, Ordering::Relaxed);
                }

                // Evaluate closed-loop ABR decision using media backlog ONLY (excludes Bulk!)
                let media_backlog = cap_writer.media_backlog_bytes();
                let decision = cap_abr.lock().evaluate(now_ms, media_backlog);

                // Dynamically tune TCP kernel send buffer & Opus audio bitrate
                cap_writer.set_tcp_send_buffer_size(decision.recommended_tcp_sndbuf_bytes);
                cap_audio_bps.store(decision.target_audio_bitrate_bps, Ordering::Relaxed);

                let zero_copy_gpu = cur_codec != VideoCodecType::TileDelta
                    && capturer.is_dxgi_active()
                    && mf_enc.as_ref().is_some_and(|e| e.is_zero_copy_gpu());
                let enc_label = if cur_codec == VideoCodecType::TileDelta {
                    "Tile-Delta".to_string()
                } else {
                    mf_enc
                        .as_ref()
                        .map(|e| e.encoder_label().to_string())
                        .unwrap_or_else(|| cur_codec.label().to_string())
                };

                // Update live dashboard snapshot
                {
                    let mut info = cap_info.write();
                    info.active_codec = cur_codec;
                    info.active_backend = capturer.active_backend_label().to_string();
                    info.encoder_label = enc_label;
                    info.zero_copy_gpu = zero_copy_gpu;
                    info.udp_fec_active = cap_udp_fec.load(Ordering::Relaxed);
                    info.fec_recovered_frames = cap_writer
                        .transport_telemetry()
                        .map(|t| t.fec_recovered_frames)
                        .unwrap_or(0);
                    info.bytes_sent = cap_writer.bytes_sent();
                    info.bytes_received = cap_writer.bytes_received();
                    info.current_fps = decision.effective_fps;
                    info.current_bitrate_kbps = decision.target_video_bitrate_bps / 1000;
                    info.render_scale = decision.render_scale;
                    info.dynamic_quality_mode = decision.dynamic_quality_mode;
                    info.effective_quality = decision.effective_quality;
                    info.quality_level = decision.quality_level;
                    info.network_grade = decision.network_grade;
                }

                let frame_interval_us =
                    (1_000_000u64 / (decision.effective_fps.max(10) as u64)).max(8_000);

                // Pre-encode skip when media queue is saturated — preserves video DPB (NO keyframe storm!)
                let must_key = cap_force_key.load(Ordering::Acquire);
                if decision.should_skip_encode && !must_key {
                    std::thread::sleep(Duration::from_micros(frame_interval_us.min(20_000)));
                    continue;
                }

                let cap_timeout = ((frame_interval_us / 1000) / 2).clamp(2, 16) as u32;

                // ---- Stage 3 True Zero-Copy GPU Path: DXGI VRAM Texture -> D3D11 VideoProcessor -> HW MFT ----
                if zero_copy_gpu {
                    match capturer.capture_gpu_frame(cap_timeout, now_ms) {
                        Ok(Some(gpu_f)) => {
                            last_change_at = Instant::now();
                            still_frame_sent = false;
                            cap_abr
                                .lock()
                                .set_source_dimensions(gpu_f.width, gpu_f.height);
                            let force_key_now = cap_force_key.swap(false, Ordering::AcqRel);
                            let pkt_opt = if let Some(enc) = mf_enc.as_mut() {
                                enc.set_target_bitrate_bps(decision.target_video_bitrate_bps);
                                enc.set_render_scale(decision.render_scale);
                                enc.set_dynamic_quality(decision.quality_level);
                                enc.encode_gpu_texture(
                                    &gpu_f.texture,
                                    gpu_f.width,
                                    gpu_f.height,
                                    now_ms,
                                    force_key_now,
                                )
                            } else {
                                None
                            };
                            if let Some(pkt) = pkt_opt {
                                frame_id += 1;
                                let msg = VideoFrameMsg {
                                    frame_id,
                                    timestamp_ms: now_ms,
                                    codec: pkt.codec,
                                    width: pkt.width as u16,
                                    height: pkt.height as u16,
                                    monitor_index: gpu_f.monitor_index,
                                    is_key_frame: pkt.is_key_frame,
                                    payload: pkt.payload,
                                };
                                let wire_payload = serialize_video_frame(&msg);
                                cap_abr
                                    .lock()
                                    .on_frame_encoded(frame_id, now_ms, wire_payload.len());
                                let _ = cap_writer.send_frame(MsgType::VideoFrame, wire_payload);
                                last_frame_sent_at = Instant::now();
                            }
                        }
                        Err(_) => {
                            // DXGI surface lost (e.g. UAC / mode change): re-init capturer & re-attach D3D11 device
                            let _ = capturer.ensure_initialized();
                            d3d11_device_changed = true;
                            cap_cfg_dirty.store(true, Ordering::Release);
                        }
                        Ok(None) => {
                            if must_key {
                                if let Some(cpu_f) = capturer.readback_last_gpu_frame(now_ms) {
                                    cap_abr
                                        .lock()
                                        .set_source_dimensions(cpu_f.width, cpu_f.height);
                                    let _ = cap_force_key.swap(false, Ordering::AcqRel);
                                    if let Some(enc) = mf_enc.as_mut() {
                                        enc.set_target_bitrate_bps(decision.target_video_bitrate_bps);
                                        enc.set_render_scale(decision.render_scale);
                                        enc.set_dynamic_quality(decision.quality_level);
                                        if let Some(pkt) = enc.encode(&cpu_f, true) {
                                            frame_id += 1;
                                            let msg = VideoFrameMsg {
                                                frame_id,
                                                timestamp_ms: now_ms,
                                                codec: pkt.codec,
                                                width: pkt.width as u16,
                                                height: pkt.height as u16,
                                                monitor_index: cpu_f.monitor_index,
                                                is_key_frame: pkt.is_key_frame,
                                                payload: pkt.payload,
                                            };
                                            let wire_payload = serialize_video_frame(&msg);
                                            cap_abr
                                                .lock()
                                                .on_frame_encoded(frame_id, now_ms, wire_payload.len());
                                            let _ = cap_writer.send_frame(MsgType::VideoFrame, wire_payload);
                                            last_frame_sent_at = Instant::now();
                                        }
                                    }
                                }
                            } else if hybrid_still_active
                                && decision.allow_still_frame
                                && !still_frame_sent
                                && !use_444
                                && last_change_at.elapsed() >= Duration::from_millis(260)
                                && media_backlog < 32 * 1024
                            {
                                // Stage 2: Lazy 1-frame readback + 4:4:4 crisp lossless/Q92 StillFrame!
                                if let Some(cpu_f) = capturer.readback_last_gpu_frame(now_ms) {
                                    let max_still_bytes = decision.still_frame_max_bytes.max(36_000);
                                    if let Some(pkt) =
                                        tile_enc.encode_crisp_still_frame(&cpu_f, max_still_bytes)
                                    {
                                        frame_id += 1;
                                        let msg = VideoFrameMsg {
                                            frame_id,
                                            timestamp_ms: now_ms,
                                            codec: VideoCodecType::TileDelta,
                                            width: pkt.width as u16,
                                            height: pkt.height as u16,
                                            monitor_index: cpu_f.monitor_index,
                                            is_key_frame: true,
                                            payload: pkt.payload,
                                        };
                                        let wire_payload = serialize_video_frame(&msg);
                                        cap_abr
                                            .lock()
                                            .on_frame_encoded(frame_id, now_ms, wire_payload.len());
                                        let _ = cap_writer.send_frame(MsgType::StillFrame, wire_payload);
                                        still_frame_sent = true;
                                        last_frame_sent_at = Instant::now();
                                    }
                                }
                            } else if last_frame_sent_at.elapsed() >= Duration::from_secs(5) {
                                std::thread::sleep(Duration::from_millis(12));
                            }
                        }
                    }
                } else {
                    // ---- CPU Path (GDI, Tile-Delta, or software MFT) ----
                    let captured_opt = match capturer.capture_frame(cap_timeout, now_ms) {
                        Ok(opt) => opt,
                        Err(_) => None,
                    };

                    let mut emit_still_frame = false;
                    let frame_to_encode = match captured_opt {
                        Some(f) => {
                            last_change_at = Instant::now();
                            still_frame_sent = false;
                            Some((f, false))
                        }
                        None => {
                            if must_key {
                                capturer.last_frame().cloned().map(|mut f| {
                                    f.timestamp_ms = now_ms;
                                    (f, false)
                                })
                            } else if cur_codec == VideoCodecType::TileDelta
                                && tile_enc.needs_progressive_refresh()
                                && last_change_at.elapsed() >= Duration::from_millis(240)
                            {
                                capturer.last_frame().cloned().map(|mut f| {
                                    f.timestamp_ms = now_ms;
                                    (f, true)
                                })
                            } else if cur_codec != VideoCodecType::TileDelta
                                && hybrid_still_active
                                && decision.allow_still_frame
                                && !still_frame_sent
                                && !use_444
                                && last_change_at.elapsed() >= Duration::from_millis(260)
                                && media_backlog < 32 * 1024
                            {
                                emit_still_frame = true;
                                capturer.last_frame().cloned().map(|mut f| {
                                    f.timestamp_ms = now_ms;
                                    (f, false)
                                })
                            } else {
                                None
                            }
                        }
                    };

                    if let Some((frame, is_progressive_refresh)) = frame_to_encode {
                        cap_abr
                            .lock()
                            .set_source_dimensions(frame.width, frame.height);

                        if emit_still_frame {
                            let max_still_bytes = decision.still_frame_max_bytes.max(36_000);
                            if let Some(pkt) =
                                tile_enc.encode_crisp_still_frame(&frame, max_still_bytes)
                            {
                                frame_id += 1;
                                let msg = VideoFrameMsg {
                                    frame_id,
                                    timestamp_ms: now_ms,
                                    codec: VideoCodecType::TileDelta,
                                    width: pkt.width as u16,
                                    height: pkt.height as u16,
                                    monitor_index: frame.monitor_index,
                                    is_key_frame: true,
                                    payload: pkt.payload,
                                };
                                let wire_payload = serialize_video_frame(&msg);
                                cap_abr
                                    .lock()
                                    .on_frame_encoded(frame_id, now_ms, wire_payload.len());
                                let _ = cap_writer.send_frame(MsgType::StillFrame, wire_payload);
                                still_frame_sent = true;
                                last_frame_sent_at = Instant::now();
                            }
                        } else {
                            let force_key_now = cap_force_key.swap(false, Ordering::AcqRel);
                            let encoded_opt = if cur_codec != VideoCodecType::TileDelta {
                                if let Some(enc) = mf_enc.as_mut() {
                                    enc.set_target_bitrate_bps(decision.target_video_bitrate_bps);
                                    enc.set_render_scale(decision.render_scale);
                                    enc.set_dynamic_quality(decision.quality_level);
                                    enc.encode(&frame, force_key_now)
                                } else {
                                    None
                                }
                            } else {
                                tile_enc.set_target_bitrate_bps(decision.target_video_bitrate_bps);
                                tile_enc.set_render_scale(decision.render_scale);
                                tile_enc.set_dynamic_quality(decision.quality_level);
                                if is_progressive_refresh {
                                    tile_enc.encode_progressive_refresh(&frame)
                                } else {
                                    tile_enc.encode(&frame, force_key_now)
                                }
                            };

                            if let Some(pkt) = encoded_opt {
                                frame_id += 1;
                                let msg = VideoFrameMsg {
                                    frame_id,
                                    timestamp_ms: now_ms,
                                    codec: pkt.codec,
                                    width: pkt.width as u16,
                                    height: pkt.height as u16,
                                    monitor_index: frame.monitor_index,
                                    is_key_frame: pkt.is_key_frame,
                                    payload: pkt.payload,
                                };
                                let wire_payload = serialize_video_frame(&msg);
                                cap_abr
                                    .lock()
                                    .on_frame_encoded(frame_id, now_ms, wire_payload.len());
                                let _ = cap_writer.send_frame(MsgType::VideoFrame, wire_payload);
                                last_frame_sent_at = Instant::now();
                            }
                        }
                    } else if last_frame_sent_at.elapsed() >= Duration::from_secs(5) {
                        // Nothing changed for 5s; sleep gently
                        std::thread::sleep(Duration::from_millis(12));
                    }
                }

                // Pace capture loop precisely to effective_fps (supports true 90/120 FPS on Windows)
                let target_dur = Duration::from_micros(frame_interval_us);
                let elapsed = loop_start.elapsed();
                if elapsed < target_dur {
                    let remain = target_dur - elapsed;
                    let high_fps_active = target_dur <= Duration::from_millis(12)
                        && last_change_at.elapsed() < Duration::from_millis(500);
                    if high_fps_active {
                        if remain > Duration::from_millis(2) {
                            std::thread::sleep(remain - Duration::from_micros(1_500));
                        }
                        while loop_start.elapsed() < target_dur {
                            std::hint::spin_loop();
                        }
                    } else {
                        std::thread::sleep(remain);
                    }
                }
            }
        })
        .ok();

    // ---- Start WASAPI Loopback Audio Capture with Dynamic Opus Bitrate (supports mid-session toggle) ----
    let start_audio_capturer = || -> WasapiLoopbackCapturer {
        let aud_writer = writer.clone();
        let aud_cfg = Arc::clone(&active_config);
        let aud_perms = Arc::clone(&perms_arc);
        let aud_bps = Arc::clone(&target_audio_bps);
        let mut opus_enc = OpusStereoEncoder::new(48_000);
        let mut applied_opus_bps = 48_000u32;
        let mut audio_seq = 0u64;
        WasapiLoopbackCapturer::start(move |pcm_stereo| {
            if aud_writer.is_closed() {
                return;
            }
            let perms = *aud_perms.read();
            let cfg = *aud_cfg.read();
            if !perms.allow_audio || !cfg.audio_enabled {
                return;
            }

            if cfg.preferred_audio_codec == AudioCodecType::Opus {
                if let Some(enc) = opus_enc.as_mut() {
                    let desired_bps = aud_bps.load(Ordering::Relaxed);
                    if desired_bps != applied_opus_bps {
                        enc.set_bitrate_bps(desired_bps as i32);
                        applied_opus_bps = desired_bps;
                    }
                    let packets = enc.encode_pcm(pcm_stereo);
                    for payload in packets {
                        audio_seq += 1;
                        let msg = AudioFrameMsg {
                            seq: audio_seq,
                            sample_rate: 48_000,
                            channels: 2,
                            codec: AudioCodecType::Opus as u8,
                            payload,
                        };
                        let _ =
                            aud_writer.send_frame(MsgType::AudioFrame, serialize_audio_frame(&msg));
                    }
                    return;
                }
            }

            audio_seq += 1;
            let msg = AudioFrameMsg {
                seq: audio_seq,
                sample_rate: 48_000,
                channels: 2,
                codec: AudioCodecType::ImaAdpcm as u8,
                payload: encode_ima_adpcm_stereo(pcm_stereo),
            };
            let _ = aud_writer.send_frame(MsgType::AudioFrame, serialize_audio_frame(&msg));
        })
    };

    let mut audio_capturer = if permissions.allow_audio && snap.audio_enabled {
        Some(start_audio_capturer())
    } else {
        None
    };

    enum CompletedHostUpgrade {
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
    }
    let (completed_upg_tx, mut completed_upg_rx) =
        mpsc::unbounded_channel::<CompletedHostUpgrade>();

    // ---- Main Async Control, Input, Clipboard & File Transfer Loop ----
    let mut clipboard = ClipboardBridge::new();
    let mut file_mgr = FileTransferManager::new();
    let default_recv_dir = dirs::desktop_dir().unwrap_or_else(|| PathBuf::from("."));
    let mut maint_tick = tokio::time::interval(Duration::from_millis(25));
    let mut clip_counter = 0u32;
    let mut last_rx_at = Instant::now();
    let mut sent_disconnect = false;

    loop {
        tokio::select! {
            _ = shutdown_rx.changed() => {
                if *shutdown_rx.borrow() {
                    let _ = writer.send_frame(
                        MsgType::Disconnect,
                        "主机已主动断开连接".as_bytes().to_vec(),
                    );
                    sent_disconnect = true;
                    break;
                }
            }
            maybe_upg = async {
                match upgrade_rx.as_mut() {
                    Some(rx) => rx.recv().await,
                    None => std::future::pending().await,
                }
            } => {
                upgrade_rx = None;
                if let Some(upg) = maybe_upg {
                    // Run 3s NYUP handshake off the main select loop so input, Ping/Pong, and file
                    // transfer never stall while waiting for the peer's NYUP packet.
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
                                    true,
                                    &session_token,
                                    Duration::from_secs(3),
                                )
                                .await
                                {
                                    Ok((udp_rx, udp_tx, leftover, new_keys)) => {
                                        let _ = done_tx.send(CompletedHostUpgrade::Udp {
                                            udp_rx,
                                            udp_tx,
                                            leftover,
                                            new_keys,
                                            label,
                                        });
                                    }
                                    Err(e) => {
                                        tracing::warn!(
                                            session_id,
                                            error = %e,
                                            "Host P2P UDP hot-upgrade handshake failed; staying on Relay"
                                        );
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
                                    true,
                                    &session_token,
                                    Duration::from_secs(3),
                                )
                                .await
                                {
                                    Ok((stream, new_keys)) => {
                                        let _ = done_tx.send(CompletedHostUpgrade::Tcp {
                                            stream,
                                            new_keys,
                                            label,
                                        });
                                    }
                                    Err(e) => {
                                        tracing::warn!(
                                            session_id,
                                            error = %e,
                                            "Host P2P TCP hot-upgrade handshake failed; staying on Relay"
                                        );
                                    }
                                }
                            }
                        }
                    });
                }
            }
            Some(done_upg) = completed_upg_rx.recv() => {
                match done_upg {
                    CompletedHostUpgrade::Udp {
                        udp_rx,
                        udp_tx,
                        leftover,
                        new_keys,
                        label,
                    } => {
                        if let (Ok(send_c), Ok(recv_c)) = (
                            Aes256GcmCipher::new(&new_keys.s2c_key, &new_keys.s2c_salt),
                            Aes256GcmCipher::new(&new_keys.c2s_key, &new_keys.c2s_salt),
                        ) {
                            let new_peer_ip = udp_tx.peer_addr().ip().to_canonical().to_string();
                            reader.hot_swap_to_udp(
                                udp_rx,
                                udp_tx.clone(),
                                recv_c,
                                leftover,
                            );
                            if writer.hot_swap_to_udp(udp_tx, send_c).is_ok() {
                                let want_fec = snap.udp_fec_datagrams_enabled
                                    && peer_caps.read().is_some_and(|pc| {
                                        (pc.decode_caps & CODEC_CAP_UDP_MEDIA_DATAGRAM) != 0
                                            && (pc.flags & CODEC_CAP_FLAG_ENABLE_UDP_FEC) != 0
                                    });
                                writer.enable_udp_media_datagrams(want_fec);
                                udp_fec_active.store(want_fec, Ordering::Relaxed);
                                force_keyframe.store(true, Ordering::Release);
                                let mut inf = info_arc.write();
                                inf.peer_ip = new_peer_ip;
                                inf.transport_label = format!("{label} · 热升级");
                                inf.udp_fec_active = writer.udp_media_datagrams_enabled();
                                tracing::info!(
                                    session_id,
                                    label = %inf.transport_label,
                                    udp_fec = inf.udp_fec_active,
                                    "Host seamlessly hot-upgraded Relay -> P2P UDP"
                                );
                            }
                        }
                    }
                    CompletedHostUpgrade::Tcp {
                        stream,
                        new_keys,
                        label,
                    } => {
                        if let (Ok(peer_a), Ok(send_c), Ok(recv_c)) = (
                            stream.peer_addr(),
                            Aes256GcmCipher::new(&new_keys.s2c_key, &new_keys.s2c_salt),
                            Aes256GcmCipher::new(&new_keys.c2s_key, &new_keys.c2s_salt),
                        ) {
                            let (r_half, w_half) = stream.into_split();
                            reader.hot_swap_to_tcp(r_half, recv_c);
                            if writer.hot_swap_to_tcp(w_half, peer_a, send_c).is_ok() {
                                udp_fec_active.store(false, Ordering::Relaxed);
                                force_keyframe.store(true, Ordering::Release);
                                let mut inf = info_arc.write();
                                inf.peer_ip = peer_a.ip().to_canonical().to_string();
                                inf.transport_label = format!("{label} · 热升级");
                                inf.udp_fec_active = false;
                                tracing::info!(
                                    session_id,
                                    label = %inf.transport_label,
                                    "Host seamlessly hot-upgraded Relay -> P2P TCP"
                                );
                            }
                        }
                    }
                }
            }
            _ = maint_tick.tick() => {
                if writer.is_closed() {
                    break;
                }
                // Application-level TCP liveness guard (clients send Ping every 1s & feedback every 200ms)
                if !writer.is_udp() && last_rx_at.elapsed() >= Duration::from_secs(20) {
                    tracing::warn!(session_id, "Host TCP session idle liveness timeout (20s)");
                    break;
                }
                // Pump active file transfer chunks under bulk backpressure
                file_mgr.pump_outgoing(&writer);

                // Poll host clipboard & dynamic audio toggle every ~300ms
                clip_counter = clip_counter.wrapping_add(1);
                if clip_counter % 12 == 0 {
                    let perms = *perms_arc.read();
                    let cfg = *active_config.read();
                    if audio_capturer.is_none() && perms.allow_audio && snap.audio_enabled {
                        audio_capturer = Some(start_audio_capturer());
                    }
                    if perms.allow_clipboard && cfg.clipboard_enabled {
                        if let Some(text) = clipboard.poll_changed_text() {
                            let _ = writer.send_frame(MsgType::ClipboardText, text.into_bytes());
                        }
                    }
                }
            }
            frame_res = reader.recv_frame() => {
                let Ok(frame) = frame_res else {
                    break;
                };
                last_rx_at = Instant::now();
                let now_ms = start_instant.elapsed().as_millis() as i64;
                let perms = *perms_arc.read();

                match frame.msg_type {
                    MsgType::Ping => {
                        if let Ok((ts, last_rtt)) = deserialize_ping_payload(&frame.payload) {
                            if last_rtt > 0 {
                                abr.lock().on_ping_rtt(last_rtt, now_ms);
                            }
                            let _ = writer
                                .send_frame(MsgType::Pong, serialize_ping_payload(ts, last_rtt));
                        }
                    }
                    MsgType::Pong => {
                        if let Ok((ts, _)) = deserialize_ping_payload(&frame.payload) {
                            let rtt = (now_ms - ts).clamp(1, 5000) as u32;
                            abr.lock().on_ping_rtt(rtt, now_ms);
                        }
                    }
                    MsgType::NetworkFeedback => {
                        if let Ok(fb) = deserialize_network_feedback(&frame.payload) {
                            abr.lock().on_network_feedback(&fb, now_ms);
                            if (fb.flags & FEEDBACK_FLAG_NEED_KEYFRAME) != 0 {
                                force_keyframe.store(true, Ordering::Release);
                            }
                        }
                    }
                    MsgType::SessionConfig => {
                        if let Ok(new_cfg) = deserialize_session_config(&frame.payload) {
                            *active_config.write() = new_cfg;
                            config_dirty.store(true, Ordering::Release);
                        }
                    }
                    MsgType::CodecCapabilities => {
                        if let Ok(pc) = deserialize_codec_capabilities(&frame.payload) {
                            *peer_caps.write() = Some(pc);
                            config_dirty.store(true, Ordering::Release);
                            if writer.is_udp() {
                                let want_fec = snap.udp_fec_datagrams_enabled
                                    && (pc.decode_caps & CODEC_CAP_UDP_MEDIA_DATAGRAM) != 0
                                    && (pc.flags & CODEC_CAP_FLAG_ENABLE_UDP_FEC) != 0;
                                writer.enable_udp_media_datagrams(want_fec);
                                udp_fec_active.store(want_fec, Ordering::Relaxed);
                            }
                        }
                    }
                    MsgType::SwitchMonitor => {
                        if let Ok(idx) = deserialize_switch_monitor(&frame.payload) {
                            let mons = enumerate_monitors();
                            *active_monitors.write() = mons.clone();
                            let valid_idx = if mons.iter().any(|m| m.index == idx) {
                                active_monitor_idx.store(idx, Ordering::Relaxed);
                                idx
                            } else {
                                active_monitor_idx.load(Ordering::Relaxed)
                            };
                            let _ = writer.send_frame(
                                MsgType::MonitorList,
                                serialize_monitor_list(&mons, valid_idx),
                            );
                        }
                    }
                    MsgType::RequestKeyframe => {
                        force_keyframe.store(true, Ordering::Release);
                    }
                    MsgType::MouseEvent => {
                        if perms.allow_input {
                            if let Ok(m) = deserialize_mouse_event(&frame.payload) {
                                let cur_idx = active_monitor_idx.load(Ordering::Relaxed);
                                let mon = active_monitors
                                    .read()
                                    .iter()
                                    .find(|mi| mi.index == cur_idx)
                                    .cloned()
                                    .unwrap_or_else(MonitorInfo::default);
                                InputInjector::inject_mouse(&m, &mon);
                            }
                        }
                    }
                    MsgType::KeyEvent => {
                        if perms.allow_input {
                            if let Ok(k) = deserialize_key_event(&frame.payload) {
                                InputInjector::inject_key(&k);
                            }
                        }
                    }
                    MsgType::SpecialAction => {
                        if perms.allow_input {
                            if let Ok(act) = deserialize_special_action(&frame.payload) {
                                InputInjector::inject_special_action(act);
                            }
                        }
                    }
                    MsgType::ClipboardText => {
                        if perms.allow_clipboard && active_config.read().clipboard_enabled {
                            if let Ok(text) = std::str::from_utf8(&frame.payload) {
                                clipboard.set_text(text);
                            }
                        }
                    }
                    MsgType::FileListRequest => {
                        if perms.allow_file_transfer {
                            file_mgr.handle_file_list_request(&frame.payload, &writer);
                        } else {
                            file_mgr.reject_list_request(
                                &frame.payload,
                                "远端主机未允许文件传输",
                                &writer,
                            );
                        }
                    }
                    MsgType::FileMkdirRequest => {
                        if perms.allow_file_transfer {
                            file_mgr.handle_file_mkdir_request(&frame.payload, &writer);
                        } else {
                            file_mgr.reject_mkdir_request(
                                &frame.payload,
                                "远端主机未允许文件传输",
                                &writer,
                            );
                        }
                    }
                    MsgType::FileTransferOffer => {
                        if perms.allow_file_transfer {
                            file_mgr.handle_offer(&frame.payload, &default_recv_dir, &writer);
                        } else {
                            file_mgr.reject_offer(
                                &frame.payload,
                                "远端主机未允许文件传输",
                                &writer,
                            );
                        }
                    }
                    MsgType::FileTransferAccept => {
                        if perms.allow_file_transfer {
                            file_mgr.handle_accept(&frame.payload);
                        }
                    }
                    MsgType::FileTransferChunk => {
                        if perms.allow_file_transfer {
                            file_mgr.handle_chunk(&frame.payload, &writer);
                        }
                    }
                    MsgType::FileTransferComplete => {
                        if perms.allow_file_transfer {
                            file_mgr.handle_complete(&frame.payload, &writer);
                        }
                    }
                    MsgType::FileTransferCancel => {
                        file_mgr.handle_cancel(&frame.payload);
                    }
                    MsgType::Disconnect => {
                        break;
                    }
                    _ => {}
                }
            }
        }
    }

    stop_flag.store(true, Ordering::SeqCst);
    if sent_disconnect {
        writer.close_graceful();
        tokio::time::sleep(Duration::from_millis(60)).await;
    } else {
        writer.close();
    }
    sessions.write().remove(&session_id);
    let _ = tokio::task::spawn_blocking(move || {
        if let Some(mut ac) = audio_capturer {
            ac.stop();
        }
        if let Some(handle) = capture_thread {
            let _ = handle.join();
        }
    })
    .await;
}
