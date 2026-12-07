#include "core/Crypto.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace nyandesk::crypto {

namespace {

constexpr DWORD kAesGcmTagSize = 16;
constexpr DWORD kAesGcmNonceSize = 12;

void buildNonce(const QByteArray& salt4, uint64_t seq, uint8_t outNonce[kAesGcmNonceSize]) {
    std::memcpy(outNonce, salt4.constData(), 4);
    for (int i = 0; i < 8; ++i) {
        outNonce[4 + i] = static_cast<uint8_t>((seq >> ((7 - i) * 8)) & 0xFF);
    }
}

} // namespace

QByteArray randomBytes(qsizetype length) {
    if (length <= 0) {
        return {};
    }
    QByteArray out(length, Qt::Uninitialized);
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr,
                                        reinterpret_cast<PUCHAR>(out.data()),
                                        static_cast<ULONG>(length),
                                        BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
        return {};
    }
    return out;
}

QByteArray sha256(const QByteArray& data) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    QByteArray digest(32, Qt::Uninitialized);

    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        return {};
    }

    NTSTATUS status = BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0);
    if (BCRYPT_SUCCESS(status)) {
        if (!data.isEmpty()) {
            status = BCryptHashData(hHash,
                                    reinterpret_cast<PUCHAR>(const_cast<char*>(data.constData())),
                                    static_cast<ULONG>(data.size()),
                                    0);
        }
        if (BCRYPT_SUCCESS(status)) {
            status = BCryptFinishHash(hHash, reinterpret_cast<PUCHAR>(digest.data()), 32, 0);
        }
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return BCRYPT_SUCCESS(status) ? digest : QByteArray{};
}

QByteArray hmacSha256(const QByteArray& key, const QByteArray& data) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    QByteArray mac(32, Qt::Uninitialized);

    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG))) {
        return {};
    }

    uint8_t emptyByte = 0;
    PUCHAR keyPtr = key.isEmpty() ? &emptyByte : reinterpret_cast<PUCHAR>(const_cast<char*>(key.constData()));
    ULONG keyLen = static_cast<ULONG>(key.size());

    NTSTATUS status = BCryptCreateHash(hAlg, &hHash, nullptr, 0, keyPtr, keyLen, 0);
    if (BCRYPT_SUCCESS(status)) {
        if (!data.isEmpty()) {
            status = BCryptHashData(hHash,
                                    reinterpret_cast<PUCHAR>(const_cast<char*>(data.constData())),
                                    static_cast<ULONG>(data.size()),
                                    0);
        }
        if (BCRYPT_SUCCESS(status)) {
            status = BCryptFinishHash(hHash, reinterpret_cast<PUCHAR>(mac.data()), 32, 0);
        }
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return BCRYPT_SUCCESS(status) ? mac : QByteArray{};
}

QByteArray hkdfSha256(const QByteArray& ikm, const QByteArray& salt, const QByteArray& info, qsizetype outLen) {
    if (outLen <= 0) {
        return {};
    }
    const QByteArray actualSalt = salt.isEmpty() ? QByteArray(32, '\0') : salt;
    const QByteArray prk = hmacSha256(actualSalt, ikm);
    if (prk.size() != 32) {
        return {};
    }

    QByteArray okm;
    okm.reserve(outLen);
    QByteArray prev;
    uint8_t counter = 1;
    while (okm.size() < outLen) {
        QByteArray input;
        input.reserve(prev.size() + info.size() + 1);
        input.append(prev);
        input.append(info);
        input.append(static_cast<char>(counter));
        prev = hmacSha256(prk, input);
        if (prev.size() != 32) {
            return {};
        }
        okm.append(prev);
        ++counter;
    }
    okm.truncate(outLen);
    return okm;
}

