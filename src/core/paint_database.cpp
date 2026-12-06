#include "paint_database.h"

#include "material_hashes.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>

#include <algorithm>
#include <cmath>

#include <stdexcept>
#include <utility>

namespace fls {
namespace {

using namespace material_hashes::binding;

constexpr quint32 kMattePaintFinish = 3;

struct FinishIndex {
    QHash<quint32, QString> materials;
    QHash<QString, int> codes;
};

QJsonObject loadPaintDatabase() {
    const QString relativePath = QStringLiteral("assets/cars/paint_colors.json");
    const QStringList candidates = {
        QDir(QCoreApplication::applicationDirPath()).filePath(relativePath),
        QDir::current().filePath(relativePath),
    };
    for (const QString &path : candidates) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            continue;
        }
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()
            || document.object().value(QStringLiteral("version")).toInt() != 1) {
            throw std::runtime_error("invalid paint_colors.json");
        }

        return document.object().value(QStringLiteral("games")).toObject();
    }
    throw std::runtime_error("paint_colors.json was not found");
}

const QJsonObject &paintDatabase() {
    static const QJsonObject games = loadPaintDatabase();

    return games;
}

const QHash<QString, FinishIndex> &finishIndices() {
    static const QHash<QString, FinishIndex> indices = [] {
        QHash<QString, FinishIndex> result;
        const QJsonObject &games = paintDatabase();
        for (auto game = games.begin(); game != games.end(); ++game) {
            FinishIndex index;
            const QJsonArray finishes = game.value().toObject().value(QStringLiteral("finishes")).toArray();
            for (const QJsonValue &value : finishes) {
                const QJsonObject finish = value.toObject();
                QString material = paintFinishMaterialName(finish);
                if (material == QStringLiteral("metalflakelarge")) {
                    material = QStringLiteral("metallicpaint");
                }
                const int code = finish.value(QStringLiteral("ID")).toInt();
                index.materials.insert(static_cast<quint32>(code), material);
                index.codes.insert(material, code);
            }
            result.insert(game.key(), std::move(index));
        }

        return result;
    }();

    return indices;
}

QColor nativeColor(const QJsonArray &rgb) {
    const auto channel = [](double linear) {
        linear = std::clamp(linear, 0.0, 1.0);
        return linear <= 0.0031308 ? linear * 12.92 : 1.055 * std::pow(linear, 1.0 / 2.4) - 0.055;
    };

    return QColor::fromRgbF(channel(rgb[0].toDouble()), channel(rgb[1].toDouble()), channel(rgb[2].toDouble()));
}

qsizetype stripePanelIndex(const QString &name) {
    const QString prefix = QStringLiteral("Stripes");
    if (name.compare(prefix, Qt::CaseInsensitive) == 0) return 0;
    if (name.size() == prefix.size() + 1 && name.startsWith(prefix, Qt::CaseInsensitive)) {
        const int suffix = name.back().digitValue();
        if (suffix >= 0) return suffix + 1;
    }

    return -1;
}

QVector<QColor> stripeColors(const QJsonArray &entries, const QColor &bodyColor) {
    QVector<QColor> colors;
    for (const QJsonValue &value : entries) {
        const QJsonObject entry = value.toObject();
        const QJsonArray rgb = entry.value(QStringLiteral("rgb")).toArray();
        const QJsonArray materialSlots = entry.value(QStringLiteral("material_slots")).toArray();
        const auto mask = static_cast<quint64>(entry.value(QStringLiteral("material_mask")).toDouble());
        if (!hasVisibleManufacturerPaint(entry)) continue;
        if ((mask & material_hashes::binding::kLegacyLiveryOverlay) == 0
            && std::none_of(materialSlots.cbegin(), materialSlots.cend(), [](const QJsonValue &slot) {
                return stripePanelIndex(slot.toString()) >= 0;
            })) continue;

        const QColor color = nativeColor(rgb);
        if (color.rgb() != bodyColor.rgb() && !colors.contains(color)) colors.push_back(color);
    }

    return colors;
}

