#include "game_export.h"

#include "binary_io.h"
#include "cgroup_codec.h"
#include "layer.h"
#include "livery_codec.h"
#include "matrix_math.h"
#include "project_codec.h"
#include "positional_paint.h"
#include "raster_decals.h"
#include "shape_registry.h"
#include "vinyl_framing.h"
#include "xbox360_vinyl.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QUuid>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <utility>

namespace fls {
namespace {

constexpr int kPaintRecordCount = 34;
constexpr int kPaintRecordSize = 40;
constexpr int kMotorsportBlockSize = 32768;
constexpr int kCreatorTagSize = 8;
constexpr quint32 kDefaultMotorsportCategory = 11;
constexpr quint32 kDefaultMotorsportPayloadFlags = 2;
constexpr int kMotorsportArtworkOffset = 66;
constexpr int kLiveryEntrySize = 7;
constexpr int kMotorsportEntryCountOffset = 58;
constexpr int kMotorsportEntriesOffset = 62;
constexpr int kEarlyEntryCountOffset = 41;
constexpr int kTaggedLiveryOverhead = 40;
constexpr quint16 kEnglishMtCentShapeId = 2633;
constexpr quint16 kXbox360DecalFlag = 32768;
constexpr int kMaskFlag = 64;
constexpr quint32 kLastEarlyLiveryVersion = 7;
constexpr double kNativeFramePositionRange = 25000.0;
constexpr double kNativeFrameScaleRange = 100.0;

struct ExportProfile {
    quint32 headerVersion;
    quint32 liveryVersion;
    int sectionCount;
    int paintRecordCount;
    GroupRecordGeneration groupGeneration;
};

ExportProfile exportProfile(ExportGameVersion game) {
    switch (game) {
    case ExportGameVersion::Horizon2:
        return {0, 5, kBodyLiverySectionCount, 20, GroupRecordGeneration::First};
    case ExportGameVersion::Horizon3:
        return {1, 6, kBodyLiverySectionCount, 30, GroupRecordGeneration::Second};
    case ExportGameVersion::Motorsport5:
        return {0, 2, kBodyLiverySectionCount, 20, GroupRecordGeneration::First};
    case ExportGameVersion::Motorsport6:
        return {0, 5, kBodyLiverySectionCount, 30, GroupRecordGeneration::First};
    case ExportGameVersion::Motorsport7:
        return {2, 7, kBodyLiverySectionCount, 30, GroupRecordGeneration::Second};
    case ExportGameVersion::Horizon4:
        return {4, 17, kBodyLiverySectionCount, kPaintRecordCount, GroupRecordGeneration::Current};
    case ExportGameVersion::Horizon5:
        return {6, 18, kBodyLiverySectionCount, kPaintRecordCount, GroupRecordGeneration::Current};
    case ExportGameVersion::Motorsport2023:
        return {9, 19, kBodyLiverySectionCount, kPaintRecordCount, GroupRecordGeneration::Current};
    default:
        throw std::runtime_error("unsupported native export game");
    }
}

void writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)
        || file.write(bytes) != bytes.size()) {
        throw std::runtime_error(("could not write export file: " + path).toStdString());
    }
}

HeaderMetadata projectHeader(const Project &project) {
    if (project.headerMetadata) {
        return *project.headerMetadata;
    }
    if (!project.sourceHeader.isEmpty()) {
        return parseHeader(project.sourceHeader);
    }

    return defaultDraftHeader(project.name, QString(), static_cast<quint32>(project.carId));
}

QByteArray destinationCreatorTag(const Project &project, const QString &outputFolder) {
    QByteArray tag = creatorTagFromSavePath(outputFolder);
    if (tag.isEmpty()) {
        tag = projectHeader(project).creatorTag.left(kCreatorTagSize);
        tag.append(QByteArray(kCreatorTagSize - tag.size(), '\0'));
    }

    return tag;
}

QByteArray nativeGuidBytes(const QUuid &guid) {
    QByteArray bytes;
    detail::appendLeU32(bytes, guid.data1);
    detail::appendLeU16(bytes, guid.data2);
    detail::appendLeU16(bytes, guid.data3);
    bytes.append(reinterpret_cast<const char *>(guid.data4), 8);

    return bytes;
}