QByteArray pbkdf2HmacSha256(const QByteArray& password, const QByteArray& salt, uint32_t iterations, qsizetype outLen) {
    if (outLen <= 0 || iterations == 0) {
        return {};
    }
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG))) {
        return {};
    }

    QByteArray out(outLen, Qt::Uninitialized);
    uint8_t emptyByte = 0;
    PUCHAR pwPtr = password.isEmpty() ? &emptyByte : reinterpret_cast<PUCHAR>(const_cast<char*>(password.constData()));
    PUCHAR saltPtr = salt.isEmpty() ? &emptyByte : reinterpret_cast<PUCHAR>(const_cast<char*>(salt.constData()));

    const NTSTATUS status = BCryptDeriveKeyPBKDF2(
        hAlg,
        pwPtr,
        static_cast<ULONG>(password.size()),
        saltPtr,
        static_cast<ULONG>(salt.size()),
        static_cast<ULONGLONG>(iterations),
        reinterpret_cast<PUCHAR>(out.data()),
        static_cast<ULONG>(outLen),
        0);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return BCRYPT_SUCCESS(status) ? out : QByteArray{};
}

bool constantTimeEqual(const QByteArray& a, const QByteArray& b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (qsizetype i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

QByteArray hashPassword(const QString& password, const QByteArray& salt) {
    return pbkdf2HmacSha256(password.toUtf8(), salt, kPasswordKdfIterations, 32);
}

QByteArray hashTempPassword(const QString& password, const QString& hostDeviceId) {
    const QByteArray salt = QByteArrayLiteral("NyanDesk-TempPw-v2:") + hostDeviceId.toUtf8();
    return pbkdf2HmacSha256(password.toUtf8(), salt, kPasswordKdfIterations, 32);
}

QByteArray hashSameAccountToken(const QString& accountAuthToken) {
    return sha256(QByteArrayLiteral("NyanDesk-SameAccount-v2:") + accountAuthToken.toUtf8());
}

QString formatSha256Fingerprint(const QByteArray& rawBytes) {
    if (rawBytes.isEmpty()) return {};
    const QByteArray digest = sha256(rawBytes);
    if (digest.size() != 32) return {};
    QString out;
    out.reserve(32 * 3 - 1);
    for (int i = 0; i < digest.size(); ++i) {
        if (i > 0) out.append(QLatin1Char(':'));
        out.append(QStringLiteral("%1").arg(static_cast<uint8_t>(digest[i]), 2, 16, QLatin1Char('0')).toUpper());
    }
    return out;
}

QByteArray buildIdentityChallengeHash(const QByteArray& serverEcdhPubKey64,
                                      const QByteArray& serverNonce32,
                                      const QString& hostDeviceId) {
    QByteArray msg;
    msg.reserve(32 + serverEcdhPubKey64.size() + serverNonce32.size() + hostDeviceId.size());
    msg.append("NyanDesk-Identity-v2:");
    msg.append(serverEcdhPubKey64);
    msg.append(serverNonce32);
    msg.append(hostDeviceId.toUtf8());
    return sha256(msg);
}

// ---------------- EcdsaIdentityKeyPair ----------------

struct EcdsaIdentityKeyPair::Impl {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    QByteArray pubKeyRaw;

    ~Impl() {
        cleanup();
    }

    void cleanup() {
        if (hKey) {
            BCryptDestroyKey(hKey);
            hKey = nullptr;
        }
        if (hAlg) {
            BCryptCloseAlgorithmProvider(hAlg, 0);
            hAlg = nullptr;
        }
        pubKeyRaw.clear();
    }

    bool extractPublicKey() {
        ULONG blobSize = 0;
        if (!BCRYPT_SUCCESS(BCryptExportKey(hKey, nullptr, BCRYPT_ECCPUBLIC_BLOB, nullptr, 0, &blobSize, 0))) {
            return false;
        }
        if (blobSize != sizeof(BCRYPT_ECCKEY_BLOB) + 64) {
            return false;
        }
        std::vector<uint8_t> blob(blobSize);
        if (!BCRYPT_SUCCESS(BCryptExportKey(hKey, nullptr, BCRYPT_ECCPUBLIC_BLOB, blob.data(), blobSize, &blobSize, 0))) {
            return false;
        }
        pubKeyRaw = QByteArray(reinterpret_cast<const char*>(blob.data() + sizeof(BCRYPT_ECCKEY_BLOB)), 64);
        return true;
    }
};

EcdsaIdentityKeyPair::EcdsaIdentityKeyPair() : m_impl(std::make_unique<Impl>()) {}
EcdsaIdentityKeyPair::~EcdsaIdentityKeyPair() = default;

bool EcdsaIdentityKeyPair::generate() {
    m_impl->cleanup();
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&m_impl->hAlg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0))) {
        return false;
    }
    if (!BCRYPT_SUCCESS(BCryptGenerateKeyPair(m_impl->hAlg, &m_impl->hKey, 256, 0))) {
        m_impl->cleanup();
        return false;
    }
    if (!BCRYPT_SUCCESS(BCryptFinalizeKeyPair(m_impl->hKey, 0))) {
        m_impl->cleanup();
        return false;
    }
    if (!m_impl->extractPublicKey()) {
        m_impl->cleanup();
        return false;
    }
    return true;
}

