#include "positional_paint.h"

#include "binary_io.h"
#include "material_hashes.h"
#include "paint_database.h"

#include <algorithm>
#include <array>
#include <optional>
#include <stdexcept>

namespace fls {
namespace {

constexpr int kRecordSize = kPositionalPaintRecordSize;
constexpr int kBlockOverhead = kPositionalPaintBlockOverhead;
constexpr int kLiveryOverlaySlot = 1;
constexpr int kRimsSlot = 6;
constexpr int kRimGroup2Slot = 30;
constexpr int kRimBarrelSlot = 32;
constexpr char kLiveryOverlayEnabled = '\0';
constexpr char kLiveryOverlayDisabled = '\x01';
constexpr quint32 kCustomColorSelector = 0xffffffffu;
constexpr std::array<int, 3> kRecordCounts = {20, 30, 34};
using namespace material_hashes::binding;

struct RimGroup {
    int slot;
    quint64 hash;
    int channel;
};

constexpr std::array<RimGroup, 2> kRimGroups = {{
    {kRimGroup2Slot, kRims2, 1},
    {kRimBarrelSlot, kRimsInner, 2},
}};

quint64 rimGroupHash(quint64 hash) {
    for (const auto &group : kRimGroups) {
        if (hash == group.hash || hash == kFrontWheelPaint[group.channel]
            || hash == kRearWheelPaint[group.channel]) return group.hash;
    }

    return kRims;
}

bool validPaintBlock(const QByteArray &block) {
    const int recordCount = (static_cast<int>(block.size()) - kBlockOverhead) / kRecordSize;
    if (block.size() != kBlockOverhead + recordCount * kRecordSize
        || std::find(kRecordCounts.begin(), kRecordCounts.end(), recordCount) == kRecordCounts.end()
        || static_cast<quint8>(block.front()) > 1
        || block[block.size() - 2] != '\0'
        || static_cast<quint8>(block.back()) > 1) {
        return false;
    }
    for (int slot = 0; slot < recordCount; ++slot) {
        if (!detail::bytesAt(block, 1 + slot * kRecordSize, {1, 1})) {
            return false;
        }
    }

    return true;
}

LiveryPaintMaterial decodeRecord(const QByteArray &record, quint64 hash) {
    LiveryPaintMaterial material;
    material.materialHash = hash;
    material.primary.enabled = record[2] != 0;
    material.secondary.enabled = record[7] != 0;
    for (int channel = 0; channel < 4; ++channel) {
        material.primary.bgra[channel] = static_cast<quint8>(record[3 + channel]);
        material.secondary.bgra[channel] = static_cast<quint8>(record[8 + channel]);
    }
    material.manufacturerSelector = detail::readLeU32(record, 27);
    material.finish = detail::readLeU32(record, 31);

    return material;
}

QByteArray defaultRecord(int slot) {
    QByteArray record(kRecordSize, '\0');
    QByteArray selector;
    const bool selectable = (slot >= 5 && slot <= 7) || slot >= 12;
    record[0] = '\x01';
    record[1] = '\x01';
    detail::appendLeU32(selector, selectable ? kCustomColorSelector : 0);
    record.replace(27, selector.size(), selector);

    return record;
}

void patchRecord(QByteArray &record, const LiveryPaintMaterial &material,
                 const QString &sourceGame, const QString &targetGame, bool authored, bool edited) {
    QByteArray selectors;
    quint32 finish = exportedPaintFinish(material.finish, sourceGame, targetGame);
    const bool custom = material.manufacturerSelector == kCustomColorSelector;
    if ((authored || edited) && finish == 0 && custom && material.materialHash != kWindowGlass
        && (material.primary.enabled || material.secondary.enabled)) {
        finish = 1;
    }
    record[2] = material.primary.enabled ? '\x01' : '\0';
    record[7] = material.secondary.enabled ? '\x01' : '\0';
    for (int channel = 0; channel < 4; ++channel) {
        record[3 + channel] = static_cast<char>(material.primary.bgra[channel]);
        record[8 + channel] = static_cast<char>(material.secondary.bgra[channel]);
    }
    detail::appendLeU32(selectors, material.manufacturerSelector);
    detail::appendLeU32(selectors, finish);
    record.replace(27, selectors.size(), selectors);
    if (authored && material.primary.enabled && material.materialHash != kWindowGlass) {
        for (const int offset : {12, 17, 22}) {
            record[offset] = '\x01';
        }
    }
}

LiveryPaintMaterial normalizedWheelPaint(LiveryPaintMaterial material) {
    material.materialHash = kRims;
    if (!material.primary.enabled) material.primary = {};
    if (!material.secondary.enabled) material.secondary = {};
    if (material.manufacturerSelector == kCustomColorSelector && material.finish == 0) {
        if (material.primary.enabled || material.secondary.enabled) material.finish = 1;
        else material.manufacturerSelector = 0;
    }

    return material;
}

void mergeWheelPaint(std::optional<LiveryPaintMaterial> &shared, const LiveryPaintMaterial &material) {
    const auto normalized = normalizedWheelPaint(material);

    if (shared && *shared != normalized) {
        throw std::runtime_error("destination requires shared wheel paint");
    }
    shared = normalized;
}

std::optional<LiveryPaintMaterial> wheelOverride(const LiveryPaintState &state) {
    std::optional<LiveryPaintMaterial> result;
    const LiveryPaintMaterial *base = state.find(kRims);
    for (const auto &hashes : {kFrontWheelPaint, kRearWheelPaint}) {
        for (const quint64 hash : hashes) {
            const LiveryPaintMaterial *material = state.find(hash);
            if (material == nullptr) {
                continue;
            }
            mergeWheelPaint(result, *material);
        }
    }
    if (result) {
        for (const auto &hashes : {kFrontWheelPaint, kRearWheelPaint}) {
            const bool present = std::any_of(hashes.begin(), hashes.end(), [&state](quint64 hash) {
                return state.find(hash) != nullptr;
            });
            if (!present) mergeWheelPaint(result, base ? *base : LiveryPaintMaterial{});
        }
    }

    return result;
}

bool isManufacturerPaint(const LiveryPaintMaterial &paint) {
    return paint.finish == 0 && paint.manufacturerSelector != kCustomColorSelector;
}

bool hasStripedPreset(const LiveryPaintMaterial &body, const QString &game, int carId) {
    const auto presets = manufacturerPaintPresets(game, carId, kBodyPaint, false, ManufacturerPaintColorSource::Palette);

    return std::any_of(presets.cbegin(), presets.cend(), [&body](const ManufacturerPaintPreset &preset) {
        return preset.index == static_cast<int>(body.manufacturerSelector) && !preset.dependentSlots.isEmpty();
    });
}

bool retainsLiveryOverlay(const QByteArray &source, const LiveryPaintMaterial &body) {
    if (source.isEmpty() || source.back() != kLiveryOverlayEnabled || !isManufacturerPaint(body)) return false;
    const auto retainedBody = decodeRecord(source.mid(1, kRecordSize), kBodyPaint);

    return isManufacturerPaint(retainedBody) && retainedBody.manufacturerSelector == body.manufacturerSelector;
}

} // namespace

QByteArray positionalPaintBlock(const QByteArray &payload) {
    const int artwork = payload.indexOf(QByteArray("gyvl", 4));
    if (artwork < 4) {
        return {};
    }
    const qint64 stats = static_cast<qint64>(artwork) + detail::readLeU32(payload, artwork - 4);
    if (stats < artwork || stats + 28 > payload.size()) {
        return {};
    }
    const bool tagged = payload.mid(stats, 4) == QByteArray("yrvl", 4);
    const qint64 start = stats + (tagged ? 36 : 28);
    if (tagged && payload.mid(start - 4, 4) != QByteArray("yrvl", 4)) {
        return {};
    }
    for (const int count : kRecordCounts) {
        const int size = kBlockOverhead + count * kRecordSize;
        const qint64 end = start + size;
        if (end > payload.size()
            || (tagged ? payload.mid(end, 4) != QByteArray("yrvl", 4) : end != payload.size())) {
            continue;
        }
        const QByteArray block = payload.mid(start, size);
        if (validPaintBlock(block)) {
            return block;
        }
    }

    return {};
}

QString positionalPaintGame(const QByteArray &payload, int recordCount) {
    const bool motorsport = payload.mid(41, 4) == QByteArray("yrvl", 4)
        && detail::readLeU32(payload, 4) == 2;
    const quint32 version = detail::readLeU32(payload, motorsport ? 45 : 29);
    if (motorsport) {
        return QStringLiteral("FM2023");
    }
    if (recordCount == 20) {
        return version == 2 ? QStringLiteral("FM5") : QStringLiteral("FH2");
    }
    if (recordCount == 30) {
        return version == 5 ? QStringLiteral("FM6")
            : version == 6 ? QStringLiteral("FH3") : QStringLiteral("FM7");
    }

    return version >= 18 ? QStringLiteral("FH5") : QStringLiteral("FH4");
}

LiveryPaintState decodePositionalPaint(const QByteArray &block, const QString &game) {
    LiveryPaintState state;
    if (!validPaintBlock(block)) {
        throw std::runtime_error("invalid positional paint block");
    }
    state.positionalSource = block;
    state.game = game;
    for (int slot = 0; slot < static_cast<int>(kPositionalPaintSlots.size()); ++slot) {
        const quint64 hash = kPositionalPaintSlots[slot];
        if (hash != 0) {
            state.materials.push_back(decodeRecord(block.mid(1 + slot * kRecordSize, kRecordSize), hash));
        }
    }

    return state;
}

std::optional<quint32> positionalLiveryOverlaySelector(const LiveryPaintState &paint) {
    const auto *body = paint.find(kBodyPaint);
    const auto &source = paint.positionalSource;
    if (body == nullptr || !isManufacturerPaint(*body)) return std::nullopt;
    if (!paint.manufacturerGame.isEmpty() || !validPaintBlock(source)) return body->manufacturerSelector;
    if (!retainsLiveryOverlay(source, *body)) return std::nullopt;
    const auto overlay = decodeRecord(source.mid(1 + kLiveryOverlaySlot * kRecordSize, kRecordSize), kLegacyLiveryOverlay);

    return isManufacturerPaint(overlay) ? std::optional<quint32>(overlay.manufacturerSelector) : std::nullopt;
}

std::vector<quint64> wheelPaintBindings(quint64 hash) {
    const quint64 group = rimGroupHash(hash);
    std::vector<quint64> bindings{hash};
    if (group != kRims && group != hash) bindings.push_back(group);
    if (hash != kRims) bindings.push_back(kRims);

    return bindings;
}

void expandPositionalWheelPaint(LiveryPaintState &paint) {
    const auto &source = paint.positionalSource;
    const auto *shared = paint.find(kRims);
    if (!shared || !validPaintBlock(source) || source.size() < kBlockOverhead + (kRimBarrelSlot + 1) * kRecordSize
        || decodeRecord(source.mid(1 + kRimsSlot * kRecordSize, kRecordSize), kRims) != *shared) return;

    for (const auto &group : kRimGroups) {
        if (paint.find(group.hash)) continue;
        const auto record = decodeRecord(source.mid(1 + group.slot * kRecordSize, kRecordSize), group.hash);
        if (hasSelectedPaint(record) || record.finish != 0) paint.ensure(group.hash) = record;
    }
}

void applySharedWheelPaint(LiveryPaintState &paint, const QVector<LiveryPaintMaterial> &wheelSlots) {
    QHash<quint64, std::optional<LiveryPaintMaterial>> groups;
    const auto *base = paint.find(kRims);

    if (wheelSlots.isEmpty()) return;
    if (!paint.positionalSource.isEmpty() && std::none_of(wheelSlots.cbegin(), wheelSlots.cend(),
            [&paint](const LiveryPaintMaterial &slot) {
                return slot.materialHash != kRims && paint.find(slot.materialHash) != nullptr;
            })) return;
    for (const auto &material : wheelSlots) mergeWheelPaint(groups[rimGroupHash(material.materialHash)], material);
    if (!groups.contains(kRims)) groups[kRims] = groups.value(rimGroupHash(wheelSlots.front().materialHash));
    if (base && normalizedWheelPaint(*base) == *groups.value(kRims)) groups[kRims] = *base;
    paint.materials.removeIf([](const LiveryPaintMaterial &material) {
        return isWheelPaintBinding(material.materialHash);
    });
    for (auto it = groups.cbegin(); it != groups.cend(); ++it) {
        auto &material = paint.ensure(it.key());
        material = *it.value();
        material.materialHash = it.key();
    }
}

QByteArray encodePositionalPaint(const Project &project, int recordCount, const QString &game) {
    const auto projected = manufacturerPaintForGame(project.liveryPaint, project.carId, game);
    const auto &state = projected ? *projected : project.liveryPaint;
    const QByteArray source = validPaintBlock(state.positionalSource)
        ? state.positionalSource : positionalPaintBlock(project.liverySource);
    const int sourceCount = source.isEmpty() ? 0
        : (static_cast<int>(source.size()) - kBlockOverhead) / kRecordSize;
    const QString sourceGame = state.game.isEmpty() && sourceCount > 0
        ? positionalPaintGame(project.liverySource, sourceCount) : state.game;
    const std::optional<LiveryPaintMaterial> wheels = wheelOverride(state);
    const auto *body = state.find(kBodyPaint);
    const bool selectedPreset = state.manufacturerGame == game
        || (source.isEmpty() && state.manufacturerGame.isEmpty());
    const auto *stripedBody = selectedPreset && body != nullptr && isManufacturerPaint(*body)
        && hasStripedPreset(*body, game, project.carId) ? body : nullptr;
    QByteArray block(1, source.isEmpty() ? '\0' : source.front());
    bool changedWheels = false;
    if (std::find(kRecordCounts.begin(), kRecordCounts.end(), recordCount) == kRecordCounts.end()) {
        throw std::runtime_error("invalid destination paint record count");
    }
    if (!wheels && recordCount <= kRimGroup2Slot) {
        std::optional<LiveryPaintMaterial> shared;
        if (const auto *rim = state.find(kRims)) mergeWheelPaint(shared, *rim);
        for (const auto &group : kRimGroups) {
            if (const auto *material = state.find(group.hash)) mergeWheelPaint(shared, *material);
        }
    }
    for (int slot = 0; slot < recordCount; ++slot) {
        const quint64 hash = slot < static_cast<int>(kPositionalPaintSlots.size()) ? kPositionalPaintSlots[slot] : 0;
        const bool retained = slot < sourceCount;
        QByteArray record = retained ? source.mid(1 + slot * kRecordSize, kRecordSize) : defaultRecord(slot);
        const LiveryPaintMaterial *material = hash == kRims && wheels ? &*wheels : state.find(hash);
        if (hash != 0 && material != nullptr) {
            const LiveryPaintMaterial previous = decodeRecord(record, hash);
            const bool changed = !retained || previous != *material;
            if (changed || sourceGame != game) {
                patchRecord(record, *material, sourceGame, game, !retained, changed);
            }
            if (hash == kRims) {
                changedWheels = changed;
            }
        } else if (slot == kLiveryOverlaySlot && stripedBody != nullptr) {
            patchRecord(record, *stripedBody, sourceGame, game, !retained, true);
        } else if (retained && sourceGame != game) {
            QByteArray finish;
            detail::appendLeU32(finish, exportedPaintFinish(detail::readLeU32(record, 31), sourceGame, game));
            record.replace(31, finish.size(), finish);
        }
        if (slot >= kRimGroup2Slot) {
            const LiveryPaintMaterial *rim = nullptr;
            for (const auto &group : kRimGroups) {
                if (!wheels && group.slot == slot) rim = state.find(group.hash);
            }
            if (!rim && (changedWheels || !retained)) rim = wheels ? &*wheels : state.find(kRims);
            if (rim != nullptr) {
                patchRecord(record, *rim, sourceGame, game, !retained, true);
            }
        }
        block.append(record);
    }
    const auto exportedBody = decodeRecord(block.mid(1, kRecordSize), kBodyPaint);
    const bool retainsOverlay = state.manufacturerGame.isEmpty() && retainsLiveryOverlay(source, exportedBody);
    block.append('\0');
    block.append(stripedBody != nullptr || retainsOverlay ? kLiveryOverlayEnabled : kLiveryOverlayDisabled);

    return block;
}

} // namespace fls