QByteArray nativeHeader(const Project &project, ExportGameVersion game,
                       quint32 shapeCount, const QByteArray &creatorTag,
                       const QString &outputFolder) {
    HeaderMetadata metadata = projectHeader(project);
    const QUuid folderId(QDir(outputFolder).dirName());
    const quint32 sourceVersion = metadata.formatVersion;
    const bool motorsport = game == ExportGameVersion::Motorsport2023;
    const ExportProfile profile = exportProfile(game);

    metadata.formatVersion = profile.headerVersion;
    metadata.name = project.name;
    metadata.published = false;
    metadata.description.clear();
    metadata.publishedTail.clear();
    metadata.trailing.clear();
    metadata.typeValue = shapeCount;
    metadata.carId = project.isLivery ? static_cast<quint32>(project.carId) : 0;
    metadata.hasCarId = motorsport || project.isLivery;
    metadata.creatorTag = creatorTag;
    metadata.fieldBlock = metadata.fieldBlock.left(16);
    metadata.fieldBlock.append(QByteArray(16 - metadata.fieldBlock.size(), '\0'));
    metadata.fieldBlock.replace(12, 4, QByteArray(project.isLivery ? "\x03\0\0\0" : "\x02\0\0\0", 4));
    if (profile.headerVersion <= 1) {
        const int identifierSize = 8;
        if (metadata.guid.size() != identifierSize || sourceVersion != profile.headerVersion) {
            metadata.guid = nativeGuidBytes(QUuid::createUuid()).left(identifierSize);
        }
        metadata.sectionPrefix = QByteArray(16, '\0');
        metadata.sectionPrefix.replace(12, 4, QByteArray(4, '\xff'));
        metadata.sectionMarker.clear();
        metadata.sectionPadding = QByteArray(static_cast<int>(profile.headerVersion), '\x01');
        metadata.category.reset();
        if (profile.headerVersion == 0) {
            metadata.guid = QByteArray(identifierSize, '\xff');
        }
        if (game == ExportGameVersion::Motorsport5 || game == ExportGameVersion::Horizon2
            || (game == ExportGameVersion::Horizon3 && !project.isLivery)) {
            metadata.trailing = QByteArray(project.isLivery ? 2 : 6 - profile.headerVersion, '\0');
            if (!project.isLivery) {
                metadata.trailing.append(QByteArray(4, '\xff'));
                metadata.trailing.append(metadata.sectionPadding);
            }
            detail::appendLeU32(metadata.trailing, project.isLivery ? metadata.carId : shapeCount);
            metadata.trailing.append(QByteArray(identifierSize, '\xff'));
        }

        return buildHeader(metadata);
    }
    if (metadata.guid.size() != 16) {
        metadata.guid = nativeGuidBytes(QUuid::createUuid());
    }
    if (motorsport && !folderId.isNull()) {
        metadata.guid = nativeGuidBytes(folderId);
    }
    metadata.sectionPrefix = QByteArray(28, '\0');
    metadata.sectionMarker = profile.headerVersion == 2
        ? QByteArray(1, '\x01') : QByteArray("\x01\x02", 2);
    metadata.sectionPadding = QByteArray(profile.headerVersion == 2 ? 0 : motorsport ? 7 : 3, '\0');
    if (motorsport) {
        metadata.sectionPrefix[0] = '\x01';
        metadata.sectionPrefix.replace(12, 16, metadata.guid);
        metadata.sectionPadding[3] = '\x01';
        metadata.category = metadata.category.value_or(kDefaultMotorsportCategory);
    } else {
        metadata.category.reset();
        if (profile.headerVersion == 2) {
            metadata.trailing = QByteArray(project.isLivery ? 7 : 11, '\0');
            metadata.trailing.append('\x01');
            detail::appendLeU32(metadata.trailing, shapeCount);
            if (project.isLivery) {
                detail::appendLeU32(metadata.trailing, metadata.carId);
            }
            metadata.trailing.append(QByteArray(16, '\0'));
        } else {
            metadata.trailing = QByteArray(project.isLivery ? 14 : 2, '\0');
            if (!project.isLivery) {
                detail::appendLeU32(metadata.trailing, shapeCount);
                metadata.trailing.append(QByteArray(16, '\0'));
            }
        }
    }

    return buildHeader(metadata);
}

} // namespace

QString exportGameCode(ExportGameVersion game) {
    switch (game) {
    case ExportGameVersion::Horizon2: return QStringLiteral("FH2");
    case ExportGameVersion::Horizon3: return QStringLiteral("FH3");
    case ExportGameVersion::Horizon4: return QStringLiteral("FH4");
    case ExportGameVersion::Horizon5: return QStringLiteral("FH5");
    case ExportGameVersion::Motorsport5: return QStringLiteral("FM5");
    case ExportGameVersion::Motorsport6: return QStringLiteral("FM6");
    case ExportGameVersion::Motorsport7: return QStringLiteral("FM7");
    case ExportGameVersion::Motorsport2023: return QStringLiteral("FM2023");
    case ExportGameVersion::Motorsport2: return QStringLiteral("FM2");
    case ExportGameVersion::Motorsport3: return QStringLiteral("FM3");
    case ExportGameVersion::Motorsport4: return QStringLiteral("FM4");
    case ExportGameVersion::Horizon1: return QStringLiteral("FH1");
    default: return QStringLiteral("FH6");
    }
}

NativeExportVersions nativeExportVersions(ExportGameVersion game) {
    const ExportProfile profile = exportProfile(game);

    return {profile.headerVersion, profile.liveryVersion};
}

bool isXbox360ExportGame(ExportGameVersion game) {
    return game == ExportGameVersion::Motorsport2 || game == ExportGameVersion::Motorsport3
        || game == ExportGameVersion::Motorsport4 || game == ExportGameVersion::Horizon1;
}

QString xbox360ExportExtension(ExportGameVersion game, Xbox360FileKind kind) {
    if (kind == Xbox360FileKind::Livery) {
        return QStringLiteral(".liv");
    }

    return game == ExportGameVersion::Motorsport2 ? QStringLiteral(".livgroup") : QStringLiteral(".lvg");
}