bool EcdsaIdentityKeyPair::importPrivateBlob(const QByteArray& privBlob) {
    m_impl->cleanup();
    if (privBlob.size() < static_cast<qsizetype>(sizeof(BCRYPT_ECCKEY_BLOB) + 96)) {
        return false;
    }
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&m_impl->hAlg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0))) {
        return false;
    }
    if (!BCRYPT_SUCCESS(BCryptImportKeyPair(m_impl->hAlg,
                                            nullptr,
                                            BCRYPT_ECCPRIVATE_BLOB,
                                            &m_impl->hKey,
                                            reinterpret_cast<PUCHAR>(const_cast<char*>(privBlob.constData())),
                                            static_cast<ULONG>(privBlob.size()),
                                            0))) {
        m_impl->cleanup();
        return false;
    }
    if (!m_impl->extractPublicKey()) {
        m_impl->cleanup();
        return false;
    }
    return true;
}

QByteArray EcdsaIdentityKeyPair::exportPrivateBlob() const {
    if (!isValid()) return {};
    ULONG blobSize = 0;
    if (!BCRYPT_SUCCESS(BCryptExportKey(m_impl->hKey, nullptr, BCRYPT_ECCPRIVATE_BLOB, nullptr, 0, &blobSize, 0))) {
        return {};
    }
    QByteArray out(static_cast<qsizetype>(blobSize), Qt::Uninitialized);
    if (!BCRYPT_SUCCESS(BCryptExportKey(m_impl->hKey,
                                        nullptr,
                                        BCRYPT_ECCPRIVATE_BLOB,
                                        reinterpret_cast<PUCHAR>(out.data()),
                                        blobSize,
                                        &blobSize,
                                        0))) {
        return {};
    }
    return out;
}

bool EcdsaIdentityKeyPair::isValid() const {
    return m_impl->hKey != nullptr && m_impl->pubKeyRaw.size() == 64;
}

QByteArray EcdsaIdentityKeyPair::publicKey() const {
    return m_impl->pubKeyRaw;
}

QString EcdsaIdentityKeyPair::fingerprint() const {
    return formatSha256Fingerprint(m_impl->pubKeyRaw);
}

QByteArray EcdsaIdentityKeyPair::signHash(const QByteArray& hash32) const {
    if (!isValid() || hash32.size() != 32) return {};
    ULONG sigSize = 0;
    if (!BCRYPT_SUCCESS(BCryptSignHash(m_impl->hKey,
                                       nullptr,
                                       reinterpret_cast<PUCHAR>(const_cast<char*>(hash32.constData())),
                                       32,
                                       nullptr,
                                       0,
                                       &sigSize,
                                       0))) {
        return {};
    }
    if (sigSize != 64) return {};
    QByteArray sig(64, Qt::Uninitialized);
    if (!BCRYPT_SUCCESS(BCryptSignHash(m_impl->hKey,
                                       nullptr,
                                       reinterpret_cast<PUCHAR>(const_cast<char*>(hash32.constData())),
                                       32,
                                       reinterpret_cast<PUCHAR>(sig.data()),
                                       64,
                                       &sigSize,
                                       0))) {
        return {};
    }
    return sig;
}

