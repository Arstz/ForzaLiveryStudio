#pragma once

#include "vinyl_decoder.h"

#include <QByteArrayView>

namespace fls {
enum class ExportGameVersion;
}

namespace fls::detail {

inline constexpr char kXbox360LiveryMagic[] = "crlv";
inline constexpr char kXbox360GroupMagic[] = "lvyg";
inline constexpr int kMotorsport2GroupHeaderSize = 32;

struct Xbox360Livery {
    QVector<LiverySection> sections;
    QVector<int> sectionCounts;
    LiveryPaintState paint;
    QString creatorName;
    int carId = 0;
    bool locked = false;
};

bool isMotorsport2Livery(const QByteArray &bytes);
bool isMotorsport2LiveryContainer(const QByteArray &bytes);
bool isMotorsport2Group(const QByteArray &bytes);
bool isXbox360LiveryPayload(const QByteArray &bytes);
int motorsport2CarIdForName(const QString &name);
bool normalizeMotorsport2Sections(Project &project, bool rightAlreadyNormalized = false);
Matrix3 liveryEditorOrientation(const Project &project, int slot);
enum class Motorsport2SectionOrientation { Current, Legacy };
void reorientMotorsport2LiverySections(Project &project,
    Motorsport2SectionOrientation orientation = Motorsport2SectionOrientation::Current);
QString motorsport2CreatorName(const QByteArray &bytes);
QByteArray inflateXbox360CompressionBlock(QByteArrayView &blocks, int maximumSize);
void appendXbox360CompressionBlock(QByteArray &blocks, QByteArrayView payload);
QByteArray inflateMotorsport2Livery(const QByteArray &bytes);
QByteArray deflateMotorsport2Livery(const QByteArray &payload);
Xbox360Livery readXbox360Livery(const QByteArray &bytes);
VinylGroup readXbox360Group(const QByteArray &bytes);
QByteArray encodeXbox360Vinyl(const Project &project, ExportGameVersion game, const QByteArray &creatorTag);

} // namespace fls::detail
