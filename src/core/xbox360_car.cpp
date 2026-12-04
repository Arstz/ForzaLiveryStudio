#include "xbox360_car.h"

#include "binary_io.h"
#include "car_scene.h"
#include "game_paths.h"
#include "material_hashes.h"
#include "model_material.h"
#include "zip_extract.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMap>
#include <QSet>
#include <QXmlStreamReader>
#include <QtEndian>
#include <QFloat16>

#include <algorithm>
#include <bit>
#include <cmath>
#include <iterator>
#include <limits>
#include <stdexcept>

namespace fls {
namespace {

constexpr quint32 kMotorsport2PartVersion = 713;
constexpr quint32 kMotorsport2SettingsVersion = 714;
constexpr quint32 kMotorsport3SettingsVersion = 13;
constexpr quint32 kMotorsport4SettingsVersion = 16;
constexpr quint32 kHorizonSettingsVersion = 17;
constexpr quint32 kTriangleList = 4;
constexpr quint32 kTriangleStrip = 6;
constexpr quint32 kBufferHasKey = 1;
constexpr quint32 kBufferStripped = 2;
constexpr quint32 kSharedBufferMarker = 0x000decaf;
constexpr quint32 kMaximumLods = 6;
constexpr int kWheelHeaderSize = 72;
constexpr int kStockRimRadiusOffset = 60;
constexpr float kMillimetresToMetres = 0.001f;
constexpr float kMetresPerInch = 0.0254f;
constexpr auto kInvalidCarBin = "invalid Xbox 360 carbin";

class CarReader : public detail::BinaryCursor {
public:
    explicit CarReader(const QByteArray &bytes)
        : BinaryCursor(bytes, "truncated Xbox 360 carbin", detail::ByteOrder::BigEndian) {}

    QByteArrayView take(quint64 size) {
        if (size > static_cast<quint64>(bytes_.size() - position_)
            || size > static_cast<quint64>(std::numeric_limits<int>::max() - position_)) {
            throw std::runtime_error("truncated Xbox 360 carbin");
        }
        const int offset = position();
        skip(static_cast<int>(size));

        return QByteArrayView(bytes_).sliced(offset, static_cast<qsizetype>(size));
    }

    void skipRecords(quint32 count, quint32 size) {
        take(quint64(count) * size);
    }

    void expect(quint32 version) {
        if (u32() != version) throw std::runtime_error(kInvalidCarBin);
    }

    quint32 count(quint32 minimumRecordSize) {
        const quint32 value = u32();
        if (quint64(value) * minimumRecordSize > static_cast<quint64>(bytes_.size() - position_)) {
            throw std::runtime_error(kInvalidCarBin);
        }

        return value;
    }

    quint32 arrayCount(quint32 minimumRecordSize) {
        expect(1);

        return count(minimumRecordSize);
    }