namespace {

void prepareNativeArtworkLayers(scene::Group &group) {
    auto &children = group.children;
    children.erase(std::remove_if(children.begin(), children.end(), [](const auto &child) {
        return !child->visible;
    }), children.end());
    for (const auto &child : children) {
        if (child->kind() == scene::LayerKind::Group) {
            prepareNativeArtworkLayers(static_cast<scene::Group &>(*child));
        } else if (child->kind() == scene::LayerKind::Shape) {
            static_cast<scene::Shape &>(*child).marker.clear();
        }
    }
}

bool containsArtwork(const scene::Layer &layer) {
    if (layer.kind() == scene::LayerKind::Shape) {
        return true;
    }
    if (layer.kind() == scene::LayerKind::Group) {
        const auto &group = static_cast<const scene::Group &>(layer);

        return std::any_of(group.children.begin(), group.children.end(), [](const auto &child) {
            return containsArtwork(*child);
        });
    }

    return false;
}

bool isExtendedLiverySection(const scene::Layer &layer) {
    if (layer.kind() != scene::LayerKind::Group) return false;
    const auto &group = static_cast<const scene::Group &>(layer);

    return group.isLiverySection && group.liverySectionSlot >= kBodyLiverySectionCount
        && group.liverySectionSlot < kFH6SectionCount;
}

quint16 compatibleExportShape(quint16 shapeId, ExportGameVersion game) {
    const auto catalogue = exportShapeCatalogue(game);
    const quint16 id = detail::canonicalShapeId(canonicalEditorShapeId(shapeId));
    const quint16 native = nativeShapeId(id);
    const quint16 target = catalogueShapeId(catalogue, native);
    if (target == 0 || (game == ExportGameVersion::Motorsport2023 && native == kEnglishMtCentShapeId)) {
        return 0;
    }

    return target == id || matchingCatalogueShape(id, catalogue) == target ? target : 0;
}

bool incompatibleExportShape(const scene::Shape &shape, ExportGameVersion game) {
    if (shape.isRaster() || (shape.shapeId & kXbox360DecalFlag) != 0) {
        return false;
    }
    return compatibleExportShape(shape.shapeId, game) == 0;
}

Matrix3 shapeBoundsAdjustment(quint16 sourceId, quint16 targetId) {
    const QRectF source = catalogueShapeBounds(sourceId);
    const QRectF target = catalogueShapeBounds(targetId);
    if (!source.isValid() || !target.isValid()) {
        return {};
    }
    const double scaleX = source.width() / target.width();
    const double scaleY = source.height() / target.height();

    return affine(scaleX, 0.0, source.x() - target.x() * scaleX,
                  0.0, scaleY, source.y() - target.y() * scaleY);
}

void replaceExportShape(scene::Shape &shape, quint16 replacement) {
    const auto fit = catalogueRemapTransform(shape.shapeId, replacement);
    const Matrix3 adjustment = fit ? *fit : shapeBoundsAdjustment(shape.shapeId, replacement);

    shape.transform = decomposeTransform2D(detail::multiply(shape.transform.matrix(), adjustment));
    shape.setVectorShape(replacement);
}

struct ExportLogoCatalog {
    QString sourceGame;
    QString targetGame;
    bool livery = false;