bool verifyEcdsaP256Signature(const QByteArray& peerPublicKey64,
                              const QByteArray& hash32,
                              const QByteArray& signature64) {
    if (peerPublicKey64.size() != 64 || hash32.size() != 32 || signature64.size() != 64) {
        return false;
    }
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0))) {
        return false;
    }

    std::vector<uint8_t> blob(sizeof(BCRYPT_ECCKEY_BLOB) + 64);
    auto* hdr = reinterpret_cast<BCRYPT_ECCKEY_BLOB*>(blob.data());
    hdr->dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
    hdr->cbKey = 32;
    std::memcpy(blob.data() + sizeof(BCRYPT_ECCKEY_BLOB), peerPublicKey64.constData(), 64);

    BCRYPT_KEY_HANDLE hKey = nullptr;
    bool ok = false;
    if (BCRYPT_SUCCESS(BCryptImportKeyPair(hAlg,
                                           nullptr,
                                           BCRYPT_ECCPUBLIC_BLOB,
                                           &hKey,
                                           blob.data(),
                                           static_cast<ULONG>(blob.size()),
                                           0))) {
        const NTSTATUS st = BCryptVerifySignature(
            hKey,
            nullptr,
            reinterpret_cast<PUCHAR>(const_cast<char*>(hash32.constData())),
            32,
            reinterpret_cast<PUCHAR>(const_cast<char*>(signature64.constData())),
            64,
            0);
        ok = BCRYPT_SUCCESS(st);
        BCryptDestroyKey(hKey);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

// ---------------- EcdhKeyPair ----------------

struct EcdhKeyPair::Impl {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    QByteArray pubKeyRaw;

    ~Impl() {
        cleanup();
    }

    void cleanup() {
        if (hKey) {
            BCryptDestroyKey(hKey);
            hKey = nullptr;
        }
        if (hAlg) {
            BCryptCloseAlgorithmProvider(hAlg, 0);
            hAlg = nullptr;
        }
        pubKeyRaw.clear();
    }
};

EcdhKeyPair::EcdhKeyPair() : m_impl(std::make_unique<Impl>()) {}
EcdhKeyPair::~EcdhKeyPair() = default;

bool EcdhKeyPair::generate() {
    m_impl->cleanup();

    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&m_impl->hAlg, BCRYPT_ECDH_P256_ALGORITHM, nullptr, 0))) {
        return false;
    }
    if (!BCRYPT_SUCCESS(BCryptGenerateKeyPair(m_impl->hAlg, &m_impl->hKey, 256, 0))) {
        m_impl->cleanup();
        return false;
    }
    if (!BCRYPT_SUCCESS(BCryptFinalizeKeyPair(m_impl->hKey, 0))) {
        m_impl->cleanup();
        return false;
    }

    ULONG blobSize = 0;
    if (!BCRYPT_SUCCESS(BCryptExportKey(m_impl->hKey, nullptr, BCRYPT_ECCPUBLIC_BLOB, nullptr, 0, &blobSize, 0))) {
        m_impl->cleanup();
        return false;
    }
    if (blobSize != sizeof(BCRYPT_ECCKEY_BLOB) + 64) {
        m_impl->cleanup();
        return false;
    }

    std::vector<uint8_t> blob(blobSize);
    if (!BCRYPT_SUCCESS(BCryptExportKey(m_impl->hKey, nullptr, BCRYPT_ECCPUBLIC_BLOB, blob.data(), blobSize, &blobSize, 0))) {
        m_impl->cleanup();
        return false;
    }

    m_impl->pubKeyRaw = QByteArray(reinterpret_cast<const char*>(blob.data() + sizeof(BCRYPT_ECCKEY_BLOB)), 64);
    return true;
}

bool EcdhKeyPair::isValid() const {
    return m_impl->hKey != nullptr && m_impl->pubKeyRaw.size() == 64;
}

QByteArray EcdhKeyPair::publicKey() const {
    return m_impl->pubKeyRaw;
}

