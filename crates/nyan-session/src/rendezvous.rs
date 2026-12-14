//! Async Rendezvous client for `Nyan-Desk-Service`:
//! - TCP or TLS 1.3 signaling (`tokio-rustls` with SHA-256 certificate fingerprint pinning)
//! - Dual-port UDP STUN NAT-type probing (`OpenOrCone` vs `Symmetric`)
//! - Mandatory member account login/logout & same-account peer discovery
//! - Coordinated IPv6-first P2P UDP hole-punching + automatic TCP Relay (`NYRL`) fallback

use crate::lan::local_ip_addresses;
use crate::settings::AppSettings;
use nyan_crypto::{format_sha256_fingerprint, normalize_fingerprint};
use nyan_transport::{
    parse_udp_endpoint, PreparedUdpSocket, ReliableUdpChannel,
};
use nyan_wire::{
    build_stun_probe_packet, parse_stun_probe_response, AccountPeerItem, ClientSignal, NatType,
    RelayHandshake, RelayRole, ServerSignal, MAX_SIGNAL_FRAME_LEN, RELAY_RESPONSE_OK,
};
use parking_lot::RwLock;
use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::pki_types::{CertificateDer, ServerName, UnixTime};
use rustls::{ClientConfig, DigitallySignedStruct, SignatureScheme};
use std::collections::HashMap;
use std::net::{IpAddr, SocketAddr};
use std::sync::Arc;
use std::time::Duration;
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};
use tokio::net::TcpStream;
use tokio::sync::{mpsc, oneshot};
use tokio_rustls::TlsConnector;

#[derive(Debug, Clone)]
pub struct RendezvousStatus {
    pub registered: bool,
    pub status_text: String,
    pub nat_type: NatType,
    pub observed_ip: String,
    pub account_peers: Vec<AccountPeerItem>,
}

impl Default for RendezvousStatus {
    fn default() -> Self {
        Self {
            registered: false,
            status_text: "未启用中继服务".to_string(),
            nat_type: NatType::Unknown,
            observed_ip: String::new(),
            account_peers: Vec::new(),
        }
    }
}

#[derive(Debug, Clone)]
pub struct AccountLoginResponse {
    pub ok: bool,
    pub username: String,
    pub display_name: String,
    pub session_token: String,
    pub message: String,
}

/// An incoming P2P or Relay connection established on behalf of the local Host server.
pub enum IncomingRendezvousTransport {
    Udp {
        channel: ReliableUdpChannel,
        peer_name: String,
        same_account: bool,
        account_auth_token: Option<String>,
    },
    TcpRelay {
        stream: TcpStream,
        peer_name: String,
        same_account: bool,
        account_auth_token: Option<String>,
    },
}

/// Result of an outgoing device-ID connection dialed via Rendezvous (P2P or Relay).
pub enum OutgoingRendezvousTransport {
    Udp {
        channel: ReliableUdpChannel,
        peer_name: String,
        same_account: bool,
        account_auth_token: Option<String>,
    },
    TcpRelay {
        stream: TcpStream,
        peer_name: String,
        same_account: bool,
        account_auth_token: Option<String>,
    },
}

enum RendezvousCmd {
    Reconfigure,
    LoginAccount {
        username: String,
        password: String,
        reply: oneshot::Sender<AccountLoginResponse>,
    },
    LogoutAccount,
    RefreshAccountPeers,
    ConnectDevice {
        target_device_id: String,
        prefer_p2p: bool,
        reply: oneshot::Sender<Result<OutgoingRendezvousTransport, String>>,
    },
    Stop,
}

#[derive(Clone)]
pub struct RendezvousClient {
    cmd_tx: mpsc::UnboundedSender<RendezvousCmd>,
    status: Arc<RwLock<RendezvousStatus>>,
}

impl RendezvousClient {
    pub fn start(
        settings: AppSettings,
        incoming_host_tx: mpsc::UnboundedSender<IncomingRendezvousTransport>,
    ) -> Self {
        let (cmd_tx, cmd_rx) = mpsc::unbounded_channel();
        let status = Arc::new(RwLock::new(RendezvousStatus::default()));

        let t_status = Arc::clone(&status);
        tokio::spawn(async move {
            run_rendezvous_actor(settings, cmd_rx, incoming_host_tx, t_status).await;
        });

        Self { cmd_tx, status }
    }