    QString string() { return QString::fromLatin1(take(u32())); }
    ModelVec3 vector() { return {f32(), f32(), f32()}; }
};

struct Buffer {
    QByteArrayView bytes;
    quint32 count = 0;
    quint32 stride = 0;
};

struct DrawMesh {
    QString material;
    Buffer indices;
    std::array<TexCoordTransform, 2> uvTransforms;
    quint32 lod = 0;
    quint32 primitive = 0;
};

struct Part {
    QString name;
    ModelVec3 origin;
    Buffer vertices;
    Buffer lodZeroVertices;
    std::vector<DrawMesh> meshes;
    quint16 firstVertex = 0;
    quint16 lastVertex = 0;
    bool transparent = false;
    float radius = 1.0f;
};

struct DrawEntry {
    quint16 part;
    quint16 mesh;
    bool transparent;
};

using ModelLods = std::array<std::vector<CarMesh>, kMaximumLods>;

struct WheelPlacement {
    AxleSizing front;
    AxleSizing rear;
    float wheelbase = 0.0f;
    float centreZ = 0.0f;
};

struct StockWheel {
    QString modelCode;
    ModelLods lods;
    float rimRadius = 0.0f;
};

struct WheelLod {
    std::vector<CarMesh> rims;
    std::vector<CarMesh> tires;
    float rimRadius = 0.0f;
};

struct TireDimensions {
    float width = 0.0f;
    float beadRadius = 0.0f;
    float radius = 0.0f;
};

using WheelLods = std::array<WheelLod, kMaximumLods>;

struct LegacyPartSlot {
    QLatin1StringView prefix;
    int type;
};

constexpr LegacyPartSlot kPartSlots[] = {
    {QLatin1StringView("bumperf"), car_part_types::FrontBumper},
    {QLatin1StringView("bumperr"), car_part_types::RearBumper},
    {QLatin1StringView("hood"), car_part_types::Hood},
    {QLatin1StringView("skirtl"), car_part_types::SideSkirts},
    {QLatin1StringView("skirtr"), car_part_types::SideSkirts},
    {QLatin1StringView("wing"), car_part_types::RearWing},
};

bool isMotorsport2(quint32 settings) {
    return settings == kMotorsport2PartVersion || settings == kMotorsport2SettingsVersion;
}

bool supportedSettings(quint32 settings) {
    return isMotorsport2(settings) || settings == kMotorsport3SettingsVersion
        || settings == kMotorsport4SettingsVersion || settings == kHorizonSettingsVersion;
}

quint32 settingsAt(const QByteArray &bytes, quint64 offset) {
    return offset + sizeof(quint32) <= static_cast<quint64>(bytes.size())
        ? qFromBigEndian<quint32>(bytes.constData() + offset) : 0;
}

quint64 settingsOffset(const QByteArray &bytes) {
    const quint32 header = settingsAt(bytes, 0);
    constexpr quint64 kAfterWheelLighting = 4 + 4 * 64;
    constexpr quint64 kAfterMirrorBox = kAfterWheelLighting + 80;
    switch (header) {
    case 1:
        return supportedSettings(settingsAt(bytes, 4)) ? 4 : kAfterWheelLighting;
    case 2:
        if (isMotorsport2(settingsAt(bytes, kAfterWheelLighting))) return kAfterWheelLighting;

        return settingsAt(bytes, 24) == kMotorsport3SettingsVersion ? 24 : kAfterMirrorBox;
    case 3:
        return kWheelHeaderSize;
    case 5:
        return kAfterMirrorBox + 4 + quint64(settingsAt(bytes, kAfterMirrorBox)) * 32;
    default:
        return 0;
    }
}

QString defaultGame(quint32 settings) {
    if (isMotorsport2(settings)) return QStringLiteral("FM2");
    if (settings == kMotorsport3SettingsVersion) return QStringLiteral("FM3");
    if (settings == kMotorsport4SettingsVersion) return QStringLiteral("FM4");

    return QStringLiteral("FH1");
}

void skipModelSettings(CarReader &reader, quint32 settings) {
    if (!isMotorsport2(settings)) reader.skip(4);
    const quint32 emitters = reader.arrayCount(68);
    for (quint32 index = 0; index < emitters; ++index) {
        const quint32 version = reader.u32();
        if (version != 1 && version != 2) throw std::runtime_error(kInvalidCarBin);
        reader.skip(version == 2 ? 136 : 68);
    }
    switch (reader.u32()) {
    case 1: reader.skip(6 * 16); break;
    case 2: reader.skip(13 * 16); break;
    case 3: reader.skip(16 * 16); break;
    default: throw std::runtime_error(kInvalidCarBin);
    }
    if (isMotorsport2(settings)) return;

    const int gauges = settings >= kMotorsport4SettingsVersion ? 15 : 4;
    reader.skip(8 + gauges * 36 + 8);
    if (settings >= kMotorsport4SettingsVersion) {
        reader.skip(4);
        const quint32 bones = reader.arrayCount(4);
        for (quint32 index = 0; index < bones; ++index) reader.take(reader.u32());
    }
}

std::vector<DrawEntry> readDrawOrder(CarReader &reader) {
    std::vector<DrawEntry> entries;
    reader.expect(4);
    reader.expect(4);
    const quint32 lodCount = reader.u32();
    if (lodCount == 0 || lodCount > kMaximumLods) throw std::runtime_error(kInvalidCarBin);
    for (quint32 list = 0; list < 2 * lodCount; ++list) {
        const quint32 count = reader.count(4);
        for (quint32 index = 0; index < count; ++index) {
            entries.push_back({reader.u16(), reader.u16(), list < lodCount});
        }
    }

    return entries;
}

bool bufferIsStripped(CarReader &reader) {
    const quint32 flags = reader.u32();
    if (flags & kBufferHasKey) reader.skip(4);

    return (flags & kBufferStripped) != 0;
}

Buffer readVertexBuffer(CarReader &reader, bool motorsport2) {
    Buffer buffer;
    const quint32 version = reader.u32();
    if (version != 2 && version != 3) throw std::runtime_error(kInvalidCarBin);
    if (motorsport2) reader.expect(1);
    buffer.count = reader.u32();
    buffer.stride = reader.u32();
    const bool stripped = version == 3 && bufferIsStripped(reader);
    if (!stripped && buffer.count != 0) {
        if (buffer.stride == 0) throw std::runtime_error(kInvalidCarBin);
        if (motorsport2) reader.expect(kSharedBufferMarker);
        buffer.bytes = reader.take(quint64(buffer.count) * buffer.stride);
        if (motorsport2) reader.expect(kSharedBufferMarker);
    }

    return buffer;
}

Buffer readIndexBuffer(CarReader &reader) {
    Buffer buffer;
    const quint32 version = reader.u32();
    if (version != 3 && version != 4) throw std::runtime_error(kInvalidCarBin);
    const bool stripped = version == 4 && bufferIsStripped(reader);
    buffer.count = reader.u32();
    buffer.stride = reader.u32();
    if (!stripped && buffer.count != 0) {
        if (buffer.stride != 2 && buffer.stride != 4) throw std::runtime_error(kInvalidCarBin);
        buffer.bytes = reader.take(quint64(buffer.count) * buffer.stride);
    }

    return buffer;
}

DrawMesh readMesh(CarReader &reader, bool motorsport2) {
    DrawMesh mesh;
    const quint32 materialVersion = reader.u32();
    if (materialVersion < 1 || materialVersion > 3) throw std::runtime_error(kInvalidCarBin);
    if (materialVersion >= 2) reader.skip(1);
    if (materialVersion >= 3) {
        for (TexCoordTransform &transform : mesh.uvTransforms) {
            transform = {reader.f32(), reader.f32(), reader.f32(), reader.f32()};
        }
        reader.skip(2 * 16);
    }
    const quint32 version = reader.u32();
    if (version != (motorsport2 ? 3u : 2u)) throw std::runtime_error(kInvalidCarBin);
    mesh.material = reader.string();
    if (motorsport2) {
        mesh.primitive = reader.u32();
        mesh.lod = reader.u32();
    } else {
        mesh.lod = reader.u32();
        mesh.primitive = reader.u32();
        reader.skip(4);
        reader.expect(1);
        reader.skip(3 * 16);
    }
    mesh.indices = readIndexBuffer(reader);
    if (!motorsport2) reader.skip(4);

    return mesh;
}

Part readPart(CarReader &reader, quint32 settings) {
    Part part;
    const bool motorsport2 = isMotorsport2(settings);
    const quint32 physicsVersion = reader.u32();
    if (physicsVersion != (motorsport2 ? kMotorsport2PartVersion
            : settings == kMotorsport3SettingsVersion ? 2u : 5u)) {
        throw std::runtime_error(kInvalidCarBin);
    }
    part.origin = reader.vector();
    const ModelVec3 minimum = reader.vector();
    const ModelVec3 maximum = reader.vector();
    if (!motorsport2) {
        part.origin.x += (minimum.x + maximum.x) * 0.5f;
        part.origin.y += (minimum.y + maximum.y) * 0.5f;
        part.origin.z += (minimum.z + maximum.z) * 0.5f;
        if (settings != kMotorsport3SettingsVersion) {
            part.radius = std::hypot(maximum.x - minimum.x, maximum.y - minimum.y,
                                     maximum.z - minimum.z) * 0.5f;
        }
    }
    reader.skip(20);
    reader.expect(1);
    reader.skipRecords(reader.arrayCount(16), 16);
    reader.skipRecords(reader.arrayCount(2), 2);
    if (motorsport2) {
        part.firstVertex = reader.u16();
        part.lastVertex = reader.u16();
    }
    part.transparent = reader.u8() != 0;
    if (!motorsport2 && physicsVersion >= 4) reader.skip(4);
    reader.expect(1);
    part.name = reader.string();
    part.vertices = readVertexBuffer(reader, motorsport2);
    const quint32 meshes = reader.arrayCount(24);
    for (quint32 index = 0; index < meshes; ++index) part.meshes.push_back(readMesh(reader, motorsport2));
    if (!motorsport2) {
        part.lodZeroVertices = readVertexBuffer(reader, false);
        if (physicsVersion >= 5) {
            reader.expect(1);
            reader.skip(1);
            readVertexBuffer(reader, false);
            readVertexBuffer(reader, false);
        }
    }

    return part;
}

Buffer partVertexRange(const Part &part, const Buffer &shared) {
    if (shared.bytes.isEmpty() || part.firstVertex > part.lastVertex || part.lastVertex >= shared.count) return {};
    const quint32 count = quint32(part.lastVertex) - part.firstVertex + 1;

    return {shared.bytes.sliced(qsizetype(part.firstVertex) * shared.stride,
                                qsizetype(count) * shared.stride), count, shared.stride};
}

float signedNormalized(quint32 bits, int width) {
    const int sign = 1 << (width - 1);
    const int value = static_cast<int>(bits & (2 * sign - 1));

    return std::max(-1.0f, static_cast<float>((value ^ sign) - sign) / (sign - 1));
}

float half(const char *data) {
    return std::bit_cast<qfloat16>(qFromBigEndian<quint16>(data));
}

ModelVec3 unpackNormal(quint32 word) {
    return {signedNormalized(word, 11), signedNormalized(word >> 11, 11), signedNormalized(word >> 22, 10)};
}

void appendVertex(CarMesh &mesh, const Part &part, const Buffer &vertices, quint32 index) {
    const char *data = vertices.bytes.data() + qsizetype(index) * vertices.stride;
    ModelVec3 position;
    ModelVec3 normal;
    ModelVec2 uv;
    ModelVec2 secondaryUv;
    if (vertices.stride == 28 || vertices.stride == 32) {
        const auto snorm = [data](int offset) { return signedNormalized(qFromBigEndian<quint16>(data + offset), 16); };
        const auto unorm = [data](int offset) { return qFromBigEndian<quint16>(data + offset) / 65535.0f; };
        const float distance = snorm(6) * part.radius;
        const float x = snorm(16), y = snorm(18), z = snorm(20), w = snorm(22);
        position = {snorm(0) * distance, snorm(2) * distance, snorm(4) * distance};
        normal = {1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y + w * z), 2.0f * (x * z - w * y)};
        uv = {unorm(8), unorm(10)};
        secondaryUv = {unorm(12), unorm(14)};
    } else {
        const float distance = half(data + 6);
        position = {half(data) * distance, half(data + 2) * distance, half(data + 4) * distance};
        normal = unpackNormal(qFromBigEndian<quint32>(data + (vertices.stride == 40 || vertices.stride == 60 ? 16 : 12)));
        if (vertices.stride == 60) {
            constexpr float kUvUnits = 1310.72f;
            uv = {(qFromBigEndian<quint16>(data + 8) - 32768) / kUvUnits,
                  (qFromBigEndian<quint16>(data + 10) - 32768) / kUvUnits};
        } else {
            uv = {half(data + 8), half(data + 10)};
            if (vertices.stride == 40) secondaryUv = {half(data + 12), half(data + 14)};
        }
    }
    // The preview's longitudinal axis points forward.
    mesh.positions.push_back({position.x + part.origin.x, position.y + part.origin.y, -(position.z + part.origin.z)});
    mesh.normals.push_back({normal.x, normal.y, -normal.z});
    mesh.uvChannels[0].push_back(uv);
    mesh.uvChannels[1].push_back(secondaryUv);
}

void decodeTriangles(CarMesh &mesh, const Part &part, const Buffer &vertices, const DrawMesh &draw) {
    constexpr quint32 kUnmapped = std::numeric_limits<quint32>::max();
    const Buffer &indices = draw.indices;
    std::vector<quint32> vertexMap(vertices.count, kUnmapped);
    const auto appendTriangle = [&](quint32 a, quint32 b, quint32 c) {
        if (a == b || b == c || c == a || std::max({a, b, c}) >= vertices.count) return;
        for (quint32 index : {a, c, b}) {
            quint32 &mapped = vertexMap[index];
            if (mapped == kUnmapped) {
                mapped = static_cast<quint32>(mesh.positions.size());
                appendVertex(mesh, part, vertices, index);
            }
            mesh.indices.push_back(mapped);
        }
    };
    quint32 a = 0;
    quint32 b = 0;
    quint32 run = 0;
    for (quint32 index = 0; index < indices.count; ++index) {
        const char *data = indices.bytes.data() + qsizetype(index) * indices.stride;
        const quint32 c = indices.stride == 2 ? qFromBigEndian<quint16>(data) : qFromBigEndian<quint32>(data);
        if (draw.primitive == kTriangleStrip) {
            if (c == (indices.stride == 2 ? 0xffffu : 0x00ffffffu) || c == kUnmapped) {
                run = 0;
                continue;
            }
            if (run >= 2) {
                if ((run & 1) == 0) appendTriangle(a, b, c);
                else appendTriangle(b, a, c);
            }
        } else if (run == 2) {
            appendTriangle(a, b, c);
            run = 0;
            continue;
        }
        a = b;
        b = c;
        ++run;
    }
}

CarMesh decodeDrawMesh(const Part &part, const DrawMesh &draw, const QString &path, bool transparent) {
    CarMesh mesh;
    const Buffer &vertices = draw.lod == 0 && !part.lodZeroVertices.bytes.isEmpty()
        ? part.lodZeroVertices : part.vertices;
    constexpr std::array<quint32, 6> kVertexStrides = {16, 28, 32, 40, 44, 60};
    if (vertices.bytes.isEmpty() || draw.indices.bytes.isEmpty()
        || (draw.primitive != kTriangleList && draw.primitive != kTriangleStrip)
        || std::find(kVertexStrides.begin(), kVertexStrides.end(), vertices.stride) == kVertexStrides.end()) {
        return mesh;
    }

    mesh.name = part.name;
    mesh.sourceModelPath = path;
    mesh.materialName = draw.material;
    mesh.drawGroups = car_draw_groups::kExterior;
    mesh.uvChannels.resize(2);
    std::copy(draw.uvTransforms.begin(), draw.uvTransforms.end(), mesh.texCoordTransforms.begin());
    decodeTriangles(mesh, part, vertices, draw);

    const QString technique = draw.material.toLower();
    if (technique == QStringLiteral("body") || technique.startsWith(QStringLiteral("body_"))
        || technique == QStringLiteral("lights_body") || technique == QStringLiteral("headlight_paint")) {
        mesh.paintMaterialHash = material_hashes::binding::kBodyPaint;
    }
    if (technique == QStringLiteral("body_2")) mesh.paintMaterialHash = material_hashes::binding::kBodySecondaryPaint;
    if (technique == QStringLiteral("body_3")) mesh.paintMaterialHash = material_hashes::binding::kBodyTertiaryPaint;
    if (transparent) {
        mesh.material = std::make_shared<ModelMaterial>();
        mesh.material->name = draw.material;
        mesh.material->glass = true;
        mesh.material->opacity = 0.35f;
        if (technique.contains(QStringLiteral("window"))) mesh.material->windowSurface = WindowSurface::Exterior;
    }

    return mesh;
}

ModelLods decodeCar(const QByteArray &bytes, const QString &path) {
    CarReader reader(bytes);
    reader.take(settingsOffset(bytes));
    const quint32 settings = reader.u32();
    if (!supportedSettings(settings)) throw std::runtime_error(kInvalidCarBin);
    skipModelSettings(reader, settings);
    const std::vector<DrawEntry> drawOrder = readDrawOrder(reader);
    const quint32 partCount = reader.arrayCount(80);
    std::vector<Part> parts;
    for (quint32 index = 0; index < partCount; ++index) parts.push_back(readPart(reader, settings));
    if (isMotorsport2(settings)) {
        const Buffer transparent = readVertexBuffer(reader, true);
        const Buffer opaque = readVertexBuffer(reader, true);
        for (Part &part : parts) part.vertices = partVertexRange(part, part.transparent ? transparent : opaque);
    } else {
        for (int list = 0; list < 3; ++list) {
            reader.expect(1);
            reader.expect(0);
        }
    }

    ModelLods lods;
    for (const DrawEntry &entry : drawOrder) {
        if (entry.part >= parts.size() || entry.mesh >= parts[entry.part].meshes.size()) {
            throw std::runtime_error(kInvalidCarBin);
        }
        const Part &part = parts[entry.part];
        const DrawMesh &draw = part.meshes[entry.mesh];
        if (draw.lod >= lods.size()) throw std::runtime_error(kInvalidCarBin);
        CarMesh mesh = decodeDrawMesh(part, draw, path, entry.transparent);
        if (!mesh.indices.empty()) lods[draw.lod].push_back(std::move(mesh));
    }

    return lods;
}

ModelLods loadCompanion(const QString &path) {
    if (path.isEmpty()) return {};
    QFile file(path);
    if (file.open(QIODevice::ReadOnly)) {
        try {
            return decodeCar(file.readAll(), path);
        } catch (const std::runtime_error &) {
        }
    }

    return {};
}

bool isWheel(const CarMesh &mesh) {
    return mesh.name.compare(QStringLiteral("wheel"), Qt::CaseInsensitive) == 0;
}

bool isTireTechnique(const QString &material) {
    return material.startsWith(QStringLiteral("tire"), Qt::CaseInsensitive);
}

void appendMissingParts(std::vector<CarMesh> &target, const std::vector<CarMesh> &source,
                        const QSet<QString> &allowed) {
    QSet<QString> present;
    for (const CarMesh &mesh : target) present.insert(mesh.name.toLower());
    for (const CarMesh &mesh : source) {
        const QString part = mesh.name.toLower();
        if (!present.contains(part) && allowed.contains(part) && !isWheel(mesh)) target.push_back(mesh);
    }
}

ModelLods loadCarLods(const QByteArray &bytes, const QFileInfo &source, const CarAssetIndex &assets,
                     const QString &modelCode) {
    ModelLods lods = decodeCar(bytes, source.absoluteFilePath());
    if (!lods.front().empty() || lods[1].empty()) return lods;
    const auto companion = [&](QLatin1StringView suffix) {
        const QString path = assets.resolve(modelCode + suffix, source.absolutePath());

        return loadCompanion(path);
    };
    auto detail = companion(QLatin1StringView("_lod0.carbin"));
    if (detail.front().empty()) return lods;
    lods.front() = std::move(detail.front());
    QSet<QString> exteriorParts;
    for (const CarMesh &mesh : lods[1]) exteriorParts.insert(mesh.name.toLower());
    const auto cockpit = companion(QLatin1StringView("_cockpit.carbin"));
    appendMissingParts(lods.front(), cockpit.front(), exteriorParts);
    appendMissingParts(lods.front(), lods[1], exteriorParts);

    return lods;
}

QPair<int, int> partOption(const QString &name) {
    const QString part = name.toLower();
    constexpr int kRaceOption = 26;
    for (const auto &slot : kPartSlots) {
        if (!part.startsWith(slot.prefix)) continue;
        const QStringView suffix = QStringView(part).sliced(slot.prefix.size());
        if (suffix == u"race") return {slot.type, kRaceOption};
        if (suffix.size() == 1 && suffix.front() >= u'a' && suffix.front() <= u'z') {
            return {slot.type, suffix.front().unicode() - u'a'};
        }
    }

    return {-1, -1};
}

void applyPartOptions(CarModel &car, ModelLods &lods) {
    QMap<QPair<int, int>, QStringList> options;
    QHash<int, int> stockOptions;
    for (const auto &lod : lods) {
        for (const CarMesh &mesh : lod) {
            const auto key = partOption(mesh.name);
            if (key.first < 0) continue;
            QStringList &parts = options[key];
            if (!parts.contains(mesh.name)) parts.push_back(mesh.name);
        }
    }
    for (auto entry = options.cbegin(); entry != options.cend(); ++entry) {
        const auto [type, id] = entry.key();
        const bool stock = !stockOptions.contains(type);
        if (stock) stockOptions.insert(type, id);
        car.partOptions.push_back({type, id, id, -1, true, stock, entry.value()});
    }
    for (auto &lod : lods) {
        for (CarMesh &mesh : lod) {
            const auto [type, id] = partOption(mesh.name);
            if (type < 0) continue;
            mesh.carPartType = type;
            mesh.stockPart = stockOptions.value(type) == id;
            mesh.partOptionIds.push_back(id);
        }
    }
}

QString mediaArchive(const QString &origin, const QString &relativePath) {
    QDir directory = QFileInfo(origin).absoluteDir();
    do {
        const QString path = directory.filePath(relativePath);
        if (QFileInfo(path).isFile()) return path;
    } while (directory.cdUp());

    return {};
}

QString exteriorTexture(const QString &technique, bool lodZero) {
    constexpr std::array kLampPrefixes = {
        "head_light", "hidhead", "xenonhead", "oldhead", "fullbeam", "fog", "tail_light", "taillight",
        "brkreverse", "reverse_light", "indicator_", "drl", "detail_glass", "lights_glass",
        "lights_gls", "textured_reflector", "reflector",
    };
    constexpr std::array kAtlasPrefixes = {
        "body", "badge", "decal", "emblem", "engine", "frame", "interior", "leather", "matte",
        "misc", "plastic", "seat", "weatherstrip",
    };
    const auto includes = [&technique](const auto &prefixes) {
        return std::any_of(prefixes.begin(), prefixes.end(), [&technique](const char *prefix) {
            return technique.startsWith(QLatin1StringView(prefix));
        });
    };
    if (includes(kLampPrefixes)) return lodZero ? QStringLiteral("lights_lod0.xds") : QStringLiteral("lights.xds");
    if (includes(kAtlasPrefixes) || technique == QStringLiteral("headlight_paint")
        || technique == QStringLiteral("lights_body")) {
        return lodZero ? QStringLiteral("nodamage_lod0.xds") : QStringLiteral("nodamage.xds");
    }

    return {};
}

WheelPlacement readWheelPlacement(const CarAssetIndex &assets, const WheelSizing &wheels) {
    QFile file(assets.resolve(QStringLiteral("Physics/MAXData.xml")));
    WheelPlacement result{wheels.front, wheels.rear};
    if (!file.open(QIODevice::ReadOnly)) return result;
    QXmlStreamReader xml(&file);
    while (!xml.atEnd()) {
        if (!xml.readNextStartElement()) {
            if (xml.tokenType() == QXmlStreamReader::EndElement) continue;
            break;
        }
        const auto attributes = xml.attributes();
        if (xml.name() == u"Misc") {
            result.wheelbase = attributes.value(u"Wheelbase").toFloat();
            const auto useDimension = [&attributes](QLatin1StringView key, float &destination) {
                const float value = attributes.value(key).toFloat();
                if (std::isfinite(value) && value > 0.0f) destination = value;
            };
            useDimension(QLatin1StringView("FrontTrackOuter"), result.front.trackOuterMetres);
            useDimension(QLatin1StringView("RearTrackOuter"), result.rear.trackOuterMetres);
            useDimension(QLatin1StringView("FrontStockRideHeight"), result.front.rideHeightMetres);
            useDimension(QLatin1StringView("RearStockRideHeight"), result.rear.rideHeightMetres);
        } else if (xml.name() == u"BottomCenterWheelbasePos") {
            result.centreZ = attributes.value(u"z").toFloat();
            break;
        }
    }

    return result;
}

QString wheelArchivePath(const QString &source, const QString &modelCode) {
    return mediaArchive(source, QStringLiteral("wheels/") + modelCode + QStringLiteral(".zip"));
}

StockWheel loadStockWheel(const QString &source, const QString &carCode, const QString &stockRimModel) {
    QStringList candidates;
    if (!stockRimModel.isEmpty()) candidates.push_back(stockRimModel);
    if (!candidates.contains(carCode, Qt::CaseInsensitive)) candidates.push_back(carCode);
    for (const QString &code : candidates) {
        const QString archive = wheelArchivePath(source, code);
        if (archive.isEmpty()) continue;
        const QByteArray bytes = readZipEntry(archive, code + QStringLiteral(".carbin"));
        if (!isXbox360CarBin(bytes)) continue;
        try {
            StockWheel wheel{code, decodeCar(bytes, archive)};
            if (settingsOffset(bytes) == kWheelHeaderSize) {
                wheel.rimRadius = std::bit_cast<float>(qFromBigEndian<quint32>(bytes.constData() + kStockRimRadiusOffset));
            }

            return wheel;
        } catch (const std::runtime_error &) {
        }
    }

    return {carCode, {}};
}

void keepWheelSurface(WheelLod &wheel, CarMesh mesh) {
    if (isTireTechnique(mesh.materialName)) {
        wheel.tires.push_back(std::move(mesh));
    } else if (!mesh.materialName.contains(QStringLiteral("blur"), Qt::CaseInsensitive)) {
        for (const ModelVec3 &point : mesh.positions) {
            wheel.rimRadius = std::max(wheel.rimRadius, std::hypot(point.y, point.z));
        }
        wheel.rims.push_back(std::move(mesh));
    }
}

WheelLods collectWheels(ModelLods &lods, ModelLods stock) {
    WheelLods wheels;
    for (size_t lod = 0; lod < lods.size(); ++lod) {
        WheelLod &wheel = wheels[lod];
        for (CarMesh &mesh : stock[lod]) keepWheelSurface(wheel, std::move(mesh));
        const bool useEmbeddedRim = wheel.rims.empty();
        const bool useEmbeddedTire = wheel.tires.empty();
        auto &meshes = lods[lod];
        const auto firstWheel = std::stable_partition(meshes.begin(), meshes.end(), [](const CarMesh &mesh) {
            return !isWheel(mesh);
        });
        for (auto mesh = firstWheel; mesh != meshes.end(); ++mesh) {
            if (isTireTechnique(mesh->materialName) ? useEmbeddedTire : useEmbeddedRim) {
                keepWheelSurface(wheel, std::move(*mesh));
            }
        }
        meshes.erase(firstWheel, meshes.end());
    }

    return wheels;
}

template<typename Available>
const WheelLod *closestWheelLod(const WheelLods &wheels, int lod, Available available) {
    const WheelLod *closest = nullptr;
    int distance = kMaximumLods;
    for (int index = 0; index < static_cast<int>(wheels.size()); ++index) {
        if (std::abs(lod - index) < distance && available(wheels[index])) {
            closest = &wheels[index];
            distance = std::abs(lod - index);
        }
    }

    return closest;
}

TireDimensions tireDimensions(const WheelLod *source) {
    TireDimensions result;
    if (source == nullptr) return result;
    ModelBounds bounds;
    result.beadRadius = std::numeric_limits<float>::max();
    for (const CarMesh &mesh : source->tires) {
        for (const ModelVec3 &point : mesh.positions) {
            const float radius = std::hypot(point.y, point.z);
            bounds.include(point);
            result.beadRadius = std::min(result.beadRadius, radius);
            result.radius = std::max(result.radius, radius);
        }
    }
    result.width = bounds.maximum.x - bounds.minimum.x;

    return result;
}

float stockRadiusForTire(float stockRadius, const TireDimensions &tire) {
    if (!std::isfinite(stockRadius) || stockRadius <= 0.0f) return tire.beadRadius;
    if (tire.radius <= 0.0f) return stockRadius;

    return stockRadius > tire.radius ? tire.beadRadius : std::max(stockRadius, tire.beadRadius);
}

void scaleRim(CarMesh &mesh, float scale) {
    for (ModelVec3 &point : mesh.positions) {
        point.y *= scale;
        point.z *= scale;
    }
    for (ModelVec3 &normal : mesh.normals) {
        normal.y /= scale;
        normal.z /= scale;
    }
}

void placeWheels(std::vector<CarMesh> &lod, const WheelLod *rim, const WheelLod *tireLod,
                 const TireDimensions &tire, const WheelPlacement &placement,
                 const QString &resource, float rimScale) {
    for (int corner = 0; corner < 4; ++corner) {
        const bool front = corner < 2;
        const auto &axle = front ? placement.front : placement.rear;
        const float side = corner % 2 == 0 ? -1.0f : 1.0f;
        const float width = tire.width > 0.0f ? tire.width : axle.tireWidthMillimetres * kMillimetresToMetres;
        const float radius = tire.radius > 0.0f ? tire.radius
            : axle.rimDiameterInches * kMetresPerInch * 0.5f + width * axle.tireAspectPercent * 0.01f;
        ModelMat4 transform;
        transform.m[0] = transform.m[10] = -side;
        transform.m[12] = side * (axle.trackOuterMetres - width) * 0.5f;
        transform.m[13] = radius - axle.rideHeightMetres;
        transform.m[14] = placement.centreZ + (front ? 0.5f : -0.5f) * placement.wheelbase;
        const auto append = [&](const std::vector<CarMesh> &surfaces, const QString &prefix, float scale) {
            for (const CarMesh &source : surfaces) {
                CarMesh mesh = source;
                mesh.name = prefix + QString::number(corner);
                mesh.sourceModelPath = resource;
                mesh.boneTransform = transform;
                if (scale != 1.0f) scaleRim(mesh, scale);
                mesh.modelInstanceId = corner;
                lod.push_back(std::move(mesh));
            }
        };
        if (rim) append(rim->rims, QStringLiteral("wheel_"), rimScale);
        if (tireLod) append(tireLod->tires, QStringLiteral("tire_"), 1.0f);
    }
}

void installWheels(ModelLods &lods, const WheelPlacement &placement, StockWheel stock) {
    const QString resource = QStringLiteral("game:/media/wheels/") + stock.modelCode + QStringLiteral(".carbin");
    const bool validPlacement = std::isfinite(placement.wheelbase) && placement.wheelbase > 0.0f
        && std::isfinite(placement.centreZ);
    if (!validPlacement) return;
    const WheelLods wheels = collectWheels(lods, std::move(stock.lods));
    const auto usableRim = [](const WheelLod &wheel) { return std::isfinite(wheel.rimRadius) && wheel.rimRadius > 0.0f; };
    if (!std::isfinite(stock.rimRadius) || stock.rimRadius <= 0.0f) {
        const WheelLod *reference = closestWheelLod(wheels, 1, usableRim);
        if (reference) stock.rimRadius = reference->rimRadius;
    }
    for (int index = 0; index < static_cast<int>(lods.size()); ++index) {
        if (lods[index].empty()) continue;
        const WheelLod *tireLod = closestWheelLod(wheels, index, [](const WheelLod &wheel) {
            return !wheel.tires.empty();
        });
        const TireDimensions tire = tireDimensions(tireLod);
        const float target = stockRadiusForTire(stock.rimRadius, tire);
        constexpr float kMinRimFraction = 0.5f;
        const WheelLod *rim = closestWheelLod(wheels, index, [target, usableRim](const WheelLod &wheel) {
            return usableRim(wheel) && wheel.rimRadius >= target * kMinRimFraction;
        });
        if (!rim) rim = closestWheelLod(wheels, index, usableRim);
        if (!rim && !tireLod) continue;
        const float scale = rim && target > 0.0f ? target / rim->rimRadius : 1.0f;
        placeWheels(lods[index], rim, tireLod, tire, placement, resource, scale);
    }
}

} // namespace

