#include "car_scene.h"

#include "binary_io.h"
#include "game_paths.h"
#include "material_hashes.h"
#include "model_bundle.h"
#include "model_material.h"
#include "xbox360_car.h"

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <map>
#include <stdexcept>

namespace fls {

using fls::detail::readLeFloat;
using fls::detail::readLeU16;
using fls::detail::readLeU32;

// The shared wheel and tyre models in _library/scene carry no size of their own: every one of
// them is normalised to the same canonical rim radius, with the axial X spanning 0..1 across the
// wheel width. The real dimensions come from the axle's tyre spec, read the way a sidewall states
// it — section width, aspect ratio, rim diameter. These are shared by the wheel bake and the
// approximated tyre.
constexpr float kCanonRimRadial = 0.1397f;  // normalised rim outer == tyre inner bead
constexpr float kMetresPerInch = 0.0254f;
constexpr float kMetresPerMillimetre = 0.001f;
constexpr float kPercent = 0.01f;
constexpr float kMaxHubReach = 0.25f;  // furthest a corner part is moved to meet its hub

float rimRadiusMetres(const AxleSizing &axle) {
    return axle.rimDiameterInches * kMetresPerInch * 0.5f;
}

float tireWidthMetres(const AxleSizing &axle) {
    return axle.tireWidthMillimetres * kMetresPerMillimetre;
}

float tireRadiusMetres(const AxleSizing &axle) {
    return rimRadiusMetres(axle) + tireWidthMetres(axle) * axle.tireAspectPercent * kPercent;
}

float wheelRadialScale(const AxleSizing &axle) {
    return rimRadiusMetres(axle) / kCanonRimRadial;
}

// Track and ride height describe the assembled stance in car space.
float wheelCentreOffsetMetres(const AxleSizing &axle) {
    return axle.trackOuterMetres * 0.5f - tireWidthMetres(axle) * 0.5f;
}

float wheelCentreHeightMetres(const AxleSizing &axle) {
    return tireRadiusMetres(axle) - axle.rideHeightMetres;
}

namespace {

struct Cursor {
    const QByteArray &bytes;
    int pos = 0;
    explicit Cursor(const QByteArray &data) : bytes(data) {}

    void require(int n) const {
        if (pos < 0 || pos + n > bytes.size()) {
            throw std::runtime_error("carbin: unexpected end of data");
        }
    }
    quint8 u8() { require(1); return static_cast<quint8>(bytes[pos++]); }
    bool bl() { return u8() != 0; }
    qint16 i16() { require(2); const quint16 v = readLeU16(bytes, pos); pos += 2; return static_cast<qint16>(v); }
    quint16 u16() { require(2); const quint16 v = readLeU16(bytes, pos); pos += 2; return v; }
    qint32 i32() { require(4); const quint32 v = readLeU32(bytes, pos); pos += 4; return static_cast<qint32>(v); }
    quint32 u32() { require(4); const quint32 v = readLeU32(bytes, pos); pos += 4; return v; }
    quint64 u64() { const quint64 lo = u32(); return lo | (static_cast<quint64>(u32()) << 32); }
    float f32() { require(4); const float v = readLeFloat(bytes, pos); pos += 4; return v; }
    void skip(int n) { require(n); pos += n; }

    QByteArray materialData(quint32 length) {
        if (length > static_cast<quint32>(bytes.size() - pos)) {
            throw std::runtime_error("carbin: truncated material override");
        }
        const QByteArray material = bytes.mid(pos, length);
        pos += static_cast<int>(length);

        return material;
    }

    QString str() {
        const qint32 n = i32();
        if (n < 0 || n > (1 << 20)) {
            throw std::runtime_error("carbin: bad string length");
        }
        require(n);
        QString s = QString::fromLatin1(bytes.constData() + pos, n);
        pos += n;
        return s;
    }

    ModelMat4 matrix() {
        ModelMat4 m;
        for (int i = 0; i < 16; ++i) {
            m.m[i] = f32();
        }
        return m;
    }
};

enum class Series { Horizon, Motorsport };

constexpr quint16 kSharedLegacySceneVersion = 5;
constexpr quint16 kLegacyMotorsportRenderVersion = 17;

Series renderModelSeries(quint16 sceneVersion, quint16 renderVersion) {
    const bool legacyMotorsport = sceneVersion == kSharedLegacySceneVersion
        && renderVersion == kLegacyMotorsportRenderVersion;

    return legacyMotorsport || sceneVersion == 10 || sceneVersion == 11
        ? Series::Motorsport : Series::Horizon;
}

struct PartInstance {
    struct MaterialBinding {
        QString name;
        quint64 hash = 0;
    };
    struct MaterialOverride {
        QString name;
        QByteArray data;
    };

