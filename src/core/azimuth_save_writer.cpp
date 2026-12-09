#include "azimuth_save_writer.h"

#include "binary_io.h"
#include "header_codec.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QLockFile>
#include <QMap>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QTemporaryDir>

#include <limits>
#include <stdexcept>

namespace fls {
namespace {

constexpr char kCommitHeader[] = "Azimuth complete save revision v2";
constexpr char kRevisionsFolder[] = "revisions";
constexpr char kDataFolder[] = "data";
constexpr char kCommitFile[] = "commit";
constexpr char kHeaderFile[] = "header";
constexpr char kBigThumbnail[] = "bigThumb.png";
constexpr char kSmallThumbnail[] = "smallThumb.png";
constexpr char kGroupThumbnail[] = "thumb.png";
constexpr char kHorizon3GroupThumbnail[] = "thumb";
constexpr int kRevisionDigits = 16;
constexpr QSize kLiveryThumbnailSize(816, 459);
constexpr QSize kGroupThumbnailSize(256, 256);

struct ExistingAsset {
    QString path;
    HeaderMetadata header;
    QString groupThumbnail;
    quint64 latestRevision = 0;
};

void require(bool condition, const QString &message) {
    if (!condition) {
        throw std::runtime_error(message.toStdString());
    }
}

QStringList titleIds(ExportGameVersion game) {
    switch (game) {
    case ExportGameVersion::Horizon2:
        return {QStringLiteral("1A96545B"), QStringLiteral("5A9771A4")};
    case ExportGameVersion::Horizon3:
        return {QStringLiteral("4CE1DFAB")};
    case ExportGameVersion::Motorsport5:
        return {QStringLiteral("7B35D917")};
    case ExportGameVersion::Motorsport6:
        return {QStringLiteral("64F9397E")};
    default:
        return {};
    }
}

std::optional<quint64> profileId(const QString &name) {
    static const QRegularExpression pattern(QStringLiteral("^User_([0-9a-f]{1,16})$"),
                                             QRegularExpression::CaseInsensitiveOption);
    const auto match = pattern.match(name);
    if (!match.hasMatch()) {
        return std::nullopt;
    }

    return match.captured(1).toULongLong(nullptr, 16);
}

bool isLocalDirectory(const QFileInfo &info) {
    return info.isDir() && !info.isSymLink() && info.canonicalFilePath() == info.absoluteFilePath();
}

QByteArray profileCreatorTag(const QDir &profile) {
    const quint64 id = profileId(profile.dirName()).value();
    QByteArray tag;
    detail::appendLeU32(tag, static_cast<quint32>(id));
    detail::appendLeU32(tag, static_cast<quint32>(id >> 32));

    return tag;
}

QByteArray readFile(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }

    return file.readAll();
}

void writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    require(file.open(QIODevice::WriteOnly | QIODevice::NewOnly)
                && file.write(bytes) == bytes.size() && file.flush(),
            QStringLiteral("Could not write Azimuth file %1.").arg(QDir::toNativeSeparators(path)));
}

QByteArray commitFor(const QMap<QString, QByteArray> &files) {
    QByteArray commit = QByteArray(kCommitHeader) + "\nblobs " + QByteArray::number(files.size()) + '\n';
    for (auto file = files.cbegin(); file != files.cend(); ++file) {
        commit += QCryptographicHash::hash(file.value(), QCryptographicHash::Sha256).toHex();
        commit += ' ' + QByteArray::number(file.value().size()) + ' ' + file.key().toUtf8() + '\n';
    }

    return commit;
}

QString payloadName(bool livery) {
    return livery ? QStringLiteral("C_livery") : QStringLiteral("C_group");
}