bool isXbox360CarBin(const QByteArray &bytes) {
    return supportedSettings(settingsAt(bytes, settingsOffset(bytes)));
}

CarModel loadXbox360Car(const QByteArray &bytes, const QString &path,
                       const CarAssetIndex &assets, const WheelSizing &wheels,
                       const QString &resourceSource, QString *error) {
    const QFileInfo source(path);
    CarModel car;
    car.mediaName = source.completeBaseName();
    for (const auto suffix : {QLatin1StringView("_s_lod0"), QLatin1StringView("_lod0")}) {
        if (car.mediaName.endsWith(suffix, Qt::CaseInsensitive)) {
            car.mediaName.chop(suffix.size());
            break;
        }
    }
    car.sourcePath = path;
    car.xbox360Game = defaultGame(settingsAt(bytes, settingsOffset(bytes)));
    try {
        ModelLods lods = loadCarLods(bytes, source, assets, car.mediaName);
        const WheelPlacement placement = readWheelPlacement(assets, wheels);
        if (placement.wheelbase > 0.0f) {
            installWheels(lods, placement, loadStockWheel(resourceSource, car.mediaName, wheels.stockRimModel));
        }
        applyPartOptions(car, lods);
        for (auto &lod : lods) {
            if (lod.empty()) continue;
            const auto variants = std::stable_partition(lod.begin(), lod.end(), [](const CarMesh &mesh) {
                return mesh.stockPart;
            });
            std::vector<CarMesh> optionMeshes(std::make_move_iterator(variants), std::make_move_iterator(lod.end()));
            lod.erase(variants, lod.end());
            if (car.meshes.empty()) {
                car.meshes = std::move(lod);
                car.variantMeshes = std::move(optionMeshes);
            } else {
                car.additionalLodMeshes.push_back(std::move(lod));
                car.additionalVariantLodMeshes.push_back(std::move(optionMeshes));
            }
        }
    } catch (const std::exception &exception) {
        if (error) *error = QString::fromUtf8(exception.what());
        return {};
    }
    if (car.meshes.empty()) {
        if (error) *error = QStringLiteral("Xbox 360 carbin contains no drawable geometry");
        return {};
    }
    ModelBounds bounds;
    for (const CarMesh &mesh : car.meshes) bounds.include(mesh);
    car.boundsMin = bounds.minimum;
    car.boundsMax = bounds.maximum;

    return car;
}