    bool incompatible(const scene::Shape &shape) const {
        const bool raster = shape.isRaster();
        if (!raster && (shape.shapeId & kXbox360DecalFlag) == 0) return false;
        if (!livery) return true;
        const auto &pack = sharedRasterDecals();
        const quint32 id = raster ? shape.rasterId : (shape.shapeId & ~kXbox360DecalFlag);
        const quint32 target = pack.textureKey(id, targetGame);
        const quint32 source = pack.textureKey(id, raster ? shape.rasterGame : sourceGame);

        return target == 0 || source != target;
    }
};

template<typename Visit>
void visitExportLayers(const scene::Layer &layer, bool inheritedMask, const Visit &visit,
                       bool includeHiddenShapes = false) {
    if (layer.kind() == scene::LayerKind::Shape) {
        if (!layer.visible && !includeHiddenShapes) return;
        const auto &shape = static_cast<const scene::Shape &>(layer);
        visit(shape, inheritedMask || shape.mask);
    } else if (layer.visible && layer.kind() == scene::LayerKind::Group) {
        const auto &group = static_cast<const scene::Group &>(layer);
        const bool masked = inheritedMask || (group.flags & kMaskFlag) != 0;
        for (const auto &child : group.children) {
            visitExportLayers(*child, masked, visit, includeHiddenShapes);
        }
    }
}

void collapseSingleArtworkChild(scene::Group &parent, int index, scene::Group &group) {
    int artworkIndex = -1;
    for (int child = 0; child < static_cast<int>(group.children.size()); ++child) {
        if (containsArtwork(*group.children[child])) {
            if (artworkIndex >= 0) {
                return;
            }
            artworkIndex = child;
        }
    }
    if (artworkIndex >= 0) {
        auto child = group.takeAt(artworkIndex);
        child->transform = decomposeTransform2D(detail::multiply(group.transform.matrix(), child->transform.matrix()));
        child->opacity *= group.opacity;
        child->visible = child->visible && group.visible;
        parent.takeAt(index);
        parent.insert(index, std::move(child));
    }
}

template<typename Discard>
bool discardExportLayers(scene::Group &group, const Discard &discard, bool collapseSingletons,
                         bool inheritedMask = false) {
    bool discarded = false;
    const bool masked = inheritedMask || (group.flags & kMaskFlag) != 0;
    for (int index = static_cast<int>(group.children.size()) - 1; index >= 0; --index) {
        auto &child = *group.children[index];
        if (child.kind() == scene::LayerKind::Shape) {
            auto &shape = static_cast<scene::Shape &>(child);
            if (discard(shape, masked || shape.mask)) {
                group.takeAt(index);
                discarded = true;
            }
        } else if (child.kind() == scene::LayerKind::Group) {
            auto &childGroup = static_cast<scene::Group &>(child);
            if (discardExportLayers(childGroup, discard, collapseSingletons, masked)) {
                discarded = true;
                if (!childGroup.isLiverySection) {
                    if (!containsArtwork(childGroup)) {
                        group.takeAt(index);
                    } else if (collapseSingletons && (childGroup.flags & kMaskFlag) == 0) {
                        collapseSingleArtworkChild(group, index, childGroup);
                    }
                }
            }
        }
    }

    return discarded;
}

bool clearExportMasks(scene::Group &group) {
    bool changed = (group.flags & kMaskFlag) != 0;
    group.flags &= ~kMaskFlag;
    for (auto &child : group.children) {
        if (child->kind() == scene::LayerKind::Group) {
            changed |= clearExportMasks(static_cast<scene::Group &>(*child));
        } else if (child->kind() == scene::LayerKind::Shape) {
            auto &shape = static_cast<scene::Shape &>(*child);
            changed |= std::exchange(shape.mask, false);
        }
    }

    return changed;
}

Project nativeArtworkProject(const Project &project, const ExportProfile &profile) {
    Project artwork = project;
    std::array<bool, 11> sections{};
    if (artwork.root == nullptr) {
        return artwork;
    }
    detail::reorientMotorsport2LiverySections(artwork);
    prepareNativeArtworkLayers(*artwork.root);
    auto &children = artwork.root->children;
    std::erase_if(children, [](const auto &child) { return isExtendedLiverySection(*child); });
    if (profile.headerVersion <= 1 || (!artwork.liverySource.isEmpty()
        && parseInflatedLiveryPayload(artwork.liverySource).legacyRecords)) {
        artwork.liverySource.clear();
    }
    for (const auto &child : artwork.root->children) {
        if (!containsArtwork(*child)) {
            continue;
        }
        if (child->kind() != scene::LayerKind::Group) {
            throw std::runtime_error("livery artwork must belong to a section");
        }
        const auto &group = static_cast<const scene::Group &>(*child);
        const int slot = group.liverySectionSlot;
        if (!group.isLiverySection || slot < 0 || slot >= static_cast<int>(sections.size())
            || sections[slot]) {
            throw std::runtime_error("livery artwork has invalid or duplicate section metadata");
        }
        sections[slot] = true;
    }

    return artwork;
}

int bakeNativeArtwork(scene::Group &group, const Matrix3 &adjustment) {
    int count = 0;
    for (int index = static_cast<int>(group.children.size()) - 1; index >= 0; --index) {
        auto &child = *group.children[index];
        if (child.kind() == scene::LayerKind::Group) {
            auto &childGroup = static_cast<scene::Group &>(child);
            const int childCount = bakeNativeArtwork(childGroup, adjustment);
            if (childCount == 0) {
                group.takeAt(index);
                continue;
            }
            count += childCount;
            if (childGroup.children.size() == 1 && !childGroup.isLiverySection
                && (childGroup.flags & kMaskFlag) == 0) {
                collapseSingleArtworkChild(group, index, childGroup);
            }
        } else if (child.kind() == scene::LayerKind::Shape) {
            child.transform = decomposeTransform2D(detail::multiply(adjustment, child.worldMatrix()));
            ++count;
        } else {
            group.takeAt(index);
        }
    }
    group.transform = {};

    return count;
}

double nativeArtworkScale(const scene::Layer &layer, const Matrix3 &adjustment) {
    double scale = 1.0;
    if (layer.kind() == scene::LayerKind::Shape) {
        const auto transform = decomposeTransform2D(detail::multiply(adjustment, layer.worldMatrix()));
        scale = std::max({scale, std::abs(transform.x) / kNativeFramePositionRange,
            std::abs(transform.y) / kNativeFramePositionRange,
            std::abs(transform.scaleX) / kNativeFrameScaleRange,
            std::abs(transform.scaleY) / kNativeFrameScaleRange});
    } else if (layer.kind() == scene::LayerKind::Group) {
        for (const auto &child : static_cast<const scene::Group &>(layer).children) {
            scale = std::max(scale, nativeArtworkScale(*child, adjustment));
        }
    }

    return std::ceil(scale);
}

QByteArray earlyArtwork(const Project &project, const ExportProfile &profile, ShapeCatalogue catalogue,
                        std::array<int, 11> &counts) {
    QByteArray artwork("gyvl", 4);
    artwork.append(QByteArray(8, '\0'));
    detail::appendLeFloat(artwork, 1.0f);
    artwork.append(QByteArray(5, '\0'));
    for (int slot = 0; slot < profile.sectionCount; ++slot) {
        Project section = project;
        auto &children = section.root->children;
        children.erase(std::remove_if(children.begin(), children.end(), [slot](const auto &child) {
            return child->kind() != scene::LayerKind::Group
                || static_cast<const scene::Group &>(*child).liverySectionSlot != slot;
        }), children.end());
        const Matrix3 canvasInverse = invertAffine(liverySectionCanvasTransform(slot));
        const double scale = nativeArtworkScale(*section.root, canvasInverse);
        const Matrix3 scaleInverse = affine(1.0 / scale, 0, 0, 0, 1.0 / scale, 0);
        counts[slot] = bakeNativeArtwork(*section.root, detail::multiply(scaleInverse, canvasInverse));
        if (counts[slot] == 0) {
            artwork.append(detail::writeVinylChildHeader(0, {}));
        } else {
            if (scale == 1.0) {
                section.root = std::unique_ptr<scene::Group>(
                    static_cast<scene::Group *>(section.root->takeAt(0).release()));
            }
            artwork.append(buildLegacyLiverySection(section, scale, catalogue));
        }
        if (slot + 1 < profile.sectionCount) {
            detail::VinylBoundary boundary;
            if (counts[slot] != 0) {
                boundary.orientation = static_cast<float>(kFH6LiverySlots[slot].rotationDeg);
            }
            artwork.append(detail::writeVinylBoundary(boundary));
        }
    }

    return artwork;
}

QByteArray nativeArtwork(const Project &project, const ExportProfile &profile, ShapeCatalogue catalogue,
                         std::array<int, 11> &counts, bool keepIncompatibleShapes, bool neutralBlankBoundaries) {
    const Project artworkProject = nativeArtworkProject(project, profile);
    if (profile.liveryVersion <= kLastEarlyLiveryVersion) {
        return earlyArtwork(artworkProject, profile, catalogue, counts);
    }

    return buildLiveryGyvlForSectionCount(artworkProject, profile.sectionCount, &counts,
                                         keepIncompatibleShapes, neutralBlankBoundaries);
}

QByteArray nativeLiveryPayload(const Project &project, ExportGameVersion game,
                              const QByteArray &creatorTag,
                              std::array<int, 11> &counts, bool keepIncompatibleShapes) {
    if (!project.isLivery) {
        throw std::runtime_error("not a livery project");
    }
    const bool motorsport = game == ExportGameVersion::Motorsport2023;
    const bool horizon5 = game == ExportGameVersion::Horizon5;
    const ExportProfile profile = exportProfile(game);
    const bool early = profile.liveryVersion <= kLastEarlyLiveryVersion;
    const bool tagged = profile.liveryVersion != 2;
    const QByteArray paint = encodePositionalPaint(project, profile.paintRecordCount, exportGameCode(game));
    const QByteArray artwork = nativeArtwork(project, profile, exportShapeCatalogue(game),
                                             counts, keepIncompatibleShapes, horizon5);
    QByteArray payload("vlrc", 4);
    QByteArray sourceEntries;
    const QByteArray &source = project.liverySource;
    const int sourceArtwork = source.indexOf(QByteArray("gyvl", 4));
    const bool sourceMotorsport = sourceArtwork >= kMotorsportArtworkOffset
        && detail::readLeU32(source, 4) == 2;
    quint32 entryCount = 0;
    if (motorsport && sourceMotorsport) {
        entryCount = detail::readLeU32(source, kMotorsportEntryCountOffset);
        const quint64 entriesSize = static_cast<quint64>(entryCount) * kLiveryEntrySize;
        if (entriesSize + kMotorsportArtworkOffset != static_cast<quint64>(sourceArtwork)) {
            throw std::runtime_error("invalid Motorsport livery entry metadata");
        }
        sourceEntries = source.mid(kMotorsportEntriesOffset, static_cast<qsizetype>(entriesSize));
    } else if (early && profile.liveryVersion >= 5 && sourceArtwork >= kEarlyEntryCountOffset + 8
        && detail::readLeU32(source, 4) == 1
        && detail::readLeU32(source, 29) == profile.liveryVersion) {
        const int entryCountOffset = kEarlyEntryCountOffset + (profile.liveryVersion >= 6 ? 1 : 0);
        const quint32 sourceEntryCount = detail::readLeU32(source, entryCountOffset);
        const quint64 entriesSize = static_cast<quint64>(sourceEntryCount) * kLiveryEntrySize;
        const int sourcePaintSize = source.size() - sourceArtwork
            - static_cast<int>(detail::readLeU32(source, sourceArtwork - 4)) - kTaggedLiveryOverhead;
        if (entriesSize + entryCountOffset + 8 == static_cast<quint64>(sourceArtwork)
            && sourcePaintSize == 1 + profile.paintRecordCount * kPaintRecordSize + 2) {
            entryCount = sourceEntryCount;
            sourceEntries = source.mid(entryCountOffset + 4, static_cast<qsizetype>(entriesSize));
        }
    }

    detail::appendLeU32(payload, motorsport ? 2 : 1);
    detail::appendLeU32(payload, 0);
    detail::appendLeU32(payload, 0);
    detail::appendLeU32(payload, static_cast<quint32>(project.carId));
    detail::appendLeU32(payload, motorsport
        ? (sourceMotorsport ? detail::readLeU32(source, 20) : kDefaultMotorsportPayloadFlags) : 0);
    if (motorsport) {
        payload.append(QByteArray(8, '\xff'));
        payload.append(QByteArray(8, '\0'));
    }
    payload.append('\0');
    payload.append("yrvl", 4);
    detail::appendLeU32(payload, profile.liveryVersion);
    payload.append(creatorTag);
    if (motorsport) {
        payload.append('\0');
        detail::appendLeU32(payload, entryCount);
        payload.append(sourceEntries);
    } else if (!early) {
        detail::appendLeU32(payload, 1);
        payload.append('\0');
    } else if (profile.liveryVersion >= 5) {
        if (profile.liveryVersion >= 6) {
            payload.append('\x01');
        }
        detail::appendLeU32(payload, entryCount);
        payload.append(sourceEntries);
    }
    detail::appendLeU32(payload, static_cast<quint32>(artwork.size()));
    payload.append(artwork);
    if (tagged) {
        payload.append("yrvl", 4);
    }
    for (int index = 0; index < kLegacyLiveryCounterCount; ++index) {
        detail::appendLeU32(payload, static_cast<quint32>(counts[index]));
    }
    if (tagged) {
        payload.append("yrvl", 4);
    }
    payload.append(paint);
    if (tagged) {
        payload.append("yrvl", 4);
    }
    if (motorsport || horizon5) {
        detail::appendLeU32(payload, 0);
    }

    return payload;
}

void createOutputFolder(const QString &path) {
    if (path.isEmpty() || !QDir().mkpath(path)) {
        throw std::runtime_error(("could not create export folder: " + path).toStdString());
    }
}

void copyThumbnail(const Project &project, const QString &outputFolder,
                   ExportGameVersion game) {
    const QByteArray thumbnail = sourceExportThumbnail(project, game);
    if (!thumbnail.isEmpty()) {
        writeFile(QDir(outputFolder).filePath(exportThumbnailName(game, project.isLivery)), thumbnail);
    }
}

quint64 visibleShapeCount(const scene::Layer &layer) {
    if (!layer.visible) {
        return 0;
    }
    if (layer.kind() == scene::LayerKind::Shape) {
        return 1;
    }
    quint64 count = 0;
    if (layer.kind() == scene::LayerKind::Group) {
        for (const auto &child : static_cast<const scene::Group &>(layer).children) {
            count += visibleShapeCount(*child);
        }
    }

    return count;
}

NativeAssetData encodeNativeLivery(const Project &project, const QString &outputFolder, ExportGameVersion game,
                                  const ExportLayerChoices &choices) {
    Project artwork = project;
    const QByteArray creatorTag = destinationCreatorTag(project, outputFolder);
    std::array<int, 11> counts{};

    prepareExportLayers(artwork, game, choices);
    const QByteArray payload = nativeLiveryPayload(artwork, game, creatorTag, counts, choices.keepShapes);
    const quint32 shapeCount = static_cast<quint32>(std::accumulate(counts.begin(), counts.end(), 0));
    const QByteArray wrapped = game == ExportGameVersion::Motorsport2023
        ? deflateContainerBlocks(payload, kMotorsportBlockSize) : deflateContainer(payload);

    return {wrapped, nativeHeader(project, game, shapeCount, creatorTag, outputFolder)};
}

NativeAssetData encodeNativeGroup(const Project &project, const QString &outputFolder, ExportGameVersion game,
                                 const SpriteSizeFn &spriteSize, const ExportLayerChoices &choices) {
    if (project.isLivery || project.root == nullptr) {
        throw std::runtime_error("not a group project");
    }
    Project artwork = project;
    prepareExportLayers(artwork, game, choices);
    const quint64 count = visibleShapeCount(*artwork.root);
    if (count > std::numeric_limits<quint32>::max()) {
        throw std::runtime_error("too many group shapes for header metadata");
    }
    artwork.sourceDecPrefix.clear();
    const QByteArray payload = buildNestedPayload(artwork, spriteSize, exportProfile(game).groupGeneration,
                                                 true, exportShapeCatalogue(game));
    const QByteArray header = nativeHeader(project, game, static_cast<quint32>(count),
                                         destinationCreatorTag(project, outputFolder), outputFolder);

    return {game == ExportGameVersion::Motorsport2023 ? payload : deflateContainer(payload), header};
}

} // namespace