QString slotToken(quint64 hash) {
    using namespace material_hashes::binding;
    if (hash == kBodyPaint) return QStringLiteral("Body");
    if (hash == kHoodPaint) return QStringLiteral("Hood");
    if (hash == kMirrorPaint) return QStringLiteral("Mirror");
    if (hash == kSpoilerPaint) return QStringLiteral("Wing");
    if (hash == kBodySecondaryPaint) return QStringLiteral("Body_SecondaryColor");
    if (hash == kHoodSecondaryPaint) return QStringLiteral("Hood_SecondaryColor");
    if (hash == kMirrorSecondaryPaint) return QStringLiteral("Mirror_SecondaryColor");
    if (hash == kWingSecondaryPaint) return QStringLiteral("Wing_SecondaryColor");
    if (hash == kBodyTertiaryPaint) return QStringLiteral("Body_TertiaryColor");
    if (hash == kHoodTertiaryPaint) return QStringLiteral("Hood_TertiaryColor");
    if (hash == kMirrorTertiaryPaint) return QStringLiteral("Mirror_TertiaryColor");
    if (hash == kWingTertiaryPaint) return QStringLiteral("Wing_TertiaryColor");
    if (hash == kTrim1) return QStringLiteral("Trim1");
    if (hash == kTrim2) return QStringLiteral("Trim2");
    if (hash == kWingEndPlates) return QStringLiteral("p_WingEndPlates");
    if (hash == kWingPlane || hash == kManufacturerWingPlane) return QStringLiteral("p_WingPlane");
    if (hash == kWingStruts || hash == kManufacturerWingStruts) return QStringLiteral("p_WingStruts");
    const auto overrideSlot = std::find(kOverridePaintGroups.cbegin(), kOverridePaintGroups.cend(), hash);
    if (overrideSlot != kOverridePaintGroups.cend()) {
        return QStringLiteral("Override%1").arg(1 + (overrideSlot - kOverridePaintGroups.cbegin()));
    }

    return {};
}

QVector<quint64> stripeDependentSlots(const QSet<QString> &namedSlots, bool positional) {
    using namespace material_hashes::binding;
    QVector<quint64> result;
    if (positional) {
        for (quint64 hash : kPositionalPaintSlots) {
            if (material_hashes::contains(kDefaultCarPaintGroups, hash)) result.push_back(hash);
        }
        return result;
    }
    for (quint64 hash : kDefaultCarPaintGroups) {
        if (hash == kBodyPaint || namedSlots.contains(slotToken(hash))) result.push_back(hash);
    }
    for (quint64 hash : {kManufacturerWingPlane, kManufacturerWingStruts}) {
        if (namedSlots.contains(slotToken(hash))) result.push_back(hash);
    }
    QVector<bool> panels(kLiveryPanels.size(), false);
    for (const QString &name : namedSlots) {
        const qsizetype index = stripePanelIndex(name);
        if (index >= 0) panels[index] = true;
    }
    for (qsizetype index = 0; index < panels.size(); ++index) {
        if (panels[index]) result.push_back(kLiveryPanels[index]);
    }

    return result;
}

std::optional<ManufacturerPaintPreset> selectedBodyStripe(const LiveryPaintState &paint, int carId) {
    const auto *body = paint.find(kBodyPaint);
    if (body == nullptr || body->finish != 0 || body->manufacturerSelector == 0xffffffffu) return std::nullopt;
    const QString &game = paint.manufacturerGame.isEmpty() ? paint.game : paint.manufacturerGame;
    const auto presets = manufacturerPaintPresets(game, carId, kBodyPaint, false);
    const auto selected = std::find_if(presets.cbegin(), presets.cend(), [body](const ManufacturerPaintPreset &preset) {
        return preset.index == static_cast<int>(body->manufacturerSelector) && !preset.dependentSlots.isEmpty();
    });

    return selected == presets.cend() ? std::nullopt : std::optional<ManufacturerPaintPreset>(*selected);
}

bool sameStripeColors(const ManufacturerPaintPreset &first, const ManufacturerPaintPreset &second) {
    if (first.color.rgb() != second.color.rgb() || first.stripeColors.size() != second.stripeColors.size()) return false;

    return std::all_of(first.stripeColors.cbegin(), first.stripeColors.cend(), [&second](const QColor &color) {
        return std::any_of(second.stripeColors.cbegin(), second.stripeColors.cend(), [&color](const QColor &candidate) {
            return color.rgb() == candidate.rgb();
        });
    });
}

} // namespace

QJsonObject gamePaintDatabase(const QString &game) {
    return paintDatabase().value(game.isEmpty() ? QStringLiteral("FH6") : game).toObject();
}