    pub fn status(&self) -> RendezvousStatus {
        self.status.read().clone()
    }

    pub fn is_registered(&self) -> bool {
        self.status.read().registered
    }

    pub fn is_same_account_peer(&self, device_id: &str) -> bool {
        let norm: String = device_id.chars().filter(|c| c.is_ascii_digit()).collect();
        if norm.is_empty() {
            return false;
        }
        self.status
            .read()
            .account_peers
            .iter()
            .any(|p| p.device_id == norm)
    }

    pub fn reconfigure(&self) {
        let _ = self.cmd_tx.send(RendezvousCmd::Reconfigure);
    }

    pub fn refresh_account_peers(&self) {
        let _ = self.cmd_tx.send(RendezvousCmd::RefreshAccountPeers);
    }

    pub fn logout_account(&self) {
        let _ = self.cmd_tx.send(RendezvousCmd::LogoutAccount);
    }

    pub async fn login_account(&self, username: String, password: String) -> AccountLoginResponse {
        let (tx, rx) = oneshot::channel();
        if self
            .cmd_tx
            .send(RendezvousCmd::LoginAccount {
                username,
                password,
                reply: tx,
            })
            .is_err()
        {
            return AccountLoginResponse {
                ok: false,
                username: String::new(),
                display_name: String::new(),
                session_token: String::new(),
                message: "信令客户端未运行".to_string(),
            };
        }
        tokio::time::timeout(Duration::from_secs(12), rx)
            .await
            .ok()
            .and_then(|r| r.ok())
            .unwrap_or_else(|| AccountLoginResponse {
                ok: false,
                username: String::new(),
                display_name: String::new(),
                session_token: String::new(),
                message: "连接中继服务器超时，请检查服务器地址、端口及 TLS 配置".to_string(),
            })
    }

    pub async fn connect_device(
        &self,
        target_device_id: String,
        prefer_p2p: bool,
    ) -> Result<OutgoingRendezvousTransport, String> {
        let (tx, rx) = oneshot::channel();
        self.cmd_tx
            .send(RendezvousCmd::ConnectDevice {
                target_device_id,
                prefer_p2p,
                reply: tx,
            })
            .map_err(|_| "信令服务未运行".to_string())?;
        tokio::time::timeout(Duration::from_secs(20), rx)
            .await
            .map_err(|_| "跨网协商超时".to_string())?
            .map_err(|_| "信令协商通道已关闭".to_string())?
    }

    pub fn stop(&self) {
        let _ = self.cmd_tx.send(RendezvousCmd::Stop);
    }
}

/// Custom TLS verifier supporting SHA-256 fingerprint pinning OR unpinned self-signed private servers.
#[derive(Debug)]
struct FingerprintCertVerifier {
    pinned_sha256: String,
}

impl ServerCertVerifier for FingerprintCertVerifier {
    fn verify_server_cert(
        &self,
        end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _server_name: &ServerName<'_>,
        _ocsp_response: &[u8],
        _now: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        let peer_fp = format_sha256_fingerprint(end_entity.as_ref());
        if !self.pinned_sha256.is_empty() {
            if normalize_fingerprint(&self.pinned_sha256) != normalize_fingerprint(&peer_fp) {
                return Err(rustls::Error::General(format!(
                    "TLS fingerprint mismatch: expected {}, got {peer_fp}",
                    self.pinned_sha256
                )));
            }
        }
        Ok(ServerCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Ok(HandshakeSignatureValid::assertion())
    }

    fn verify_tls13_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Ok(HandshakeSignatureValid::assertion())
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        vec![
            SignatureScheme::ECDSA_NISTP256_SHA256,
            SignatureScheme::ECDSA_NISTP384_SHA384,
            SignatureScheme::ED25519,
            SignatureScheme::RSA_PSS_SHA256,
            SignatureScheme::RSA_PSS_SHA384,
            SignatureScheme::RSA_PSS_SHA512,
            SignatureScheme::RSA_PKCS1_SHA256,
        ]
    }
}