void loadXbox360CarTextures(CarModel &car, const CarAssetIndex &assets, const QString &resourceSource) {
    using Texture = std::shared_ptr<const ModelMaterialTexture>;
    QHash<QString, Texture> textures;
    const QString sharedTire = QStringLiteral("tirea0.xds");
    const QString sharedFolder = QStringLiteral("cars/shared/");
    const QString sharedArchive = mediaArchive(resourceSource, QStringLiteral("cars/shared.zip"));
    const auto textureFor = [&](const QString &entry, const QString &archive) -> Texture {
        if (entry.isEmpty()) return {};
        const QString id = (archive.isEmpty() ? resourceSource : archive) + QLatin1Char('|') + entry;
        const auto existing = textures.constFind(id);
        if (existing != textures.cend()) return *existing;
        QByteArray bytes;
        if (!archive.isEmpty()) {
            bytes = readZipEntry(archive, entry);
        } else {
            QString path = assets.resolve(entry);
            if (path.isEmpty() && entry == sharedTire) path = mediaArchive(resourceSource, sharedFolder + entry);
            QFile file(path);
            if (file.open(QIODevice::ReadOnly)) bytes = file.readAll();
        }
        Texture texture;
        SwatchImage image = decodeXbox360Texture(bytes);
        if (image.valid()) texture = std::make_shared<ModelMaterialTexture>(ModelMaterialTexture{id, std::move(image)});
        textures.insert(id, texture);

        return texture;
    };
    const auto rim = std::find_if(car.meshes.cbegin(), car.meshes.cend(), [](const CarMesh &mesh) {
        return mesh.name.startsWith(QStringLiteral("wheel_"));
    });
    const QString wheelArchive = rim == car.meshes.cend() ? QString()
        : wheelArchivePath(resourceSource, QFileInfo(rim->sourceModelPath).completeBaseName());
    const auto apply = [&](std::vector<CarMesh> &meshes) {
        for (CarMesh &mesh : meshes) {
            const QString material = mesh.materialName.toLower();
            const bool lodZero = mesh.sourceModelPath.contains(QStringLiteral("_lod0.carbin"), Qt::CaseInsensitive)
                || mesh.sourceModelPath.contains(QStringLiteral("_cockpit.carbin"), Qt::CaseInsensitive);
            Texture texture;
            if (mesh.isTire()) {
                texture = textureFor(sharedTire, sharedArchive);
            } else if (!wheelArchive.isEmpty() && mesh.name.startsWith(QStringLiteral("wheel_"))) {
                texture = textureFor(QStringLiteral("wheel_lod0.xds"), wheelArchive);
                if (!texture) texture = textureFor(QStringLiteral("wheel.xds"), wheelArchive);
            } else {
                const QString entry = exteriorTexture(material, lodZero);
                texture = textureFor(entry, {});
                if (!texture && lodZero) texture = textureFor(exteriorTexture(material, false), {});
            }
            if (!texture) continue;
            if (!mesh.material) mesh.material = std::make_shared<ModelMaterial>();
            mesh.material->name = mesh.materialName;
            mesh.material->diffuseTexture = std::move(texture);
            // The atlas alpha is a technique-specific shader input.
            mesh.material->useDiffuseAlpha = mesh.material->glass && material == QStringLiteral("lights_glass");
            mesh.material->resolvedFromResource = true;
            mesh.material->materialUvChannel = 0;
        }
    };
    apply(car.meshes);
    apply(car.variantMeshes);
    for (auto &lod : car.additionalLodMeshes) apply(lod);
    for (auto &lod : car.additionalVariantLodMeshes) apply(lod);
}

} // namespace fls
