//! LAN UDP peer discovery (`LanBeacon` on UDP port 45819) and local IPv4/IPv6 enumeration.

use crate::settings::AppSettings;
use nyan_win_capture::enumerate_monitors;
use nyan_wire::{LanBeacon, LAN_DISCOVERY_PORT};
use parking_lot::RwLock;
use socket2::{Domain, Protocol, SockAddr, Socket, Type};
use std::collections::HashMap;
use std::net::{IpAddr, Ipv4Addr, Ipv6Addr, SocketAddr};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};
use tokio::net::UdpSocket;
use tokio::sync::Notify;
use windows::Win32::Foundation::ERROR_BUFFER_OVERFLOW;
use windows::Win32::NetworkManagement::IpHelper::{
    GetAdaptersAddresses, GAA_FLAG_SKIP_ANYCAST, GAA_FLAG_SKIP_DNS_SERVER,
    GAA_FLAG_SKIP_MULTICAST, IP_ADAPTER_ADDRESSES_LH,
};
use windows::Win32::Networking::WinSock::{
    AF_INET, AF_INET6, AF_UNSPEC, SOCKADDR_IN, SOCKADDR_IN6,
};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DiscoveredPeer {
    pub device_id: String,
    pub host_name: String,
    pub ip_address: String,
    pub listen_port: u16,
    pub monitor_count: u16,
    pub host_enabled: bool,
    pub is_self: bool,
}

/// Enumerates non-loopback local IPv4 and global unicast IPv6 addresses via Win32 `GetAdaptersAddresses`.
pub fn local_ip_addresses() -> Vec<String> {
    let mut ipv4s = Vec::new();
    let mut ipv6s = Vec::new();

    unsafe {
        let flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
        let mut size = 16 * 1024u32;
        let mut buf = vec![0u8; size as usize];
        let mut ret = GetAdaptersAddresses(
            AF_UNSPEC.0 as u32,
            flags,
            None,
            Some(buf.as_mut_ptr() as *mut IP_ADAPTER_ADDRESSES_LH),
            &mut size,
        );
        if ret == ERROR_BUFFER_OVERFLOW.0 {
            buf.resize(size as usize, 0);
            ret = GetAdaptersAddresses(
                AF_UNSPEC.0 as u32,
                flags,
                None,
                Some(buf.as_mut_ptr() as *mut IP_ADAPTER_ADDRESSES_LH),
                &mut size,
            );
        }
        if ret == 0 {
            let mut adapter = buf.as_ptr() as *const IP_ADAPTER_ADDRESSES_LH;
            while !adapter.is_null() {
                let a = &*adapter;
                // Only active operational interfaces (IfOperStatusUp = 1)
                if a.OperStatus.0 == 1 {
                    let mut uni = a.FirstUnicastAddress;
                    while !uni.is_null() {
                        let u = &*uni;
                        let sa = u.Address.lpSockaddr;
                        if !sa.is_null() {
                            let family = (*sa).sa_family;
                            if family == AF_INET {
                                let sin = &*(sa as *const SOCKADDR_IN);
                                let ip = Ipv4Addr::from(u32::from_be(sin.sin_addr.S_un.S_addr));
                                if !ip.is_loopback() && !ip.is_link_local() && !ip.is_unspecified()
                                {
                                    let s = ip.to_string();
                                    if !ipv4s.contains(&s) {
                                        ipv4s.push(s);
                                    }
                                }
                            } else if family == AF_INET6 {
                                let sin6 = &*(sa as *const SOCKADDR_IN6);
                                let octets = sin6.sin6_addr.u.Byte;
                                let ip6 = Ipv6Addr::from(octets);
                                let seg0 = ip6.segments()[0];
                                // Only global unicast (2000::/3) for WAN P2P
                                if (seg0 & 0xE000) == 0x2000 && !ip6.is_loopback() {
                                    let s = ip6.to_string();
                                    if !ipv6s.contains(&s) {
                                        ipv6s.push(s);
                                    }
                                }
                            }
                        }
                        uni = u.Next;
                    }
                }
                adapter = a.Next;
            }
        }
    }

    // Prefer private RFC1918 LAN IPv4 first, then global IPv6.
    ipv4s.sort_by_key(|ip| {
        if ip.starts_with("192.168.") {
            0
        } else if ip.starts_with("10.") {
            1
        } else if ip.starts_with("172.") {
            2
        } else {
            3
        }
    });

    let mut out = ipv4s;
    out.extend(ipv6s);
    if out.is_empty() {
        out.push("127.0.0.1".to_string());
    }
    out
}

pub fn local_ipv4_addresses() -> Vec<String> {
    let v4: Vec<String> = local_ip_addresses()
        .into_iter()
        .filter(|s| s.parse::<Ipv4Addr>().is_ok())
        .collect();
    if v4.is_empty() {
        vec!["127.0.0.1".to_string()]
    } else {
        v4
    }
}

#[derive(Clone)]
pub struct LanDiscovery {
    peers: Arc<RwLock<Vec<DiscoveredPeer>>>,
    running: Arc<AtomicBool>,
    broadcast_trigger: Arc<Notify>,
}