QString exportThumbnailName(ExportGameVersion game, bool livery) {
    if (game == ExportGameVersion::Motorsport2023) {
        return QStringLiteral("thumbnail");
    }
    if (game != ExportGameVersion::Horizon6) {
        return livery ? QStringLiteral("bigThumb.png") : QStringLiteral("thumb.png");
    }

    return livery ? QStringLiteral("bigThumb.webp") : QStringLiteral("thumb.webp");
}

QByteArray sourceExportThumbnail(const Project &project, ExportGameVersion game) {
    if (project.sourceFolder.isEmpty()) {
        return {};
    }
    const QStringList candidates = {
        exportThumbnailName(game, project.isLivery), QStringLiteral("thumbnail"),
        QStringLiteral("bigThumb.png"), QStringLiteral("bigThumb.webp"),
        QStringLiteral("thumb.png"), QStringLiteral("thumb.webp")};
    const QByteArray pngSignature = QByteArray::fromHex("89504e470d0a1a0a");
    for (const QString &name : candidates) {
        QFile file(QDir(project.sourceFolder).filePath(name));
        if (file.open(QIODevice::ReadOnly)) {
            const QByteArray thumbnail = file.readAll();
            if (thumbnail.startsWith(pngSignature)) {
                return thumbnail;
            }
        }
    }

    return {};
}

