#pragma once

#include <QByteArray>
#include <QString>
#include <cstdint>
#include <memory>

namespace nyandesk::crypto {

QByteArray randomBytes(qsizetype length);
QByteArray sha256(const QByteArray& data);
QByteArray hmacSha256(const QByteArray& key, const QByteArray& data);
QByteArray hkdfSha256(const QByteArray& ikm, const QByteArray& salt, const QByteArray& info, qsizetype outLen);
bool constantTimeEqual(const QByteArray& a, const QByteArray& b);

// Password helper: SHA256(salt || passwordUtf8)
QByteArray hashPassword(const QString& password, const QByteArray& salt);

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

    // Encrypts plaintext using monotonic sequence number and AAD; outputs ciphertext || 16-byte GCM tag
    bool encrypt(uint64_t sequence, const QByteArray& aad, const QByteArray& plaintext, QByteArray& outCipherAndTag) const;

    // Decrypts ciphertext || 16-byte GCM tag and verifies authentication tag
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
