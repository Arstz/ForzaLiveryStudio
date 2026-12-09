#include "shape_registry.h"

#include "matrix_math.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <array>

namespace {

struct ShapeRange {
    quint16 start;
    quint16 end;
    const char *prefix;
};

constexpr quint16 kLowerLetters1WireAlias = 2000;
constexpr quint16 kLowerLetters1Start = 2001;
constexpr quint16 kImpactLowercaseAWireAlias = 3000;
constexpr quint16 kImpactLowercaseA = 3001;
constexpr int kShapeFamilyStride = 100;
constexpr int kShapeFamilySize = 40;
constexpr quint16 kFirstLegacyCatalogueId = 30000;
constexpr quint16 kFirstRasterId = 32768;

struct CatalogueEntry {
    const char *code;
    const char *label;
};

constexpr std::array kCatalogues = {
    CatalogueEntry{"XboxOnePc", "Xbox One / PC"},
    CatalogueEntry{"FM2", "Forza Motorsport 2"},
    CatalogueEntry{"FM3", "Forza Motorsport 3"},
    CatalogueEntry{"FM4FH1", "Forza Motorsport 4 / Forza Horizon 1"},
    CatalogueEntry{"FH2", "Forza Horizon 2"},
};

struct CatalogueData {
    QHash<quint16, quint16> shapes;
    QHash<quint16, quint16> matches;
    QHash<quint16, QVector<quint16>> remaps;
    QHash<quint16, quint16> wireAliases;
};

struct ShapeCatalogues {
    std::array<CatalogueData, kCatalogues.size()> games;
    QHash<quint16, QRectF> bounds;
    QHash<quint16, quint16> nativeIds;
    QHash<quint16, quint16> aliases;
    QHash<quint16, QHash<quint16, fls::Matrix3>> remapTransforms;
};

int catalogueIndex(fls::ShapeCatalogue catalogue) {
    return std::clamp(static_cast<int>(catalogue), 0, static_cast<int>(kCatalogues.size()) - 1);
}

const ShapeCatalogues &catalogueData() {
    static const auto data = [] {
        const QString asset = QStringLiteral("assets/vector/shape_catalogues.json");
        QFile file;
        for (const QString &directory : {QCoreApplication::applicationDirPath(), QDir::currentPath()}) {
            file.setFileName(QDir(directory).filePath(asset));
            if (file.open(QIODevice::ReadOnly)) {
                break;
            }
        }
        ShapeCatalogues result;
        if (!file.isOpen()) {
            return result;
        }
        const auto root = QJsonDocument::fromJson(file.readAll()).object();
        const auto aliases = root.value(QStringLiteral("aliases")).toObject();
        for (auto it = aliases.constBegin(); it != aliases.constEnd(); ++it) {
            result.aliases.insert(it.key().toUShort(), static_cast<quint16>(it.value().toInt()));
        }
        const auto legacyNativeIds = root.value(QStringLiteral("legacyNativeIds")).toObject();
        for (auto it = legacyNativeIds.constBegin(); it != legacyNativeIds.constEnd(); ++it) {
            result.nativeIds.insert(it.key().toUShort(), static_cast<quint16>(it.value().toInt()));
        }
        for (int index = 0; index < static_cast<int>(kCatalogues.size()); ++index) {
            const auto object = root.value(QLatin1String(kCatalogues[index].code)).toObject();
            auto &catalogue = result.games[index];
            if (index == catalogueIndex(fls::ShapeCatalogue::Horizon2)) {
                catalogue = result.games[catalogueIndex(fls::ShapeCatalogue::XboxOnePc)];
            }
            const auto shapes = object.value(QStringLiteral("shapes")).toObject();
            const auto matches = object.value(QStringLiteral("matches")).toObject();
            for (auto it = shapes.constBegin(); it != shapes.constEnd(); ++it) {
                const quint16 wireId = it.key().toUShort();
                const quint16 native = fls::detail::canonicalShapeId(wireId);
                const auto editor = static_cast<quint16>(it.value().toInt());
                catalogue.shapes.insert(native, editor);
                if (wireId != native) {
                    catalogue.wireAliases.insert(native, wireId);
                }
                if (native != editor) {
                    result.nativeIds.insert(editor, native);
                }
            }
            for (auto it = matches.constBegin(); it != matches.constEnd(); ++it) {
                catalogue.matches.insert(it.key().toUShort(), static_cast<quint16>(it.value().toInt()));
            }
            const auto remaps = object.value(QStringLiteral("remaps")).toObject();
            for (auto it = remaps.constBegin(); it != remaps.constEnd(); ++it) {
                QVector<quint16> targets;
                for (const auto &value : it.value().toArray()) {
                    targets.append(static_cast<quint16>(value.toInt()));
                }
                catalogue.remaps.insert(it.key().toUShort(), std::move(targets));
            }
        }
        const auto remapTransforms = root.value(QStringLiteral("remapTransforms")).toObject();
        for (auto it = remapTransforms.constBegin(); it != remapTransforms.constEnd(); ++it) {
            const auto targets = it.value().toObject();
            auto &transforms = result.remapTransforms[it.key().toUShort()];
            for (auto target = targets.constBegin(); target != targets.constEnd(); ++target) {
                const auto values = target.value().toArray();
                if (values.size() == 6) {
                    transforms.insert(target.key().toUShort(), fls::affine(values.at(0).toDouble(), values.at(1).toDouble(),
                        values.at(2).toDouble(), values.at(3).toDouble(), values.at(4).toDouble(), values.at(5).toDouble()));
                }
            }
        }
        const auto bounds = root.value(QStringLiteral("bounds")).toObject();
        for (auto it = bounds.constBegin(); it != bounds.constEnd(); ++it) {
            const auto values = it.value().toArray();
            if (values.size() == 4) {
                result.bounds.insert(it.key().toUShort(), QRectF(values.at(0).toDouble(), values.at(1).toDouble(),
                    values.at(2).toDouble(), values.at(3).toDouble()));
            }
        }

        return result;
    }();

    return data;
}

// Native C_group and C_livery formats share these 40-shape families.
constexpr ShapeRange kShapeRanges[] = {
    {0x0065, 0x008c, "Primitives"},
    {0x00c9, 0x00f0, "Gradient_Shapes"},
    {0x012d, 0x0154, "Stripes"},
    {0x0191, 0x01b8, "Tears"},
    {0x01f5, 0x021c, "Racing_Icons"},
    {0x0259, 0x0280, "Flames"},
    {0x02bd, 0x02e4, "Paint_Splats"},
    {0x0321, 0x0348, "Tribal"},
    {0x0385, 0x03ac, "Nature"},
    {1201, 1240, "Convection_Lowercase"},
    {0x0515, 0x053c, "Upper_Letters_2"},
    {0x0579, 0x05a0, "Lower_Letters_2"},
    {0x05dd, 0x0604, "Upper_Letters_3"},
    {0x0641, 0x0668, "Lower_Letters_3"},
    {0x06a5, 0x06cc, "Upper_Letters_4"},
    {0x0709, 0x0730, "Lower_Letters_4"},
    {0x076d, 0x0794, "Upper_Letters_1"},
    {0x07d1, 0x07f8, "Lower_Letters_1"},
    {0x0835, 0x085c, "Community_Vinyls_1"},
    {0x0899, 0x08c0, "Community_Vinyls_2"},
    {0x08fd, 0x0924, "Community_Vinyls_3"},
    {0x0961, 0x0988, "Community_Vinyls_4"},
    {0x09c5, 0x09ec, "Upper_Letters_5"},
    {0x0a29, 0x0a50, "Lower_Letters_5"},
    {0x0a8d, 0x0ab4, "Upper_Letters_6"},
    {0x0af1, 0x0b18, "Lower_Letters_6"},
    {0x0b55, 0x0b7c, "Upper_Letters_7"},
    {0x0bb9, 0x0be0, "Lower_Letters_7"},
    {0x0c1d, 0x0c44, "Upper_Letters_8"},
    {0x0c81, 0x0ca8, "Lower_Letters_8"},
    {0x0ce5, 0x0d0c, "Upper_Letters_9"},
    {0x0d49, 0x0d70, "Lower_Letters_9"},
    {0x0dad, 0x0dd4, "Upper_Letters_10"},
    {0x0e11, 0x0e38, "Lower_Letters_10"},
    {0x0e75, 0x0e9c, "Upper_Letters_11"},
    {0x0ed9, 0x0f00, "Lower_Letters_11"},
};

const ShapeRange *rangeForShape(quint16 shapeId) {
    for (const ShapeRange &range : kShapeRanges) {
        if (shapeId >= range.start && shapeId <= range.end) {
            return &range;
        }
    }
    return nullptr;
}

} // namespace

