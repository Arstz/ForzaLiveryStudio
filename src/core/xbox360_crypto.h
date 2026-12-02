#pragma once

#include <QByteArray>
#include <QString>

#include <optional>

namespace fls {

enum class ExportGameVersion;

enum class Xbox360KeySource { ProfileKeys, Executable, HorizonTitleUpdate, BaseKeys, Bundled };

struct Xbox360Credentials {
    QByteArray profileId;
    QByteArray keyData;
    Xbox360KeySource source = Xbox360KeySource::ProfileKeys;
};

enum class Xbox360FileKind { Unknown, Livery, Group };
enum class Xbox360Envelope { Unknown, Motorsport2, Sha1, Sha256, Motorsport2Encrypted };

struct Xbox360KeyRequirements {
    int profileIdSize;
    int aesKeySize;
    int hmacKeySize;
    bool bundled;
};

Xbox360FileKind xbox360FileKind(const QString &fileName);
Xbox360Envelope xbox360Envelope(const QByteArray &bytes);
Xbox360KeyRequirements xbox360KeyRequirements(ExportGameVersion game, Xbox360FileKind kind);
QByteArray xbox360ProfileId(const QString &hex);
bool xbox360SupportsEncryption(ExportGameVersion game, Xbox360FileKind kind);
bool xbox360SupportsExecutableKeys(ExportGameVersion game, Xbox360FileKind kind);
QByteArray decryptXbox360Asset(const QByteArray &bytes, ExportGameVersion game,
                              Xbox360FileKind kind, const Xbox360Credentials &credentials,
                              std::optional<quint32> *motorsport2LiveryGuid = nullptr);
QByteArray encryptXbox360Asset(const QByteArray &plain, ExportGameVersion game,
                              Xbox360FileKind kind, const Xbox360Credentials &credentials,
                              std::optional<quint32> motorsport2LiveryGuid = std::nullopt);

} // namespace fls
