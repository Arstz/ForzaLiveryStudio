#pragma once

#include "game_export.h"

#include <QSize>

class QImage;

namespace fls {

struct AzimuthExportTarget {
    QString profilePath;
    ExportGameVersion game = ExportGameVersion::Horizon2;
};

bool supportsAzimuthExport(ExportGameVersion game);
AzimuthExportTarget inspectAzimuthProfile(const QString &path, ExportGameVersion game);
QSize azimuthThumbnailSize(bool livery);
QString exportAzimuthAsset(const AzimuthExportTarget &target, Project project, const QImage &thumbnail,
                           const SpriteSizeFn &spriteSize, const ExportLayerChoices &choices);

} // namespace fls
