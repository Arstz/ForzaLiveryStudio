#pragma once

#include "core_types.h"
#include "nested_payload.h"
#include "shape_registry.h"
#include "xbox360_crypto.h"

namespace fls {

enum class ExportGameVersion {
    Horizon6,
    Horizon5,
    Motorsport2023,
    Horizon2,
    Horizon3,
    Motorsport5,
    Motorsport6,
    Motorsport7,
    Horizon4,
    Motorsport3,
    Motorsport4,
    Horizon1,
    Motorsport2,
};

struct NativeExportVersions {
    quint32 header = 0;
    quint32 livery = 0;
};

struct NativeAssetData {
    QByteArray artwork;
    QByteArray header;
};

struct ExportLayerWarnings {
    quint64 masks = 0;
    quint64 logos = 0;
    quint64 shapes = 0;
    QHash<quint16, quint64> incompatibleShapeIds;
};

struct ExportLayerChoices {
    bool keepMasks = false;
    bool keepLogos = true;
    bool keepShapes = false;
    bool remapShapes = false;
    QHash<quint16, quint16> shapeRemappings;
};

QString exportGameCode(ExportGameVersion game);
ShapeCatalogue exportShapeCatalogue(ExportGameVersion game);
bool exportSupportsShape(quint16 shapeId, ExportGameVersion game);
quint16 suggestedExportShape(quint16 shapeId, ExportGameVersion game);
NativeExportVersions nativeExportVersions(ExportGameVersion game);
bool isXbox360ExportGame(ExportGameVersion game);
QString xbox360ExportExtension(ExportGameVersion game, Xbox360FileKind kind);
QString exportThumbnailName(ExportGameVersion game, bool livery);
QByteArray sourceExportThumbnail(const Project &project, ExportGameVersion game);
bool exportGameSupportsMasks(ExportGameVersion game);
quint64 exportMaskedLayerCount(const Project &project);
quint64 exportIncompatibleLayerCount(const Project &project, ExportGameVersion game);
ExportLayerWarnings exportLayerWarnings(const Project &project, ExportGameVersion game);
bool prepareExportLayers(Project &project, ExportGameVersion game, const ExportLayerChoices &choices);
QByteArray encodeGameLiveryPayload(const Project &project, ExportGameVersion game,
                                  const ExportLayerChoices &choices = {});
NativeAssetData encodeNativeGameAsset(const Project &project, ExportGameVersion game,
                                     const SpriteSizeFn &spriteSize, const ExportLayerChoices &choices);
void exportGameLivery(const Project &project, const QString &outputFolder,
                      ExportGameVersion game, const ExportLayerChoices &choices = {});
void exportGameGroup(const Project &project, const QString &outputFolder,
                     ExportGameVersion game, const SpriteSizeFn &spriteSize = {},
                     const ExportLayerChoices &choices = {});
void exportXbox360Asset(const Project &project, const QString &path, ExportGameVersion game,
                        const Xbox360Credentials *credentials = nullptr,
                        const ExportLayerChoices &choices = {});

} // namespace fls