QByteArray EcdhKeyPair::deriveSharedSecret(const QByteArray& peerPublicKey) const {
    if (!isValid() || peerPublicKey.size() != 64) {
        return {};
    }

    std::vector<uint8_t> peerBlob(sizeof(BCRYPT_ECCKEY_BLOB) + 64);
    auto* header = reinterpret_cast<BCRYPT_ECCKEY_BLOB*>(peerBlob.data());
    header->dwMagic = BCRYPT_ECDH_PUBLIC_P256_MAGIC;
    header->cbKey = 32;
    std::memcpy(peerBlob.data() + sizeof(BCRYPT_ECCKEY_BLOB), peerPublicKey.constData(), 64);

    BCRYPT_KEY_HANDLE hPeerKey = nullptr;
    if (!BCRYPT_SUCCESS(BCryptImportKeyPair(m_impl->hAlg,
                                            nullptr,
                                            BCRYPT_ECCPUBLIC_BLOB,
                                            &hPeerKey,
                                            peerBlob.data(),
                                            static_cast<ULONG>(peerBlob.size()),
                                            0))) {
        return {};
    }

    BCRYPT_SECRET_HANDLE hSecret = nullptr;
    QByteArray derived(32, Qt::Uninitialized);
    NTSTATUS status = BCryptSecretAgreement(m_impl->hKey, hPeerKey, &hSecret, 0);
    if (BCRYPT_SUCCESS(status)) {
        BCryptBuffer hashAlgBuf{};
        hashAlgBuf.BufferType = KDF_HASH_ALGORITHM;
        hashAlgBuf.cbBuffer = static_cast<ULONG>((wcslen(BCRYPT_SHA256_ALGORITHM) + 1) * sizeof(wchar_t));
        hashAlgBuf.pvBuffer = const_cast<wchar_t*>(BCRYPT_SHA256_ALGORITHM);

        BCryptBufferDesc params{};
        params.ulVersion = BCRYPTBUFFER_VERSION;
        params.cBuffers = 1;
        params.pBuffers = &hashAlgBuf;

        ULONG cbResult = 0;
        status = BCryptDeriveKey(hSecret,
                                 BCRYPT_KDF_HASH,
                                 &params,
                                 reinterpret_cast<PUCHAR>(derived.data()),
                                 32,
                                 &cbResult,
                                 0);
        BCryptDestroySecret(hSecret);
        if (!BCRYPT_SUCCESS(status) || cbResult != 32) {
            derived.clear();
        }
    } else {
        derived.clear();
    }

    BCryptDestroyKey(hPeerKey);
    return derived;
}

// ---------------- AesGcmCipher ----------------

struct AesGcmCipher::Impl {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    QByteArray salt4;

    ~Impl() {
        cleanup();
    }

    void cleanup() {
        if (hKey) {
            BCryptDestroyKey(hKey);
            hKey = nullptr;
        }
        if (hAlg) {
            BCryptCloseAlgorithmProvider(hAlg, 0);
            hAlg = nullptr;
        }
        salt4.clear();
    }
};

AesGcmCipher::AesGcmCipher() : m_impl(std::make_unique<Impl>()) {}
AesGcmCipher::~AesGcmCipher() = default;

bool AesGcmCipher::init(const QByteArray& key32, const QByteArray& nonceSalt4) {
    m_impl->cleanup();
    if (key32.size() != 32 || nonceSalt4.size() != 4) {
        return false;
    }

    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&m_impl->hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0))) {
        return false;
    }
    if (!BCRYPT_SUCCESS(BCryptSetProperty(m_impl->hAlg,
                                          BCRYPT_CHAINING_MODE,
                                          reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                                          static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_GCM)),
                                          0))) {
        m_impl->cleanup();
        return false;
    }
    if (!BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(m_impl->hAlg,
                                                   &m_impl->hKey,
                                                   nullptr,
                                                   0,
                                                   reinterpret_cast<PUCHAR>(const_cast<char*>(key32.constData())),
                                                   32,
                                                   0))) {
        m_impl->cleanup();
        return false;
    }

    m_impl->salt4 = nonceSalt4;
    return true;
}

bool AesGcmCipher::isValid() const {
    return m_impl->hKey != nullptr && m_impl->salt4.size() == 4;
}

