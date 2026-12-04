#include "livery_masks.h"

#include "game_paths.h"

#include <QFile>
#include <QFileInfo>
#include <QXmlStreamReader>

#include <algorithm>
#include <utility>

namespace fls {
namespace {

struct SideDef {
    const char *maskTag;
    const char *swatchStem;
};
constexpr SideDef kSideDefs[kLiverySideCount] = {
    {"Front", "front"},
    {"Back", "back"},
    {"Top", "top"},
    {"Left", "left"},
    {"Right", "right"},
    {"Wing", "wing"},
    {"Glass_Front", "glass_Front"},
    {"Glass_Back", "glass_Back"},
    {"Glass_Top", "glass_Top"},
    {"Glass_Left", "glass_Left"},
    {"Glass_Right", "glass_Right"},
};

void parseAxis(const QString &token, int &axis, float &sign) {
    sign = 1.0f;
    int i = 0;
    if (i < token.size() && (token[i] == QLatin1Char('+') || token[i] == QLatin1Char('-'))) {
        sign = token[i] == QLatin1Char('-') ? -1.0f : 1.0f;
        ++i;
    }
    const QChar c = i < token.size() ? token[i].toLower() : QLatin1Char('x');
    axis = c == QLatin1Char('y') ? 1 : (c == QLatin1Char('z') ? 2 : 0);
}

void applyAttributes(const QXmlStreamAttributes &attrs, LiverySide &side) {
    const auto f = [&](const char *name, float def) {
        return attrs.hasAttribute(QLatin1String(name))
            ? attrs.value(QLatin1String(name)).toFloat()
            : def;
    };
    side.valid = attrs.value(QLatin1String("valid")).toString().compare(
                     QStringLiteral("true"), Qt::CaseInsensitive) == 0;
    side.xOrigin = f("xorigin", 0.0f);
    side.yOrigin = f("yorigin", 0.0f);
    side.top = f("top", 0.0f);
    side.bottom = f("bottom", 0.0f);
    side.left = f("left", 0.0f);
    side.right = f("right", 0.0f);
    side.xScale = f("xScale", 1.0f);
    side.yScale = f("yScale", 1.0f);
    side.rotationDeg = f("rotation", 0.0f);
    parseAxis(attrs.value(QLatin1String("xAxis")).toString(), side.xAxis, side.xSign);
    parseAxis(attrs.value(QLatin1String("yAxis")).toString(), side.yAxis, side.ySign);
}

void normalizeMaskCanvas(LiverySide &side) {
    const SwatchMask &mask = side.mask;
    SwatchMask canvas;
    const int width = std::max(mask.width, static_cast<int>(2 * kLiveryCanvasHalfWidth));
    const int height = std::max(mask.height, static_cast<int>(2 * kLiveryCanvasHalfHeight));
    const float offsetX = (mask.width - width) * 0.5f;
    const float offsetY = (height - mask.height) * 0.5f;

    if (!mask.valid() || (width == mask.width && height == mask.height)) return;
    canvas.width = width;
    canvas.height = height;
    canvas.coverage.assign(static_cast<size_t>(width) * height, 0);
    for (int row = 0; row < mask.height; ++row) {
        std::copy_n(mask.coverage.begin() + static_cast<size_t>(row) * mask.width, mask.width,
                    canvas.coverage.begin() + static_cast<size_t>(row) * width);
    }
    side.left += offsetX;
    side.right += offsetX;
    side.top += offsetY;
    side.bottom += offsetY;
    side.xOrigin += offsetX;
    side.yOrigin += offsetY;
    side.mask = std::move(canvas);
}

SwatchMask decodeTgaMask(QByteArrayView bytes) {
    constexpr int kHeaderSize = 18;
    constexpr int kImageType = 2;
    constexpr int kRunLengthImageType = 10;
    if (bytes.size() < kHeaderSize || bytes[1] != 0
        || (bytes[2] != kImageType && bytes[2] != kRunLengthImageType)) return {};
    SwatchMask mask;
    const auto u8 = [bytes](qsizetype offset) { return static_cast<quint8>(bytes[offset]); };
    mask.width = u8(12) + (u8(13) << 8);
    mask.height = u8(14) + (u8(15) << 8);
    const int depth = u8(16);
    const quint8 descriptor = u8(17);
    const int pixelBytes = depth / 8;
    const bool compressed = bytes[2] == kRunLengthImageType;
    const int widthLimit = static_cast<int>(2 * kLiveryCanvasHalfWidth);
    const int heightLimit = static_cast<int>(2 * kLiveryCanvasHalfHeight);
    if (mask.width <= 0 || mask.width > widthLimit || mask.height <= 0 || mask.height > heightLimit
        || (depth != 24 && depth != 32) || (descriptor & 0xc0) != 0) return {};

    const int pixelCount = mask.width * mask.height;
    qsizetype offset = kHeaderSize + u8(0);
    mask.coverage.resize(pixelCount);
    for (int pixel = 0; pixel < pixelCount;) {
        if (offset >= bytes.size()) return {};
        const quint8 packet = compressed ? u8(offset++) : 0;
        const int count = (packet & 127) + 1;
        const bool repeated = (packet & 128) != 0;
        const int packetBytes = (repeated ? 1 : count) * pixelBytes;
        if (count > pixelCount - pixel || packetBytes > bytes.size() - offset) return {};
        for (int index = 0; index < count; ++index, ++pixel) {
            int x = pixel % mask.width;
            int y = pixel / mask.width;
            if (descriptor & 0x10) x = mask.width - 1 - x;
            if ((descriptor & 0x20) == 0) y = mask.height - 1 - y;
            mask.coverage[y * mask.width + x] = u8(offset + (repeated ? 0 : index * pixelBytes) + 2);
        }
        offset += packetBytes;
    }

    return mask;
}

SwatchMask loadXbox360Mask(const QString &stem, const QString &directory, const CarAssetIndex &assets) {
    QFile tga(assets.resolve(stem + QStringLiteral(".tga"), directory));
    if (tga.open(QIODevice::ReadOnly)) return decodeTgaMask(tga.readAll());
    QFile xds(assets.resolve(stem + QStringLiteral(".xds"), directory));
    if (!xds.open(QIODevice::ReadOnly)) return {};
    const SwatchImage image = decodeXbox360Texture(xds.readAll(), Xbox360TextureStorage::Linear);
    if (!image.valid()) return {};
    SwatchMask mask;
    mask.width = image.width;
    mask.height = image.height;
    const size_t pixels = image.rgba.size() / 4;
    mask.coverage.resize(pixels);
    for (size_t pixel = 0; pixel < pixels; ++pixel) mask.coverage[pixel] = image.rgba[pixel * 4];

    return mask;
}

SwatchMask centerXbox360Mask(const SwatchMask &mask) {
    SwatchMask canvas;
    canvas.width = std::max(mask.width, static_cast<int>(2 * kLiveryCanvasHalfWidth));
    canvas.height = std::max(mask.height, static_cast<int>(2 * kLiveryCanvasHalfHeight));
    const int x = (canvas.width - mask.width) / 2;
    const int y = (canvas.height - mask.height) / 2;
    canvas.coverage.resize(static_cast<size_t>(canvas.width) * canvas.height);
    for (int row = 0; row < mask.height; ++row) {
        std::copy_n(mask.coverage.data() + size_t(row) * mask.width, mask.width,
                    canvas.coverage.data() + size_t(row + y) * canvas.width + x);
    }

    return canvas;
}

} // namespace

LiveryMaskSet loadLiveryMasks(const QString &dir, QString *error) {
    const CarAssetIndex assets(dir);
    return loadLiveryMasks(assets.resolve(QStringLiteral("Masks.xml")), assets, error);
}

LiveryMaskSet loadLiveryMasks(const QString &xmlPath, const CarAssetIndex &assets, QString *error) {
    LiveryMaskSet set;
    for (int i = 0; i < kLiverySideCount; ++i) {
        set.sides[i].slot = i;
        set.sides[i].maskName = QString::fromLatin1(kSideDefs[i].maskTag);
    }

    const QString directory = QFileInfo(xmlPath).absolutePath();
    QFile xml(xmlPath);
    if (!xml.open(QIODevice::ReadOnly)) {
        if (error != nullptr) {
            *error = QStringLiteral("cannot open %1").arg(xml.fileName());
        }
        return set;
    }

    QXmlStreamReader reader(&xml);
    while (!reader.atEnd()) {
        if (reader.readNext() != QXmlStreamReader::StartElement) {
            continue;
        }
        const QString tag = reader.name().toString();
        for (int i = 0; i < kLiverySideCount; ++i) {
            if (tag.compare(QString::fromLatin1(kSideDefs[i].maskTag), Qt::CaseInsensitive) == 0) {
                applyAttributes(reader.attributes(), set.sides[i]);
                break;
            }
        }
    }
    if (reader.hasError()) {
        if (error != nullptr) {
            *error = QStringLiteral("Masks.xml parse error: %1").arg(reader.errorString());
        }
        return set;
    }
    set.loaded = true;

    for (int i = 0; i < kLiverySideCount; ++i) {
        if (kSideDefs[i].swatchStem == nullptr) {
            continue;
        }
        const QString stem = QString::fromLatin1(kSideDefs[i].swatchStem);
        const QString name = stem + QStringLiteral(".swatchbin");
        QString path = assets.resolve(name, directory);
        if (path.isEmpty()) path = assets.resolve(QStringLiteral("LiveryMasks/") + name, directory);
        SwatchMask mask = path.isEmpty() ? loadXbox360Mask(stem, directory, assets) : loadSwatchMask(path);
        if (mask.valid()) {
            if (path.isEmpty()) {
                set.sides[i].mask = centerXbox360Mask(mask);
            } else {
                set.sides[i].mask = std::move(mask);
                normalizeMaskCanvas(set.sides[i]);
            }
            ++set.loadedMasks;
        }
    }

    return set;
}

} // namespace fls
