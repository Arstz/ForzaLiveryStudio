#include "binary_io.h"
#include "shape_registry.h"
#include "zip_extract.h"

#include <QCoreApplication>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QRegularExpression>
#include <QSaveFile>

#include <cmath>
#include <limits>
#include <stdexcept>

namespace {

using fls::detail::BinaryCursor;

constexpr quint32 kOriginalModelVersion = 1;
constexpr quint32 kLaterModelVersion = 3;
constexpr quint32 kMeshType = 1;
constexpr quint32 kVertexBufferType = 2;
constexpr quint32 kIndexBufferType = 3;
constexpr quint32 kMotorsport2BufferVersion = 1;
constexpr quint32 kMotorsport2MaterialNameTag = 3;
constexpr quint32 kTriangleList = 4;
constexpr quint32 kTriangleStrip = 6;
constexpr quint16 kStripRestart = std::numeric_limits<quint16>::max();
constexpr int kModelUnits = 256;
constexpr int kVertexSize = 36;
constexpr int kMaterialHeaderSize = 20;
constexpr int kPrimitiveTypeOffset = 4;
constexpr int kMaterialDataSize = 64;
constexpr int kShapeFamilyStride = 100;
constexpr int kShapesPerFamily = 40;
constexpr int kCommunityShapeFamily = 21;

struct ModelLayout {
    int meshCountOffset;
    int meshBoundsSize;
    int vertexPrefixSize;
    int footerSize;
};

ModelLayout modelLayout(quint32 version) {
    switch (version) {
    case kOriginalModelVersion:
        return {52, 48, 4, 72};
    case kLaterModelVersion:
        return {56, 52, 0, 76};
    default:
        throw std::runtime_error("unsupported vinyl shape model version");
    }
}

void skipString(BinaryCursor &cursor, const QByteArray &model) {
    const quint32 length = cursor.u32();
    if (length > model.size() - cursor.position()) {
        throw std::runtime_error("invalid vinyl model string length");
    }
    cursor.skip(static_cast<int>(length));
}

int appendVertices(QJsonArray &vertices, BinaryCursor &cursor, const QByteArray &model,
                   const ModelLayout &layout, bool motorsport2) {
    const quint32 type = cursor.u32();
    if ((motorsport2 && (type != kMotorsport2BufferVersion || cursor.u32() != kMotorsport2BufferVersion))
        || (!motorsport2 && type != kVertexBufferType)) {
        throw std::runtime_error("unsupported vinyl model vertex buffer");
    }
    const quint32 count = cursor.u32();
    const quint32 stride = cursor.u32();
    if (motorsport2 && (cursor.u32() != type || cursor.u32() != count || cursor.u32() != stride)) {
        throw std::runtime_error("invalid FM2 vinyl model vertex buffer");
    }
    const auto recordSize = layout.vertexPrefixSize + stride;
    if ((stride != kVertexSize && (layout.vertexPrefixSize != 0 || stride != 2 * kVertexSize))
        || count > kStripRestart || count > (model.size() - cursor.position()) / recordSize) {
        throw std::runtime_error("invalid vinyl model vertex buffer size");
    }
    for (quint32 index = 0; index < count; ++index) {
        cursor.skip(layout.vertexPrefixSize);
        const double x = kModelUnits * double(cursor.f32());
        const double y = kModelUnits * double(cursor.f32());
        cursor.skip(kVertexSize - 3 * sizeof(quint32));
        const double alpha = (cursor.u32() >> 24) / 255.0;
        cursor.skip(stride - kVertexSize);
        if (!std::isfinite(x) || !std::isfinite(y)) {
            throw std::runtime_error("invalid vinyl model vertex coordinates");
        }
        vertices.append(QJsonArray{x, y, alpha});
    }

    return static_cast<int>(count);
}

void appendTriangles(QJsonArray &triangles, BinaryCursor &cursor, const QByteArray &model,
                     int vertexStart, int vertexCount, quint32 primitiveType) {
    if (cursor.u32() != kIndexBufferType) {
        throw std::runtime_error("unsupported vinyl model index buffer");
    }
    const quint32 count = cursor.u32();
    const quint32 width = cursor.u32();
    if (width != sizeof(quint16) || count > (model.size() - cursor.position()) / width) {
        throw std::runtime_error("invalid vinyl model index buffer size");
    }
    const bool strip = primitiveType == kTriangleStrip;
    if (!strip && (primitiveType != kTriangleList || count % 3 != 0)) {
        throw std::runtime_error("invalid vinyl model primitive type or triangle list length");
    }
    quint16 first = 0;
    quint16 second = 0;
    quint32 primitiveLength = 0;
    for (quint32 index = 0; index < count; ++index) {
        const quint16 third = cursor.u16();
        if (strip && third == kStripRestart) {
            primitiveLength = 0;
            continue;
        }
        if (third >= vertexCount) {
            throw std::runtime_error("vinyl model index is out of bounds");
        }
        if (primitiveLength >= 2) {
            if (first != second && first != third && second != third) {
                const bool reverse = primitiveLength % 2 != 0;
                const int a = vertexStart + (reverse ? second : first);
                const int b = vertexStart + (reverse ? first : second);
                triangles.append(QJsonArray{a, b, vertexStart + third});
            }
            if (!strip) {
                primitiveLength = 0;
                continue;
            }
        }
        first = second;
        second = third;
        ++primitiveLength;
    }
}

quint32 readPrimitiveType(BinaryCursor &cursor, const QByteArray &model, bool motorsport2) {
    if (motorsport2) {
        for (int field = 0; field < 4; ++field) {
            if (cursor.u32() != kMotorsport2BufferVersion) {
                throw std::runtime_error("invalid FM2 vinyl shape material");
            }
        }
        if (cursor.u8() != 0 || cursor.u32() != kMotorsport2MaterialNameTag) {
            throw std::runtime_error("invalid FM2 vinyl shape material name");
        }
        skipString(cursor, model);
        const quint32 type = cursor.u32();
        cursor.skip(sizeof(quint32));

        return type;
    }
    cursor.skip(kMaterialHeaderSize);
    const quint8 materialType = cursor.u8();
    if (materialType != 1 && materialType != 2) {
        throw std::runtime_error("unsupported vinyl shape material type");
    }
    skipString(cursor, model);
    cursor.skip(kPrimitiveTypeOffset);
    const quint32 type = cursor.u32();
    cursor.skip(kMaterialDataSize - kPrimitiveTypeOffset - sizeof(quint32));

    return type;
}

QJsonObject decodeShapeModel(const QByteArray &model, const QString &name) {
    BinaryCursor cursor(model, "truncated vinyl shape model", fls::detail::ByteOrder::BigEndian);
    QJsonArray vertices;
    QJsonArray triangles;
    const quint32 version = cursor.u32();
    const ModelLayout layout = modelLayout(version);
    const double minimumX = cursor.f32();
    const double minimumY = cursor.f32();
    cursor.skip(2 * sizeof(float));
    const double maximumX = cursor.f32();
    const double maximumY = cursor.f32();
    const double width = (maximumX - minimumX) * kModelUnits;
    const double height = (maximumY - minimumY) * kModelUnits;
    cursor.skip(layout.meshCountOffset - cursor.position());
    const quint32 meshCount = cursor.u32();
    if (!std::isfinite(width) || !std::isfinite(height) || width <= 0.0
        || height <= 0.0 || meshCount == 0 || meshCount > (model.size() - cursor.position()) / layout.meshBoundsSize) {
        throw std::runtime_error("invalid vinyl shape model header");
    }
    bool motorsport2 = false;
    for (quint32 index = 0; index < meshCount; ++index) {
        if (cursor.u32() != kMeshType) {
            throw std::runtime_error("unsupported vinyl shape mesh type");
        }
        cursor.skip(layout.meshBoundsSize);
        if (cursor.u32() != 1) {
            throw std::runtime_error("invalid vinyl shape mesh name");
        }
        skipString(cursor, model);
        if (index == 0) {
            motorsport2 = version == kOriginalModelVersion
                && fls::detail::bytesAt(model, cursor.position(), {0, 0, 0, kMotorsport2BufferVersion});
        }
        const int vertexStart = static_cast<int>(vertices.size());
        const int vertexCount = appendVertices(vertices, cursor, model, layout, motorsport2);
        const quint32 primitiveType = readPrimitiveType(cursor, model, motorsport2);
        appendTriangles(triangles, cursor, model, vertexStart, vertexCount, primitiveType);
    }
    const int footerSize = motorsport2 ? 0 : layout.footerSize;
    if (model.size() - cursor.position() != footerSize || triangles.isEmpty()) {
        throw std::runtime_error("invalid vinyl shape model geometry");
    }

    return {
        {QStringLiteral("source"), name},
        {QStringLiteral("size"), QJsonArray{width, height}},
        {QStringLiteral("vertices"), vertices},
        {QStringLiteral("triangles"), triangles},
        {QStringLiteral("legacy_size"), QJsonArray{std::round(width), std::round(height)}}
    };
}

QMap<QString, quint16> exclusiveEntries() {
    QMap<QString, quint16> entryIds;
    for (quint16 id = fls::detail::kFirstXbox360ExclusiveShapeId;
         id <= fls::detail::kLastXbox360ExclusiveShapeId; ++id) {
        const QString name = fls::detail::xbox360ExclusiveShapeModelName(id);
        if (!name.isEmpty()) {
            entryIds.insert(QStringLiteral("vinyls/%1.carbin").arg(name.toLower()), id);
        }
    }
    return entryIds;
}

QMap<QString, quint16> catalogueEntries(const QString &archive) {
    const QRegularExpression vinylName(QStringLiteral("^vinyls/([a-u])_(\\d{2})\\.carbin$"));
    QMap<QString, quint16> entryIds;
    QString error;
    const QStringList paths = fls::listZipEntries(archive, &error);
    if (!error.isEmpty()) {
        throw std::runtime_error(error.toStdString());
    }
    for (const QString &path : paths) {
        const QString key = path.toLower();
        const auto match = vinylName.match(key);
        if (!match.hasMatch()) {
            continue;
        }
        const int family = match.captured(1).front().unicode() - 'a' + 1;
        const int index = match.captured(2).toInt();
        if (index < 1 || index > (family == kCommunityShapeFamily ? 2 : 1) * kShapesPerFamily) {
            continue;
        }
        const int block = (index - 1) / kShapesPerFamily;
        const int slot = (index - 1) % kShapesPerFamily + 1;
        const auto id = static_cast<quint16>((family + block) * kShapeFamilyStride + slot);
        entryIds.insert(key, id);
    }
    if (entryIds.isEmpty()) {
        throw std::runtime_error("archive contains no Xbox 360 catalogue models");
    }

    return entryIds;
}

QJsonDocument readCatalog(const QString &archive, bool full) {
    const auto entryIds = full ? catalogueEntries(archive) : exclusiveEntries();
    QString error;
    const auto models = fls::readZipEntries(archive, entryIds.keys(), &error);
    if (models.size() != entryIds.size()) {
        throw std::runtime_error(error.toStdString());
    }
    QJsonObject shapes;
    for (auto entry = entryIds.cbegin(); entry != entryIds.cend(); ++entry) {
        const quint16 id = entry.value();
        const QString modelName = entry.key().section(QLatin1Char('/'), -1).section(QLatin1Char('.'), 0, 0).toUpper();
        try {
            shapes.insert(QString::number(id), decodeShapeModel(models.value(entry.key()), modelName));
        } catch (const std::runtime_error &failure) {
            throw std::runtime_error(QStringLiteral("%1: %2").arg(modelName, QString::fromUtf8(failure.what())).toStdString());
        }
    }

    return QJsonDocument(shapes);
}

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const QStringList arguments = app.arguments();
    const bool full = arguments.size() == 4 && arguments.back() == QStringLiteral("--full-catalogue");
    if (arguments.size() != 3 && !full) {
        qCritical("Usage: fls_pack_xbox360_shapes <Livery.zip> <shapes.json> [--full-catalogue]");
        return 1;
    }
    try {
        const QJsonDocument catalog = readCatalog(arguments[1], full);
        const QByteArray bytes = catalog.toJson(QJsonDocument::Compact);
        QSaveFile output(arguments[2]);
        if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() || !output.commit()) {
            throw std::runtime_error(output.errorString().toStdString());
        }
        qInfo() << "Wrote" << catalog.object().size() << "Xbox 360 vinyl shapes";
    } catch (const std::exception &failure) {
        qCritical("%s", failure.what());
        return 1;
    }

    return 0;
}
