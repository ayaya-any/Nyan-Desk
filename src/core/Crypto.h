#pragma once

#include <QByteArray>
#include <QString>
#include <cstdint>
#include <memory>

namespace nyandesk::crypto {

inline constexpr uint32_t kPasswordKdfIterations = 10000;

QByteArray randomBytes(qsizetype length);
QByteArray sha256(const QByteArray& data);
QByteArray hmacSha256(const QByteArray& key, const QByteArray& data);
QByteArray hkdfSha256(const QByteArray& ikm, const QByteArray& salt, const QByteArray& info, qsizetype outLen);
QByteArray pbkdf2HmacSha256(const QByteArray& password, const QByteArray& salt, uint32_t iterations, qsizetype outLen);
bool constantTimeEqual(const QByteArray& a, const QByteArray& b);

// Hardened password KDF (Protocol v2): PBKDF2-HMAC-SHA256(passwordUtf8, salt, 10000, 32)
QByteArray hashPassword(const QString& password, const QByteArray& salt);

// Temporary session password KDF bound to host deviceId (resists offline dictionary attacks)
QByteArray hashTempPassword(const QString& password, const QString& hostDeviceId);

// Domain-separated SHA-256 digest of server-issued per-session same-account auth token
QByteArray hashSameAccountToken(const QString& accountAuthToken);

// Formats SHA-256 fingerprint of raw public key or certificate DER as "AA:BB:CC:..."
QString formatSha256Fingerprint(const QByteArray& rawBytes);

// Builds 32-byte challenge digest signed by Host's long-term ECDSA-P256 identity key
QByteArray buildIdentityChallengeHash(const QByteArray& serverEcdhPubKey64,
                                      const QByteArray& serverNonce32,
                                      const QString& hostDeviceId);

// Long-term ECDSA NIST P-256 identity key pair powered by Windows CNG (anti-MITM TOFU)
class EcdsaIdentityKeyPair {
public:
    EcdsaIdentityKeyPair();
    ~EcdsaIdentityKeyPair();

    EcdsaIdentityKeyPair(const EcdsaIdentityKeyPair&) = delete;
    EcdsaIdentityKeyPair& operator=(const EcdsaIdentityKeyPair&) = delete;

    bool generate();
    bool importPrivateBlob(const QByteArray& privBlob);
    QByteArray exportPrivateBlob() const;
    bool isValid() const;

    // Raw 64-byte public key (32-byte X || 32-byte Y)
    QByteArray publicKey() const;
    QString fingerprint() const;

    // Signs 32-byte SHA-256 digest -> returns 64-byte IEEE P1363 raw (R || S) signature
    QByteArray signHash(const QByteArray& hash32) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

// Verifies 64-byte raw IEEE P1363 (R || S) ECDSA-P256 signature over 32-byte SHA-256 digest
bool verifyEcdsaP256Signature(const QByteArray& peerPublicKey64,
                              const QByteArray& hash32,
                              const QByteArray& signature64);

// Ephemeral ECDH NIST P-256 key pair powered by Windows CNG (bcrypt)
class EcdhKeyPair {
public:
    EcdhKeyPair();
    ~EcdhKeyPair();

    EcdhKeyPair(const EcdhKeyPair&) = delete;
    EcdhKeyPair& operator=(const EcdhKeyPair&) = delete;

    bool generate();
    bool isValid() const;

    // Raw 64-byte public key (32-byte X || 32-byte Y)
    QByteArray publicKey() const;

    // Derives 32-byte shared secret with peer's raw 64-byte public key
    QByteArray deriveSharedSecret(const QByteArray& peerPublicKey) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

// Authenticated AES-256-GCM cipher powered by Windows CNG (bcrypt)
class AesGcmCipher {
public:
    AesGcmCipher();
    ~AesGcmCipher();

    AesGcmCipher(const AesGcmCipher&) = delete;
    AesGcmCipher& operator=(const AesGcmCipher&) = delete;

    // key must be 32 bytes (AES-256), salt must be 4 bytes
    bool init(const QByteArray& key32, const QByteArray& nonceSalt4);
    bool isValid() const;

    bool encrypt(uint64_t sequence, const QByteArray& aad, const QByteArray& plaintext, QByteArray& outCipherAndTag) const;
    bool decrypt(uint64_t sequence, const QByteArray& aad, const QByteArray& cipherAndTag, QByteArray& outPlaintext) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

struct SessionKeys {
    QByteArray c2sKey;  // 32 bytes
    QByteArray c2sSalt; // 4 bytes
    QByteArray s2cKey;  // 32 bytes
    QByteArray s2cSalt; // 4 bytes
    QByteArray authKey; // 32 bytes
};

SessionKeys deriveSessionKeys(const QByteArray& sharedSecret,
                              const QByteArray& serverNonce,
                              const QByteArray& clientNonce);

QByteArray computeAuthProof(const QByteArray& authKey,
                            const QByteArray& passwordDigest,
                            const QByteArray& serverNonce,
                            const QByteArray& clientNonce);

} // namespace nyandesk::crypto