bool exportGameSupportsMasks(ExportGameVersion game) {
    switch (game) {
    case ExportGameVersion::Horizon2:
    case ExportGameVersion::Horizon3:
    case ExportGameVersion::Motorsport5:
    case ExportGameVersion::Motorsport6:
    case ExportGameVersion::Motorsport7:
    case ExportGameVersion::Motorsport2:
    case ExportGameVersion::Motorsport3:
    case ExportGameVersion::Motorsport4:
    case ExportGameVersion::Horizon1:
        return false;
    default:
        return true;
    }
}

quint64 exportMaskedLayerCount(const Project &project) {
    quint64 count = 0;
    if (project.root) {
        visitExportLayers(*project.root, false, [&count](const scene::Shape &, bool masked) { count += masked; });
    }

    return count;
}

ShapeCatalogue exportShapeCatalogue(ExportGameVersion game) {
    return shapeCatalogueForGame(exportGameCode(game));
}

bool exportSupportsShape(quint16 shapeId, ExportGameVersion game) {
    return compatibleExportShape(shapeId, game) != 0;
}

quint16 suggestedExportShape(quint16 shapeId, ExportGameVersion game) {
    if (const quint16 supported = compatibleExportShape(shapeId, game); supported != 0) {
        return supported;
    }
    const auto catalogue = exportShapeCatalogue(game);
    const quint16 id = detail::canonicalShapeId(shapeId);
    for (const quint16 candidate : fittedCatalogueShapes(id, catalogue)) {
        if (const quint16 supported = compatibleExportShape(candidate, game); supported != 0) {
            return supported;
        }
    }
    const quint16 suggestion = matchingCatalogueShape(id, catalogue);

    return compatibleExportShape(suggestion, game);
}