namespace fls {

QString shapeCatalogueCode(ShapeCatalogue catalogue) {
    return QString::fromLatin1(kCatalogues[catalogueIndex(catalogue)].code);
}

QString shapeCatalogueLabel(ShapeCatalogue catalogue) {
    return QString::fromLatin1(kCatalogues[catalogueIndex(catalogue)].label);
}

ShapeCatalogue shapeCatalogueForGame(const QString &game) {
    if (game == QStringLiteral("FH2")) {
        return ShapeCatalogue::Horizon2;
    }
    if (game == QStringLiteral("FM2")) {
        return ShapeCatalogue::Motorsport2;
    }
    if (game == QStringLiteral("FM3")) {
        return ShapeCatalogue::Motorsport3;
    }
    if (game == QStringLiteral("FM4") || game == QStringLiteral("FH1") || game == QStringLiteral("FM4FH1")) {
        return ShapeCatalogue::Motorsport4Horizon1;
    }

    return ShapeCatalogue::XboxOnePc;
}

QVector<int> catalogueShapeIds(ShapeCatalogue catalogue) {
    const auto &shapes = catalogueData().games[catalogueIndex(catalogue)].shapes;
    QVector<int> ids;
    ids.reserve(shapes.size());
    for (const quint16 id : shapes) {
        ids.append(id);
    }
    std::ranges::sort(ids, {}, nativeShapeId);

    return ids;
}

quint16 catalogueShapeId(ShapeCatalogue catalogue, quint16 nativeId) {
    const auto &shapes = catalogueData().games[catalogueIndex(catalogue)].shapes;

    return shapes.value(detail::canonicalShapeId(nativeId));
}

quint16 canonicalEditorShapeId(quint16 editorId) {
    if (editorId < kFirstLegacyCatalogueId || editorId >= kFirstRasterId) {
        return editorId;
    }

    return catalogueData().aliases.value(editorId, editorId);
}

quint16 nativeShapeId(quint16 editorId) {
    const quint16 canonical = canonicalEditorShapeId(editorId);
    if (canonical < kFirstLegacyCatalogueId || canonical >= kFirstRasterId) {
        return canonical;
    }

    return catalogueData().nativeIds.value(canonical, canonical);
}

quint16 catalogueWireShapeId(ShapeCatalogue catalogue, quint16 nativeId) {
    return catalogueData().games[catalogueIndex(catalogue)].wireAliases.value(nativeId, nativeId);
}

quint16 matchingCatalogueShape(quint16 editorId, ShapeCatalogue catalogue) {
    return catalogueData().games[catalogueIndex(catalogue)].matches.value(canonicalEditorShapeId(editorId));
}

QVector<quint16> fittedCatalogueShapes(quint16 editorId, ShapeCatalogue catalogue) {
    return catalogueData().games[catalogueIndex(catalogue)].remaps.value(canonicalEditorShapeId(editorId));
}

std::optional<Matrix3> catalogueRemapTransform(quint16 sourceId, quint16 targetId) {
    const auto &remaps = catalogueData().remapTransforms;
    const auto source = remaps.constFind(canonicalEditorShapeId(sourceId));
    if (source == remaps.cend()) {
        return std::nullopt;
    }
    const auto target = source->constFind(canonicalEditorShapeId(targetId));

    return target != source->cend() ? std::optional(*target) : std::nullopt;
}

QRectF catalogueShapeBounds(quint16 editorId) {
    return catalogueData().bounds.value(canonicalEditorShapeId(editorId));
}

} // namespace fls