bool validateRevision(const QDir &revision, bool livery, QString &groupThumbnail) {
    const QDir data(revision.filePath(QLatin1String(kDataFolder)));
    if (!isLocalDirectory(QFileInfo(data.absolutePath()))) {
        return false;
    }
    const auto entries = data.entryInfoList(QDir::Files | QDir::Hidden | QDir::System);
    QMap<QString, QByteArray> files;
    for (const auto &entry : entries) {
        if (entry.isSymLink()) {
            return false;
        }
        const QByteArray blob = readFile(entry.absoluteFilePath());
        if (blob.isEmpty()) {
            return false;
        }
        files.insert(entry.fileName(), blob);
    }
    groupThumbnail = files.contains(QLatin1String(kHorizon3GroupThumbnail))
        ? QLatin1String(kHorizon3GroupThumbnail) : QLatin1String(kGroupThumbnail);
    const bool expected = files.contains(payloadName(livery)) && files.contains(QLatin1String(kHeaderFile))
        && (livery ? files.contains(QLatin1String(kBigThumbnail)) && files.contains(QLatin1String(kSmallThumbnail))
                   : files.contains(groupThumbnail));
    const QFileInfo commit(revision.filePath(QLatin1String(kCommitFile)));

    return expected && commit.isFile() && !commit.isSymLink()
        && readFile(commit.absoluteFilePath()).replace("\r\n", "\n") == commitFor(files);
}

std::optional<ExistingAsset> inspectAsset(const QFileInfo &asset, const Project &project,
                                         ExportGameVersion game, const QByteArray &creatorTag, bool sourceMatch) {
    const QDir revisions(QDir(asset.absoluteFilePath()).filePath(QLatin1String(kRevisionsFolder)));
    if (!isLocalDirectory(asset) || !isLocalDirectory(QFileInfo(revisions.absolutePath()))) {
        return std::nullopt;
    }
    static const QRegularExpression revisionName(QStringLiteral("^[0-9a-fA-F]{16}$"));
    QMap<quint64, QFileInfo> entries;
    for (const auto &entry : revisions.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System)) {
        if (revisionName.match(entry.fileName()).hasMatch()) {
            entries.insert(entry.fileName().toULongLong(nullptr, 16), entry);
        }
    }
    auto entry = entries.cend();
    while (entry != entries.cbegin()) {
        --entry;
        if (!isLocalDirectory(entry.value())) {
            continue;
        }
        const QDir revision(entry.value().absoluteFilePath());
        QString groupThumbnail;
        if (!validateRevision(revision, project.isLivery, groupThumbnail)) {
            continue;
        }
        HeaderMetadata header;
        try {
            header = parseHeader(readFile(revision.filePath(QStringLiteral("data/header"))));
        } catch (const std::exception &) {
            continue;
        }
        if (header.formatVersion != nativeExportVersions(game).header
            || header.creatorTag != creatorTag || header.hasCarId != project.isLivery
            || (project.isLivery && header.carId != static_cast<quint32>(project.carId))
            || (!sourceMatch && header.name != project.name)) {
            return std::nullopt;
        }

        return ExistingAsset{asset.absoluteFilePath(), header, groupThumbnail, entries.lastKey()};
    }

    return std::nullopt;
}

QString assetPrefix(const Project &project) {
    return project.isLivery
        ? QStringLiteral("Livery_%1_").arg(project.carId, 4, 10, QLatin1Char('0'))
        : QStringLiteral("LayerGroup_");
}

std::optional<ExistingAsset> findAsset(const QDir &slot, const Project &project,
                                      ExportGameVersion game, const QByteArray &creatorTag) {
    const QString source = QFileInfo(project.sourceFolder).canonicalFilePath();
    const auto sourceParts = slot.relativeFilePath(source).split(QLatin1Char('/'));
    const QString prefix = assetPrefix(project);
    const QString sourceAsset = !source.isEmpty() && sourceParts.size() == 4
            && sourceParts.at(1) == QLatin1String(kRevisionsFolder) && sourceParts.at(3) == QLatin1String(kDataFolder)
        ? sourceParts.front() : QString();
    std::optional<ExistingAsset> match;
    bool ambiguous = false;
    for (const auto &entry : slot.entryInfoList({prefix + QLatin1Char('*')}, QDir::Dirs | QDir::NoDotAndDotDot)) {
        const bool sourceMatch = entry.fileName() == sourceAsset;
        const auto found = inspectAsset(entry, project, game, creatorTag, sourceMatch);
        if (found && sourceMatch) {
            return found;
        }
        if (found) {
            ambiguous = match.has_value();
            match = found;
        }
    }
    require(!ambiguous, QStringLiteral("Several Azimuth assets match this name and profile. Give the project a unique name."));

    return match;
}