quint64 exportIncompatibleLayerCount(const Project &project, ExportGameVersion game) {
    quint64 count = 0;
    if (project.root) {
        visitExportLayers(*project.root, false, [&](const scene::Shape &shape, bool) {
            count += incompatibleExportShape(shape, game);
        });
    }

    return count;
}

ExportLayerWarnings exportLayerWarnings(const Project &project, ExportGameVersion game) {
    const ExportLogoCatalog logos{project.liveryPaint.game, exportGameCode(game), project.isLivery};
    ExportLayerWarnings warnings;
    const bool unsupportedMasks = !exportGameSupportsMasks(game);
    const bool includeHiddenShapes = project.isLivery && game == ExportGameVersion::Horizon6;
    const bool bodySectionsOnly = project.isLivery && game != ExportGameVersion::Horizon6;
    if (project.root && project.root->visible) {
        const bool rootMasked = (project.root->flags & kMaskFlag) != 0;
        const auto count = [&](const scene::Shape &shape, bool masked) {
            warnings.masks += unsupportedMasks && masked;
            warnings.logos += logos.incompatible(shape);
            if (incompatibleExportShape(shape, game)) {
                ++warnings.shapes;
                ++warnings.incompatibleShapeIds[shape.shapeId];
            }
        };
        for (const auto &child : project.root->children) {
            if (!bodySectionsOnly || !isExtendedLiverySection(*child)) {
                visitExportLayers(*child, rootMasked, count, includeHiddenShapes);
            }
        }
    }

    return warnings;
}

bool prepareExportLayers(Project &project, ExportGameVersion game, const ExportLayerChoices &choices) {
    if (!project.root) return false;
    const ExportLogoCatalog logos{project.liveryPaint.game, exportGameCode(game), project.isLivery};
    const bool xbox360 = isXbox360ExportGame(game);
    const bool collapseSingletons = !project.isLivery && !xbox360
        && (game == ExportGameVersion::Horizon6 || exportProfile(game).groupGeneration == GroupRecordGeneration::Current);
    bool changed = false;

    if (!exportGameSupportsMasks(game)) {
        if (!choices.keepMasks) {
            changed |= discardExportLayers(*project.root, [](const scene::Shape &, bool masked) { return masked; }, false);
        } else if (xbox360) {
            changed |= clearExportMasks(*project.root);
        }
    }
    const bool discarded = discardExportLayers(*project.root, [&](scene::Shape &shape, bool) {
        if (!choices.keepLogos && logos.incompatible(shape)) {
            return true;
        }
        if (shape.isRaster() || (shape.shapeId & kXbox360DecalFlag) != 0) {
            return false;
        }
        quint16 replacement = compatibleExportShape(shape.shapeId, game);
        if (replacement == 0) {
            if (choices.keepShapes) {
                return false;
            }
            if (!choices.remapShapes) {
                return true;
            }
            const auto selected = choices.shapeRemappings.constFind(shape.shapeId);
            replacement = selected == choices.shapeRemappings.cend()
                ? suggestedExportShape(shape.shapeId, game) : compatibleExportShape(selected.value(), game);
            if (replacement == 0) {
                return true;
            }
        }
        if (replacement != shape.shapeId) {
            replaceExportShape(shape, replacement);
            changed = true;
        }

        return false;
    }, collapseSingletons);

    return changed || discarded;
}

