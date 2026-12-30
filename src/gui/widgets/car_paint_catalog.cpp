#include "car_paint_catalog.h"
#include "car_paint_geometry.h"

#include "material_hashes.h"
#include "paint_database.h"
#include "paint_finish_catalog.h"

#include <QJsonArray>
#include <QRegularExpression>

namespace gui {
namespace {

QString displayName(QString name) {
    name.replace(QLatin1Char('_'), QLatin1Char(' '));
    name.replace(QRegularExpression(QStringLiteral("([a-z])([A-Z])")), QStringLiteral("\\1 \\2"));

    return name;
}

} // namespace

bool CarPaintSlot::inheritsBody() const {
    using namespace fls::material_hashes::binding;

    return hash() != kBodyPaint && fls::material_hashes::contains(bindings, kBodyPaint);
}

QVector<CarPaintSlot> carPaintSlots(const fls::CarModel &model, const fls::LiveryPaintState &paint,
                                  int lodIndex, const QHash<int, int> &partSelections) {
    using namespace fls::material_hashes::binding;
    const QStringList names = {
        QStringLiteral("Body"), QStringLiteral("Hood"), QStringLiteral("Mirrors"), QStringLiteral("Spoiler"),
        QStringLiteral("Brakes"), QStringLiteral("Rims"), QStringLiteral("Windows"),
        QStringLiteral("Body 2"), QStringLiteral("Hood 2"), QStringLiteral("Mirrors 2"), QStringLiteral("Spoiler 2"),
        QStringLiteral("Body 3"), QStringLiteral("Hood 3"), QStringLiteral("Mirrors 3"), QStringLiteral("Spoiler 3"),
        QStringLiteral("Trim 1"), QStringLiteral("Trim 2"), QStringLiteral("Wheel detail 1"), QStringLiteral("Wheel detail 2"),
        QStringLiteral("Override 1"), QStringLiteral("Override 2"), QStringLiteral("Override 3"),
        QStringLiteral("Override 4"), QStringLiteral("Override 5"), QStringLiteral("Override 6"),
        QStringLiteral("Override 7"), QStringLiteral("Override 8"), QStringLiteral("Override 9"),
        QStringLiteral("Rims 2"), QStringLiteral("Rims 3"), QStringLiteral("Rim barrel"), QStringLiteral("Rim lip"),
        QStringLiteral("Spoiler end plates"), QStringLiteral("Spoiler plane"), QStringLiteral("Spoiler struts"),
        QStringLiteral("Tow hook"),
        QStringLiteral("Front rims"), QStringLiteral("Front rim group 2"), QStringLiteral("Front rim barrel"),
        QStringLiteral("Front hub"), QStringLiteral("Front wheel bolts"),
        QStringLiteral("Rear rims"), QStringLiteral("Rear rim group 2"), QStringLiteral("Rear rim barrel"),
        QStringLiteral("Rear hub"), QStringLiteral("Rear wheel bolts"),
    };
    QVector<CarPaintSlot> paintSlots;
    const auto present = carPaintableBindings(model, lodIndex, partSelections);

    for (size_t index = 0; index < kLiveryMaterials.size(); ++index) {
        const quint64 hash = kLiveryMaterials[index];
        const auto binding = present.constFind(hash);
        if (binding == present.cend()) continue;
        paintSlots.push_back({names[static_cast<qsizetype>(index)], *binding,
                              fls::isWheelPaintBinding(hash), hash == kWindowGlass});
    }
    for (const auto &material : paint.materials) {
        const auto binding = present.constFind(material.materialHash);
        if (binding != present.cend() && !fls::material_hashes::contains(kLiveryMaterials, material.materialHash)) {
            paintSlots.push_back({QStringLiteral("Paint slot %1").arg(paintSlots.size() + 1), *binding});
        }
    }

    return paintSlots;
}

QVector<CarPaintFinish> carPaintFinishes(const QString &game) {
    const QJsonArray finishes = fls::gamePaintDatabase(game).value(QStringLiteral("finishes")).toArray();
    QVector<CarPaintFinish> result;
    for (const QJsonValue &value : finishes) {
        const QJsonObject entry = value.toObject();
        CarPaintFinish finish;
        finish.code = static_cast<quint32>(entry.value(QStringLiteral("ID")).toInt());
        finish.colorCount = entry.value(QStringLiteral("NumInputColors")).toInt(1);
        finish.wheelsAllowed = entry.value(QStringLiteral("WheelsOK")).toInt(1) != 0;
        const int previewCode = fls::matchingPaintFinish(finish.code, game, QStringLiteral("FH6"));
        const fls::PaintFinishInfo *info = fls::findPaintFinish(previewCode);
        finish.special = finish.colorCount == 0 || (info != nullptr
            && (info->category == fls::PaintFinishCategory::Pattern || info->category == fls::PaintFinishCategory::Metal));
        finish.name = info != nullptr ? info->displayName
            : displayName(entry.value(QStringLiteral("Material")).toString());
        if (finish.name.isEmpty()) finish.name = QStringLiteral("Material %1").arg(finish.code);
        result.push_back(std::move(finish));
    }
    if (result.isEmpty()) {
        for (const auto &info : fls::paintFinishTable()) {
            result.push_back({info.displayName, static_cast<quint32>(info.code),
                              info.category == fls::PaintFinishCategory::TwoTone ? 2 : 1, true,
                              info.category == fls::PaintFinishCategory::Pattern || info.category == fls::PaintFinishCategory::Metal});
        }
    }

    return result;
}

QVector<PaintColorPreset> carManufacturerColors(const QString &game, int carId, quint64 slot, bool secondary) {
    QVector<PaintColorPreset> result;
    for (const auto &preset : fls::manufacturerPaintPresets(game, carId, slot, secondary)) {
        result.push_back({displayName(preset.name), {preset.color, preset.stripeColors}, preset.dependentSlots, preset.index});
    }

    return result;
}

} // namespace gui