trait SignalStream: AsyncRead + AsyncWrite + Unpin + Send {}
impl<T: AsyncRead + AsyncWrite + Unpin + Send> SignalStream for T {}

async fn dial_signal_stream(
    host: &str,
    port: u16,
    use_tls: bool,
    pinned_fp: &str,
) -> Result<(Box<dyn SignalStream>, SocketAddr), String> {
    let tcp = tokio::time::timeout(Duration::from_secs(6), TcpStream::connect((host, port)))
        .await
        .map_err(|_| "连接信令服务器超时".to_string())?
        .map_err(|e| format!("连接信令服务器失败: {e}"))?;
    let _ = tcp.set_nodelay(true);
    let peer_addr = tcp.peer_addr().map_err(|e| e.to_string())?;

    if !use_tls {
        return Ok((Box::new(tcp), peer_addr));
    }

    let verifier = Arc::new(FingerprintCertVerifier {
        pinned_sha256: normalize_fingerprint(pinned_fp),
    });
    #[allow(deprecated)]
    let provider = Arc::new(rustls::crypto::ring::default_provider());
    let tls_cfg = ClientConfig::builder_with_provider(provider)
    .with_safe_default_protocol_versions()
    .map_err(|e| format!("TLS config error: {e}"))?
    .dangerous()
    .with_custom_certificate_verifier(verifier)
    .with_no_client_auth();

    let connector = TlsConnector::from(Arc::new(tls_cfg));
    let server_name = ServerName::try_from(host.to_string())
        .or_else(|_| ServerName::try_from("localhost".to_string()))
        .map_err(|e| format!("invalid server name: {e}"))?;
    let tls_stream = tokio::time::timeout(Duration::from_secs(6), connector.connect(server_name, tcp))
        .await
        .map_err(|_| "TLS 握手超时".to_string())?
        .map_err(|e| format!("TLS 握手失败: {e}"))?;

    Ok((Box::new(tls_stream), peer_addr))
}

async fn send_signal_msg(stream: &mut dyn SignalStream, msg: &ClientSignal) -> Result<(), String> {
    let body = serde_json::to_vec(msg).map_err(|e| e.to_string())?;
    let len_be = (body.len() as u32).to_be_bytes();
    stream
        .write_all(&len_be)
        .await
        .map_err(|e| e.to_string())?;
    stream.write_all(&body).await.map_err(|e| e.to_string())?;
    stream.flush().await.map_err(|e| e.to_string())?;
    Ok(())
}

async fn recv_signal_msg(stream: &mut dyn SignalStream) -> Result<ServerSignal, String> {
    let mut len_buf = [0u8; 4];
    stream
        .read_exact(&mut len_buf)
        .await
        .map_err(|e| e.to_string())?;
    let len = u32::from_be_bytes(len_buf) as usize;
    if len == 0 || len > MAX_SIGNAL_FRAME_LEN {
        return Err(format!("invalid signal frame length {len}"));
    }
    let mut body = vec![0u8; len];
    stream
        .read_exact(&mut body)
        .await
        .map_err(|e| e.to_string())?;
    serde_json::from_slice(&body).map_err(|e| format!("invalid signal json: {e}"))
}

async fn probe_stun_nat(
    warm_udp: &PreparedUdpSocket,
    server_ip: IpAddr,
    primary_port: u16,
    secondary_port: u16,
) -> (Option<String>, NatType) {
    let mut primary_mapped: Option<String> = None;
    let mut secondary_mapped: Option<String> = None;

    let tx1 = 1001u64;
    let tx2 = 1002u64;
    let p1 = build_stun_probe_packet(tx1);
    let _ = warm_udp
        .socket()
        .send_to(&p1, SocketAddr::new(server_ip, primary_port))
        .await;
    if secondary_port > 0 && secondary_port != primary_port {
        let p2 = build_stun_probe_packet(tx2);
        let _ = warm_udp
            .socket()
            .send_to(&p2, SocketAddr::new(server_ip, secondary_port))
            .await;
    }

    let deadline = tokio::time::Instant::now() + Duration::from_millis(600);
    let mut buf = [0u8; 512];
    while tokio::time::Instant::now() < deadline {
        let Ok(Ok((n, _))) =
            tokio::time::timeout_at(deadline, warm_udp.socket().recv_from(&mut buf)).await
        else {
            break;
        };
        if let Some(resp) = parse_stun_probe_response(&buf[..n]) {
            let formatted = if resp.public_ip.contains(':') {
                format!("[{}]:{}", resp.public_ip, resp.public_port)
            } else {
                format!("{}:{}", resp.public_ip, resp.public_port)
            };
            if resp.tx_id == tx1 {
                primary_mapped = Some(formatted);
            } else if resp.tx_id == tx2 {
                secondary_mapped = Some(formatted);
            }
            if primary_mapped.is_some()
                && (secondary_port == 0
                    || secondary_port == primary_port
                    || secondary_mapped.is_some())
            {
                break;
            }
        }
    }

    let nat = match (&primary_mapped, &secondary_mapped) {
        (Some(a), Some(b)) if a == b => NatType::OpenOrCone,
        (Some(_), Some(_)) => NatType::Symmetric,
        (Some(_), None) => NatType::OpenOrCone,
        _ => NatType::Unknown,
    };
    (primary_mapped, nat)
}

