#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QVector>

#include <array>
#include <memory>

namespace fls {

struct ModelMaterial;

struct ManufacturerColor {
    QString materialPath;
    QString liveryMaterialPath;
    std::shared_ptr<ModelMaterial> material;
    std::shared_ptr<ModelMaterial> liveryMaterial;
    QHash<quint64, std::array<float, 3>> stripeColors;
    std::array<float, 3> primary = {0.0f, 0.0f, 0.0f};
    std::array<float, 3> secondary = {0.0f, 0.0f, 0.0f};
    bool enabled = false;
    bool secondaryEnabled = false;
};

struct ManufacturerColorPalette {
    QVector<ManufacturerColor> colors;

    const ManufacturerColor *find(quint32 selector) const;
};

quint64 manufacturerStripeBinding(const QString &name);
bool hasVisibleManufacturerPaintName(const QString &name);
ManufacturerColorPalette decodeManufacturerColors(const QByteArray &bytes, const QJsonObject &materialColors = {});

} // namespace fls