QByteArray encodeGameLiveryPayload(const Project &project, ExportGameVersion game, const ExportLayerChoices &choices) {
    Project artwork = project;
    prepareExportLayers(artwork, game, choices);
    if (isXbox360ExportGame(game)) {
        if (!project.isLivery) {
            throw std::runtime_error("not a livery project");
        }

        return detail::encodeXbox360Vinyl(artwork, game, destinationCreatorTag(project, QString()));
    }
    if (game == ExportGameVersion::Horizon6) {
        return encodeCLiveryPayload(artwork);
    }
    std::array<int, 11> counts{};

    return nativeLiveryPayload(artwork, game, destinationCreatorTag(project, QString()), counts, choices.keepShapes);
}

NativeAssetData encodeNativeGameAsset(const Project &project, ExportGameVersion game,
                                     const SpriteSizeFn &spriteSize, const ExportLayerChoices &choices) {
    return project.isLivery ? encodeNativeLivery(project, {}, game, choices)
        : encodeNativeGroup(project, {}, game, spriteSize, choices);
}

void exportGameLivery(const Project &project, const QString &outputFolder, ExportGameVersion game,
                      const ExportLayerChoices &choices) {
    if (isXbox360ExportGame(game)) {
        if (!project.isLivery || outputFolder.isEmpty()) {
            throw std::runtime_error("Xbox 360 livery export requires a livery project and destination");
        }
        exportXbox360Asset(project, QDir(outputFolder).filePath(QStringLiteral("Livery.liv")), game, nullptr, choices);
        return;
    }
    if (game == ExportGameVersion::Horizon6) {
        Project artwork = project;
        prepareExportLayers(artwork, game, choices);
        exportCLivery(artwork, outputFolder);
        return;
    }
    const NativeAssetData asset = encodeNativeLivery(project, outputFolder, game, choices);
    createOutputFolder(outputFolder);
    QDir output(outputFolder);
    writeFile(output.filePath(game == ExportGameVersion::Motorsport2023
        ? QStringLiteral("data") : QStringLiteral("C_livery")), asset.artwork);
    writeFile(output.filePath(QStringLiteral("header")), asset.header);
    copyThumbnail(project, outputFolder, game);
}

void exportGameGroup(const Project &project, const QString &outputFolder,
                    ExportGameVersion game, const SpriteSizeFn &spriteSize, const ExportLayerChoices &choices) {
    if (isXbox360ExportGame(game)) {
        if (project.isLivery || outputFolder.isEmpty()) {
            throw std::runtime_error("Xbox 360 vinyl group export requires a group project and destination");
        }
        const QString name = QStringLiteral("VinylGroup") + xbox360ExportExtension(game, Xbox360FileKind::Group);
        exportXbox360Asset(project, QDir(outputFolder).filePath(name), game, nullptr, choices);
        return;
    }
    if (game == ExportGameVersion::Horizon6) {
        Project artwork = project;
        prepareExportLayers(artwork, game, choices);
        exportNestedProjectFolder(artwork, outputFolder, project.name, spriteSize);
        return;
    }
    const NativeAssetData asset = encodeNativeGroup(project, outputFolder, game, spriteSize, choices);
    const bool motorsport = game == ExportGameVersion::Motorsport2023;

    createOutputFolder(outputFolder);
    QDir output(outputFolder);
    writeFile(output.filePath(motorsport ? QStringLiteral("data") : QStringLiteral("C_group")), asset.artwork);
    writeFile(output.filePath(QStringLiteral("header")), asset.header);
    copyThumbnail(project, outputFolder, game);
}

void exportXbox360Asset(const Project &project, const QString &path, ExportGameVersion game,
                        const Xbox360Credentials *credentials, const ExportLayerChoices &choices) {
    const Xbox360FileKind kind = project.isLivery ? Xbox360FileKind::Livery : Xbox360FileKind::Group;
    if (!isXbox360ExportGame(game) || !path.endsWith(xbox360ExportExtension(game, kind), Qt::CaseInsensitive)) {
        throw std::runtime_error("invalid Xbox 360 export game or file extension");
    }
    Project artwork = project;
    prepareExportLayers(artwork, game, choices);
    QByteArray plain = detail::encodeXbox360Vinyl(artwork, game, destinationCreatorTag(project, QString()));
    if (credentials != nullptr) {
        plain = encryptXbox360Asset(plain, game, kind, *credentials, project.motorsport2LiveryGuid);
    } else if (game == ExportGameVersion::Motorsport2 && kind == Xbox360FileKind::Livery) {
        plain = detail::deflateMotorsport2Livery(plain);
    }
    createOutputFolder(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(plain) != plain.size() || !file.commit()) {
        throw std::runtime_error(("could not write Xbox 360 asset: " + file.errorString()).toStdString());
    }
}

} // namespace fls
