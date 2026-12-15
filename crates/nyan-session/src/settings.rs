//! Persistent application settings, ECDSA-P256 identity keypair, TOFU trusted host fingerprints,
//! PBKDF2 unattended password, connection history/favorites, and relay account session.

use base64::engine::general_purpose::STANDARD as B64;
use base64::Engine;
use chrono::Utc;
use nyan_crypto::{
    format_sha256_fingerprint, hash_password, normalize_fingerprint, random_bytes,
    EcdsaIdentityKeyPair,
};
use nyan_win_capture::CaptureBackendMode;
use nyan_wire::{
    AudioCodecType, DynamicQualityMode, QualityPreset, SessionPermissions, VideoCodecType,
    DEFAULT_LISTEN_PORT, DEFAULT_RELAY_PORT, DEFAULT_SIGNAL_PORT, DEFAULT_STUN_SECONDARY_PORT,
};
use parking_lot::RwLock;
use rand::Rng;
use serde::{Deserialize, Serialize};
use std::collections::HashMap;
use std::fs;
use std::path::PathBuf;
use std::sync::Arc;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ThemePreference {
    #[default]
    System,
    Light,
    Dark,
}

/// Material Design 3 (Material You) dynamic color seed shared across the Nyan-Desk ecosystem.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ThemeSeed {
    #[default]
    Ocean,
    Violet,
    Emerald,
    Rose,
}

impl ThemeSeed {
    pub const ALL: [ThemeSeed; 4] = [
        ThemeSeed::Ocean,
        ThemeSeed::Violet,
        ThemeSeed::Emerald,
        ThemeSeed::Rose,
    ];