async fn dial_relay_socket(
    host: &str,
    relay_port: u16,
    role: RelayRole,
    session_token: &str,
) -> Result<TcpStream, String> {
    let mut tcp = tokio::time::timeout(
        Duration::from_secs(8),
        TcpStream::connect((host, relay_port)),
    )
    .await
    .map_err(|_| "连接中继端口超时".to_string())?
    .map_err(|e| format!("连接中继端口失败: {e}"))?;
    let _ = tcp.set_nodelay(true);

    let hs = RelayHandshake {
        role,
        session_token: session_token.to_string(),
    };
    tcp.write_all(&hs.encode())
        .await
        .map_err(|e| format!("发送中继握手失败: {e}"))?;
    tcp.flush().await.map_err(|e| e.to_string())?;

    let mut resp = [0u8; 4];
    tokio::time::timeout(Duration::from_secs(10), tcp.read_exact(&mut resp))
        .await
        .map_err(|_| "等待中继配对超时".to_string())?
        .map_err(|e| format!("读取中继应答失败: {e}"))?;

    if resp != RELAY_RESPONSE_OK {
        return Err(format!(
            "中继配对被拒绝 (code={})",
            resp[2]
        ));
    }
    Ok(tcp)
}

async fn run_rendezvous_actor(
    settings: AppSettings,
    mut cmd_rx: mpsc::UnboundedReceiver<RendezvousCmd>,
    incoming_host_tx: mpsc::UnboundedSender<IncomingRendezvousTransport>,
    status_out: Arc<RwLock<RendezvousStatus>>,
) {
    let mut pending_logins: Vec<(String, String, oneshot::Sender<AccountLoginResponse>)> =
        Vec::new();
    let mut pending_connects: HashMap<
        String,
        oneshot::Sender<Result<OutgoingRendezvousTransport, String>>,
    > = HashMap::new();
    let mut active_client_tokens: HashMap<
        String,
        oneshot::Sender<Result<OutgoingRendezvousTransport, String>>,
    > = HashMap::new();
    let (internal_tx, mut internal_rx) = mpsc::unbounded_channel::<ClientSignal>();

    loop {
        let cfg = settings.snapshot();
        if !cfg.service_enabled || cfg.service_host.trim().is_empty() {
            *status_out.write() = RendezvousStatus {
                registered: false,
                status_text: "未启用中继服务".to_string(),
                nat_type: NatType::Unknown,
                observed_ip: String::new(),
                account_peers: Vec::new(),
            };
            // Wait until reconfigured or stopped
            match cmd_rx.recv().await {
                Some(RendezvousCmd::Stop) | None => return,
                Some(RendezvousCmd::LoginAccount { reply, .. }) => {
                    let _ = reply.send(AccountLoginResponse {
                        ok: false,
                        username: String::new(),
                        display_name: String::new(),
                        session_token: String::new(),
                        message: "请先在设置中配置并启用中继服务器".to_string(),
                    });
                }
                Some(RendezvousCmd::ConnectDevice { reply, .. }) => {
                    let _ = reply.send(Err("未启用中继服务器".to_string()));
                }
                _ => {}
            }
            continue;
        }

        // If configured but no member token AND no pending login, stay idle waiting for login
        if cfg.service_account_token.trim().is_empty() && pending_logins.is_empty() {
            *status_out.write() = RendezvousStatus {
                registered: false,
                status_text: "请先登录成员账号".to_string(),
                nat_type: NatType::Unknown,
                observed_ip: String::new(),
                account_peers: Vec::new(),
            };
            match cmd_rx.recv().await {
                Some(RendezvousCmd::Stop) | None => return,
                Some(RendezvousCmd::LoginAccount {
                    username,
                    password,
                    reply,
                }) => {
                    pending_logins.push((username, password, reply));
                }
                Some(RendezvousCmd::ConnectDevice { reply, .. }) => {
                    let _ = reply.send(Err("请先登录中继服务成员账号".to_string()));
                }
                _ => {}
            }
            continue;
        }

        {
            let mut st = status_out.write();
            st.registered = false;
            st.status_text = format!("正在连接 {}:{}...", cfg.service_host, cfg.service_signal_port);
        }

        let dial_res = dial_signal_stream(
            cfg.service_host.trim(),
            cfg.service_signal_port,
            cfg.service_use_tls,
            &cfg.service_cert_fingerprint,
        )
        .await;

        let (mut stream, server_peer_addr) = match dial_res {
            Ok(pair) => pair,
            Err(err) => {
                for (_, _, reply) in pending_logins.drain(..) {
                    let _ = reply.send(AccountLoginResponse {
                        ok: false,
                        username: String::new(),
                        display_name: String::new(),
                        session_token: String::new(),
                        message: err.clone(),
                    });
                }
                for (_, reply) in pending_connects.drain() {
                    let _ = reply.send(Err(err.clone()));
                }
                {
                    let mut st = status_out.write();
                    st.registered = false;
                    st.status_text = err;
                }
                tokio::select! {
                    _ = tokio::time::sleep(Duration::from_secs(4)) => {}
                    cmd = cmd_rx.recv() => {
                        match cmd {
                            Some(RendezvousCmd::Stop) | None => return,
                            Some(RendezvousCmd::LoginAccount { username, password, reply }) => {
                                pending_logins.push((username, password, reply));
                            }
                            _ => {}
                        }
                    }
                }
                continue;
            }
        };

        // Prepare warm dual-stack UDP socket and run STUN probe
        let mut warm_udp = PreparedUdpSocket::bind(true)
            .or_else(|_| PreparedUdpSocket::bind(false))
            .ok();
        let (mut public_udp_addr, mut nat_type) = if let Some(u) = &warm_udp {
            probe_stun_nat(
                u,
                server_peer_addr.ip(),
                cfg.service_signal_port,
                cfg.service_stun_secondary_port,
            )
            .await
        } else {
            (None, NatType::Unknown)
        };

        let mut active_login_reply: Option<oneshot::Sender<AccountLoginResponse>> = None;

        // If a login is pending, perform AccountLogin first; otherwise Register directly.
        if let Some((username, password, reply)) = pending_logins.pop() {
            let msg = ClientSignal::AccountLogin { username, password };
            if send_signal_msg(stream.as_mut(), &msg).await.is_err() {
                let _ = reply.send(AccountLoginResponse {
                    ok: false,
                    username: String::new(),
                    display_name: String::new(),
                    session_token: String::new(),
                    message: "发送登录请求失败".to_string(),
                });
                continue;
            }
            active_login_reply = Some(reply);
        } else {
            let reg = build_register_signal(&settings, &warm_udp, &public_udp_addr, nat_type);
            if send_signal_msg(stream.as_mut(), &reg).await.is_err() {
                continue;
            }
        }

        let mut heartbeat = tokio::time::interval(Duration::from_secs(10));
        heartbeat.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);

        let mut reconnect_now = false;
        while !reconnect_now {
            tokio::select! {
                _ = heartbeat.tick() => {
                    if status_out.read().registered {
                        let snap = settings.snapshot();
                        let hb = ClientSignal::Heartbeat {
                            host_enabled: snap.host_enabled,
                            udp_local_port: warm_udp.as_ref().map(|u| u.local_addr().port()).unwrap_or(0),
                            public_udp_addr: public_udp_addr.clone(),
                            nat_type,
                        };
                        if send_signal_msg(stream.as_mut(), &hb).await.is_err() {
                            break;
                        }
                    }
                }
                Some(sig) = internal_rx.recv() => {
                    if send_signal_msg(stream.as_mut(), &sig).await.is_err() {
                        break;
                    }
                }
                cmd = cmd_rx.recv() => {
                    match cmd {
                        Some(RendezvousCmd::Stop) | None => return,
                        Some(RendezvousCmd::Reconfigure) => {
                            reconnect_now = true;
                        }
                        Some(RendezvousCmd::LoginAccount { username, password, reply }) => {
                            if let Some(old) = active_login_reply.take() {
                                let _ = old.send(AccountLoginResponse {
                                    ok: false,
                                    username: String::new(),
                                    display_name: String::new(),
                                    session_token: String::new(),
                                    message: "已被新的登录请求取代".to_string(),
                                });
                            }
                            let msg = ClientSignal::AccountLogin { username, password };
                            if send_signal_msg(stream.as_mut(), &msg).await.is_err() {
                                pending_logins.push(("".into(), "".into(), reply));
                                reconnect_now = true;
                            } else {
                                active_login_reply = Some(reply);
                            }
                        }
                        Some(RendezvousCmd::LogoutAccount) => {
                            let tok = settings.snapshot().service_account_token;
                            let _ = send_signal_msg(stream.as_mut(), &ClientSignal::AccountLogout {
                                account_token: if tok.is_empty() { None } else { Some(tok) },
                            }).await;
                            settings.clear_service_account_session();
                            reconnect_now = true;
                        }
                        Some(RendezvousCmd::RefreshAccountPeers) => {
                            let _ = send_signal_msg(stream.as_mut(), &ClientSignal::ListAccountPeers).await;
                        }
                        Some(RendezvousCmd::ConnectDevice { target_device_id, prefer_p2p, reply }) => {
                            let snap = settings.snapshot();
                            let req = ClientSignal::ConnectRequest {
                                target_device_id: target_device_id.clone(),
                                client_name: snap.host_name,
                                local_ips: local_ip_addresses(),
                                udp_local_port: warm_udp.as_ref().map(|u| u.local_addr().port()).unwrap_or(0),
                                public_udp_addr: public_udp_addr.clone(),
                                nat_type,
                                prefer_p2p,
                            };
                            if send_signal_msg(stream.as_mut(), &req).await.is_ok() {
                                pending_connects.insert(target_device_id, reply);
                            } else {
                                let _ = reply.send(Err("发送跨网连接请求失败".to_string()));
                                reconnect_now = true;
                            }
                        }
                    }
                }
                sig_res = recv_signal_msg(stream.as_mut()) => {
                    let Ok(server_sig) = sig_res else {
                        break;
                    };
                    match server_sig {
                        ServerSignal::AccountLoginAck {
                            ok,
                            error,
                            session_token,
                            username,
                            display_name,
                            ..
                        } => {
                            if ok {
                                let tok = session_token.unwrap_or_default();
                                let uname = username.unwrap_or_default();
                                let dname = display_name.unwrap_or_else(|| uname.clone());
                                settings.set_service_account_session(tok.clone(), uname.clone(), dname.clone());
                                if let Some(reply) = active_login_reply.take() {
                                    let _ = reply.send(AccountLoginResponse {
                                        ok: true,
                                        username: uname,
                                        display_name: dname,
                                        session_token: tok,
                                        message: "普通成员账号登录成功".to_string(),
                                    });
                                }
                                let reg = build_register_signal(&settings, &warm_udp, &public_udp_addr, nat_type);
                                let _ = send_signal_msg(stream.as_mut(), &reg).await;
                            } else {
                                let msg = error.unwrap_or_else(|| "账号登录失败".to_string());
                                if let Some(reply) = active_login_reply.take() {
                                    let _ = reply.send(AccountLoginResponse {
                                        ok: false,
                                        username: String::new(),
                                        display_name: String::new(),
                                        session_token: String::new(),
                                        message: msg,
                                    });
                                }
                            }
                        }
                        ServerSignal::RegisterAck {
                            ok,
                            error,
                            observed_ip,
                            account_invalid,
                            account_peers,
                            ..
                        } => {
                            if ok {
                                let snap = settings.snapshot();
                                *status_out.write() = RendezvousStatus {
                                    registered: true,
                                    status_text: format!(
                                        "已上线{} · {}",
                                        if snap.service_use_tls { " (TLS)" } else { "" },
                                        nat_type.label_zh()
                                    ),
                                    nat_type,
                                    observed_ip,
                                    account_peers,
                                };
                            } else {
                                if account_invalid {
                                    settings.clear_service_account_session();
                                }
                                *status_out.write() = RendezvousStatus {
                                    registered: false,
                                    status_text: error.unwrap_or_else(|| "设备注册失败".to_string()),
                                    nat_type,
                                    observed_ip,
                                    account_peers: Vec::new(),
                                };
                                reconnect_now = true;
                            }
                        }
                        ServerSignal::AccountPeersUpdated { peers } => {
                            status_out.write().account_peers = peers;
                        }
                        ServerSignal::ConnectError { target_device_id, error } => {
                            if let Some(reply) = pending_connects.remove(&target_device_id) {
                                let _ = reply.send(Err(error));
                            }
                        }
                        ServerSignal::PunchCoordinate {
                            session_token,
                            role,
                            peer_device_id,
                            peer_name,
                            peer_public_udp_addr,
                            peer_local_udp_addrs,
                            punch_timeout_ms,
                            relay_port,
                            same_account,
                            account_auth_token,
                            ..
                        } => {
                            let mut candidates = Vec::new();
                            if let Some(pub_str) = peer_public_udp_addr {
                                if let Some(a) = parse_udp_endpoint(&pub_str) {
                                    candidates.push(a);
                                }
                            }
                            for raw in peer_local_udp_addrs {
                                if let Some(a) = parse_udp_endpoint(&raw) {
                                    if !candidates.contains(&a) {
                                        candidates.push(a);
                                    }
                                }
                            }

                            let taken_udp = warm_udp.take().or_else(|| {
                                PreparedUdpSocket::bind(true)
                                    .or_else(|_| PreparedUdpSocket::bind(false))
                                    .ok()
                            });
                            // Immediately re-arm a fresh warm UDP socket for subsequent sessions
                            warm_udp = PreparedUdpSocket::bind(true)
                                .or_else(|_| PreparedUdpSocket::bind(false))
                                .ok();
                            if let Some(u) = &warm_udp {
                                let (p, n) = probe_stun_nat(
                                    u,
                                    server_peer_addr.ip(),
                                    cfg.service_signal_port,
                                    cfg.service_stun_secondary_port,
                                )
                                .await;
                                public_udp_addr = p;
                                nat_type = n;
                            }

                            let timeout = Duration::from_millis((punch_timeout_ms as u64).clamp(1500, 6000));
                            let sig_tx = internal_tx.clone();
                            let svc_host = cfg.service_host.clone();

                            if role == "host" {
                                let host_tx = incoming_host_tx.clone();
                                tokio::spawn(async move {
                                    if let Some(sock) = taken_udp {
                                        if let Ok(ch) = sock.punch_and_connect(&session_token, candidates, timeout).await {
                                            let _ = sig_tx.send(ClientSignal::PunchResult {
                                                session_token,
                                                succeeded: true,
                                            });
                                            let _ = host_tx.send(IncomingRendezvousTransport::Udp {
                                                channel: ch,
                                                peer_name,
                                                same_account,
                                                account_auth_token,
                                            });
                                            return;
                                        }
                                    }
                                    // Punch failed -> fallback to TCP Relay automatically
                                    let _ = sig_tx.send(ClientSignal::FallbackToRelay {
                                        session_token: session_token.clone(),
                                    });
                                    let _ = svc_host;
                                    let _ = relay_port;
                                });
                            } else {
                                // Client role: move pending_connects reply into active_client_tokens
                                let client_reply = pending_connects.remove(&peer_device_id);
                                if let Some(reply) = client_reply {
                                    // Create an intermediate slot so RelayReady can pick it up if punch fails
                                    let (fallback_tx, fallback_rx) = oneshot::channel();
                                    active_client_tokens.insert(session_token.clone(), fallback_tx);
                                    tokio::spawn(async move {
                                        if let Some(sock) = taken_udp {
                                            if let Ok(ch) = sock.punch_and_connect(&session_token, candidates, timeout).await {
                                                let _ = sig_tx.send(ClientSignal::PunchResult {
                                                    session_token,
                                                    succeeded: true,
                                                });
                                                let _ = reply.send(Ok(OutgoingRendezvousTransport::Udp {
                                                    channel: ch,
                                                    peer_name,
                                                    same_account,
                                                    account_auth_token,
                                                }));
                                                return;
                                            }
                                        }
                                        // Request fallback to Relay and wait for RelayReady handler to deliver stream
                                        let _ = sig_tx.send(ClientSignal::FallbackToRelay {
                                            session_token,
                                        });
                                        match tokio::time::timeout(Duration::from_secs(10), fallback_rx).await {
                                            Ok(Ok(res)) => {
                                                let _ = reply.send(res);
                                            }
                                            _ => {
                                                let _ = reply.send(Err("P2P 打洞与中继回退均超时".to_string()));
                                            }
                                        }
                                    });
                                }
                            }
                        }
                        ServerSignal::RelayReady {
                            session_token,
                            role,
                            peer_device_id,
                            peer_name,
                            relay_port,
                            same_account,
                            account_auth_token,
                            ..
                        } => {
                            let svc_host = cfg.service_host.clone();
                            let rport = if relay_port > 0 { relay_port } else { cfg.service_relay_port };
                            if role == "host" {
                                let host_tx = incoming_host_tx.clone();
                                tokio::spawn(async move {
                                    match dial_relay_socket(&svc_host, rport, RelayRole::Host, &session_token).await {
                                        Ok(tcp) => {
                                            let _ = host_tx.send(IncomingRendezvousTransport::TcpRelay {
                                                stream: tcp,
                                                peer_name,
                                                same_account,
                                                account_auth_token,
                                            });
                                        }
                                        Err(e) => {
                                            tracing::warn!(error = %e, "Host relay dial failed");
                                        }
                                    }
                                });
                            } else {
                                let reply = active_client_tokens
                                    .remove(&session_token)
                                    .or_else(|| pending_connects.remove(&peer_device_id));
                                if let Some(reply) = reply {
                                    tokio::spawn(async move {
                                        let res = dial_relay_socket(&svc_host, rport, RelayRole::Client, &session_token)
                                            .await
                                            .map(|stream| OutgoingRendezvousTransport::TcpRelay {
                                                stream,
                                                peer_name,
                                                same_account,
                                                account_auth_token,
                                            });
                                        let _ = reply.send(res);
                                    });
                                }
                            }
                        }
                        ServerSignal::HeartbeatAck { .. }
                        | ServerSignal::AccountLogoutAck { .. }
                        | ServerSignal::PeerInfo { .. } => {}
                    }
                }
            }
        }

        // Connection dropped -> mark offline and retry shortly
        {
            let mut st = status_out.write();
            st.registered = false;
            st.status_text = "信令已断开，正在重连...".to_string();
        }
        if !reconnect_now {
            tokio::select! {
                _ = tokio::time::sleep(Duration::from_secs(3)) => {}
                cmd = cmd_rx.recv() => {
                    if matches!(cmd, Some(RendezvousCmd::Stop) | None) {
                        return;
                    }
                }
            }
        }
    }
}

fn build_register_signal(
    settings: &AppSettings,
    warm_udp: &Option<PreparedUdpSocket>,
    public_udp_addr: &Option<String>,
    nat_type: NatType,
) -> ClientSignal {
    let snap = settings.snapshot();
    ClientSignal::Register {
        device_id: snap.device_id,
        host_name: snap.host_name,
        host_enabled: snap.host_enabled,
        tcp_listen_port: snap.listen_port,
        local_ips: local_ip_addresses(),
        udp_local_port: warm_udp
            .as_ref()
            .map(|u| u.local_addr().port())
            .unwrap_or(0),
        public_udp_addr: public_udp_addr.clone(),
        nat_type,
        account_token: if snap.service_account_token.is_empty() {
            None
        } else {
            Some(snap.service_account_token)
        },
    }
}
