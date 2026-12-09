#pragma once

#include "core_types.h"

#include <QRectF>
#include <QString>
#include <QVector>
#include <QtGlobal>

#include <optional>

namespace fls {

enum class ShapeCatalogue { XboxOnePc, Motorsport2, Motorsport3, Motorsport4Horizon1, Horizon2 };

QString shapeCatalogueCode(ShapeCatalogue catalogue);
QString shapeCatalogueLabel(ShapeCatalogue catalogue);
ShapeCatalogue shapeCatalogueForGame(const QString &game);
QVector<int> catalogueShapeIds(ShapeCatalogue catalogue);
quint16 catalogueShapeId(ShapeCatalogue catalogue, quint16 nativeId);
quint16 canonicalEditorShapeId(quint16 editorId);
quint16 nativeShapeId(quint16 editorId);
quint16 catalogueWireShapeId(ShapeCatalogue catalogue, quint16 nativeId);
quint16 matchingCatalogueShape(quint16 editorId, ShapeCatalogue catalogue);
QVector<quint16> fittedCatalogueShapes(quint16 editorId, ShapeCatalogue catalogue);
std::optional<Matrix3> catalogueRemapTransform(quint16 sourceId, quint16 targetId);
QRectF catalogueShapeBounds(quint16 editorId);

} // namespace fls

namespace fls::detail {

inline constexpr quint16 kFirstXbox360ExclusiveShapeId = 1001;
inline constexpr quint16 kLastXbox360ExclusiveShapeId = 1240;

quint16 canonicalShapeId(quint16 encodedShapeId);
bool isKnownShapeId(quint16 shapeId);
QString xbox360ExclusiveShapeModelName(quint16 shapeId);
bool isXbox360ExclusiveShapeId(quint16 shapeId);
QString shapeName(quint16 shapeId);

} // namespace fls::detail