    pub fn label_zh(self) -> &'static str {
        match self {
            ThemeSeed::Ocean => "海洋蓝",
            ThemeSeed::Violet => "喵紫",
            ThemeSeed::Emerald => "翠青",
            ThemeSeed::Rose => "珊瑚粉",
        }
    }

    pub fn next(self) -> Self {
        match self {
            ThemeSeed::Ocean => ThemeSeed::Violet,
            ThemeSeed::Violet => ThemeSeed::Emerald,
            ThemeSeed::Emerald => ThemeSeed::Rose,
            ThemeSeed::Rose => ThemeSeed::Ocean,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum CapturePreference {
    #[default]
    AutoDxgi,
    ForceGdi,
}

impl From<CapturePreference> for CaptureBackendMode {
    fn from(p: CapturePreference) -> Self {
        match p {
            CapturePreference::AutoDxgi => CaptureBackendMode::AutoDxgi,
            CapturePreference::ForceGdi => CaptureBackendMode::ForceGdi,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct ConnectionRecord {
    pub host: String,
    pub port: u16,
    #[serde(default)]
    pub alias: String,
    #[serde(default)]
    pub device_id: String,
    #[serde(default)]
    pub favorite: bool,
    #[serde(default)]
    pub last_connected_secs: i64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum TofuCheckResult {
    Trusted,
    FirstUsePinned(String),
    Mismatch { expected: String, actual: String },
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct SettingsData {
    pub device_id: String,
    pub host_name: String,
    pub host_enabled: bool,
    pub listen_port: u16,
    pub require_approval: bool,
    pub default_permissions: SessionPermissions,

    pub unattended_salt_b64: String,
    pub unattended_hash_b64: String,
    pub identity_pkcs8_b64: String,
    pub trusted_host_fingerprints: HashMap<String, String>,

    pub capture_backend: CapturePreference,
    pub preferred_codec: VideoCodecType,
    pub auto_select_codec: bool,
    pub hybrid_still_enabled: bool,
    pub prefer_hevc_444: bool,
    pub udp_fec_datagrams_enabled: bool,
    pub dynamic_quality_mode: DynamicQualityMode,
    pub default_quality: QualityPreset,
    pub target_fps: u8,
    pub audio_enabled: bool,
    pub preferred_audio_codec: AudioCodecType,
    pub clipboard_sync_enabled: bool,
    pub lan_discovery_enabled: bool,

    pub theme: ThemePreference,
    pub theme_seed: ThemeSeed,

    // Relay & NAT traversal service (Nyan-Desk-Service)
    pub service_enabled: bool,
    pub service_host: String,
    pub service_signal_port: u16,
    pub service_stun_secondary_port: u16,
    pub service_relay_port: u16,
    pub prefer_p2p_punch: bool,
    pub service_use_tls: bool,
    pub service_cert_fingerprint: String,

    // Member account session bound to relay service
    pub service_account_token: String,
    pub service_account_username: String,
    pub service_account_display_name: String,

    pub connections: Vec<ConnectionRecord>,
}

impl Default for SettingsData {
    fn default() -> Self {
        let host_name = std::env::var("COMPUTERNAME")
            .ok()
            .filter(|s| !s.trim().is_empty())
            .unwrap_or_else(|| "Windows-PC".to_string());
        Self {
            device_id: generate_9digit_device_id(),
            host_name,
            host_enabled: true,
            listen_port: DEFAULT_LISTEN_PORT,
            require_approval: false,
            default_permissions: SessionPermissions::default(),
            unattended_salt_b64: String::new(),
            unattended_hash_b64: String::new(),
            identity_pkcs8_b64: String::new(),
            trusted_host_fingerprints: HashMap::new(),
            capture_backend: CapturePreference::AutoDxgi,
            preferred_codec: VideoCodecType::H264,
            auto_select_codec: true,
            hybrid_still_enabled: true,
            prefer_hevc_444: false,
            udp_fec_datagrams_enabled: true,
            dynamic_quality_mode: DynamicQualityMode::Balanced,
            default_quality: QualityPreset::Balanced,
            target_fps: 30,
            audio_enabled: true,
            preferred_audio_codec: AudioCodecType::Opus,
            clipboard_sync_enabled: true,
            lan_discovery_enabled: true,
            theme: ThemePreference::System,
            theme_seed: ThemeSeed::Ocean,
            service_enabled: false,
            service_host: String::new(),
            service_signal_port: DEFAULT_SIGNAL_PORT,
            service_stun_secondary_port: DEFAULT_STUN_SECONDARY_PORT,
            service_relay_port: DEFAULT_RELAY_PORT,
            prefer_p2p_punch: true,
            service_use_tls: false,
            service_cert_fingerprint: String::new(),
            service_account_token: String::new(),
            service_account_username: String::new(),
            service_account_display_name: String::new(),
            connections: Vec::new(),
        }
    }
}

pub fn generate_9digit_device_id() -> String {
    let mut rng = rand::rng();
    let num: u32 = rng.random_range(100_000_000..=999_999_999);
    format!("{num:09}")
}

pub fn generate_temp_password() -> String {
    let mut rng = rand::rng();
    let num: u32 = rng.random_range(100_000..=999_999);
    format!("{num:06}")
}

pub fn format_device_id_display(id: &str) -> String {
    let digits: String = id.chars().filter(|c| c.is_ascii_digit()).collect();
    if digits.len() == 9 {
        format!("{} {} {}", &digits[0..3], &digits[3..6], &digits[6..9])
    } else {
        id.to_string()
    }
}

/// Thread-safe application settings store backed by JSON on disk.
#[derive(Clone)]
pub struct AppSettings {
    path: PathBuf,
    data: Arc<RwLock<SettingsData>>,
    temp_password: Arc<RwLock<String>>,
    identity_kp: Arc<EcdsaIdentityKeyPair>,
}

impl AppSettings {
    pub fn default_config_path() -> PathBuf {
        dirs::config_dir()
            .unwrap_or_else(|| PathBuf::from("."))
            .join("NyanDesk")
            .join("settings.json")
    }

    pub fn load_default() -> Self {
        Self::load_from(Self::default_config_path())
    }

    pub fn load_from(path: PathBuf) -> Self {
        let mut data: SettingsData = fs::read_to_string(&path)
            .ok()
            .and_then(|raw| serde_json::from_str(&raw).ok())
            .unwrap_or_default();

        if data.device_id.trim().is_empty() {
            data.device_id = generate_9digit_device_id();
        }
        if data.listen_port < 1024 {
            data.listen_port = DEFAULT_LISTEN_PORT;
        }
        data.target_fps = data.target_fps.clamp(15, 120);

        let identity_kp = B64
            .decode(data.identity_pkcs8_b64.trim())
            .ok()
            .and_then(|der| EcdsaIdentityKeyPair::from_pkcs8(&der).ok())
            .unwrap_or_else(|| {
                let fresh = EcdsaIdentityKeyPair::generate()
                    .expect("ECDSA-P256 identity key generation must succeed");
                data.identity_pkcs8_b64 = B64.encode(fresh.export_pkcs8());
                fresh
            });

        let settings = Self {
            path,
            data: Arc::new(RwLock::new(data)),
            temp_password: Arc::new(RwLock::new(generate_temp_password())),
            identity_kp: Arc::new(identity_kp),
        };
        settings.save();
        settings
    }

    /// Creates an ephemeral in-memory settings instance for automated tests.
    pub fn ephemeral_for_test(device_id: &str, host_name: &str) -> Self {
        let mut data = SettingsData::default();
        data.device_id = device_id.to_string();
        data.host_name = host_name.to_string();
        let identity_kp = EcdsaIdentityKeyPair::generate().unwrap();
        data.identity_pkcs8_b64 = B64.encode(identity_kp.export_pkcs8());
        Self {
            path: PathBuf::new(),
            data: Arc::new(RwLock::new(data)),
            temp_password: Arc::new(RwLock::new("123456".to_string())),
            identity_kp: Arc::new(identity_kp),
        }
    }

    pub fn snapshot(&self) -> SettingsData {
        self.data.read().clone()
    }

    pub fn update<F: FnOnce(&mut SettingsData)>(&self, f: F) {
        {
            let mut guard = self.data.write();
            f(&mut guard);
        }
        self.save();
    }

    pub fn save(&self) {
        if self.path.as_os_str().is_empty() {
            return;
        }
        if let Some(parent) = self.path.parent() {
            let _ = fs::create_dir_all(parent);
        }
        let snapshot = self.data.read().clone();
        if let Ok(json) = serde_json::to_string_pretty(&snapshot) {
            let tmp = self.path.with_extension("json.tmp");
            if fs::write(&tmp, json).is_ok() {
                let _ = fs::rename(&tmp, &self.path);
            }
        }
    }

    pub fn identity_keypair(&self) -> Arc<EcdsaIdentityKeyPair> {
        Arc::clone(&self.identity_kp)
    }

    pub fn host_identity_fingerprint(&self) -> String {
        self.identity_kp.fingerprint()
    }

    pub fn temp_password(&self) -> String {
        self.temp_password.read().clone()
    }

    pub fn regenerate_temp_password(&self) -> String {
        let next = generate_temp_password();
        *self.temp_password.write() = next.clone();
        next
    }

    pub fn set_temp_password_for_test(&self, pwd: &str) {
        *self.temp_password.write() = pwd.to_string();
    }

    pub fn has_unattended_password(&self) -> bool {
        let d = self.data.read();
        !d.unattended_salt_b64.is_empty() && !d.unattended_hash_b64.is_empty()
    }

    pub fn unattended_credentials(&self) -> Option<(Vec<u8>, Vec<u8>)> {
        let d = self.data.read();
        if d.unattended_salt_b64.is_empty() || d.unattended_hash_b64.is_empty() {
            return None;
        }
        let salt = B64.decode(&d.unattended_salt_b64).ok()?;
        let hash = B64.decode(&d.unattended_hash_b64).ok()?;
        if salt.is_empty() || hash.len() != 32 {
            return None;
        }
        Some((salt, hash))
    }

    pub fn set_unattended_password(&self, password: &str) {
        if let Ok(salt) = random_bytes(16) {
            let hash = hash_password(password, &salt);
            self.update(|d| {
                d.unattended_salt_b64 = B64.encode(&salt);
                d.unattended_hash_b64 = B64.encode(&hash);
            });
        }
    }

    pub fn clear_unattended_password(&self) {
        self.update(|d| {
            d.unattended_salt_b64.clear();
            d.unattended_hash_b64.clear();
        });
    }

    pub fn verify_or_pin_host_fingerprint(
        &self,
        host_key: &str,
        identity_pub64: &[u8],
    ) -> TofuCheckResult {
        let actual = format_sha256_fingerprint(identity_pub64);
        let key = host_key.trim().to_string();
        if key.is_empty() || actual.is_empty() {
            return TofuCheckResult::Trusted;
        }
        let existing = self.data.read().trusted_host_fingerprints.get(&key).cloned();
        match existing {
            Some(expected) => {
                if normalize_fingerprint(&expected) == normalize_fingerprint(&actual) {
                    TofuCheckResult::Trusted
                } else {
                    TofuCheckResult::Mismatch { expected, actual }
                }
            }
            None => {
                self.update(|d| {
                    d.trusted_host_fingerprints.insert(key, actual.clone());
                });
                TofuCheckResult::FirstUsePinned(actual)
            }
        }
    }

    pub fn clear_trusted_hosts(&self) {
        self.update(|d| d.trusted_host_fingerprints.clear());
    }

    pub fn has_relay_service_configured(&self) -> bool {
        let d = self.data.read();
        d.service_enabled && !d.service_host.trim().is_empty() && d.service_signal_port > 0
    }

    pub fn has_service_account_session(&self) -> bool {
        let d = self.data.read();
        !d.service_account_token.trim().is_empty() && !d.service_account_username.trim().is_empty()
    }

    pub fn set_service_account_session(&self, token: String, username: String, display_name: String) {
        self.update(|d| {
            d.service_account_token = token;
            d.service_account_username = username;
            d.service_account_display_name = display_name;
        });
    }

    pub fn clear_service_account_session(&self) {
        self.update(|d| {
            d.service_account_token.clear();
            d.service_account_username.clear();
            d.service_account_display_name.clear();
        });
    }

    pub fn upsert_connection(&self, host: &str, port: u16, alias: &str, device_id: &str) {
        let now = Utc::now().timestamp();
        self.update(|d| {
            if let Some(existing) = d
                .connections
                .iter_mut()
                .find(|c| c.host == host && c.port == port)
            {
                if !alias.is_empty() {
                    existing.alias = alias.to_string();
                }
                if !device_id.is_empty() {
                    existing.device_id = device_id.to_string();
                }
                existing.last_connected_secs = now;
            } else {
                d.connections.push(ConnectionRecord {
                    host: host.to_string(),
                    port,
                    alias: alias.to_string(),
                    device_id: device_id.to_string(),
                    favorite: false,
                    last_connected_secs: now,
                });
            }
            d.connections.sort_by(|a, b| {
                b.favorite
                    .cmp(&a.favorite)
                    .then_with(|| b.last_connected_secs.cmp(&a.last_connected_secs))
            });
            d.connections.truncate(32);
        });
    }

    pub fn toggle_favorite(&self, host: &str, port: u16) {
        self.update(|d| {
            if let Some(c) = d
                .connections
                .iter_mut()
                .find(|c| c.host == host && c.port == port)
            {
                c.favorite = !c.favorite;
            }
            d.connections.sort_by(|a, b| {
                b.favorite
                    .cmp(&a.favorite)
                    .then_with(|| b.last_connected_secs.cmp(&a.last_connected_secs))
            });
        });
    }

    pub fn remove_connection(&self, host: &str, port: u16) {
        self.update(|d| {
            d.connections
                .retain(|c| !(c.host == host && c.port == port));
        });
    }
}
