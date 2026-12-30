#pragma once

#include "core_types.h"

#include <vector>

namespace fls {

inline constexpr int kPositionalPaintRecordSize = 40;
inline constexpr int kPositionalPaintBlockOverhead = 3;

QByteArray positionalPaintBlock(const QByteArray &payload);
QString positionalPaintGame(const QByteArray &payload, int recordCount);
LiveryPaintState decodePositionalPaint(const QByteArray &block, const QString &game);
std::optional<quint32> positionalLiveryOverlaySelector(const LiveryPaintState &paint);
std::vector<quint64> wheelPaintBindings(quint64 hash);
void expandPositionalWheelPaint(LiveryPaintState &paint);
void applySharedWheelPaint(LiveryPaintState &paint, const QVector<LiveryPaintMaterial> &wheelSlots);
QByteArray encodePositionalPaint(const Project &project, int recordCount, const QString &game);

} // namespace fls