    QString path;
    ModelMat4 transform;
    QString boneName;
    qint16 boneId = -1;
    int partType = -1;
    quint32 drawGroups = 0;
    bool stock = true;
    std::vector<int> optionIds;
    std::vector<MaterialBinding> materialBindings;
    std::vector<MaterialOverride> materialOverrides;
};

struct SceneParts {
    std::vector<PartInstance> instances;
    std::vector<CarPartOption> options;
};

int canonicalPartType(quint32 type) {
    return type >= 42 ? static_cast<int>(type + 1) : static_cast<int>(type);
}

quint64 positionalMaterialBinding(quint32 mask) {
    const auto &bindings = material_hashes::binding::kPositionalPaintSlots;
    const size_t slot = std::countr_zero(mask);
    if (std::has_single_bit(mask) && slot < bindings.size() && bindings[slot] != 0) {
        return bindings[slot];
    }

    return mask;
}

PartInstance readRenderModel(Cursor &c, quint16 sceneVersion) {
    const quint16 version = c.u16();
    const Series series = renderModelSeries(sceneVersion, version);

    PartInstance part;
    part.path = c.str();
    part.transform = c.matrix();

    if (version >= 5) {
        c.u16(); // LODDetails
    } else {
        c.u32();
    }

    part.boneName = c.str();
    part.boneId = c.i16();
    c.bl();  // SnapToParent
    part.drawGroups = static_cast<quint32>(c.i32());

    if (version < 9) {
        c.str(); // AOSwatchPath
    }
    if (version >= 2) {
        const quint32 overrideCount = c.u32();
        for (quint32 i = 0; i < overrideCount; ++i) {
            const QString name = c.str();
            part.materialOverrides.push_back({name, c.materialData(c.u32())});
        }
    }
    if (version >= 3) {
        const quint32 indexCount = c.u32();
        part.materialBindings.reserve(indexCount);
        for (quint32 i = 0; i < indexCount; ++i) {
            PartInstance::MaterialBinding binding;
            binding.name = c.str();
            if (version >= 21) {
                binding.hash = c.u64();
            } else {
                binding.hash = positionalMaterialBinding(c.u32());
            }
            part.materialBindings.push_back(std::move(binding));
        }
    }
    if (version >= 6) {
        if (c.bl()) { // IsDroppable
            c.f32();
            c.i32();
        }
    }
    if (version >= 8) {
        c.f32(); // BreakAmount
    }
    if (version >= 9) {
        const quint32 aoCount = c.u32();
        for (quint32 i = 0; i < aoCount; ++i) {
            const quint16 aoVersion = c.u16();
            c.str();          // Path
            c.u32();          // PartType
            c.i32();          // PartId
            if (aoVersion >= 2) {
                c.skip(16);   // GUID
            } else {
                c.i16();
                c.bl();
            }
            c.bl();           // IsDefault
            if (aoVersion >= 3) {
                c.skip(2);    // LodTest, LodValue (sbyte each)
            }
        }
    }
    if (version >= 10) {
        c.bl(); // IsInteriorWindshield
    }
    if (version >= 11) {
        c.bl();
        c.bl();
        c.u32();
        c.u32();
        c.u32();
        c.u32();
    }
    if (version >= 12) {
        c.str(); // AssemblyName
    }
    if (version >= 13) {
        c.skip(16); // GuidV13
    }
    if (version >= 14) {
        c.skip(16); // DropGuidV14
        c.u32();    // AOMapInfoIdV14
    }
    if (series == Series::Horizon && version >= 15) {
        c.i32(); // HorizonUnkV15
    }
    if ((series == Series::Motorsport && version >= 15) || (series == Series::Horizon && version >= 16)) {
        const quint32 dmgCount = c.u32();
        c.skip(static_cast<int>(dmgCount) * 16);
    }
    if (series == Series::Motorsport) {
        if (version >= 16) c.u32();
        if (version >= 17) c.u8();
        if (version >= 18) c.str();
        if (version >= 19) c.str();
        if (version >= 20) {
            c.bl();
            c.u32();
            c.u32();
            c.bl();
            c.bl();
        }
    } else { // Horizon
        if (version >= 17) c.u8();  // HorizonId
        if (version >= 18) c.u32(); // HorizonUnkV18
        if (version >= 21) {
            c.u32();  // HorizonUnkV21Flag
            c.str();  // HorizonUnkV21Path
        }
    }

    return part;
}

void readPart(Cursor &c, quint16 sceneVersion, SceneParts &out) {
    const quint16 version = c.u16();
    const int partType = canonicalPartType(c.u32());
    const quint32 modelCount = c.u32();
    for (quint32 i = 0; i < modelCount; ++i) {
        PartInstance part = readRenderModel(c, sceneVersion);
        part.partType = partType;
        out.instances.push_back(std::move(part));
    }
    if (version >= 2) {
        c.skip(32); // AABB (2x Vector4)
    }
}

SceneParts readScene(const QByteArray &bytes, QString &mediaName, QString &skeletonPath) {
    Cursor c(bytes);
    const quint16 version = c.u16();

    if (version >= 3) {
        c.skip(16); // BuildGuid
    }
    if (version >= 5) {
        c.bl(); // BuildStrict
    }
    c.u32(); // Ordinal
    mediaName = c.str();
    skeletonPath = c.str();
    if (version >= 2) {
        c.u16(); // LODDetails
    }

    SceneParts parts;

    const quint32 nonUpgradableCount = c.u32();
    for (quint32 i = 0; i < nonUpgradableCount; ++i) {
        if (version >= 4) {
            c.u8(); // PartEntry.Type
        }
        readPart(c, version, parts);
    }

    const quint32 upgradableCount = c.u32();
    for (quint32 i = 0; i < upgradableCount; ++i) {
        const quint16 partVersion = c.u16();
        const int partType = canonicalPartType(c.u32());
        std::vector<int> stockUpgradeIds;
        std::vector<size_t> optionIndexes;

        const quint32 upgradeCount = c.u32();
        for (quint32 u = 0; u < upgradeCount; ++u) {
            const quint16 upgradeVersion = c.u16();
            const int level = c.u8();
            const bool isStock = c.bl();
            const qint32 id = c.i32();
            const qint32 carBodyId = c.i32();
            const bool parentIsStock = c.bl();
            CarPartOption option;
            option.partType = partType;
            option.id = id;
            option.level = level;
            option.carBodyId = carBodyId;
            option.parentIsStock = parentIsStock;
            option.stock = isStock;
            optionIndexes.push_back(parts.options.size());
            parts.options.push_back(std::move(option));
            if (isStock) {
                stockUpgradeIds.push_back(id);
            }
            if (upgradeVersion < 3) {
                const quint32 modelCount = c.u32();
                for (quint32 m = 0; m < modelCount; ++m) {
                    PartInstance inst = readRenderModel(c, version);
                    inst.partType = partType;
                    inst.stock = isStock;
                    inst.optionIds.push_back(id);
                    parts.options[optionIndexes.back()].modelPaths.push_back(inst.path);
                    parts.instances.push_back(std::move(inst));
                }
            }
            if (upgradeVersion >= 2) {
                c.skip(32); // AABB
            }
        }

        if (partVersion >= 3) {
            const quint32 sharedCount = c.u32();
            for (quint32 s = 0; s < sharedCount; ++s) {
                const quint32 idCount = c.u32();
                std::vector<int> upgradeIds(idCount);
                for (quint32 k = 0; k < idCount; ++k) {
                    upgradeIds[k] = c.i32();
                }
                PartInstance inst = readRenderModel(c, version);
                inst.partType = partType;
                inst.optionIds = upgradeIds;
                const bool stock = idCount == 0
                    || std::any_of(upgradeIds.begin(), upgradeIds.end(), [&](int id) {
                           return std::find(stockUpgradeIds.begin(), stockUpgradeIds.end(), id) != stockUpgradeIds.end();
                       });
                inst.stock = stock;
                for (size_t optionIndex : optionIndexes) {
                    CarPartOption &option = parts.options[optionIndex];
                    if (upgradeIds.empty()
                        || std::find(upgradeIds.begin(), upgradeIds.end(), option.id)
                            != upgradeIds.end()) {
                        option.modelPaths.push_back(inst.path);
                    }
                }
                parts.instances.push_back(std::move(inst));
            }
        }
    }

    return parts;
}

QString partKey(const PartInstance &part) {
    QString path = part.path.toLower();
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    QString key = path + QLatin1Char('|') + part.boneName.toLower()
        + QLatin1Char('|') + QString::number(part.boneId)
        + QLatin1Char('|') + QString::number(part.partType)
        + QLatin1Char('|') + QString::number(part.drawGroups);
    for (float value : part.transform.m) {
        key += QLatin1Char('|') + QString::number(value, 'g', 9);
    }
    for (const PartInstance::MaterialBinding &binding : part.materialBindings) {
        key += QLatin1Char('|') + binding.name.toLower()
            + QLatin1Char('=') + QString::number(binding.hash, 16);
    }
    for (const PartInstance::MaterialOverride &override : part.materialOverrides) {
        key += QLatin1Char('|') + override.name.toLower() + QLatin1Char('=')
            + QString::fromLatin1(QCryptographicHash::hash(override.data, QCryptographicHash::Sha256).toHex());
    }
    return key;
}

std::vector<PartInstance> mergePartInstances(std::vector<PartInstance> instances) {
    QHash<QString, size_t> indexes;
    std::vector<PartInstance> merged;
    merged.reserve(instances.size());
    for (PartInstance &part : instances) {
        const QString key = partKey(part);
        const auto existing = indexes.constFind(key);
        if (existing == indexes.cend()) {
            indexes.insert(key, merged.size());
            merged.push_back(std::move(part));
            continue;
        }
        PartInstance &target = merged[*existing];
        target.stock |= part.stock;
        if (part.optionIds.empty()) {
            target.optionIds.clear();
        } else if (!target.optionIds.empty()) {
            for (int id : part.optionIds) {
                if (std::find(target.optionIds.cbegin(), target.optionIds.cend(), id) == target.optionIds.cend()) {
                    target.optionIds.push_back(id);
                }
            }
        }
    }

    return merged;
}

QHash<QString, std::shared_ptr<ModelMaterial>> decodePartMaterialOverrides(const PartInstance &part) {
    QHash<QString, std::shared_ptr<ModelMaterial>> overrides;
    for (const auto &entry : part.materialOverrides) {
        try {
            if (auto material = decodeMaterialBundle(entry.data)) {
                material->name = entry.name;
                material->overriddenByScene = true;
                overrides.insert(entry.name.toLower(), std::move(material));
            }
        } catch (const std::exception &) {
        }
    }

    return overrides;
}

void applyPartMaterialOverride(CarMesh &mesh, const QHash<QString, std::shared_ptr<ModelMaterial>> &overrides) {
    const auto material = overrides.value(mesh.materialName.toLower());
    if (!material) return;
    if (mesh.material && (material->resourcePath.isEmpty()
        || mesh.material->resourcePath.compare(material->resourcePath, Qt::CaseInsensitive) == 0)) {
        mesh.material = mergeModelMaterialDefaults(*mesh.material, *material);
    } else {
        mesh.material = material;
    }
}

QString materialToken(QString value) {
    value.replace('\\', '/');
    value = value.mid(value.lastIndexOf('/') + 1).toLower();
    const int pipe = value.indexOf('|');
    if (pipe >= 0) {
        value.truncate(pipe);
    }
    if (value.endsWith(QStringLiteral(".materialbin"))) {
        value.chop(12);
    }
    return value;
}

quint64 materialBindingHash(const PartInstance &part, const CarMesh &mesh) {
    const auto exact = std::find_if(part.materialBindings.cbegin(), part.materialBindings.cend(),
        [&](const auto &binding) { return binding.name.compare(mesh.materialName, Qt::CaseInsensitive) == 0; });
    if (!mesh.materialName.isEmpty() && exact != part.materialBindings.cend()) return exact->hash;

    QStringList candidates;
    candidates.push_back(materialToken(mesh.materialName));
    if (mesh.material) {
        candidates.push_back(materialToken(mesh.material->name));
        candidates.push_back(materialToken(mesh.material->resourcePath));
    }
    for (const PartInstance::MaterialBinding &binding : part.materialBindings) {
        const QString key = materialToken(binding.name);
        for (const QString &candidate : candidates) {
            if (!key.isEmpty() && key == candidate) {
                return binding.hash;
            }
        }
    }
    for (const PartInstance::MaterialBinding &binding : part.materialBindings) {
        const QString key = materialToken(binding.name);
        for (const QString &candidate : candidates) {
            if (key.size() >= 6 && candidate.size() >= 6
                && (key.contains(candidate) || candidate.contains(key))) {
                return binding.hash;
            }
        }
    }
    return 0;
}

bool isWheelModelPath(QString path) {
    path.replace('\\', '/');
    return path.contains(QStringLiteral("/wheels/"), Qt::CaseInsensitive);
}

// Corner parts — wheel, rotor, caliper, suspension arm — name the bone of the corner they belong
// to, so the suffix says which one and which side without relying on the placement itself.
enum Corner { kCornerLF, kCornerRF, kCornerLR, kCornerRR, kCornerCount };

int cornerFromBoneName(const QString &boneName) {
    static const QLatin1String suffixes[kCornerCount] = {
        QLatin1String("LF"), QLatin1String("RF"), QLatin1String("LR"), QLatin1String("RR")};
    for (int corner = 0; corner < kCornerCount; ++corner) {
        if (boneName.endsWith(suffixes[corner], Qt::CaseInsensitive)) {
            return corner;
        }
    }
    return -1;
}

bool isFrontCorner(int corner) {
    return corner == kCornerLF || corner == kCornerRF;
}

bool isLeftCorner(int corner) {
    return corner == kCornerLF || corner == kCornerLR;
}

bool isBrakeRotorPath(QString path) {
    path.replace('\\', '/');
    return path.contains(QStringLiteral("/rotors/"), Qt::CaseInsensitive);
}

// The rotor and its caliper ride on the hub, so they follow the rim rather than the pose the
// carbin authored them against.
bool isHubMountedPath(QString path) {
    path.replace('\\', '/');
    return path.contains(QStringLiteral("/rotors/"), Qt::CaseInsensitive)
        || path.contains(QStringLiteral("/calipers/"), Qt::CaseInsensitive);
}

// Car-space X span of a model, taken from the bundle's own bounding box so the caller does not
// have to decode geometry to find where a part reaches.
bool modelSpanX(const ModelBundle &bundle, const ModelMat4 &instance, float &minX, float &maxX) {
    for (const BundleBlobRecord *blob : bundle.blobsWithTag(bundle_tags::Model)) {
        if (!blob->bbox) {
            continue;
        }
        const std::array<float, 6> &box = *blob->bbox;
        minX = std::numeric_limits<float>::max();
        maxX = std::numeric_limits<float>::lowest();
        for (int corner = 0; corner < 8; ++corner) {
            const ModelVec3 point{(corner & 1) ? box[3] : box[0],
                                  (corner & 2) ? box[4] : box[1],
                                  (corner & 4) ? box[5] : box[2]};
            const float x = instance.transformPoint(point).x;
            minX = std::min(minX, x);
            maxX = std::max(maxX, x);
        }
        return true;
    }
    return false;
}

// Stand-ins the game draws instead of the wheel itself: the blur slots hold the full-radius discs
// it swaps in for a spinning wheel, and the black slot a shell laid over the barrel to read as
// unlit depth. Both sit on top of the geometry they stand for, so a static render wants neither.
bool isWheelStandInSlot(const QString &materialName) {
    return materialName.startsWith(QStringLiteral("blur"), Qt::CaseInsensitive)
        || materialName.compare(QStringLiteral("black"), Qt::CaseInsensitive) == 0;
}

// The model's axial X runs from the outboard face at 0 to the inboard rim edge at 1, and the
// plane the part transform positions is the wheel's mid-width, so X maps onto the axle directly.
void bakeWheelTransform(CarMesh &mesh, const AxleSizing &axle) {
    const float radialScale = wheelRadialScale(axle);
    const float widthScale = tireWidthMetres(axle);
    for (ModelVec3 &position : mesh.positions) {
        position = mesh.boneTransform.transformPoint(
            {(position.x - 0.5f) * widthScale,
             position.y * radialScale,
             position.z * radialScale});
    }
    for (ModelVec3 &normal : mesh.normals) {
        normal = mesh.boneTransform.transformVector(
            {normal.x / widthScale,
             normal.y / radialScale,
             normal.z / radialScale});
        const float length = std::sqrt(normal.x * normal.x + normal.y * normal.y + normal.z * normal.z);
        if (length > 0.000001f) {
            normal.x /= length;
            normal.y /= length;
            normal.z /= length;
        }
    }
    for (auto &channel : mesh.tangentChannels) {
        for (auto &tangent : channel) {
            const auto direction = mesh.boneTransform.transformVector(
                {tangent.x * widthScale, tangent.y * radialScale, tangent.z * radialScale});
            const float length = std::sqrt(direction.x * direction.x + direction.y * direction.y + direction.z * direction.z);
            if (length > 0.000001f) {
                tangent.x = direction.x / length;
                tangent.y = direction.y / length;
                tangent.z = direction.z / length;
            }
        }
    }
    mesh.boneTransform = ModelMat4{};
}

int wheelPaintChannel(const QString &materialName) {
    const QString name = materialToken(materialName);
    if (name == QStringLiteral("rim")) return 0;
    if (name == QStringLiteral("rim2")) return 1;
    if (name == QStringLiteral("inner_rim")) return 2;
    if (name == QStringLiteral("hub")) return 3;
    if (name == QStringLiteral("lug")) return 4;
    return -1;
}

bool frontWheel(const PartInstance &part, const CarMesh &mesh) {
    const QString identity = part.boneName.toLower() + QLatin1Char('|') + mesh.name.toLower();
    if (identity.contains(QStringLiteral("wheellf"))
        || identity.contains(QStringLiteral("wheelrf"))) {
        return true;
    }
    if (identity.contains(QStringLiteral("wheellr"))
        || identity.contains(QStringLiteral("wheelrr"))) {
        return false;
    }
    if (mesh.positions.empty()) {
        return false;
    }
    double z = 0.0;
    for (const ModelVec3 &position : mesh.positions) {
        z += position.z;
    }
    return z / static_cast<double>(mesh.positions.size()) >= 0.0;
}

quint64 wheelPaintHash(bool front, const CarMesh &mesh) {
    const int channel = wheelPaintChannel(mesh.materialName);
    if (channel >= 0) {
        return front
            ? material_hashes::binding::kFrontWheelPaint[channel]
            : material_hashes::binding::kRearWheelPaint[channel];
    }
    const QString name = materialToken(mesh.materialName);
    if (name == QStringLiteral("rim3")) return material_hashes::binding::kRims3;
    if (name == QStringLiteral("lip")) return material_hashes::binding::kRimsLip;
    if (name == QStringLiteral("detail")) return material_hashes::binding::kWheel1;
    if (name == QStringLiteral("detail2")) return material_hashes::binding::kWheel2;
    return 0;
}

std::vector<CarLocator> loadCarLocators(const QString &path) {
    if (path.isEmpty()) return {};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    const QString text = QString::fromUtf8(file.readAll());
    const QRegularExpression locatorExpression(
        QStringLiteral(R"(<Locator\b[^>]*>([\s\S]*?)</Locator>)"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpression nameExpression(
        QStringLiteral(R"re(<Name\s+value="([^"]+)")re"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpression transformExpression(
        QStringLiteral(R"(<SceneTransform\s+([^>]*)/>)"),
        QRegularExpression::CaseInsensitiveOption);

    std::vector<CarLocator> locators;
    QRegularExpressionMatchIterator it = locatorExpression.globalMatch(text);
    while (it.hasNext()) {
        const QString block = it.next().captured(1);
        const QRegularExpressionMatch nameMatch = nameExpression.match(block);
        const QRegularExpressionMatch transformMatch = transformExpression.match(block);
        if (!nameMatch.hasMatch() || !transformMatch.hasMatch()) {
            continue;
        }
        const QString attributes = transformMatch.captured(1);
        const auto component = [&](const char *name, bool &ok) {
            const QRegularExpression expression(
                QStringLiteral(R"re(value\._%1="([^"]+)")re").arg(QLatin1String(name)));
            const QRegularExpressionMatch match = expression.match(attributes);
            if (!match.hasMatch()) {
                ok = false;
                return 0.0f;
            }
            bool parsed = false;
            const float value = match.captured(1).toFloat(&parsed);
            ok = ok && parsed;
            return value;
        };
        bool ok = true;
        CarLocator locator;
        locator.name = nameMatch.captured(1);
        locator.position.x = component("41", ok);
        locator.position.y = component("42", ok);
        locator.position.z = component("43", ok);
        if (ok) {
            locators.push_back(std::move(locator));
        }
    }
    return locators;
}

// A part whose transform carries no translation is placed entirely by the bone it names, which
// belongs to the car skeleton rather than the part's own bundle.
bool placedByBoneAlone(const PartInstance &part) {
    const ModelMat4 &t = part.transform;
    return !part.boneName.isEmpty()
        && part.boneName.compare(QStringLiteral("<root>"), Qt::CaseInsensitive) != 0
        && std::abs(t.m[12]) < 0.000001f
        && std::abs(t.m[13]) < 0.000001f
        && std::abs(t.m[14]) < 0.000001f;
}

std::vector<SkeletonBone> loadCarSkeleton(const QString &skeletonPath) {
    QFile file(skeletonPath);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    try {
        return loadSkeletonBones(parseModelBundle(file.readAll()));
    } catch (const std::exception &) {
        return {};
    }
}

const SkeletonBone *findBone(const std::vector<SkeletonBone> &bones, const QString &name, qint16 id) {
    if (!name.isEmpty()) {
        for (const SkeletonBone &bone : bones) {
            if (bone.name.compare(name, Qt::CaseInsensitive) == 0) {
                return &bone;
            }
        }
        // A bone name was requested but this part's local model-bundle skeleton doesn't contain
        // it: the numeric boneId indexes the *global* car skeleton, not this local one, so
        // bones[id] here would attach the part to an unrelated local bone and misplace it (e.g.
        // Ultima's spindleLF -> local root_boneTrunk flings the wheel/brake into the air). The
        // part transform already carries the correct world placement, so fall back to no bone.
        return nullptr;
    }
    if (id >= 0 && id < static_cast<qint16>(bones.size())) {
        return &bones[id];
    }
    return nullptr;
}

struct CornerPlacement {
    ModelVec3 authored;
    ModelVec3 centre;
    const SkeletonBone *wheelBone = nullptr;
    bool known = false;
};

void alignWheelbaseOrigin(const std::vector<CarLocator> &locators,
                          std::array<CornerPlacement, kCornerCount> &placements) {
    constexpr float kMinOriginOffset = 0.075f;
    constexpr float kMaxOffsetSpread = 0.025f;
    constexpr std::array<QLatin1String, kCornerCount> kWheelLocators = {
        QLatin1String("carLocator_wheelLF"), QLatin1String("carLocator_wheelRF"),
        QLatin1String("carLocator_wheelLR"), QLatin1String("carLocator_wheelRR")};

    std::array<float, kCornerCount> depths;
    std::array<float, kCornerCount> offsets;
    for (int corner = 0; corner < kCornerCount; ++corner) {
        if (!placements[corner].known || !std::isfinite(placements[corner].authored.z)) return;
        const auto locator = std::find_if(locators.cbegin(), locators.cend(), [&](const CarLocator &entry) {
            return entry.name.compare(kWheelLocators[corner], Qt::CaseInsensitive) == 0;
        });
        if (locator == locators.cend() || !std::isfinite(locator->position.z)) return;
        depths[corner] = locator->position.z;
        offsets[corner] = depths[corner] - placements[corner].authored.z;
    }

    // A shared offset signals that the body and wheel assemblies use different origins.
    const auto [minOffset, maxOffset] = std::minmax_element(offsets.cbegin(), offsets.cend());
    const bool substantialOffset = *minOffset >= kMinOriginOffset || *maxOffset <= -kMinOriginOffset;
    if (!substantialOffset || *maxOffset - *minOffset > kMaxOffsetSpread) return;

    for (int corner = 0; corner < kCornerCount; ++corner) {
        placements[corner].centre.z = depths[corner];
    }
}

ModelMat4 resolvePartPlacement(const PartInstance &part, const ModelBundle &bundle,
                              const std::vector<SkeletonBone> &carSkeleton, const CornerPlacement *corner) {
    const auto partSkeleton = loadSkeletonBones(bundle);
    const bool boneOnly = placedByBoneAlone(part);
    ModelMat4 instance = part.transform;

    if (const auto *bone = findBone(partSkeleton, part.boneName, part.boneId)) {
        instance = matMul(instance, bone->world);
    } else if (boneOnly) {
        if (const auto *bone = findBone(carSkeleton, part.boneName, -1)) instance = bone->world;
    } else if (corner && corner->wheelBone && isHubMountedPath(part.path)) {
        if (const auto *bone = findBone(carSkeleton, part.boneName, -1)) {
            const auto &wheel = corner->wheelBone->world;
            const auto &authored = corner->authored;
            ModelMat4 attached = matMul(instance, bone->world);
            attached.m[12] += authored.x - wheel.m[12];
            attached.m[13] += authored.y - wheel.m[13];
            attached.m[14] += authored.z - wheel.m[14];
            const auto distanceToWheel = [&authored](const ModelMat4 &transform) {
                const float x = transform.m[12] - authored.x;
                const float y = transform.m[13] - authored.y;
                const float z = transform.m[14] - authored.z;

                return x * x + y * y + z * z;
            };
            if (distanceToWheel(attached) < distanceToWheel(instance)) instance = attached;
        }
    }
    if (corner) {
        const auto &centre = corner->centre;
        if (boneOnly) {
            instance.m[12] = centre.x;
            instance.m[13] = centre.y;
            instance.m[14] = centre.z;
        } else {
            instance.m[12] += centre.x - corner->authored.x;
            instance.m[13] += centre.y - corner->authored.y;
            instance.m[14] += centre.z - corner->authored.z;
        }
    }

    return instance;
}

bool isParkedRoofMesh(const CarMesh &mesh) {
    constexpr float kParkedRoofHeight = -5.0f;
    const auto &transform = mesh.boneTransform;
    if (transform.m[13] >= kParkedRoofHeight) return false;
    QString path = mesh.sourceModelPath;
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));

    return path.contains(QStringLiteral("/roof/"), Qt::CaseInsensitive)
        && std::all_of(mesh.positions.cbegin(), mesh.positions.cend(), [&](const ModelVec3 &point) {
            return transform.transformPoint(point).y < kParkedRoofHeight;
        });
}

} // namespace

CarModel loadCarBin(const QString &path, QString *error, const WheelSizing &wheels) {
    const CarAssetIndex assets(QFileInfo(path).absolutePath());
    return loadCarBin(path, assets, error, wheels);
}

CarModel loadCarBin(const QString &path, const CarAssetIndex &assets, QString *error,
                    const WheelSizing &wheels, const QString &resourceSource) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) {
            *error = QStringLiteral("cannot open %1").arg(path);
        }
        return {};
    }
    const QByteArray bytes = file.readAll();
    file.close();
    if (isXbox360CarBin(bytes)) {
        return loadXbox360Car(bytes, path, assets, wheels, resourceSource.isEmpty() ? path : resourceSource, error);
    }

    QString mediaName;
    QString skeletonPath;
    SceneParts parts;
    try {
        parts = readScene(bytes, mediaName, skeletonPath);
    } catch (const std::exception &ex) {
        if (error) {
            *error = QString::fromUtf8(ex.what());
        }
        return {};
    }

    const QString carbinDir = QFileInfo(path).absolutePath();
    const std::vector<SkeletonBone> carSkeleton =
        loadCarSkeleton(assets.resolve(skeletonPath, carbinDir));
    const std::vector<PartInstance> instances = mergePartInstances(std::move(parts.instances));

    CarModel car;
    car.sourcePath = path;
    car.mediaName = mediaName;
    car.partOptions = std::move(parts.options);
    car.locators = loadCarLocators(assets.resolve(QStringLiteral("Locators.xml"), carbinDir));
    ModelBounds bounds;
    int loaded = 0;
    int modelInstanceId = 0;

    // Every part of a corner moves with its wheel, so the whole assembly stays together.
    std::array<CornerPlacement, kCornerCount> cornerPlacements;
    for (const PartInstance &part : instances) {
        const int corner = cornerFromBoneName(part.boneName);
        if (corner < 0 || cornerPlacements[corner].known || !isWheelModelPath(part.path)) {
            continue;
        }
        const AxleSizing &axle = isFrontCorner(corner) ? wheels.front : wheels.rear;
        const float side = isLeftCorner(corner) ? -1.0f : 1.0f;
        CornerPlacement &placement = cornerPlacements[corner];
        placement.authored = {part.transform.m[12], part.transform.m[13], part.transform.m[14]};
        placement.centre = {side * wheelCentreOffsetMetres(axle),
                            wheelCentreHeightMetres(axle),
                            placement.authored.z};
        placement.wheelBone = findBone(carSkeleton, part.boneName, -1);
        placement.known = true;
    }
    alignWheelbaseOrigin(car.locators, cornerPlacements);

    // The rotor's outer face is the wheel's mounting plane, so it is seated on the rim's centre
    // and the rest of the corner hangs off it: the caliper rides along, and the suspension arm
    // reaches the rotor's inboard face.
    std::array<float, kCornerCount> hubShiftX{};
    std::array<float, kCornerCount> hubFaceX{};
    std::array<bool, kCornerCount> hubFaceKnown{};
    for (const PartInstance &part : instances) {
        const int corner = cornerFromBoneName(part.boneName);
        if (corner < 0 || hubFaceKnown[corner] || !isBrakeRotorPath(part.path)
            || !cornerPlacements[corner].known) {
            continue;
        }
        QFile rotorFile(assets.resolve(part.path, carbinDir));
        if (!rotorFile.open(QIODevice::ReadOnly)) {
            continue;
        }
        const CornerPlacement &placement = cornerPlacements[corner];
        float minX = 0.0f;
        float maxX = 0.0f;
        try {
            const auto bundle = parseModelBundle(rotorFile.readAll());
            const auto instance = resolvePartPlacement(part, bundle, carSkeleton, &placement);
            if (modelSpanX(bundle, instance, minX, maxX)) {
                const bool left = isLeftCorner(corner);
                hubShiftX[corner] = placement.centre.x - (left ? minX : maxX);
                hubFaceX[corner] = (left ? maxX : minX) + hubShiftX[corner];
                hubFaceKnown[corner] = true;
            }
        } catch (const std::exception &) {
        }
    }

    QSet<QString> unresolvedPaths;
    QSet<QString> loadedPartPaths;
    for (const PartInstance &part : instances) {
        const int currentInstanceId = modelInstanceId++;
        const bool stock = part.stock;
        const QString modelPath = assets.resolve(part.path, carbinDir);
        if (modelPath.isEmpty()) {
            if (!part.path.isEmpty()) unresolvedPaths.insert(part.path);
            continue;
        }
        QFile modelFile(modelPath);
        if (!modelFile.open(QIODevice::ReadOnly)) {
            unresolvedPaths.insert(part.path);
            continue;
        }
        ModelBundle bundle;
        try {
            bundle = parseModelBundle(modelFile.readAll());
        } catch (const std::exception &) {
            unresolvedPaths.insert(part.path);
            continue;
        }
        CarModel model = decodeModel(bundle);
        const bool hasAdditionalMeshes = std::any_of(
            model.additionalLodMeshes.cbegin(), model.additionalLodMeshes.cend(),
            [](const std::vector<CarMesh> &meshes) { return !meshes.empty(); });
        if (model.meshes.empty() && !hasAdditionalMeshes) {
            continue;
        }
        loadedPartPaths.insert(part.path);

        const bool boneOnly = placedByBoneAlone(part);
        const int corner = cornerFromBoneName(part.boneName);
        const auto *placement = corner >= 0 && cornerPlacements[corner].known ? &cornerPlacements[corner] : nullptr;
        ModelMat4 instance = resolvePartPlacement(part, bundle, carSkeleton, placement);
        if (corner >= 0 && hubFaceKnown[corner] && isHubMountedPath(part.path)) {
            instance.m[12] += hubShiftX[corner];
        }
        if (corner >= 0 && boneOnly && hubFaceKnown[corner]) {
            float minX = 0.0f;
            float maxX = 0.0f;
            if (modelSpanX(bundle, instance, minX, maxX)) {
                const float reach = hubFaceX[corner] - (isLeftCorner(corner) ? minX : maxX);
                // A part that would have to travel this far to reach the hub spans more than one
                // corner — a beam axle rather than an arm — and belongs where the corner put it.
                if (std::abs(reach) <= kMaxHubReach) {
                    instance.m[12] += reach;
                }
            }
        }

        if (stock && corner >= 0 && isWheelModelPath(part.path)
            && std::none_of(car.wheelMounts.cbegin(), car.wheelMounts.cend(), [corner](const auto &mount) {
                return mount.front == isFrontCorner(corner) && mount.left == isLeftCorner(corner);
            })) {
            car.wheelMounts.push_back({instance, currentInstanceId, isFrontCorner(corner), isLeftCorner(corner)});
        }

        const auto materialOverrides = decodePartMaterialOverrides(part);
        QHash<qint16, std::shared_ptr<ModelMaterial>> overriddenMaterials;
        const auto prepareMesh = [&](CarMesh &mesh) {
            if (isWheelModelPath(part.path) && isWheelStandInSlot(mesh.materialName)) {
                return false;
            }
            mesh.sourceModelPath = part.path;
            mesh.boneTransform = matMul(mesh.boneTransform, instance);
            if (isParkedRoofMesh(mesh)) return false;
            mesh.carPartType = part.partType;
            mesh.modelInstanceId = currentInstanceId;
            mesh.drawGroups = part.drawGroups;
            mesh.stockPart = stock;
            mesh.partOptionIds = part.optionIds;
            mesh.paintMaterialHash = materialBindingHash(part, mesh);
            if (!materialOverrides.isEmpty()) {
                const auto cached = overriddenMaterials.constFind(mesh.materialId);
                if (cached != overriddenMaterials.cend()) {
                    mesh.material = *cached;
                } else {
                    applyPartMaterialOverride(mesh, materialOverrides);
                    overriddenMaterials.insert(mesh.materialId, mesh.material);
                }
            }
            if (isWheelModelPath(part.path)) {
                const bool front = corner >= 0 ? isFrontCorner(corner) : frontWheel(part, mesh);
                bakeWheelTransform(mesh, front ? wheels.front : wheels.rear);
                if (mesh.paintMaterialHash == 0) {
                    mesh.paintMaterialHash = wheelPaintHash(front, mesh);
                }
            }

            return true;
        };
        std::vector<CarMesh> &targetBase = stock ? car.meshes : car.variantMeshes;
        std::vector<std::vector<CarMesh>> &targetLods = stock
            ? car.additionalLodMeshes
            : car.additionalVariantLodMeshes;
        while (targetLods.size() < model.additionalLodMeshes.size()) {
            targetLods.push_back(targetLods.empty() ? targetBase : targetLods.back());
        }
        std::vector<std::vector<CarMesh>> partLodMeshes(
            1 + model.additionalLodMeshes.size());
        for (CarMesh &mesh : model.meshes) {
            if (!prepareMesh(mesh)) {
                continue;
            }
            if (stock) {
                bounds.include(mesh);
            }
            targetBase.push_back(mesh);
            partLodMeshes[0].push_back(mesh);
            car.liveryProjectionMeshes.push_back(std::move(mesh));
        }
        for (size_t lodIndex = 0;
             lodIndex < model.additionalLodMeshes.size();
             ++lodIndex) {
            for (CarMesh &mesh : model.additionalLodMeshes[lodIndex]) {
                if (prepareMesh(mesh)) {
                    partLodMeshes[lodIndex + 1].push_back(std::move(mesh));
                }
            }
        }
        for (size_t lodIndex = 1; lodIndex < partLodMeshes.size(); ++lodIndex) {
            if (partLodMeshes[lodIndex].empty()) {
                partLodMeshes[lodIndex] = partLodMeshes[lodIndex - 1];
            }
        }
        for (size_t lodIndex = 0; lodIndex < targetLods.size(); ++lodIndex) {
            const std::vector<CarMesh> &partMeshes = partLodMeshes[
                std::min(lodIndex + 1, partLodMeshes.size() - 1)];
            targetLods[lodIndex].insert(
                targetLods[lodIndex].end(), partMeshes.begin(), partMeshes.end());
        }
        if (stock) {
            ++loaded;
        }
    }

    if (car.meshes.empty()) {
        if (error) {
            *error = loaded == 0
                ? QStringLiteral("carbin: no referenced modelbins found next to %1").arg(QFileInfo(path).fileName())
                : QStringLiteral("carbin: referenced models decoded to zero meshes");
        }
        return {};
    }
    car.boundsMin = bounds.minimum;
    car.boundsMax = bounds.maximum;
    std::erase_if(car.partOptions, [&loadedPartPaths](const CarPartOption &option) {
        return !option.stock && !option.modelPaths.isEmpty()
            && std::none_of(option.modelPaths.cbegin(), option.modelPaths.cend(), [&loadedPartPaths](const QString &path) {
                return loadedPartPaths.contains(path);
            });
    });
    car.unresolvedModelPaths = unresolvedPaths.values();
    car.unresolvedModelPaths.sort(Qt::CaseInsensitive);
    return car;
}

void appendCarRim(CarModel &car, const CarModel &rim, const CarWheelMount &mount,
                  const AxleSizing &sizing) {
    for (const CarMesh &source : rim.meshes) {
        if (isWheelStandInSlot(source.materialName)) continue;
        CarMesh mesh = source;
        mesh.boneTransform = matMul(mesh.boneTransform, mount.transform);
        mesh.modelInstanceId = mount.instanceId;
        mesh.stockPart = true;
        mesh.paintMaterialHash = wheelPaintHash(mount.front, mesh);
        bakeWheelTransform(mesh, sizing);
        car.meshes.push_back(std::move(mesh));
    }
}

void appendApproximateTires(
    CarModel &car, const CarModel &leftTemplate, const CarModel &rightTemplate,
    const WheelSizing &wheels) {
    constexpr float kFlangeRadiusFraction = 0.95f;
    constexpr float kOutboardFlangePercentile = 0.9f;
    struct MountBounds {
        ModelBounds extents;
        std::vector<ModelVec3> positions;
    };

    std::map<int, MountBounds> mounts;
    for (const CarMesh &mesh : car.meshes) {
        if (mesh.modelInstanceId < 0 || mesh.isTire()
            || (!isWheelModelPath(mesh.sourceModelPath)
                && !mesh.name.startsWith(QStringLiteral("wheel_"), Qt::CaseInsensitive))) {
            continue;
        }
        MountBounds &bounds = mounts[mesh.modelInstanceId];
        for (const ModelVec3 &position : mesh.positions) {
            const ModelVec3 point = mesh.boneTransform.transformPoint(position);
            bounds.extents.include(point);
            bounds.positions.push_back(point);
        }
    }

    struct TemplateBounds {
        float minX = std::numeric_limits<float>::max();
        float maxX = std::numeric_limits<float>::lowest();
        float beadRadius = std::numeric_limits<float>::max();
        float radius = 0.0f;
    };
    const auto templateBounds = [](const CarModel &source) {
        TemplateBounds bounds;
        for (const CarMesh &mesh : source.meshes) {
            for (const ModelVec3 &position : mesh.positions) {
                const ModelVec3 p = mesh.boneTransform.transformPoint(position);
                const float radius = std::hypot(p.y, p.z);
                bounds.minX = std::min(bounds.minX, p.x);
                bounds.maxX = std::max(bounds.maxX, p.x);
                bounds.beadRadius = std::min(bounds.beadRadius, radius);
                bounds.radius = std::max(bounds.radius, radius);
            }
        }
        return bounds;
    };
    const TemplateBounds leftBounds = templateBounds(leftTemplate);
    const TemplateBounds rightBounds = templateBounds(rightTemplate);

    for (const auto &[sourceInstanceId, bounds] : mounts) {
        const ModelVec3 &minimum = bounds.extents.minimum;
        const ModelVec3 &maximum = bounds.extents.maximum;

        if (minimum.x > maximum.x) {
            continue;
        }
        const auto mount = std::find_if(car.wheelMounts.cbegin(), car.wheelMounts.cend(),
            [sourceInstanceId](const CarWheelMount &wheel) { return wheel.instanceId == sourceInstanceId; });
        const float centerY = (minimum.y + maximum.y) * 0.5f;
        const float centerZ = (minimum.z + maximum.z) * 0.5f;
        const bool left = mount == car.wheelMounts.cend() ? minimum.x + maximum.x < 0.0f : mount->left;
        const bool front = mount == car.wheelMounts.cend() ? centerZ >= 0.0f : mount->front;
        const AxleSizing &axle = front ? wheels.front : wheels.rear;
        const float side = left ? -1.0f : 1.0f;
        const float mountRadius = std::max(maximum.y - minimum.y, maximum.z - minimum.z) * 0.5f;
        const float tireWidth = tireWidthMetres(axle);
        const float tireRadius = tireRadiusMetres(axle);
        std::vector<float> lipSamples;
        lipSamples.reserve(bounds.positions.size());
        for (const ModelVec3 &position : bounds.positions) {
            const float radius = std::hypot(position.y - centerY, position.z - centerZ);
            if (radius >= mountRadius * kFlangeRadiusFraction) {
                lipSamples.push_back(side * position.x);
            }
        }
        std::sort(lipSamples.begin(), lipSamples.end());
        const float rimOuterX = lipSamples.empty()
            ? (side > 0.0f ? maximum.x : minimum.x)
            : side * lipSamples[static_cast<size_t>(
                  kOutboardFlangePercentile * static_cast<float>(lipSamples.size() - 1))];
        const float centerX = rimOuterX - side * tireWidth * 0.5f;
        const CarModel &source = side < 0.0f ? leftTemplate : rightTemplate;
        const TemplateBounds &sourceBounds = side < 0.0f ? leftBounds : rightBounds;
        const float sourceWidth = sourceBounds.maxX - sourceBounds.minX;
        if (mountRadius <= 0.0f || sourceWidth <= 0.0f || sourceBounds.radius <= 0.0f) {
            continue;
        }
        const float sourceCenterX = (sourceBounds.minX + sourceBounds.maxX) * 0.5f;
        const float sidewallSpan = sourceBounds.radius - sourceBounds.beadRadius;
        const float axialScale = tireWidth / sourceWidth;
        // The bead sits just clear of the rim in the shipped models; scaling it by the rim's own
        // factor keeps that gap, where seating it flat on the rim radius makes the two surfaces
        // coincide and fight.
        const float fittedBeadRadius = sourceBounds.beadRadius * mountRadius / kCanonRimRadial;
        const float beadSeatRadius = fittedBeadRadius < tireRadius ? fittedBeadRadius
            : sourceBounds.beadRadius * wheelRadialScale(axle);
        if (tireRadius <= beadSeatRadius) continue;
        // The template's own bead-to-tread proportion only matches the axle's at one aspect
        // ratio, so the sidewall is stretched to reach the tyre radius rather than scaled whole.
        const float sidewallScale = sidewallSpan > 0.000001f
            ? (tireRadius - beadSeatRadius) / sidewallSpan
            : tireRadius / sourceBounds.radius;
        for (const CarMesh &sourceMesh : source.meshes) {
            CarMesh mesh = sourceMesh;
            mesh.carPartType = 8;
            mesh.modelInstanceId = sourceInstanceId;
            mesh.stockPart = true;
            mesh.paintMaterialHash = 0;
            mesh.boneTransform = ModelMat4{};
            mesh.tangentChannels.clear();
            if (side > 0.0f) {
                for (size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
                    std::swap(mesh.indices[i + 1], mesh.indices[i + 2]);
                }
            }

            for (size_t i = 0; i < mesh.positions.size(); ++i) {
                const ModelVec3 p = sourceMesh.boneTransform.transformPoint(sourceMesh.positions[i]);
                const float sourceRadius = std::hypot(p.y, p.z);
                const float hoopScale = sourceRadius > 0.000001f
                    ? (beadSeatRadius + (sourceRadius - sourceBounds.beadRadius) * sidewallScale)
                        / sourceRadius
                    : 1.0f;

                mesh.positions[i] = {
                    centerX - side * (p.x - sourceCenterX) * axialScale,
                    centerY + p.y * hoopScale,
                    centerZ + p.z * hoopScale,
                };
                const ModelVec3 &position = mesh.positions[i];
                car.boundsMin.x = std::min(car.boundsMin.x, position.x);
                car.boundsMin.y = std::min(car.boundsMin.y, position.y);
                car.boundsMin.z = std::min(car.boundsMin.z, position.z);
                car.boundsMax.x = std::max(car.boundsMax.x, position.x);
                car.boundsMax.y = std::max(car.boundsMax.y, position.y);
                car.boundsMax.z = std::max(car.boundsMax.z, position.z);

                if (i >= mesh.normals.size() || sourceRadius <= 0.000001f) {
                    continue;
                }
                const ModelVec3 n = sourceMesh.boneTransform.transformVector(sourceMesh.normals[i]);
                const float radialY = p.y / sourceRadius;
                const float radialZ = p.z / sourceRadius;
                const float alongRadius = (n.y * radialY + n.z * radialZ) / sidewallScale;
                const float aroundRim = (n.y * -radialZ + n.z * radialY) / hoopScale;
                ModelVec3 normal{n.x / (-side * axialScale),
                                 alongRadius * radialY + aroundRim * -radialZ,
                                 alongRadius * radialZ + aroundRim * radialY};
                const float length = std::sqrt(
                    normal.x * normal.x + normal.y * normal.y + normal.z * normal.z);
                if (length > 0.000001f) {
                    normal.x /= length;
                    normal.y /= length;
                    normal.z /= length;
                }
                mesh.normals[i] = normal;
            }
            car.meshes.push_back(std::move(mesh));
        }
    }
}

} // namespace fls