QString newAssetName(const QDir &slot, const Project &project, ExportGameVersion game, QDateTime &createdAt) {
    const QString prefix = assetPrefix(project);
    if (!project.isLivery && game == ExportGameVersion::Motorsport6) {
        QString name;
        do {
            name = prefix + QString::number(QRandomGenerator::global()->bounded(100'000, 1'000'000));
        } while (QFileInfo::exists(slot.filePath(name)));

        return name;
    }
    const QString stem = project.isLivery ? prefix : prefix + QStringLiteral("0000_");
    QString name = stem + createdAt.toString(QStringLiteral("yyyyMMddHHmmss"));
    while (QFileInfo::exists(slot.filePath(name))) {
        createdAt = createdAt.addSecs(1);
        name = stem + createdAt.toString(QStringLiteral("yyyyMMddHHmmss"));
    }

    return name;
}

void setCreationTime(HeaderMetadata &header, const QDateTime &createdAt) {
    const QDate date = createdAt.date();
    const QTime time = createdAt.time();
    QByteArray fields;
    detail::appendLeU16(fields, static_cast<quint16>(date.dayOfWeek() % 7));
    detail::appendLeU16(fields, static_cast<quint16>(date.day()));
    detail::appendLeU16(fields, static_cast<quint16>(time.hour()));
    detail::appendLeU16(fields, static_cast<quint16>(time.minute()));
    detail::appendLeU16(fields, static_cast<quint16>(time.second()));
    detail::appendLeU16(fields, static_cast<quint16>(time.msec()));
    header.year = static_cast<quint16>(date.year());
    header.month = static_cast<quint8>(date.month());
    header.day = 0;
    header.fieldBlock.replace(0, fields.size(), fields);
}

QByteArray encodeThumbnail(const QImage &image, bool livery) {
    QBuffer buffer;
    const QImage thumbnail = image.scaled(azimuthThumbnailSize(livery), Qt::IgnoreAspectRatio,
                                           Qt::SmoothTransformation).convertToFormat(QImage::Format_RGBA8888);
    require(!thumbnail.isNull() && buffer.open(QIODevice::WriteOnly) && thumbnail.save(&buffer, "PNG"),
            QStringLiteral("Could not encode the Azimuth thumbnail."));

    return buffer.data();
}

} // namespace

bool supportsAzimuthExport(ExportGameVersion game) {
    return !titleIds(game).isEmpty();
}

AzimuthExportTarget inspectAzimuthProfile(const QString &path, ExportGameVersion game) {
    const QStringList titles = titleIds(game);
    const QFileInfo selected(path);
    require(!titles.isEmpty() && selected.isAbsolute() && selected.isDir(),
            QStringLiteral("Select an existing Azimuth save profile for this game."));
    QDir directory(selected.canonicalFilePath());
    if (directory.dirName() == QStringLiteral("player-1")) {
        QStringList profiles;
        for (const auto &entry : directory.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (profileId(entry.fileName()) && isLocalDirectory(entry)
                && isLocalDirectory(QFileInfo(QDir(entry.absoluteFilePath()).filePath(QLatin1String(kRevisionsFolder))))) {
                profiles.append(entry.fileName());
            }
        }
        require(profiles.size() == 1 && directory.cd(profiles.front()),
                QStringLiteral("Select the User_… profile folder inside player-1."));
    }
    const QDir profile = directory;
    require(profileId(profile.dirName()).has_value()
                && isLocalDirectory(QFileInfo(profile.filePath(QLatin1String(kRevisionsFolder))))
                && directory.cdUp() && directory.dirName() == QStringLiteral("player-1")
                && directory.cdUp() && directory.dirName() == QStringLiteral("saves")
                && directory.cdUp() && titles.contains(directory.dirName(), Qt::CaseInsensitive)
                && directory.cdUp() && directory.dirName() == QStringLiteral("titles"),
            QStringLiteral("Select the Azimuth User_… profile folder for the selected game."));

    return {profile.absolutePath(), game};
}

QSize azimuthThumbnailSize(bool livery) {
    return livery ? kLiveryThumbnailSize : kGroupThumbnailSize;
}

QString exportAzimuthAsset(const AzimuthExportTarget &target, Project project, const QImage &thumbnail,
                           const SpriteSizeFn &spriteSize, const ExportLayerChoices &choices) {
    const QDir profile(inspectAzimuthProfile(target.profilePath, target.game).profilePath);
    const QDir slot(QFileInfo(profile.absolutePath()).absolutePath());
    const QByteArray creatorTag = profileCreatorTag(profile);
    require(!project.name.trimmed().isEmpty() && (!project.isLivery || project.carId > 0),
            QStringLiteral("The Azimuth asset needs a name and a target car for a livery."));
    QLockFile lock(slot.filePath(QStringLiteral(".fls-azimuth-export.lock")));
    require(lock.tryLock(), QStringLiteral("Another Forza Livery Studio export is using this Azimuth save."));

    const auto previous = findAsset(slot, project, target.game, creatorTag);
    require(!previous || previous->latestRevision < std::numeric_limits<quint64>::max(),
            QStringLiteral("The Azimuth revision number cannot be incremented."));
    QDateTime createdAt = QDateTime::currentDateTime();
    const QString assetName = previous ? QFileInfo(previous->path).fileName()
                                       : newAssetName(slot, project, target.game, createdAt);
    const quint64 next = previous ? previous->latestRevision + 1 : 1;
    const QString revisionName = QStringLiteral("%1").arg(next, kRevisionDigits, 16, QLatin1Char('0'));
    const QString relativeRevision = QLatin1String(kRevisionsFolder) + QLatin1Char('/') + revisionName;
    auto header = previous ? previous->header : project.headerMetadata.value_or(
        defaultDraftHeader(project.name, {}, static_cast<quint32>(project.carId)));
    if (!previous) {
        setCreationTime(header, createdAt);
    }
    header.creatorTag = creatorTag;
    project.headerMetadata = header;
    const NativeAssetData asset = encodeNativeGameAsset(project, target.game, spriteSize, choices);
    const QByteArray png = encodeThumbnail(thumbnail, project.isLivery);
    const QString groupThumbnail = previous ? previous->groupThumbnail : QLatin1String(
        target.game == ExportGameVersion::Horizon3 ? kHorizon3GroupThumbnail : kGroupThumbnail);
    QMap<QString, QByteArray> files{{payloadName(project.isLivery), asset.artwork},
                                   {QLatin1String(kHeaderFile), asset.header},
                                   {project.isLivery ? QLatin1String(kBigThumbnail) : groupThumbnail, png}};
    if (project.isLivery) {
        files.insert(QLatin1String(kSmallThumbnail), png);
    }
    QTemporaryDir staging(slot.filePath(QStringLiteral(".fls-azimuth-XXXXXX")));
    require(staging.isValid(), QStringLiteral("Could not stage the Azimuth revision."));
    const QDir stagedAsset(staging.filePath(assetName));
    const QDir stagedRevision(stagedAsset.filePath(relativeRevision));
    const QDir data(stagedRevision.filePath(QLatin1String(kDataFolder)));
    require(QDir().mkpath(data.absolutePath()), QStringLiteral("Could not create the staged Azimuth revision."));
    for (auto file = files.cbegin(); file != files.cend(); ++file) {
        writeFile(data.filePath(file.key()), file.value());
    }
    writeFile(stagedRevision.filePath(QLatin1String(kCommitFile)), commitFor(files));
    QString verifiedThumbnail;
    require(validateRevision(stagedRevision, project.isLivery, verifiedThumbnail),
            QStringLiteral("The staged Azimuth revision failed verification."));
    const QDir destination(slot.filePath(assetName));
    const QString revisionPath = destination.filePath(relativeRevision);
    const QString stagedPath = previous ? stagedRevision.absolutePath() : stagedAsset.absolutePath();
    const QString publishPath = previous ? revisionPath : destination.absolutePath();
    require((!previous || isLocalDirectory(QFileInfo(destination.filePath(QLatin1String(kRevisionsFolder)))))
                && !QFileInfo::exists(publishPath) && QDir().rename(stagedPath, publishPath),
            QStringLiteral("Could not publish the new Azimuth revision. Check the save folder and try again."));

    return revisionPath;
}

} // namespace fls