namespace fls::detail {

quint16 canonicalShapeId(quint16 encodedShapeId) {
    switch (encodedShapeId) {
    case kLowerLetters1WireAlias:
        return kLowerLetters1Start;
    case kImpactLowercaseAWireAlias:
        return kImpactLowercaseA;
    default:
        return encodedShapeId;
    }
}

bool isKnownShapeId(quint16 shapeId) {
    return rangeForShape(shapeId) != nullptr;
}

QString xbox360ExclusiveShapeModelName(quint16 shapeId) {
    if (!isXbox360ExclusiveShapeId(shapeId)) {
        return {};
    }
    const int family = (shapeId - kFirstXbox360ExclusiveShapeId) / kShapeFamilyStride;
    const int index = shapeId % kShapeFamilyStride;

    return QStringLiteral("%1_%2").arg(QLatin1Char('J' + family)).arg(index, 2, 10, QLatin1Char('0'));
}

bool isXbox360ExclusiveShapeId(quint16 shapeId) {
    const int index = shapeId % kShapeFamilyStride;

    return shapeId >= kFirstXbox360ExclusiveShapeId && shapeId <= kLastXbox360ExclusiveShapeId
        && index >= 1 && index <= kShapeFamilySize;
}

QString shapeName(quint16 shapeId) {
    const ShapeRange *range = rangeForShape(shapeId);
    const bool isAnimal = shapeId >= kFirstXbox360ExclusiveShapeId
        && shapeId < kFirstXbox360ExclusiveShapeId + kShapeFamilySize;
    if (range != nullptr || isAnimal) {
        return QStringLiteral("%1_0x%2")
            .arg(QString::fromLatin1(isAnimal ? "Animals (xb360 only)" : range->prefix))
            .arg(shapeId, 4, 16, QLatin1Char('0'));
    }

    return QStringLiteral("0x%1").arg(shapeId, 0, 16);
}

} // namespace fls::detail
