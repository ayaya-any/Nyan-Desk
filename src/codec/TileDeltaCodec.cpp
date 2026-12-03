#include "codec/TileDeltaCodec.h"
#include "core/WireCodec.h"

#include <QBuffer>
#include <QIODevice>
#include <QPainter>
#include <QRect>

#include <algorithm>
#include <cstring>

namespace nyandesk {

namespace {

enum TileFormat : uint8_t {
    TileJpeg     = 0,
    TileZlibBgra = 1,
};

bool tileChanged(const uint8_t* curr,
                 const uint8_t* prev,
                 int stride,
                 int x,
                 int y,
                 int w,
                 int h) {
    const size_t rowBytes = static_cast<size_t>(w) * 4;
    for (int row = 0; row < h; ++row) {
        const size_t off = static_cast<size_t>(y + row) * static_cast<size_t>(stride) + static_cast<size_t>(x) * 4;
        if (std::memcmp(curr + off, prev + off, rowBytes) != 0) {
            return true;
        }
    }
    return false;
}

QByteArray encodeRectJpeg(const QImage& fullImg, const QRect& rect, int quality) {
    QImage sub = fullImg.copy(rect);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    sub.save(&buffer, "JPEG", quality);
    return bytes;
}

} // namespace

bool TileDeltaEncoder::configure(int width, int height, int fps, QualityPreset quality) {
    const bool dimChanged = (width != m_width || height != m_height);
    m_width = width;
    m_height = height;
    m_fps = fps;
    m_quality = quality;
    if (dimChanged) {
        m_hasPrev = false;
        m_prevBgra.clear();
    }
    return m_width > 0 && m_height > 0;
}

void TileDeltaEncoder::setDynamicBitrateScale(float scale01) {
    m_abrScale = std::clamp(scale01, 0.30f, 1.0f);
}

void TileDeltaEncoder::reset() {
    m_hasPrev = false;
    m_prevBgra.clear();
}

bool TileDeltaEncoder::encode(const CapturedFrame& frame, bool forceKeyFrame, EncodedVideoPacket& outPacket) {
    if (frame.width <= 0 || frame.height <= 0 ||
        frame.bgra.size() < static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height) * 4) {
        return false;
    }

    const bool dimChanged = (frame.width != m_width || frame.height != m_height);
    if (dimChanged) {
        m_width = frame.width;
        m_height = frame.height;
        m_hasPrev = false;
    }

    const bool keyFrame = forceKeyFrame || !m_hasPrev || m_prevBgra.size() != frame.bgra.size();
    const int baseQ = jpegQualityForPreset(m_quality);
    const int jpegQ = std::clamp(static_cast<int>(baseQ * (0.45f + 0.55f * m_abrScale)), 32, 96);

    // Wrap BGRA buffer as QImage without copying
    const QImage fullImg(frame.bgra.data(),
                         frame.width,
                         frame.height,
                         frame.stride,
                         QImage::Format_RGB32);

    std::vector<QRect> regions;
    if (keyFrame) {
        regions.emplace_back(0, 0, frame.width, frame.height);
    } else {
        const int cols = (frame.width + kTileSize - 1) / kTileSize;
        const int rows = (frame.height + kTileSize - 1) / kTileSize;
        int dirtyTiles = 0;

        for (int ty = 0; ty < rows; ++ty) {
            const int y = ty * kTileSize;
            const int h = std::min(kTileSize, frame.height - y);
            int runStartCol = -1;

            for (int tx = 0; tx <= cols; ++tx) {
                bool dirty = false;
                if (tx < cols) {
                    const int x = tx * kTileSize;
                    const int w = std::min(kTileSize, frame.width - x);
                    dirty = tileChanged(frame.bgra.data(), m_prevBgra.data(), frame.stride, x, y, w, h);
                }

                if (dirty) {
                    ++dirtyTiles;
                    if (runStartCol < 0) {
                        runStartCol = tx;
                    }
                } else if (runStartCol >= 0) {
                    const int rx = runStartCol * kTileSize;
                    const int rxEnd = std::min(frame.width, tx * kTileSize);
                    regions.emplace_back(rx, y, rxEnd - rx, h);
                    runStartCol = -1;
                }
            }
        }

        if (dirtyTiles == 0) {
            return false; // Nothing visually changed
        }

        // If >60% of the screen changed, a single full-frame JPEG is faster and smaller
        if (dirtyTiles * 10 > cols * rows * 6) {
            regions.clear();
            regions.emplace_back(0, 0, frame.width, frame.height);
        }
    }

