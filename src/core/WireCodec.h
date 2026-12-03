#pragma once

#include <QByteArray>
#include <QString>
#include <cstdint>
#include <cstring>

namespace nyandesk {

/**
 * NyanWire v2: Explicit little-endian, UTF-8, Qt-QDataStream-free compact binary codec.
 * Identical wire layout across C++20 (Windows), Kotlin (Android), Rust, Swift, and TypeScript.
 *
 * Wire primitives:
 * - bool: 1 byte (0/1)
 * - u8/u16/i32/u32/i64/u64: little-endian fixed width
 * - f32: 4-byte IEEE-754 little-endian
 * - f64: 8-byte IEEE-754 little-endian
 * - string: u32 LE byte length + UTF-8 bytes
 * - bytes: u32 LE byte length + raw bytes
 */
class WireWriter {
public:
    explicit WireWriter(qsizetype reserveBytes = 128) {
        m_buf.reserve(reserveBytes);
    }

    WireWriter& writeBool(bool v) {
        m_buf.append(static_cast<char>(v ? 1 : 0));
        return *this;
    }

    WireWriter& writeU8(uint8_t v) {
        m_buf.append(static_cast<char>(v));
        return *this;
    }

    WireWriter& writeU16(uint16_t v) {
        char b[2] = {
            static_cast<char>(v & 0xFF),
            static_cast<char>((v >> 8) & 0xFF),
        };
        m_buf.append(b, 2);
        return *this;
    }

    WireWriter& writeU32(uint32_t v) {
        char b[4] = {
            static_cast<char>(v & 0xFF),
            static_cast<char>((v >> 8) & 0xFF),
            static_cast<char>((v >> 16) & 0xFF),
            static_cast<char>((v >> 24) & 0xFF),
        };
        m_buf.append(b, 4);
        return *this;
    }

    WireWriter& writeI32(int32_t v) {
        return writeU32(static_cast<uint32_t>(v));
    }

    WireWriter& writeU64(uint64_t v) {
        char b[8];
        for (int i = 0; i < 8; ++i) {
            b[i] = static_cast<char>((v >> (i * 8)) & 0xFF);
        }
        m_buf.append(b, 8);
        return *this;
    }

    WireWriter& writeI64(int64_t v) {
        return writeU64(static_cast<uint64_t>(v));
    }

    WireWriter& writeF32(float v) {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, 4);
        return writeU32(bits);
    }

    WireWriter& writeF64(double v) {
        uint64_t bits = 0;
        std::memcpy(&bits, &v, 8);
        return writeU64(bits);
    }

    WireWriter& writeBytes(const QByteArray& bytes) {
        writeU32(static_cast<uint32_t>(bytes.size()));
        if (!bytes.isEmpty()) {
            m_buf.append(bytes);
        }
        return *this;
    }

    WireWriter& writeString(const QString& s) {
        return writeBytes(s.toUtf8());
    }

    QByteArray finish() {
        return std::move(m_buf);
    }

private:
    QByteArray m_buf;
};

class WireReader {
public:
    explicit WireReader(const QByteArray& data)
        : m_ptr(reinterpret_cast<const uint8_t*>(data.constData())),
          m_len(data.size()) {}

    bool ok() const { return m_ok; }
    qsizetype remaining() const { return m_ok ? (m_len - m_pos) : 0; }

    bool readBool() {
        return readU8() != 0;
    }

    uint8_t readU8() {
        if (!require(1)) return 0;
        return m_ptr[m_pos++];
    }

    uint16_t readU16() {
        if (!require(2)) return 0;
        const uint16_t v = static_cast<uint16_t>(m_ptr[m_pos]) |
                           (static_cast<uint16_t>(m_ptr[m_pos + 1]) << 8);
        m_pos += 2;
        return v;
    }

    uint32_t readU32() {
        if (!require(4)) return 0;
        const uint32_t v = static_cast<uint32_t>(m_ptr[m_pos]) |
                           (static_cast<uint32_t>(m_ptr[m_pos + 1]) << 8) |
                           (static_cast<uint32_t>(m_ptr[m_pos + 2]) << 16) |
                           (static_cast<uint32_t>(m_ptr[m_pos + 3]) << 24);
        m_pos += 4;
        return v;
    }

    int32_t readI32() {
        return static_cast<int32_t>(readU32());
    }

    uint64_t readU64() {
        if (!require(8)) return 0;
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) {
            v |= (static_cast<uint64_t>(m_ptr[m_pos + i]) << (i * 8));
        }
        m_pos += 8;
        return v;
    }

    int64_t readI64() {
        return static_cast<int64_t>(readU64());
    }

    float readF32() {
        const uint32_t bits = readU32();
        float v = 0.0f;
        std::memcpy(&v, &bits, 4);
        return v;
    }

    double readF64() {
        const uint64_t bits = readU64();
        double v = 0.0;
        std::memcpy(&v, &bits, 8);
        return v;
    }

    QByteArray readBytes(uint32_t maxLen = 32 * 1024 * 1024) {
        const uint32_t len = readU32();
        if (!m_ok || len > maxLen || !require(static_cast<qsizetype>(len))) {
            m_ok = false;
            return {};
        }
        QByteArray out(reinterpret_cast<const char*>(m_ptr + m_pos), static_cast<qsizetype>(len));
        m_pos += static_cast<qsizetype>(len);
        return out;
    }

    QString readString(uint32_t maxLen = 4 * 1024 * 1024) {
        const QByteArray utf8 = readBytes(maxLen);
        if (!m_ok) return {};
        return QString::fromUtf8(utf8);
    }

private:
    bool require(qsizetype n) {
        if (!m_ok || n < 0 || m_pos + n > m_len) {
            m_ok = false;
            return false;
        }
        return true;
    }

    const uint8_t* m_ptr = nullptr;
    qsizetype m_len = 0;
    qsizetype m_pos = 0;
    bool m_ok = true;
};

} // namespace nyandesk