impl LanDiscovery {
    pub fn start(settings: AppSettings) -> Self {
        let peers = Arc::new(RwLock::new(Vec::new()));
        let running = Arc::new(AtomicBool::new(true));
        let broadcast_trigger = Arc::new(Notify::new());

        let t_peers = Arc::clone(&peers);
        let t_running = Arc::clone(&running);
        let t_trigger = Arc::clone(&broadcast_trigger);

        tokio::spawn(async move {
            run_lan_loop(settings, t_peers, t_running, t_trigger).await;
        });

        Self {
            peers,
            running,
            broadcast_trigger,
        }
    }

    pub fn peers(&self) -> Vec<DiscoveredPeer> {
        self.peers.read().clone()
    }

    pub fn broadcast_now(&self) {
        self.broadcast_trigger.notify_one();
    }

    pub fn stop(&self) {
        self.running.store(false, Ordering::SeqCst);
        self.broadcast_trigger.notify_waiters();
    }
}

async fn run_lan_loop(
    settings: AppSettings,
    peers_out: Arc<RwLock<Vec<DiscoveredPeer>>>,
    running: Arc<AtomicBool>,
    trigger: Arc<Notify>,
) {
    let bind_udp = || -> Option<UdpSocket> {
        let sock = Socket::new(Domain::IPV4, Type::DGRAM, Some(Protocol::UDP)).ok()?;
        let _ = sock.set_reuse_address(true);
        let _ = sock.set_broadcast(true);
        let _ = sock.set_nonblocking(true);
        let addr = SocketAddr::new(IpAddr::V4(Ipv4Addr::UNSPECIFIED), LAN_DISCOVERY_PORT);
        if sock.bind(&SockAddr::from(addr)).is_err() {
            // Fallback ephemeral port if another instance holds 45819
            let ephem = SocketAddr::new(IpAddr::V4(Ipv4Addr::UNSPECIFIED), 0);
            sock.bind(&SockAddr::from(ephem)).ok()?;
        }
        UdpSocket::from_std(sock.into()).ok()
    };

    let Some(sock) = bind_udp() else {
        tracing::warn!("LAN discovery UDP socket bind failed");
        return;
    };

    let mut seen: HashMap<String, (DiscoveredPeer, Instant)> = HashMap::new();
    let mut tick = tokio::time::interval(Duration::from_millis(2500));
    let mut recv_buf = [0u8; 2048];
    let bcast_addr = SocketAddr::new(IpAddr::V4(Ipv4Addr::BROADCAST), LAN_DISCOVERY_PORT);

    while running.load(Ordering::Relaxed) {
        let cfg = settings.snapshot();
        if !cfg.lan_discovery_enabled {
            if !seen.is_empty() {
                seen.clear();
                peers_out.write().clear();
            }
            tokio::select! {
                _ = tokio::time::sleep(Duration::from_secs(2)) => {}
                _ = trigger.notified() => {}
            }
            continue;
        }

        let build_beacon = || -> Result<Vec<u8>, serde_json::Error> {
            let monitors = enumerate_monitors().len() as u32;
            let beacon = LanBeacon::new(
                cfg.device_id.clone(),
                cfg.host_name.clone(),
                cfg.listen_port,
                cfg.host_enabled,
                monitors,
            );
            serde_json::to_vec(&beacon)
        };

        tokio::select! {
            _ = tick.tick() => {
                if let Ok(bytes) = build_beacon() {
                    let _ = sock.send_to(&bytes, bcast_addr).await;
                }
                let now = Instant::now();
                seen.retain(|_, (_, last)| now.duration_since(*last) < Duration::from_secs(9));
                let mut list: Vec<DiscoveredPeer> = seen.values().map(|(p, _)| p.clone()).collect();
                list.sort_by(|a, b| a.is_self.cmp(&b.is_self).then_with(|| a.host_name.cmp(&b.host_name)));
                *peers_out.write() = list;
            }
            _ = trigger.notified() => {
                if let Ok(bytes) = build_beacon() {
                    let _ = sock.send_to(&bytes, bcast_addr).await;
                }
            }
            res = sock.recv_from(&mut recv_buf) => {
                if let Ok((n, from)) = res {
                    if let Ok(beacon) = serde_json::from_slice::<LanBeacon>(&recv_buf[..n]) {
                        if !beacon.is_valid() {
                            continue;
                        }
                        let ip_str = match from.ip() {
                            IpAddr::V4(v4) => v4.to_string(),
                            IpAddr::V6(v6) => v6.to_ipv4_mapped().map(|v4| v4.to_string()).unwrap_or_else(|| v6.to_string()),
                        };
                        let is_self = beacon.device_id == cfg.device_id;
                        let peer = DiscoveredPeer {
                            device_id: beacon.device_id.clone(),
                            host_name: beacon.host_name,
                            ip_address: ip_str,
                            listen_port: beacon.listen_port,
                            monitor_count: beacon.monitor_count as u16,
                            host_enabled: beacon.host_enabled,
                            is_self,
                        };
                        seen.insert(beacon.device_id, (peer, Instant::now()));
                        let mut list: Vec<DiscoveredPeer> = seen.values().map(|(p, _)| p.clone()).collect();
                        list.sort_by(|a, b| a.is_self.cmp(&b.is_self).then_with(|| a.host_name.cmp(&b.host_name)));
                        *peers_out.write() = list;
                    }
                }
            }
        }
    }
}