    WireWriter writer(keyFrame ? 131072 : 32768);
    const uint8_t flags = keyFrame ? 1 : 0;
    writer.writeU8(flags).writeU16(static_cast<uint16_t>(regions.size()));

    for (const QRect& r : regions) {
        QByteArray tileBytes;
        uint8_t fmt = TileJpeg;

        if (m_quality == QualityPreset::Ultra && m_abrScale >= 0.85f && r.width() * r.height() <= 128 * 128) {
            QImage sub = fullImg.copy(r);
            QByteArray raw(reinterpret_cast<const char*>(sub.constBits()),
                           static_cast<qsizetype>(sub.sizeInBytes()));
            tileBytes = qCompress(raw, 4);
            fmt = TileZlibBgra;
        } else {
            tileBytes = encodeRectJpeg(fullImg, r, jpegQ);
            fmt = TileJpeg;
        }

        writer.writeU16(static_cast<uint16_t>(r.x()))
            .writeU16(static_cast<uint16_t>(r.y()))
            .writeU16(static_cast<uint16_t>(r.width()))
            .writeU16(static_cast<uint16_t>(r.height()))
            .writeU8(fmt)
            .writeBytes(tileBytes);
    }

    m_prevBgra = frame.bgra;
    m_hasPrev = true;

    outPacket.codec = VideoCodecType::TileDelta;
    outPacket.width = frame.width;
    outPacket.height = frame.height;
    outPacket.isKeyFrame = keyFrame;
    outPacket.payload = writer.finish();
    return true;
}

bool TileDeltaDecoder::decode(const VideoFrameMsg& frame, QImage& outImage) {
    if (frame.width == 0 || frame.height == 0 || frame.payload.isEmpty()) {
        return false;
    }

    WireReader reader(frame.payload);
    const uint8_t flags = reader.readU8();
    const uint16_t rectCount = reader.readU16();
    (void)flags;
    if (!reader.ok()) {
        return false;
    }

    if (m_canvas.width() != frame.width || m_canvas.height() != frame.height || m_canvas.isNull()) {
        m_canvas = QImage(frame.width, frame.height, QImage::Format_RGB32);
        m_canvas.fill(Qt::black);
    }

    QPainter painter(&m_canvas);
    painter.setCompositionMode(QPainter::CompositionMode_Source);

    for (uint16_t i = 0; i < rectCount; ++i) {
        const uint16_t x = reader.readU16();
        const uint16_t y = reader.readU16();
        const uint16_t w = reader.readU16();
        const uint16_t h = reader.readU16();
        const uint8_t fmt = reader.readU8();
        const QByteArray tileBytes = reader.readBytes();
        if (!reader.ok()) {
            return false;
        }

        if (fmt == TileJpeg) {
            QImage tileImg;
            if (tileImg.loadFromData(tileBytes, "JPEG")) {
                painter.drawImage(QPoint(x, y), tileImg);
            }
        } else if (fmt == TileZlibBgra) {
            QByteArray raw = qUncompress(tileBytes);
            const qsizetype expected = static_cast<qsizetype>(w) * static_cast<qsizetype>(h) * 4;
            if (raw.size() >= expected) {
                QImage tileImg(reinterpret_cast<const uchar*>(raw.constData()), w, h, w * 4, QImage::Format_RGB32);
                painter.drawImage(QPoint(x, y), tileImg);
            }
        }
    }
    painter.end();

    outImage = m_canvas.copy();
    return true;
}

void TileDeltaDecoder::reset() {
    m_canvas = QImage();
}

} // namespace nyandesk
