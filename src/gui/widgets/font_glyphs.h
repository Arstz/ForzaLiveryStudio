#pragma once

#include <QChar>
#include <QRectF>
#include <QString>
#include <QStringList>

#include <functional>

namespace gui {
namespace fontglyphs {

QStringList fontNames();

QString sectionForShape(int shapeId);

int glyphShapeId(const QString &fontName, QChar ch);

bool isUpperBlockShape(int shapeId);

double glyphOriginY(int shapeId, const QRectF &ink, const std::function<QRectF(int)> &inkBounds);

} // namespace fontglyphs
} // namespace gui