bool AesGcmCipher::encrypt(uint64_t sequence, const QByteArray& aad, const QByteArray& plaintext, QByteArray& outCipherAndTag) const {
    if (!isValid()) {
        return false;
    }

    uint8_t nonce[kAesGcmNonceSize];
    buildNonce(m_impl->salt4, sequence, nonce);

    outCipherAndTag.resize(plaintext.size() + kAesGcmTagSize);

    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authInfo;
    BCRYPT_INIT_AUTH_MODE_INFO(authInfo);
    authInfo.pbNonce = nonce;
    authInfo.cbNonce = kAesGcmNonceSize;
    authInfo.pbAuthData = aad.isEmpty() ? nullptr : reinterpret_cast<PUCHAR>(const_cast<char*>(aad.constData()));
    authInfo.cbAuthData = static_cast<ULONG>(aad.size());
    authInfo.pbTag = reinterpret_cast<PUCHAR>(outCipherAndTag.data() + plaintext.size());
    authInfo.cbTag = kAesGcmTagSize;

    uint8_t dummy = 0;
    PUCHAR inPtr = plaintext.isEmpty() ? &dummy : reinterpret_cast<PUCHAR>(const_cast<char*>(plaintext.constData()));
    PUCHAR outPtr = plaintext.isEmpty() ? &dummy : reinterpret_cast<PUCHAR>(outCipherAndTag.data());
    ULONG cbResult = 0;

    const NTSTATUS status = BCryptEncrypt(m_impl->hKey,
                                          inPtr,
                                          static_cast<ULONG>(plaintext.size()),
                                          &authInfo,
                                          nullptr,
                                          0,
                                          outPtr,
                                          static_cast<ULONG>(plaintext.size()),
                                          &cbResult,
                                          0);
    return BCRYPT_SUCCESS(status);
}

bool AesGcmCipher::decrypt(uint64_t sequence, const QByteArray& aad, const QByteArray& cipherAndTag, QByteArray& outPlaintext) const {
    if (!isValid() || cipherAndTag.size() < static_cast<qsizetype>(kAesGcmTagSize)) {
        return false;
    }

    const qsizetype cipherLen = cipherAndTag.size() - kAesGcmTagSize;
    uint8_t nonce[kAesGcmNonceSize];
    buildNonce(m_impl->salt4, sequence, nonce);

    outPlaintext.resize(cipherLen);

    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authInfo;
    BCRYPT_INIT_AUTH_MODE_INFO(authInfo);
    authInfo.pbNonce = nonce;
    authInfo.cbNonce = kAesGcmNonceSize;
    authInfo.pbAuthData = aad.isEmpty() ? nullptr : reinterpret_cast<PUCHAR>(const_cast<char*>(aad.constData()));
    authInfo.cbAuthData = static_cast<ULONG>(aad.size());
    authInfo.pbTag = reinterpret_cast<PUCHAR>(const_cast<char*>(cipherAndTag.constData() + cipherLen));
    authInfo.cbTag = kAesGcmTagSize;

    uint8_t dummy = 0;
    PUCHAR inPtr = cipherLen == 0 ? &dummy : reinterpret_cast<PUCHAR>(const_cast<char*>(cipherAndTag.constData()));
    PUCHAR outPtr = cipherLen == 0 ? &dummy : reinterpret_cast<PUCHAR>(outPlaintext.data());
    ULONG cbResult = 0;

    const NTSTATUS status = BCryptDecrypt(m_impl->hKey,
                                          inPtr,
                                          static_cast<ULONG>(cipherLen),
                                          &authInfo,
                                          nullptr,
                                          0,
                                          outPtr,
                                          static_cast<ULONG>(cipherLen),
                                          &cbResult,
                                          0);
    if (!BCRYPT_SUCCESS(status)) {
        outPlaintext.clear();
        return false;
    }
    return true;
}

SessionKeys deriveSessionKeys(const QByteArray& sharedSecret,
                              const QByteArray& serverNonce,
                              const QByteArray& clientNonce) {
    QByteArray salt;
    salt.reserve(serverNonce.size() + clientNonce.size());
    salt.append(serverNonce);
    salt.append(clientNonce);

    const QByteArray material = hkdfSha256(sharedSecret, salt, QByteArrayLiteral("NyanDesk-v1-SessionKeys"), 104);
    SessionKeys keys;
    if (material.size() == 104) {
        keys.c2sKey  = material.mid(0, 32);
        keys.c2sSalt = material.mid(32, 4);
        keys.s2cKey  = material.mid(36, 32);
        keys.s2cSalt = material.mid(68, 4);
        keys.authKey = material.mid(72, 32);
    }
    return keys;
}

QByteArray computeAuthProof(const QByteArray& authKey,
                            const QByteArray& passwordDigest,
                            const QByteArray& serverNonce,
                            const QByteArray& clientNonce) {
    QByteArray data;
    data.reserve(passwordDigest.size() + serverNonce.size() + clientNonce.size());
    data.append(passwordDigest);
    data.append(serverNonce);
    data.append(clientNonce);
    return hmacSha256(authKey, data);
}

} // namespace nyandesk::crypto