QJsonArray manufacturerPaletteColors(const QString &game, int carId) {
    return gamePaintDatabase(game).value(QStringLiteral("manufacturer_palettes")).toObject()
        .value(QString::number(carId)).toObject().value(QStringLiteral("colors")).toArray();
}

bool hasVisibleManufacturerPaint(const QJsonObject &entry) {
    const QString name = entry.value(QStringLiteral("name")).toString().toLower();

    return entry.value(QStringLiteral("rgb")).toArray().size() == 3
        && !name.isEmpty() && name != QStringLiteral("nodraw") && name != QStringLiteral("nostripe");
}

QVector<ManufacturerPaintPreset> manufacturerPaintPresets(const QString &game, int carId, quint64 slot, bool secondary) {
    const QJsonArray colors = manufacturerPaletteColors(game, carId);
    const QString namedToken = slotToken(slot);
    const QString token = namedToken.isEmpty() ? QStringLiteral("Body") : namedToken;
    const auto &bindings = material_hashes::binding::kPositionalPaintSlots;
    const auto legacyBinding = std::find(bindings.cbegin(), bindings.cend(), slot);
    const quint64 mask = slot == 0 || legacyBinding == bindings.cend()
        ? 0 : quint64(1) << (legacyBinding - bindings.cbegin());
    const bool bodyPrimary = slot == material_hashes::binding::kBodyPaint && !secondary;
    const bool positional = !game.isEmpty() && game != QStringLiteral("FH6");
    QSet<QString> namedSlots;
    QVector<ManufacturerPaintPreset> result;
    for (const QJsonValue &value : colors) {
        const QJsonObject color = value.toObject();
        if (!color.value(QStringLiteral("enabled")).toBool()) continue;
        const QJsonArray entries = color.value(QStringLiteral("entries")).toArray();
        QJsonObject chosen;
        for (const QJsonValue &entryValue : entries) {
            const QJsonObject entry = entryValue.toObject();
            if (entry.value(QStringLiteral("rgb")).toArray().size() != 3) continue;
            if (chosen.isEmpty()) chosen = entry;
            if (entry.value(QStringLiteral("material_slots")).toArray().contains(token)
                || (static_cast<quint64>(entry.value(QStringLiteral("material_mask")).toDouble()) & mask) != 0) {
                chosen = entry;
                break;
            }
        }
        QJsonArray rgb = chosen.value(QStringLiteral("rgb")).toArray();
        const QJsonArray overrides = color.value(QStringLiteral("color_overrides")).toArray();
        const int channel = secondary ? 1 : 0;
        if (channel < overrides.size()) {
            const QJsonObject overrideColor = overrides[channel].toObject();
            if (overrideColor.value(QStringLiteral("enabled")).toBool()
                && overrideColor.value(QStringLiteral("rgb")).toArray().size() == 3)
                rgb = overrideColor.value(QStringLiteral("rgb")).toArray();
        }
        if (rgb.size() != 3) continue;
        const int index = color.value(QStringLiteral("index")).toInt();
        QString name = chosen.value(QStringLiteral("name")).toString();
        if (name.isEmpty()) name = QStringLiteral("Manufacturer %1").arg(index + 1);
        const QColor bodyColor = nativeColor(rgb);
        QVector<QColor> stripes;
        if (bodyPrimary) {
            stripes = stripeColors(entries, bodyColor);
            if (!positional) {
                for (const QJsonValue &entry : entries) {
                    for (const QJsonValue &slotName : entry.toObject().value(QStringLiteral("material_slots")).toArray()) {
                        namedSlots.insert(slotName.toString());
                    }
                }
            }
        }
        result.push_back({std::move(name), bodyColor, std::move(stripes), {}, index});
    }
    if (bodyPrimary) {
        const auto dependentSlots = stripeDependentSlots(namedSlots, positional);
        for (auto &preset : result) {
            if (!preset.stripeColors.isEmpty()) preset.dependentSlots = dependentSlots;
        }
    }

    return result;
}

void applyManufacturerStripePaint(LiveryPaintState &paint, int carId, const QString &game, quint32 selector,
                                  const QVector<quint64> &dependentSlots) {
    const QString &previousGame = paint.manufacturerGame.isEmpty() ? paint.game : paint.manufacturerGame;
    if (previousGame != game) releaseManufacturerStripePaint(paint, carId, kBodyPaint);
    paint.manufacturerGame = game;
    for (quint64 hash : dependentSlots) {
        paint.ensure(hash) = {hash, {}, {}, selector, 0};
    }
}

