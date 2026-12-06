#include "manufacturer_colors.h"

#include "binary_io.h"
#include "material_hashes.h"
#include "model_bundle.h"

#include <QFileInfo>
#include <QJsonArray>
#include <stdexcept>

namespace fls {
namespace {

using namespace material_hashes::binding;

class Cursor : public detail::BinaryCursor {
public:
    explicit Cursor(const QByteArray &bytes)
        : BinaryCursor(bytes, "ManufacturerColors data is truncated") {}

    QString string8() {
        const int size = u8();
        require(size);
        const QString value = QString::fromLatin1(bytes_.constData() + position_, size);
        position_ += size;

        return value;
    }
};

std::array<float, 3> readColor(Cursor &cursor) {
    return {cursor.f32(), cursor.f32(), cursor.f32()};
}

std::array<float, 3> materialColor(const QJsonObject &materials, const QString &name,
                                  const std::array<float, 3> &paletteColor) {
    const auto rgb = materials.value(name.toLower()).toArray();

    return rgb.size() == 3
        ? std::array<float, 3>{static_cast<float>(rgb[0].toDouble()),
                               static_cast<float>(rgb[1].toDouble()),
                               static_cast<float>(rgb[2].toDouble())}
        : paletteColor;
}

ManufacturerColorPalette decodePaletteBlob(const QByteArray &data, const QJsonObject &materialColors,
                                            quint8 blobVersionMajor,
                                           quint8 blobVersionMinor) {
    constexpr quint32 kMaxMaterialSlots = 256;

    Cursor cursor(data);
    const quint32 groupCount = cursor.u8();

    ManufacturerColorPalette palette;
    palette.colors.reserve(static_cast<qsizetype>(groupCount));

    for (quint32 groupIndex = 0; groupIndex < groupCount; ++groupIndex) {
        const quint32 entryCount = cursor.u8();

        ManufacturerColor color;
        std::array<float, 3> palettePrimary{};
        color.enabled = entryCount > 0;

        for (quint32 entryIndex = 0; entryIndex < entryCount; ++entryIndex) {
            QVector<quint64> stripeBindings;
            if (blobVersionMajor >= 2) {
                const quint32 nameCount = cursor.u32();
                if (nameCount > kMaxMaterialSlots) {
                    throw std::runtime_error(
                        "ManufacturerColors material-name list is too large");
                }
                for (quint32 i = 0; i < nameCount; ++i) {
                    const quint64 binding = manufacturerStripeBinding(cursor.string8());
                    if (binding != 0) stripeBindings.push_back(binding);
                }
            } else {
                const quint32 mask = blobVersionMinor >= 1 ? cursor.u32() : cursor.u16();
                if ((mask & kLegacyLiveryOverlay) != 0) stripeBindings.push_back(kLegacyLiveryOverlay);
            }

            const auto rgb = readColor(cursor);
            const QString materialPath = cursor.string8();
            const QString materialName = QFileInfo(QString(materialPath).replace(QLatin1Char('\\'), QLatin1Char('/')))
                .completeBaseName();
            const auto displayRgb = materialColor(materialColors, materialName, rgb);
            if (entryIndex == 0) {
                palettePrimary = rgb;
                color.primary = displayRgb;
                color.materialPath = materialPath;
            }
            if (!hasVisibleManufacturerPaintName(materialName)) continue;
            for (quint64 binding : stripeBindings) {
                if (!color.stripeColors.contains(binding)) color.stripeColors.insert(binding, displayRgb);
                if (binding == kLegacyLiveryOverlay && color.liveryMaterialPath.isEmpty()) {
                    color.liveryMaterialPath = materialPath;
                }
            }
        }

        if (blobVersionMajor >= 2) {
            if (cursor.u8() != 0) {
                const auto primary = readColor(cursor);
                if (primary != palettePrimary) color.primary = primary;
            }
            color.secondaryEnabled = cursor.u8() != 0;
            if (color.secondaryEnabled) color.secondary = readColor(cursor);
            if (cursor.u8() != 0) readColor(cursor);
        }

        palette.colors.push_back(std::move(color));
    }

    return palette;
}

} // namespace

const ManufacturerColor *ManufacturerColorPalette::find(quint32 selector) const {
    if (selector >= static_cast<quint32>(colors.size()) || !colors[selector].enabled) {
        return nullptr;
    }

    return &colors[selector];
}

quint64 manufacturerStripeBinding(const QString &name) {
    const QString prefix = QStringLiteral("Stripes");
    if (name.compare(prefix, Qt::CaseInsensitive) == 0) return kLiveryPanels.front();
    if (name.size() == prefix.size() + 1 && name.startsWith(prefix, Qt::CaseInsensitive)) {
        const int suffix = name.back().digitValue();
        if (suffix >= 0) return kLiveryPanels[suffix + 1];
    }

    return 0;
}

bool hasVisibleManufacturerPaintName(const QString &name) {
    return !name.isEmpty() && name.compare(QStringLiteral("nodraw"), Qt::CaseInsensitive) != 0
        && name.compare(QStringLiteral("nostripe"), Qt::CaseInsensitive) != 0;
}

ManufacturerColorPalette decodeManufacturerColors(const QByteArray &bytes, const QJsonObject &materialColors) {
    const ModelBundle bundle = parseModelBundle(bytes);
    const std::vector<const BundleBlobRecord *> blobs =
        bundle.blobsWithTag(bundle_tags::ManufacturerColors);
    if (blobs.empty()) {
        throw std::runtime_error("bundle has no ManufacturerColors data");
    }

    const BundleBlobRecord *blob = blobs.front();
    return decodePaletteBlob(blob->data, materialColors, blob->versionMajor, blob->versionMinor);
}

} // namespace fls
