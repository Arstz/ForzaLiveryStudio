#pragma once

#include "core_types.h"

#include <QColor>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QVector>
#include <QtGlobal>

#include <optional>

namespace fls {

struct ManufacturerPaintPreset {
    QString name;
    QColor color;
    QVector<QColor> stripeColors;
    QVector<quint64> dependentSlots;
    int index = -1;
};

QJsonObject gamePaintDatabase(const QString &game);
QJsonArray manufacturerPaletteColors(const QString &game, int carId);
bool hasVisibleManufacturerPaint(const QJsonObject &entry);
QVector<ManufacturerPaintPreset> manufacturerPaintPresets(const QString &game, int carId, quint64 slot, bool secondary);
void applyManufacturerStripePaint(LiveryPaintState &paint, int carId, const QString &game, quint32 selector,
                                  const QVector<quint64> &dependentSlots);
bool releaseManufacturerStripePaint(LiveryPaintState &paint, int carId, quint64 editedSlot);
std::optional<LiveryPaintState> manufacturerPaintForGame(const LiveryPaintState &paint, int carId, const QString &game);
QString paintFinishMaterialName(const QJsonObject &finish);
int matchingPaintFinish(quint32 code, const QString &sourceGame, const QString &targetGame);
quint32 exportedPaintFinish(quint32 code, const QString &sourceGame, const QString &targetGame);

} // namespace fls
