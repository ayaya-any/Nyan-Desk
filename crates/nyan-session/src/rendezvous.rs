//! Async Rendezvous client for `Nyan-Desk-Service`:
//! - TCP or TLS 1.3 signaling (`tokio-rustls` with SHA-256 certificate fingerprint pinning)
//! - Dual-port UDP STUN NAT-type probing (`OpenOrCone` vs `Symmetric`)
//! - Mandatory member account login/logout & same-account peer discovery
//! - Coordinated IPv6-first P2P UDP hole-punching + automatic TCP Relay (`NYRL`) fallback

use crate::lan::local_ip_addresses;
use crate::settings::AppSettings;
use nyan_crypto::{format_sha256_fingerprint, normalize_fingerprint};
use nyan_transport::{
    adapt_target_addr, parse_udp_endpoint, probe_stun_detailed, punch_with_plan,
    tcp_simultaneous_punch, try_map_router_port, NatProbeResult, PreparedUdpSocket, PunchPlan,
    ReliableUdpChannel, TrickleCandidateUpdate, DEFAULT_BIRTHDAY_SOCKETS_DESKTOP,
    DEFAULT_BIRTHDAY_SPRAY_PORTS_DESKTOP, DEFAULT_PORT_PREDICT_WINDOW,
};
use nyan_wire::{
    build_stun_probe_packet, AccountPeerItem, ClientSignal, NatType, PunchStrategy, RelayHandshake,
    RelayRole, ServerSignal, MAX_SIGNAL_FRAME_LEN, RELAY_RESPONSE_OK,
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

/// Background P2P channel produced while a session is already streaming over Relay TCP,
/// ready for authenticated `"NYUP"` hot-upgrade inside `HostSession` / `ClientSession`.
pub enum HotUpgradeTransport {
    P2pUdp {
        channel: ReliableUdpChannel,
        epoch: u32,
        session_token: String,
        label: String,
    },
    P2pTcp {
        stream: TcpStream,
        epoch: u32,
        session_token: String,
        label: String,
    },
}

/// An incoming P2P or Relay connection established on behalf of the local Host server.
pub enum IncomingRendezvousTransport {
    Udp {
        channel: ReliableUdpChannel,
        peer_name: String,
        label: String,
        same_account: bool,
        account_auth_token: Option<String>,
    },
    P2pTcp {
        stream: TcpStream,
        peer_name: String,
        label: String,
        same_account: bool,
        account_auth_token: Option<String>,
    },
    TcpRelay {
        stream: TcpStream,
        peer_name: String,
        same_account: bool,
        account_auth_token: Option<String>,
        upgrade_rx: Option<mpsc::UnboundedReceiver<HotUpgradeTransport>>,
    },
}

/// Result of an outgoing device-ID connection dialed via Rendezvous (P2P or Relay).
pub enum OutgoingRendezvousTransport {
    Udp {
        channel: ReliableUdpChannel,
        peer_name: String,
        label: String,
        same_account: bool,
        account_auth_token: Option<String>,
    },
    P2pTcp {
        stream: TcpStream,
        peer_name: String,
        label: String,
        same_account: bool,
        account_auth_token: Option<String>,
    },
    TcpRelay {
        stream: TcpStream,
        peer_name: String,
        same_account: bool,
        account_auth_token: Option<String>,
        upgrade_rx: Option<mpsc::UnboundedReceiver<HotUpgradeTransport>>,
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
    provider: Arc<rustls::crypto::CryptoProvider>,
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
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls12_signature(
            message,
            cert,
            dss,
            &self.provider.signature_verification_algorithms,
        )
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls13_signature(
            message,
            cert,
            dss,
            &self.provider.signature_verification_algorithms,
        )
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.provider
            .signature_verification_algorithms
            .supported_schemes()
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

    #[allow(deprecated)]
    let provider = Arc::new(rustls::crypto::ring::default_provider());
    let verifier = Arc::new(FingerprintCertVerifier {
        pinned_sha256: normalize_fingerprint(pinned_fp),
        provider: provider.clone(),
    });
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

fn format_sockaddr_string(addr: SocketAddr) -> String {
    match addr {
        SocketAddr::V4(v4) => format!("{}:{}", v4.ip(), v4.port()),
        SocketAddr::V6(v6) => format!("[{}]:{}", v6.ip(), v6.port()),
    }
}

fn build_stun_targets(
    server_ip: IpAddr,
    primary_port: u16,
    secondary_port: u16,
    tertiary_port: u16,
    alt_ip: Option<&str>,
) -> Vec<SocketAddr> {
    let mut targets = Vec::with_capacity(4);
    if primary_port > 0 {
        targets.push(SocketAddr::new(server_ip, primary_port));
    }
    if secondary_port > 0 && secondary_port != primary_port {
        targets.push(SocketAddr::new(server_ip, secondary_port));
    }
    if tertiary_port > 0 && tertiary_port != primary_port && tertiary_port != secondary_port {
        targets.push(SocketAddr::new(server_ip, tertiary_port));
    }
    if let Some(raw_alt) = alt_ip {
        if let Ok(parsed_alt) = raw_alt.trim().parse::<IpAddr>() {
            if parsed_alt != server_ip && primary_port > 0 {
                targets.push(SocketAddr::new(parsed_alt, primary_port));
            }
        }
    }
    targets
}

async fn probe_stun_nat(
    warm_udp: &PreparedUdpSocket,
    server_ip: IpAddr,
    primary_port: u16,
    secondary_port: u16,
    tertiary_port: u16,
    alt_ip: Option<&str>,
) -> NatProbeResult {
    let targets = build_stun_targets(server_ip, primary_port, secondary_port, tertiary_port, alt_ip);
    probe_stun_detailed(warm_udp.socket(), &targets, Duration::from_millis(900)).await
}

fn format_nat_status_label(probe: &NatProbeResult, upnp_addr: &Option<String>) -> String {
    if upnp_addr.is_some() {
        return "UPnP/NAT-PMP 直通".to_string();
    }
    match probe.nat_type {
        NatType::OpenOrCone => "Cone NAT (支持打洞)".to_string(),
        NatType::Symmetric => {
            if let Some(d) = probe.port_delta {
                format!("Symmetric NAT (线性{:+}, 预测穿透)", d)
            } else if probe.port_random {
                "Symmetric NAT (随机/多口穿透)".to_string()
            } else {
                "Symmetric NAT (穿透+热升级)".to_string()
            }
        }
        NatType::Unknown => "NAT 探测中".to_string(),
    }
}

fn local_global_ipv6_udp_addr(udp_port: u16) -> Option<String> {
    if udp_port == 0 {
        return None;
    }
    local_ip_addresses().into_iter().find_map(|ip| {
        if let Ok(IpAddr::V6(v6)) = ip.parse::<IpAddr>() {
            if (v6.segments()[0] & 0xe000) == 0x2000 {
                return Some(format!("[{v6}]:{udp_port}"));
            }
        }
        None
    })
}

fn build_nat_capabilities_signal(
    probe: &NatProbeResult,
    upnp_addr: &Option<String>,
    observed_ip: &str,
    observed_tcp_port: u16,
    local_udp_port: u16,
) -> ClientSignal {
    let public_tcp_addr = if !observed_ip.is_empty() && observed_tcp_port > 0 {
        if observed_ip.contains(':') {
            Some(format!("[{observed_ip}]:{observed_tcp_port}"))
        } else {
            Some(format!("{observed_ip}:{observed_tcp_port}"))
        }
    } else {
        None
    };
    let public_udp_v6_addr = probe
        .public_udp_v6_addr
        .map(format_sockaddr_string)
        .or_else(|| local_global_ipv6_udp_addr(local_udp_port));
    ClientSignal::NatCapabilities {
        nat_port_delta: probe.port_delta,
        nat_port_random: probe.port_random,
        upnp_mapped_addr: upnp_addr.clone(),
        public_udp_v6_addr,
        public_tcp_addr,
        rtt_ms: probe.rtt_ms,
        supports_parallel_relay: true,
        supports_birthday_spray: true,
        supports_tcp_punch: true,
    }
}

/// Runs multi-strategy P2P punching (fresh STUN + `FreshCandidates` trickle + `punch_with_plan`
/// racing optional `tcp_simultaneous_punch` fallback).
#[allow(clippy::too_many_arguments)]
async fn execute_nat_punch_plan(
    taken_udp: Option<PreparedUdpSocket>,
    session_token: String,
    strategy: PunchStrategy,
    punch_delay_ms: u32,
    local_probe: NatProbeResult,
    upnp_mapped_addr: Option<String>,
    peer_nat_type: NatType,
    peer_nat_port_delta: Option<i16>,
    peer_nat_port_random: bool,
    peer_public_udp_addr: Option<String>,
    peer_public_udp_v6_addr: Option<String>,
    peer_public_tcp_addr: Option<String>,
    peer_local_udp_addrs: Vec<String>,
    peer_local_tcp_addrs: Vec<String>,
    stun_targets: Vec<SocketAddr>,
    trickle_rx: mpsc::UnboundedReceiver<TrickleCandidateUpdate>,
    sig_tx: mpsc::UnboundedSender<ClientSignal>,
    timeout: Duration,
) -> Option<HotUpgradeTransport> {
    let mut fresh_probe = local_probe;

    // 1. Fresh pre-punch STUN probe (< 350 ms) on the EXACT socket we're about to punch with,
    //    then immediately trickle FreshCandidates so the peer's puncher uses our newest port & delta.
    if let Some(ref sock) = taken_udp {
        let local_udp_port = sock.local_addr().port();
        if !stun_targets.is_empty() {
            let p = probe_stun_detailed(sock.socket(), &stun_targets, Duration::from_millis(380)).await;
            if p.probes_succeeded > 0 {
                fresh_probe = p;
            }
        }
        let fresh_pub = upnp_mapped_addr
            .clone()
            .or_else(|| fresh_probe.public_udp_addr.map(format_sockaddr_string));
        let fresh_v6 = fresh_probe
            .public_udp_v6_addr
            .map(format_sockaddr_string)
            .or_else(|| local_global_ipv6_udp_addr(local_udp_port));
        let local_addrs: Vec<String> = local_ip_addresses()
            .into_iter()
            .map(|ip| {
                if ip.contains(':') {
                    format!("[{ip}]:{local_udp_port}")
                } else {
                    format!("{ip}:{local_udp_port}")
                }
            })
            .collect();
        let _ = sig_tx.send(ClientSignal::FreshCandidates {
            session_token: session_token.clone(),
            public_udp_addr: fresh_pub,
            public_udp_v6_addr: fresh_v6,
            public_tcp_addr: None,
            nat_port_delta: fresh_probe.port_delta,
            nat_port_random: fresh_probe.port_random,
            local_udp_addrs: local_addrs,
        });
    }

    let parsed_pub_v4 = peer_public_udp_addr.as_deref().and_then(parse_udp_endpoint);
    let parsed_pub_v6 = peer_public_udp_v6_addr.as_deref().and_then(parse_udp_endpoint);
    let parsed_local_udp: Vec<SocketAddr> = peer_local_udp_addrs
        .iter()
        .filter_map(|s| parse_udp_endpoint(s))
        .collect();

    // Only include peer_public_tcp_addr for NYTP simultaneous open; peer_local_tcp_addrs points
    // at Host's NyanWire v2 listener (19527) which does not speak the 36-byte NYTP handshake.
    let _ = peer_local_tcp_addrs;
    let mut parsed_tcp_cands: Vec<SocketAddr> = Vec::new();
    if let Some(a) = peer_public_tcp_addr.as_deref().and_then(parse_udp_endpoint) {
        parsed_tcp_cands.push(a);
    }

    let local_eff_nat = if upnp_mapped_addr.is_some() {
        NatType::OpenOrCone
    } else {
        fresh_probe.nat_type
    };
    let plan = PunchPlan {
        session_token: session_token.clone(),
        strategy,
        punch_delay_ms,
        local_nat_type: local_eff_nat,
        local_port_random: fresh_probe.port_random && upnp_mapped_addr.is_none(),
        peer_nat_type,
        peer_port_delta: peer_nat_port_delta,
        peer_port_random: peer_nat_port_random,
        peer_public_udp_addr: parsed_pub_v4,
        peer_public_udp_v6_addr: parsed_pub_v6,
        peer_local_udp_addrs: parsed_local_udp,
        enable_low_ttl_warmup: true,
        port_predict_window: DEFAULT_PORT_PREDICT_WINDOW,
        birthday_socket_count: DEFAULT_BIRTHDAY_SOCKETS_DESKTOP,
        birthday_spray_ports: DEFAULT_BIRTHDAY_SPRAY_PORTS_DESKTOP,
    };

    let tcp_delay_before_start = if strategy == PunchStrategy::TcpSimultaneous {
        Duration::ZERO
    } else {
        Duration::from_millis(3200)
    };
    let can_try_tcp = !parsed_tcp_cands.is_empty();

    let udp_fut = async {
        match taken_udp {
            Some(sock) if strategy != PunchStrategy::TcpSimultaneous => {
                punch_with_plan(sock, None, plan, Some(trickle_rx), timeout)
                    .await
                    .ok()
            }
            _ => None,
        }
    };

    let tcp_fut = async {
        if !can_try_tcp {
            return None;
        }
        if !tcp_delay_before_start.is_zero() {
            tokio::time::sleep(tcp_delay_before_start).await;
        }
        let remaining = timeout.saturating_sub(tcp_delay_before_start);
        if remaining < Duration::from_millis(400) {
            return None;
        }
        let bind_addr: SocketAddr = "0.0.0.0:0".parse().ok()?;
        tcp_simultaneous_punch(
            bind_addr,
            &session_token,
            parsed_tcp_cands,
            punch_delay_ms,
            remaining,
        )
        .await
        .ok()
    };

    tokio::pin!(udp_fut);
    tokio::pin!(tcp_fut);

    let mut udp_done = false;
    let mut tcp_done = !can_try_tcp;
    while !udp_done || !tcp_done {
        tokio::select! {
            res = &mut udp_fut, if !udp_done => {
                udp_done = true;
                if let Some(ch) = res {
                    return Some(HotUpgradeTransport::P2pUdp {
                        channel: ch,
                        epoch: 1,
                        session_token: session_token.clone(),
                        label: format!("P2P UDP ({})", strategy.label_zh()),
                    });
                }
            }
            res = &mut tcp_fut, if !tcp_done => {
                tcp_done = true;
                if let Some(stream) = res {
                    return Some(HotUpgradeTransport::P2pTcp {
                        stream,
                        epoch: 1,
                        session_token: session_token.clone(),
                        label: "P2P TCP (同时打开)".to_string(),
                    });
                }
            }
        }
    }
    None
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
    let mut active_trickle_txs: HashMap<String, mpsc::UnboundedSender<TrickleCandidateUpdate>> =
        HashMap::new();
    let (internal_tx, mut internal_rx) = mpsc::unbounded_channel::<ClientSignal>();
    let (upnp_tx, mut upnp_rx) = mpsc::unbounded_channel::<(u16, Option<String>)>();
    let (stun_refresh_tx, mut stun_refresh_rx) =
        mpsc::unbounded_channel::<(PreparedUdpSocket, NatProbeResult)>();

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
                            Some(RendezvousCmd::Reconfigure) => {}
                            Some(RendezvousCmd::LogoutAccount) => {
                                settings.clear_service_account_session();
                            }
                            Some(RendezvousCmd::LoginAccount { username, password, reply }) => {
                                pending_logins.push((username, password, reply));
                            }
                            Some(RendezvousCmd::ConnectDevice { reply, .. }) => {
                                let _ = reply.send(Err("信令服务器离线，请稍后重试".to_string()));
                            }
                            _ => {}
                        }
                    }
                }
                continue;
            }
        };

        // Prepare warm dual-stack UDP socket and run initial STUN probe + async UPnP/NAT-PMP mapping
        let mut warm_udp = PreparedUdpSocket::bind(true)
            .or_else(|_| PreparedUdpSocket::bind(false))
            .ok();
        let mut stun_primary_port = cfg.service_signal_port;
        let mut stun_secondary_port = cfg.service_stun_secondary_port;
        let mut stun_tertiary_port: u16 = 0;
        let mut stun_alt_ip: Option<String> = None;
        let mut observed_ip_str = String::new();
        let mut observed_tcp_port: u16 = 0;
        let mut upnp_mapped_addr: Option<String> = None;
        let mut did_tri_stun = false;

        let mut nat_probe = if let Some(u) = &warm_udp {
            probe_stun_nat(
                u,
                server_peer_addr.ip(),
                stun_primary_port,
                stun_secondary_port,
                0,
                None,
            )
            .await
        } else {
            NatProbeResult::default()
        };
        let mut public_udp_addr: Option<String> =
            nat_probe.public_udp_addr.map(format_sockaddr_string);
        let mut nat_type: NatType = nat_probe.nat_type;

        // Fire non-blocking background UPnP/NAT-PMP/PCP mapping for the warm UDP port
        if let Some(u) = &warm_udp {
            let lport = u.local_addr().port();
            let tx_u = upnp_tx.clone();
            tokio::spawn(async move {
                let mapped = try_map_router_port(lport, false, 3600, Duration::from_millis(1400))
                    .await
                    .map(|r| format_sockaddr_string(r.external_addr));
                let _ = tx_u.send((lport, mapped));
            });
        }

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
        let mut hb_counter = 0u32;

        let mut reconnect_now = false;
        while !reconnect_now {
            tokio::select! {
                _ = heartbeat.tick() => {
                    hb_counter = hb_counter.wrapping_add(1);
                    if status_out.read().registered {
                        // Every 20s, emit one tiny STUN keepalive packet on warm_udp to prevent NAT pinhole expiry
                        if hb_counter % 2 == 0 {
                            if let Some(ref u) = warm_udp {
                                let keep_pkt = build_stun_probe_packet(0x4B45_4550_0000_0000 | hb_counter as u64);
                                let target = SocketAddr::new(server_peer_addr.ip(), stun_primary_port);
                                if let Some(adapted) = adapt_target_addr(u.local_addr().is_ipv6(), target) {
                                    let _ = u.socket().send_to(&keep_pkt, adapted).await;
                                }
                            }
                        }
                        let snap = settings.snapshot();
                        let hb = ClientSignal::Heartbeat {
                            host_enabled: snap.host_enabled,
                            udp_local_port: warm_udp.as_ref().map(|u| u.local_addr().port()).unwrap_or(0),
                            public_udp_addr: upnp_mapped_addr.clone().or_else(|| public_udp_addr.clone()),
                            nat_type: if upnp_mapped_addr.is_some() { NatType::OpenOrCone } else { nat_type },
                        };
                        if send_signal_msg(stream.as_mut(), &hb).await.is_err() {
                            break;
                        }
                    }
                }
                Some((mapped_port, mapped_opt)) = upnp_rx.recv() => {
                    let cur_port = warm_udp.as_ref().map(|u| u.local_addr().port()).unwrap_or(0);
                    if mapped_port == cur_port {
                        if let Some(mapped) = mapped_opt {
                            tracing::info!(addr = %mapped, port = mapped_port, "Active router port mapping (UPnP/NAT-PMP/PCP) succeeded");
                            upnp_mapped_addr = Some(mapped);
                            if status_out.read().registered {
                                let cap_sig = build_nat_capabilities_signal(
                                    &nat_probe,
                                    &upnp_mapped_addr,
                                    &observed_ip_str,
                                    observed_tcp_port,
                                    cur_port,
                                );
                                let _ = send_signal_msg(stream.as_mut(), &cap_sig).await;
                                let snap = settings.snapshot();
                                let mut st = status_out.write();
                                st.nat_type = NatType::OpenOrCone;
                                st.status_text = format!(
                                    "已上线{} · {}",
                                    if snap.service_use_tls { " (TLS)" } else { "" },
                                    format_nat_status_label(&nat_probe, &upnp_mapped_addr)
                                );
                            }
                        }
                    }
                }
                Some((fresh_warm, refreshed_probe)) = stun_refresh_rx.recv() => {
                    let cur_port = fresh_warm.local_addr().port();
                    warm_udp = Some(fresh_warm);
                    upnp_mapped_addr = None;
                    {
                        let tx_u = upnp_tx.clone();
                        tokio::spawn(async move {
                            let mapped = try_map_router_port(
                                cur_port,
                                false,
                                3600,
                                Duration::from_millis(1200),
                            )
                            .await
                            .map(|r| format_sockaddr_string(r.external_addr));
                            let _ = tx_u.send((cur_port, mapped));
                        });
                    }
                    if refreshed_probe.probes_succeeded > 0 {
                        nat_probe = refreshed_probe;
                        public_udp_addr = nat_probe.public_udp_addr.map(format_sockaddr_string);
                        nat_type = nat_probe.nat_type;
                    }
                    if status_out.read().registered {
                        let snap = settings.snapshot();
                        let hb = ClientSignal::Heartbeat {
                            host_enabled: snap.host_enabled,
                            udp_local_port: cur_port,
                            public_udp_addr: public_udp_addr.clone(),
                            nat_type,
                        };
                        let _ = send_signal_msg(stream.as_mut(), &hb).await;
                        let cap_sig = build_nat_capabilities_signal(
                            &nat_probe,
                            &upnp_mapped_addr,
                            &observed_ip_str,
                            observed_tcp_port,
                            cur_port,
                        );
                        let _ = send_signal_msg(stream.as_mut(), &cap_sig).await;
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
                            let msg = ClientSignal::AccountLogin {
                                username: username.clone(),
                                password: password.clone(),
                            };
                            if send_signal_msg(stream.as_mut(), &msg).await.is_err() {
                                pending_logins.push((username, password, reply));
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
                            let norm_target: String = target_device_id
                                .chars()
                                .filter(|c| c.is_ascii_alphanumeric())
                                .collect();
                            let snap = settings.snapshot();
                            let req = ClientSignal::ConnectRequest {
                                target_device_id: norm_target.clone(),
                                client_name: snap.host_name,
                                local_ips: local_ip_addresses(),
                                udp_local_port: warm_udp.as_ref().map(|u| u.local_addr().port()).unwrap_or(0),
                                public_udp_addr: public_udp_addr.clone(),
                                nat_type,
                                prefer_p2p,
                            };
                            if send_signal_msg(stream.as_mut(), &req).await.is_ok() {
                                pending_connects.insert(norm_target, reply);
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
                            stun_primary_port: ack_sp,
                            stun_secondary_port: ack_ss,
                            account_invalid,
                            account_peers,
                            ..
                        } => {
                            if ok {
                                let stun_ports_changed = (ack_sp > 0 && ack_sp != stun_primary_port)
                                    || (ack_ss > 0 && ack_ss != stun_secondary_port);
                                if ack_sp > 0 {
                                    stun_primary_port = ack_sp;
                                }
                                if ack_ss > 0 {
                                    stun_secondary_port = ack_ss;
                                }
                                if stun_ports_changed {
                                    if let Some(ref u) = warm_udp {
                                        let refreshed = probe_stun_nat(
                                            u,
                                            server_peer_addr.ip(),
                                            stun_primary_port,
                                            stun_secondary_port,
                                            stun_tertiary_port,
                                            stun_alt_ip.as_deref(),
                                        )
                                        .await;
                                        if refreshed.probes_succeeded > 0 {
                                            nat_probe = refreshed;
                                            public_udp_addr = nat_probe
                                                .public_udp_addr
                                                .map(format_sockaddr_string);
                                            nat_type = nat_probe.nat_type;
                                        }
                                    }
                                }
                                observed_ip_str = observed_ip.clone();
                                let snap = settings.snapshot();
                                *status_out.write() = RendezvousStatus {
                                    registered: true,
                                    status_text: format!(
                                        "已上线{} · {}",
                                        if snap.service_use_tls { " (TLS)" } else { "" },
                                        format_nat_status_label(&nat_probe, &upnp_mapped_addr)
                                    ),
                                    nat_type: if upnp_mapped_addr.is_some() {
                                        NatType::OpenOrCone
                                    } else {
                                        nat_type
                                    },
                                    observed_ip,
                                    account_peers,
                                };
                                // Advertise extended NAT traversal capabilities -> server replies StunEndpoints
                                let cur_port = warm_udp.as_ref().map(|u| u.local_addr().port()).unwrap_or(0);
                                let cap_sig = build_nat_capabilities_signal(
                                    &nat_probe,
                                    &upnp_mapped_addr,
                                    &observed_ip_str,
                                    observed_tcp_port,
                                    cur_port,
                                );
                                let _ = send_signal_msg(stream.as_mut(), &cap_sig).await;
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
                                if account_invalid {
                                    reconnect_now = true;
                                } else {
                                    // Break without reconnect_now so the 3s backoff prevents reconnect flood
                                    break;
                                }
                            }
                        }
                        ServerSignal::StunEndpoints {
                            stun_tertiary_port: t_port,
                            stun_alt_ip: alt_ip,
                            observed_tcp_port: tcp_port,
                        } => {
                            let prev_tcp_port = observed_tcp_port;
                            stun_tertiary_port = t_port;
                            stun_alt_ip = alt_ip;
                            observed_tcp_port = tcp_port;
                            let mut sent_caps = false;
                            if !did_tri_stun && (stun_tertiary_port > 0 || stun_alt_ip.is_some()) {
                                did_tri_stun = true;
                                if let Some(ref u) = warm_udp {
                                    let tri = probe_stun_nat(
                                        u,
                                        server_peer_addr.ip(),
                                        stun_primary_port,
                                        stun_secondary_port,
                                        stun_tertiary_port,
                                        stun_alt_ip.as_deref(),
                                    )
                                    .await;
                                    if tri.probes_succeeded > 0 {
                                        nat_probe = tri;
                                        public_udp_addr =
                                            nat_probe.public_udp_addr.map(format_sockaddr_string);
                                        nat_type = nat_probe.nat_type;
                                        let cap_sig = build_nat_capabilities_signal(
                                            &nat_probe,
                                            &upnp_mapped_addr,
                                            &observed_ip_str,
                                            observed_tcp_port,
                                            u.local_addr().port(),
                                        );
                                        let _ = send_signal_msg(stream.as_mut(), &cap_sig).await;
                                        sent_caps = true;
                                        let snap = settings.snapshot();
                                        let hb = ClientSignal::Heartbeat {
                                            host_enabled: snap.host_enabled,
                                            udp_local_port: u.local_addr().port(),
                                            public_udp_addr: upnp_mapped_addr
                                                .clone()
                                                .or_else(|| public_udp_addr.clone()),
                                            nat_type: if upnp_mapped_addr.is_some() {
                                                NatType::OpenOrCone
                                            } else {
                                                nat_type
                                            },
                                        };
                                        let _ = send_signal_msg(stream.as_mut(), &hb).await;
                                        let mut st = status_out.write();
                                        st.nat_type = if upnp_mapped_addr.is_some() {
                                            NatType::OpenOrCone
                                        } else {
                                            nat_type
                                        };
                                        st.status_text = format!(
                                            "已上线{} · {}",
                                            if snap.service_use_tls { " (TLS)" } else { "" },
                                            format_nat_status_label(&nat_probe, &upnp_mapped_addr)
                                        );
                                    }
                                }
                            }
                            if !sent_caps && observed_tcp_port > 0 && observed_tcp_port != prev_tcp_port {
                                let cur_port = warm_udp.as_ref().map(|u| u.local_addr().port()).unwrap_or(0);
                                let cap_sig = build_nat_capabilities_signal(
                                    &nat_probe,
                                    &upnp_mapped_addr,
                                    &observed_ip_str,
                                    observed_tcp_port,
                                    cur_port,
                                );
                                let _ = send_signal_msg(stream.as_mut(), &cap_sig).await;
                            }
                        }
                        ServerSignal::PeerFreshCandidates {
                            session_token,
                            public_udp_addr: p_v4,
                            public_udp_v6_addr: p_v6,
                            nat_port_delta: p_delta,
                            nat_port_random: p_rand,
                            local_udp_addrs: p_locals,
                            ..
                        } => {
                            active_trickle_txs.retain(|_, tx| !tx.is_closed());
                            if let Some(tx) = active_trickle_txs.get(&session_token) {
                                let upd = TrickleCandidateUpdate {
                                    public_udp_addr: p_v4.as_deref().and_then(parse_udp_endpoint),
                                    public_udp_v6_addr: p_v6.as_deref().and_then(parse_udp_endpoint),
                                    port_delta: p_delta,
                                    port_random: p_rand,
                                    local_udp_addrs: p_locals
                                        .iter()
                                        .filter_map(|s| parse_udp_endpoint(s))
                                        .collect(),
                                };
                                let _ = tx.send(upd);
                            }
                        }
                        ServerSignal::NatPunchPlan {
                            session_token,
                            role,
                            peer_device_id,
                            peer_name,
                            strategy,
                            punch_delay_ms,
                            parallel_relay_ready,
                            relay_port,
                            punch_timeout_ms,
                            peer_nat_type,
                            peer_nat_port_delta,
                            peer_nat_port_random,
                            peer_public_udp_addr,
                            peer_public_udp_v6_addr,
                            peer_public_tcp_addr,
                            peer_local_udp_addrs,
                            peer_local_tcp_addrs,
                            same_account,
                            account_auth_token,
                        } => {
                            let taken_udp = warm_udp.take().or_else(|| {
                                PreparedUdpSocket::bind(true)
                                    .or_else(|_| PreparedUdpSocket::bind(false))
                                    .ok()
                            });
                            let cur_probe = nat_probe.clone();
                            let cur_upnp = upnp_mapped_addr.clone();
                            let stun_targets = build_stun_targets(
                                server_peer_addr.ip(),
                                stun_primary_port,
                                stun_secondary_port,
                                stun_tertiary_port,
                                stun_alt_ip.as_deref(),
                            );

                            // Re-arm a fresh warm UDP socket asynchronously off the actor loop so
                            // active Trickle FreshCandidates/PeerFreshCandidates are never delayed.
                            upnp_mapped_addr = None;
                            public_udp_addr = None;
                            if let Ok(fresh_warm) = PreparedUdpSocket::bind(true)
                                .or_else(|_| PreparedUdpSocket::bind(false))
                            {
                                let targets = stun_targets.clone();
                                let tx_r = stun_refresh_tx.clone();
                                tokio::spawn(async move {
                                    let refreshed = probe_stun_detailed(
                                        fresh_warm.socket(),
                                        &targets,
                                        Duration::from_millis(400),
                                    )
                                    .await;
                                    let _ = tx_r.send((fresh_warm, refreshed));
                                });
                            }

                            let (trickle_tx, trickle_rx) = mpsc::unbounded_channel();
                            active_trickle_txs.retain(|_, tx| !tx.is_closed());
                            active_trickle_txs.insert(session_token.clone(), trickle_tx);

                            let timeout =
                                Duration::from_millis((punch_timeout_ms as u64).clamp(2000, 12_000));
                            let sig_tx = internal_tx.clone();
                            let svc_host = cfg.service_host.clone();
                            let rport = if relay_port > 0 {
                                relay_port
                            } else {
                                cfg.service_relay_port
                            };

                            if parallel_relay_ready {
                                // Phase 2: Instant Relay TCP (~150 ms) + Background P2P Hot-Upgrade!
                                let (upgrade_tx, upgrade_rx) = mpsc::unbounded_channel();
                                let tok_bg = session_token.clone();
                                let sig_bg = sig_tx.clone();
                                tokio::spawn(async move {
                                    if let Some(upg) = execute_nat_punch_plan(
                                        taken_udp,
                                        tok_bg.clone(),
                                        strategy,
                                        punch_delay_ms,
                                        cur_probe,
                                        cur_upnp,
                                        peer_nat_type,
                                        peer_nat_port_delta,
                                        peer_nat_port_random,
                                        peer_public_udp_addr,
                                        peer_public_udp_v6_addr,
                                        peer_public_tcp_addr,
                                        peer_local_udp_addrs,
                                        peer_local_tcp_addrs,
                                        stun_targets,
                                        trickle_rx,
                                        sig_bg.clone(),
                                        timeout,
                                    )
                                    .await
                                    {
                                        let _ = sig_bg.send(ClientSignal::PunchResult {
                                            session_token: tok_bg,
                                            succeeded: true,
                                        });
                                        let _ = upgrade_tx.send(upg);
                                    }
                                });

                                if role == "host" {
                                    let host_tx = incoming_host_tx.clone();
                                    tokio::spawn(async move {
                                        match dial_relay_socket(
                                            &svc_host,
                                            rport,
                                            RelayRole::Host,
                                            &session_token,
                                        )
                                        .await
                                        {
                                            Ok(tcp) => {
                                                let _ = host_tx.send(
                                                    IncomingRendezvousTransport::TcpRelay {
                                                        stream: tcp,
                                                        peer_name,
                                                        same_account,
                                                        account_auth_token,
                                                        upgrade_rx: Some(upgrade_rx),
                                                    },
                                                );
                                            }
                                            Err(e) => {
                                                tracing::warn!(
                                                    error = %e,
                                                    "Host parallel relay dial failed"
                                                );
                                            }
                                        }
                                    });
                                } else if let Some(reply) = pending_connects.remove(&peer_device_id)
                                {
                                    tokio::spawn(async move {
                                        let res = dial_relay_socket(
                                            &svc_host,
                                            rport,
                                            RelayRole::Client,
                                            &session_token,
                                        )
                                        .await
                                        .map(|stream| OutgoingRendezvousTransport::TcpRelay {
                                            stream,
                                            peer_name,
                                            same_account,
                                            account_auth_token,
                                            upgrade_rx: Some(upgrade_rx),
                                        });
                                        let _ = reply.send(res);
                                    });
                                }
                            } else if role == "host" {
                                let host_tx = incoming_host_tx.clone();
                                tokio::spawn(async move {
                                    match execute_nat_punch_plan(
                                        taken_udp,
                                        session_token.clone(),
                                        strategy,
                                        punch_delay_ms,
                                        cur_probe,
                                        cur_upnp,
                                        peer_nat_type,
                                        peer_nat_port_delta,
                                        peer_nat_port_random,
                                        peer_public_udp_addr,
                                        peer_public_udp_v6_addr,
                                        peer_public_tcp_addr,
                                        peer_local_udp_addrs,
                                        peer_local_tcp_addrs,
                                        stun_targets,
                                        trickle_rx,
                                        sig_tx.clone(),
                                        timeout,
                                    )
                                    .await
                                    {
                                        Some(HotUpgradeTransport::P2pUdp {
                                            channel, label, ..
                                        }) => {
                                            let _ = sig_tx.send(ClientSignal::PunchResult {
                                                session_token,
                                                succeeded: true,
                                            });
                                            let _ = host_tx.send(IncomingRendezvousTransport::Udp {
                                                channel,
                                                peer_name,
                                                label,
                                                same_account,
                                                account_auth_token,
                                            });
                                        }
                                        Some(HotUpgradeTransport::P2pTcp {
                                            stream, label, ..
                                        }) => {
                                            let _ = sig_tx.send(ClientSignal::PunchResult {
                                                session_token,
                                                succeeded: true,
                                            });
                                            let _ =
                                                host_tx.send(IncomingRendezvousTransport::P2pTcp {
                                                    stream,
                                                    peer_name,
                                                    label,
                                                    same_account,
                                                    account_auth_token,
                                                });
                                        }
                                        None => {
                                            let _ = sig_tx.send(ClientSignal::FallbackToRelay {
                                                session_token,
                                            });
                                        }
                                    }
                                });
                            } else if let Some(reply) = pending_connects.remove(&peer_device_id) {
                                let (fallback_tx, fallback_rx) = oneshot::channel();
                                active_client_tokens.insert(session_token.clone(), fallback_tx);
                                tokio::spawn(async move {
                                    match execute_nat_punch_plan(
                                        taken_udp,
                                        session_token.clone(),
                                        strategy,
                                        punch_delay_ms,
                                        cur_probe,
                                        cur_upnp,
                                        peer_nat_type,
                                        peer_nat_port_delta,
                                        peer_nat_port_random,
                                        peer_public_udp_addr,
                                        peer_public_udp_v6_addr,
                                        peer_public_tcp_addr,
                                        peer_local_udp_addrs,
                                        peer_local_tcp_addrs,
                                        stun_targets,
                                        trickle_rx,
                                        sig_tx.clone(),
                                        timeout,
                                    )
                                    .await
                                    {
                                        Some(HotUpgradeTransport::P2pUdp {
                                            channel, label, ..
                                        }) => {
                                            let _ = sig_tx.send(ClientSignal::PunchResult {
                                                session_token,
                                                succeeded: true,
                                            });
                                            let _ = reply.send(Ok(
                                                OutgoingRendezvousTransport::Udp {
                                                    channel,
                                                    peer_name,
                                                    label,
                                                    same_account,
                                                    account_auth_token,
                                                },
                                            ));
                                        }
                                        Some(HotUpgradeTransport::P2pTcp {
                                            stream, label, ..
                                        }) => {
                                            let _ = sig_tx.send(ClientSignal::PunchResult {
                                                session_token,
                                                succeeded: true,
                                            });
                                            let _ = reply.send(Ok(
                                                OutgoingRendezvousTransport::P2pTcp {
                                                    stream,
                                                    peer_name,
                                                    label,
                                                    same_account,
                                                    account_auth_token,
                                                },
                                            ));
                                        }
                                        None => {
                                            let _ = sig_tx.send(ClientSignal::FallbackToRelay {
                                                session_token,
                                            });
                                            match tokio::time::timeout(
                                                Duration::from_secs(10),
                                                fallback_rx,
                                            )
                                            .await
                                            {
                                                Ok(Ok(res)) => {
                                                    let _ = reply.send(res);
                                                }
                                                _ => {
                                                    let _ = reply.send(Err(
                                                        "P2P 穿透与中继回退均超时".to_string(),
                                                    ));
                                                }
                                            }
                                        }
                                    }
                                });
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
                            // Re-arm a fresh warm UDP socket and refresh STUN off-loop
                            upnp_mapped_addr = None;
                            public_udp_addr = None;
                            if let Ok(fresh_warm) = PreparedUdpSocket::bind(true)
                                .or_else(|_| PreparedUdpSocket::bind(false))
                            {
                                let targets = build_stun_targets(
                                    server_peer_addr.ip(),
                                    stun_primary_port,
                                    stun_secondary_port,
                                    stun_tertiary_port,
                                    stun_alt_ip.as_deref(),
                                );
                                let tx_r = stun_refresh_tx.clone();
                                tokio::spawn(async move {
                                    let refreshed = probe_stun_detailed(
                                        fresh_warm.socket(),
                                        &targets,
                                        Duration::from_millis(450),
                                    )
                                    .await;
                                    let _ = tx_r.send((fresh_warm, refreshed));
                                });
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
                                                label: "P2P UDP".to_string(),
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
                                                    label: "P2P UDP".to_string(),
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
                                                upgrade_rx: None,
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
                                                upgrade_rx: None,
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

        // Connection dropped -> fail pending waiters immediately and retry shortly
        if let Some(reply) = active_login_reply.take() {
            let _ = reply.send(AccountLoginResponse {
                ok: false,
                username: String::new(),
                display_name: String::new(),
                session_token: String::new(),
                message: "信令连接已断开，请重试".to_string(),
            });
        }
        for (_, reply) in pending_connects.drain() {
            let _ = reply.send(Err("信令连接已断开，请重试".to_string()));
        }
        active_client_tokens.clear();
        {
            let mut st = status_out.write();
            st.registered = false;
            st.status_text = "信令已断开，正在重连...".to_string();
        }
        if !reconnect_now {
            tokio::select! {
                _ = tokio::time::sleep(Duration::from_secs(3)) => {}
                cmd = cmd_rx.recv() => {
                    match cmd {
                        Some(RendezvousCmd::Stop) | None => return,
                        Some(RendezvousCmd::Reconfigure) => {}
                        Some(RendezvousCmd::LogoutAccount) => {
                            settings.clear_service_account_session();
                        }
                        Some(RendezvousCmd::LoginAccount { username, password, reply }) => {
                            pending_logins.push((username, password, reply));
                        }
                        Some(RendezvousCmd::ConnectDevice { reply, .. }) => {
                            let _ = reply.send(Err("信令重连中，请稍后重试".to_string()));
                        }
                        _ => {}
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