bool releaseManufacturerStripePaint(LiveryPaintState &paint, int carId, quint64 editedSlot) {
    if (!material_hashes::contains(kDefaultCarPaintGroups, editedSlot)
        && !material_hashes::contains(kLiveryPanels, editedSlot)
        && editedSlot != kManufacturerWingPlane && editedSlot != kManufacturerWingStruts) return false;
    const auto striped = selectedBodyStripe(paint, carId);
    if (!striped || !striped->dependentSlots.contains(editedSlot)) return false;
    const QColor color = striped->color;
    const LiveryPaintColor matte{true, {static_cast<quint8>(color.blue()), static_cast<quint8>(color.green()),
        static_cast<quint8>(color.red()), 255}};
    const int finish = matchingPaintFinish(kMattePaintFinish, QStringLiteral("FH6"), paint.game);
    for (quint64 hash : striped->dependentSlots) {
        auto &material = paint.ensure(hash);
        material = {hash};
        if (!material_hashes::contains(kLiveryPanels, hash)) {
            material.primary = matte;
            material.finish = finish >= 0 ? static_cast<quint32>(finish) : 0;
        }
    }
    paint.manufacturerGame.clear();

    return true;
}

std::optional<LiveryPaintState> manufacturerPaintForGame(const LiveryPaintState &paint, int carId, const QString &game) {
    if (paint.manufacturerGame.isEmpty() || paint.manufacturerGame == game) return std::nullopt;
    const auto striped = selectedBodyStripe(paint, carId);
    if (!striped) return std::nullopt;
    const auto presets = manufacturerPaintPresets(game, carId, kBodyPaint, false);
    const ManufacturerPaintPreset *equivalent = nullptr;
    for (const auto &preset : presets) {
        if (preset.dependentSlots.isEmpty() || !sameStripeColors(preset, *striped)) continue;
        if (equivalent == nullptr || preset.index == striped->index) equivalent = &preset;
    }
    LiveryPaintState result = paint;
    if (equivalent != nullptr) {
        result.materials.removeIf([&striped](const LiveryPaintMaterial &material) {
            return striped->dependentSlots.contains(material.materialHash);
        });
        applyManufacturerStripePaint(result, carId, game, static_cast<quint32>(equivalent->index),
                                     equivalent->dependentSlots);
    } else {
        releaseManufacturerStripePaint(result, carId, kBodyPaint);
    }

    return result;
}

QString paintFinishMaterialName(const QJsonObject &finish) {
    const QString suffix = QStringLiteral(".materialbin");
    QString path = finish.value(QStringLiteral("Material")).toString();
    if (path.isEmpty()) {
        path = finish.value(QStringLiteral("MaterialPath")).toString();
    }
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    QString material = path.mid(path.lastIndexOf(QLatin1Char('/')) + 1).toLower();
    if (material.endsWith(suffix)) {
        material.chop(suffix.size());
    }

    return material;
}

int matchingPaintFinish(quint32 code, const QString &sourceGame, const QString &targetGame) {
    if (code == 0) {
        return 0;
    }
    const auto &indices = finishIndices();
    const auto source = indices.constFind(sourceGame.isEmpty() ? QStringLiteral("FH6") : sourceGame);
    const auto target = indices.constFind(targetGame.isEmpty() ? QStringLiteral("FH6") : targetGame);
    if (source == indices.end() || target == indices.end()) {
        return -1;
    }

    return target->codes.value(source->materials.value(code), -1);
}

quint32 exportedPaintFinish(quint32 code, const QString &sourceGame, const QString &targetGame) {
    if (code == 0 || sourceGame == targetGame) {
        return code;
    }
    const int mapped = matchingPaintFinish(code, sourceGame, targetGame);
    if (mapped < 0) {
        throw std::runtime_error(QStringLiteral("paint finish %1 from %2 is unavailable in %3")
            .arg(code).arg(sourceGame.isEmpty() ? QStringLiteral("FH6") : sourceGame, targetGame).toStdString());
    }

    return static_cast<quint32>(mapped);
}

} // namespace fls
