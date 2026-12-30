#pragma once

#include "core_types.h"

#include <QColor>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QVector>
#include <QtGlobal>

#include <optional>
#include <vector>

namespace fls {

struct ManufacturerPaintPreset {
    QString name;
    QColor color;
    QVector<QColor> stripeColors;
    QVector<quint64> dependentSlots;
    int index = -1;
};

enum class ManufacturerPaintColorSource { Material, Palette };

bool isWheelPaintBinding(quint64 hash);
bool usesPositionalPaintSelectors(const LiveryPaintState &paint);
bool hasSelectedPaint(const LiveryPaintMaterial &paint);
std::optional<LiveryPaintMaterial> resolvePaint(const LiveryPaintState *paint, const std::vector<quint64> &bindings);
QJsonObject gamePaintDatabase(const QString &game);
QJsonArray manufacturerPaletteColors(const QString &game, int carId);
QJsonObject manufacturerMaterialColors(const QString &game);
bool hasVisibleManufacturerPaint(const QJsonObject &entry);
QVector<ManufacturerPaintPreset> manufacturerPaintPresets(
    const QString &game, int carId, quint64 slot, bool secondary,
    ManufacturerPaintColorSource colorSource = ManufacturerPaintColorSource::Material);
void applyManufacturerStripePaint(LiveryPaintState &paint, int carId, const QString &game, quint32 selector,
                                  const QVector<quint64> &dependentSlots);
bool releaseManufacturerStripePaint(LiveryPaintState &paint, int carId, quint64 editedSlot);
std::optional<LiveryPaintState> manufacturerPaintForGame(const LiveryPaintState &paint, int carId, const QString &game);
QString paintFinishMaterialName(const QJsonObject &finish);
int matchingPaintFinish(quint32 code, const QString &sourceGame, const QString &targetGame);
quint32 exportedPaintFinish(quint32 code, const QString &sourceGame, const QString &targetGame);

} // namespace fls
