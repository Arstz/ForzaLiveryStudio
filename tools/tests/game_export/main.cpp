#include "binary_io.h"
#include "azimuth_save_writer.h"
#include "cgroup_codec.h"
#include "game_export.h"
#include "header_codec.h"
#include "layer.h"
#include "livery_codec.h"
#include "project_codec.h"
#include "raster_decals.h"
#include "vinyl_decoder.h"
#include "vinyl_flattener.h"
#include "vinyl_framing.h"
#include "wgs_save_reader.h"
#include "xbox360_vinyl.h"

#include <QtCore>
#include <QtEndian>
#include <QImage>

#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <tuple>

namespace {

constexpr int kLeftSlot = 3;
constexpr int kRightSlot = 4;
constexpr int kWingSlot = 5;

void require(bool condition, const QString &message) {
    if (!condition) {
        throw std::runtime_error(message.toStdString());
    }
}

QByteArray readFile(const QString &path) {
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), QStringLiteral("read failed: %1").arg(path));
    return file.readAll();
}

std::unique_ptr<fls::scene::Shape> makeShape(int index) {
    auto shape = std::make_unique<fls::scene::Shape>();
    shape->id = QString::number(index);
    shape->setVectorShape(101);
    shape->x = index * 3.0;
    shape->y = index * -2.0;
    shape->scaleX = 0.25;
    shape->scaleY = 0.5;
    shape->rotation = index * 0.25;
    shape->color = {20, 40, 80, 255};
    return shape;
}

fls::Project makeLivery(int sectionCount, bool nested = false) {
    fls::Project project;
    project.isLivery = true;
    project.name = QStringLiteral("Native export");
    project.carId = 1069;
    project.root = std::make_unique<fls::scene::Group>();
    project.headerMetadata = fls::defaultDraftHeader(project.name, QStringLiteral("Exporter"), project.carId);
    for (int slot = 0; slot < sectionCount; ++slot) {
        auto section = std::make_unique<fls::scene::Group>();
        section->isLiverySection = true;
        section->liverySectionSlot = slot;
        section->name = QString::number(slot);
        if (nested) {
            auto group = std::make_unique<fls::scene::Group>();
            group->x = 12.0;
            group->y = -8.0;
            auto first = makeShape(slot * 2);
            first->mask = true;
            group->append(std::move(first));
            group->append(makeShape(slot * 2 + 1));
            section->append(std::move(group));
        } else {
            section->append(makeShape(slot));
        }
        project.root->append(std::move(section));
    }
    return project;
}

int shapeCount(const fls::scene::Layer &layer) {
    if (layer.kind() == fls::scene::LayerKind::Shape) {
        return 1;
    }
    int count = 0;
    if (layer.kind() == fls::scene::LayerKind::Group) {
        for (const auto &child : static_cast<const fls::scene::Group &>(layer).children) {
            count += shapeCount(*child);
        }
    }
    return count;
}

void testExportWarningChoices() {
    using Game = fls::ExportGameVersion;
    for (const auto game : {Game::Horizon6, Game::Horizon2, Game::Horizon4, Game::Motorsport2023,
                             Game::Motorsport4, Game::Motorsport2}) {
        auto project = makeLivery(1);
        auto &section = static_cast<fls::scene::Group &>(*project.root->children.front());
        auto mask = makeShape(1);
        mask->mask = true;
        section.append(std::move(mask));
        auto logo = makeShape(2);
        logo->setRasterShape(32767, 256, 256, "FH6");
        section.append(std::move(logo));
        auto shape = makeShape(3);
        shape->setVectorShape(fls::isXbox360ExportGame(game) ? 2633 : 1001);
        section.append(std::move(shape));
        auto hidden = makeShape(4);
        hidden->setRasterShape(32767);
        auto hiddenGroup = std::make_unique<fls::scene::Group>();
        hiddenGroup->visible = false;
        hiddenGroup->append(std::move(hidden));
        section.append(std::move(hiddenGroup));

        const auto warnings = fls::exportLayerWarnings(project, game);
        const bool masksUnsupported = !fls::exportGameSupportsMasks(game);
        const QString context = fls::exportGameCode(game);
        require(warnings.logos == 1 && warnings.shapes == 1 && warnings.masks == quint64(masksUnsupported),
                context + " warning counts");
        const auto count = [&](fls::ExportLayerChoices choices) {
            const auto raw = fls::encodeGameLiveryPayload(project, game, choices);
            const auto parsed = fls::isXbox360ExportGame(game)
                ? fls::parseLiveryAsset(raw) : fls::parseInflatedLiveryPayload(raw);
            return parsed.sectionCounts.value(0);
        };
        require(count({false, false, false}) == (masksUnsupported ? 1 : 2), context + " discard warnings");
        require(count({false, true, false}) == (masksUnsupported ? 2 : 3), context + " keep warned logo");
        require(count({true, true, true}) == 4, context + " keep all warned layers");
        require(shapeCount(*project.root) == 5 && fls::exportMaskedLayerCount(project) == 1,
                context + " export choices must not mutate the project");
    }
}

void testHorizon2ShapeIds() {
    using Game = fls::ExportGameVersion;
    const std::array<quint16, 5> editorIds{101, 2001, 3001, 1201, 1240};
    fls::Project livery = makeLivery(1);
    fls::Project vinylGroup;
    auto &section = static_cast<fls::scene::Group &>(*livery.root->children.front());
    section.takeAt(0);
    for (const quint16 id : editorIds) {
        auto shape = makeShape(id);
        shape->setVectorShape(id);
        vinylGroup.root->append(shape->clone());
        section.append(std::move(shape));
    }

    const auto expectWireIds = [](const QByteArray &bytes, const fls::detail::VinylRecordStream &stream,
                                  const QVector<quint16> &expected, const QString &label) {
        require(stream.complete, label + " framing");
        QVector<quint16> ids;
        for (const auto &record : stream.records) {
            if (record.group) {
                for (const auto &shape : record.group->shapes) {
                    require(shape.size() == 31 && bytes.at(shape.start) == '\x01', label + " shape framing");
                    ids.push_back(qFromLittleEndian<quint16>(bytes.constData() + shape.start + 1));
                }
            }
        }
        require(ids == expected, label + " wire IDs");
    };
    for (const auto game : {Game::Horizon2, Game::Horizon3}) {
        const QVector<quint16> expected = game == Game::Horizon2
            ? QVector<quint16>{101, 2000, 3000, 1201, 1240} : QVector<quint16>{101, 2001, 3001};
        const QString label = fls::exportGameCode(game);
        const auto liveryData = fls::encodeNativeGameAsset(livery, game, {}, {});
        const auto payload = fls::parseLiveryAsset(liveryData.artwork);
        expectWireIds(payload.body, fls::detail::readVinylRecordStream(payload.body, true), expected,
                      label + " livery");
        const auto groupData = fls::encodeNativeGameAsset(vinylGroup, game, {}, {});
        const auto groupBytes = fls::inflateContainer(groupData.artwork);
        expectWireIds(groupBytes, fls::detail::readStandaloneVinylRecords(groupBytes), expected,
                      label + " vinyl group");
    }
}

void testAzimuthSaveExports(const QString &root) {
    using Game = fls::ExportGameVersion;
    const std::array titles{
        std::pair{Game::Horizon2, "1A96545B"}, std::pair{Game::Horizon2, "5A9771A4"},
        std::pair{Game::Horizon3, "4CE1DFAB"}, std::pair{Game::Motorsport5, "7B35D917"},
        std::pair{Game::Motorsport6, "64F9397E"},
    };
    QImage thumbnail(64, 64, QImage::Format_RGBA8888);
    thumbnail.fill(Qt::blue);
    for (const auto &[game, title] : titles) {
        const QString slot = QDir(root).filePath(QStringLiteral("azimuth/titles/%1/saves/player-1").arg(title));
        const QString profile = QDir(slot).filePath(QStringLiteral("User_9000000000000"));
        require(QDir().mkpath(QDir(profile).filePath(QStringLiteral("revisions"))), "Azimuth profile fixture");
        const auto target = fls::inspectAzimuthProfile(slot, game);
        require(target.profilePath == profile, "Azimuth profile selection");
        for (const bool livery : {false, true}) {
            fls::Project project = livery ? makeLivery(1) : fls::Project{};
            project.name = QStringLiteral("Revision test");
            if (!livery) {
                project.root->append(makeShape(0));
            }
            const QString first = fls::exportAzimuthAsset(target, project, thumbnail, {}, {});
            require(first.endsWith(QStringLiteral("/revisions/0000000000000001")), "Azimuth first revision");
            const QDir firstRevision(first);
            const QByteArray firstCommit = readFile(firstRevision.filePath(QStringLiteral("commit")));
            const auto header = fls::parseHeader(readFile(firstRevision.filePath(QStringLiteral("data/header"))));
            require(header.creatorTag == QByteArray::fromHex("0000000000000900"), "Azimuth profile identity");
            require(firstCommit.startsWith(livery ? "Azimuth complete save revision v2\nblobs 4\n"
                                                 : "Azimuth complete save revision v2\nblobs 3\n"),
                    "Azimuth commit framing");
            if (livery) {
                require(readFile(firstRevision.filePath(QStringLiteral("data/bigThumb.png")))
                            == readFile(firstRevision.filePath(QStringLiteral("data/smallThumb.png"))),
                        "Azimuth thumbnail copy");
            } else {
                const QString thumb = game == Game::Horizon3 ? QStringLiteral("data/thumb")
                                                            : QStringLiteral("data/thumb.png");
                require(QFileInfo::exists(firstRevision.filePath(thumb)), "Azimuth group thumbnail");
            }
            auto &artwork = livery ? static_cast<fls::scene::Group &>(*project.root->children.front())
                                  : *project.root;
            artwork.append(makeShape(1));
            const QString second = fls::exportAzimuthAsset(target, project, thumbnail, {}, {});
            require(second == first.chopped(1) + QLatin1Char('2'), "Azimuth append to the same asset");
            require(readFile(firstRevision.filePath(QStringLiteral("commit"))) == firstCommit
                        && readFile(QDir(second).filePath(QStringLiteral("commit"))) != firstCommit,
                    "Azimuth earlier revision preserved");
        }
    }
}

void collectShapes(const fls::scene::Layer &layer, QVector<const fls::scene::Shape *> &shapes) {
    if (layer.kind() == fls::scene::LayerKind::Shape) {
        shapes.append(static_cast<const fls::scene::Shape *>(&layer));
    } else if (layer.kind() == fls::scene::LayerKind::Group) {
        for (const auto &child : static_cast<const fls::scene::Group &>(layer).children) {
            collectShapes(*child, shapes);
        }
    }
}

void compareArtwork(const fls::Project &source, const fls::Project &imported, const QString &name,
                    bool centered = false) {
    QVector<const fls::scene::Shape *> before;
    QVector<const fls::scene::Shape *> after;
    collectShapes(*source.root, before);
    collectShapes(*imported.root, after);
    if (before.size() != after.size()) {
        for (int index = 0; index < std::min(before.size(), after.size()); ++index) {
            const auto expected = before[index]->worldMatrix();
            const auto actual = after[index]->worldMatrix();
            if (before[index]->shapeId != after[index]->shapeId
                || before[index]->color != after[index]->color
                || std::abs(expected.m[0][0] - actual.m[0][0]) > 0.03) {
                qInfo() << "First divergence" << index << before[index]->shapeId << after[index]->shapeId
                    << before[index]->x << before[index]->y << before[index]->rotation
                    << before[index]->scaleX << before[index]->scaleY << before[index]->skew;
                break;
            }
        }
        for (int index = 0; index < before.size(); ++index) {
            const auto *shape = before[index];
            if (std::abs(shape->scaleX) >= 200 || std::abs(shape->scaleY) >= 5000
                || std::abs(shape->x) >= 50000 || std::abs(shape->y) >= 50000
                || std::abs(shape->scaleX) <= 1e-6 || std::abs(shape->scaleY) <= 1e-6) {
                qInfo() << "Shape outside decoder range" << index << shape->shapeId
                    << shape->x << shape->y << shape->scaleX << shape->scaleY;
            }
        }
    }
    require(before.size() == after.size(), QStringLiteral("%1 artwork count %2/%3")
        .arg(name).arg(before.size()).arg(after.size()));
    for (int index = 0; index < before.size(); ++index) {
        require(before[index]->shapeId == after[index]->shapeId
            && before[index]->rasterId == after[index]->rasterId,
            QStringLiteral("%1 shape %2 identifier %3/%4 vs %5/%6")
                .arg(name).arg(index).arg(before[index]->shapeId).arg(before[index]->rasterId)
                .arg(after[index]->shapeId).arg(after[index]->rasterId));
        auto expected = before[index]->worldMatrix();
        auto actual = after[index]->worldMatrix();
        if (centered) {
            for (int row = 0; row < 2; ++row) {
                expected.m[row][2] -= before.front()->worldMatrix().m[row][2];
                actual.m[row][2] -= after.front()->worldMatrix().m[row][2];
            }
        }
        require(before[index]->color == after[index]->color, name + " shape color");
        for (int row = 0; row < 3; ++row) {
            for (int column = 0; column < 3; ++column) {
                require(std::abs(expected.m[row][column] - actual.m[row][column]) < 0.03,
                    QStringLiteral("%1 shape %2 transform %3/%4: %5 vs %6")
                        .arg(name).arg(index).arg(row).arg(column)
                        .arg(expected.m[row][column]).arg(actual.m[row][column]));
            }
        }
    }
}

QByteArray paintBlock(const QByteArray &raw) {
    const int artwork = raw.indexOf(QByteArray("gyvl", 4));
    const int stats = artwork + static_cast<int>(fls::detail::readLeU32(raw, artwork - 4));
    const bool tagged = raw.mid(stats, 4) == QByteArray("yrvl", 4);
    const int paint = stats + (tagged ? 36 : 28);
    const int end = tagged ? raw.indexOf(QByteArray("yrvl", 4), paint) : raw.size();
    return raw.mid(paint, end - paint);
}

void testEditedLivery(const fls::Project &source, const QString &output, fls::ExportGameVersion game) {
    auto edited = source;
    QVector<const fls::scene::Shape *> shapes;
    collectShapes(*edited.root, shapes);
    if (shapes.isEmpty()) {
        return;
    }
    auto *shape = const_cast<fls::scene::Shape *>(shapes.front());
    shape->x += 0.25;
    shape->y -= 1.5;
    shape->rotation += 12.0;
    shape->scaleX *= 1.05;
    shape->skew += 0.03;
    shape->color[0] ^= 8;
    fls::exportGameLivery(edited, output, game);
    const auto imported = fls::importCLivery(output);
    compareArtwork(edited, imported, source.name + " edited");
}

void testLiveries(const QString &root) {
    const std::array<fls::ExportGameVersion, 9> games = {
        fls::ExportGameVersion::Horizon6, fls::ExportGameVersion::Horizon5,
        fls::ExportGameVersion::Motorsport2023, fls::ExportGameVersion::Horizon2,
        fls::ExportGameVersion::Horizon3, fls::ExportGameVersion::Motorsport5,
        fls::ExportGameVersion::Motorsport6, fls::ExportGameVersion::Motorsport7,
        fls::ExportGameVersion::Horizon4};
    const std::array<quint32, 9> versions = {7, 6, 9, 0, 1, 0, 0, 2, 4};
    const std::array<int, 9> envelopes = {51, 50, 66, 49, 50, 45, 49, 50, 50};
    const std::array<bool, 9> supportsMasks = {true, true, true, false, false, false, false, false, true};
    for (int gameIndex = 0; gameIndex < static_cast<int>(games.size()); ++gameIndex) {
        const auto game = games[gameIndex];
        require(fls::exportGameSupportsMasks(game) == supportsMasks[gameIndex], "game mask support");
        const int sections = gameIndex == 0 ? 11 : 6;
        for (int nested = 0; nested < 2; ++nested) {
            auto project = makeLivery(sections, nested != 0);
            auto expected = project;
            if (nested && !fls::exportGameSupportsMasks(game)) {
                for (auto &section : expected.root->children) {
                    auto &group = static_cast<fls::scene::Group &>(
                        *static_cast<fls::scene::Group &>(*section).children.front());
                    group.takeAt(0);
                }
            }
            const int expectedCount = shapeCount(*expected.root);
            const QString folder = QDir(root).filePath(QStringLiteral("livery-%1-%2").arg(gameIndex).arg(nested));
            fls::exportGameLivery(project, folder, game);
            const auto header = fls::parseHeader(readFile(QDir(folder).filePath(QStringLiteral("header"))));
            require(header.formatVersion == versions[gameIndex], "header version");
            require(header.carId == 1069 && header.typeValue == static_cast<quint32>(expectedCount), "header counts/car");
            require(header.creatorName == QStringLiteral("Exporter"), "creator");
            const auto imported = fls::importCLivery(folder);
            require(fls::readLiveryPayload(folder).motorsport
                == (game == fls::ExportGameVersion::Motorsport2023), "livery envelope selection");
            require(shapeCount(*imported.root) == expectedCount, QStringLiteral("livery shape count %1/%2").arg(gameIndex).arg(nested));
            compareArtwork(expected, imported, QStringLiteral("generated %1/%2").arg(gameIndex).arg(nested));
            require(fls::exportMaskedLayerCount(project) == (nested ? sections : 0), "livery source masks preserved");
            const auto raw = fls::encodeGameLiveryPayload(project, game);
            require(fls::detail::readLeU32(raw, 8) == 0, "unlocked payload");
            require(raw.indexOf(QByteArray("gyvl", 4)) == envelopes[gameIndex], "root envelope");
            if (gameIndex != 0) {
                auto reexport = imported;
                const auto rebuilt = fls::encodeGameLiveryPayload(reexport, game);
                require(paintBlock(raw) == paintBlock(rebuilt), "paint preservation");
            }
        }
    }
}

void testThinShearedArtwork(const QString &root) {
    for (const auto game : {fls::ExportGameVersion::Horizon6, fls::ExportGameVersion::Horizon5,
            fls::ExportGameVersion::Motorsport2023, fls::ExportGameVersion::Horizon2,
            fls::ExportGameVersion::Horizon3, fls::ExportGameVersion::Motorsport5,
            fls::ExportGameVersion::Motorsport6, fls::ExportGameVersion::Motorsport7,
            fls::ExportGameVersion::Horizon4}) {
        auto project = makeLivery(6);
        auto &section = static_cast<fls::scene::Group &>(*project.root->children[4]);
        auto &shape = static_cast<fls::scene::Shape &>(*section.children.front());
        shape.rotation = 232.0435489560202;
        shape.scaleX = 0.0032935513482179007;
        shape.scaleY = 3.357689673452735e-7;
        shape.skew = 127335.5570428808;
        const QString folder = QDir(root).filePath(QStringLiteral("thin-shear-%1").arg(static_cast<int>(game)));
        fls::exportGameLivery(project, folder, game);
        const auto imported = fls::importCLivery(folder);
        compareArtwork(project, imported, "thin sheared artwork");
        QVector<const fls::scene::Shape *> after;
        collectShapes(*imported.root, after);
        const auto expected = shape.worldMatrix();
        const auto actual = after[4]->worldMatrix();
        for (int row = 0; row < 2; ++row) {
            for (int column = 0; column < 3; ++column) {
                require(std::abs(expected.m[row][column] - actual.m[row][column]) < 1e-6,
                    "thin sheared artwork affine basis");
            }
        }
    }
}

void testGroups(const QString &root) {
    fls::Project project;
    project.name = QStringLiteral("Native group");
    project.root = std::make_unique<fls::scene::Group>();
    auto group = std::make_unique<fls::scene::Group>();
    auto first = makeShape(0);
    first->mask = true;
    group->append(std::move(first));
    group->append(makeShape(1));
    project.root->append(std::move(group));
    project.root->append(makeShape(2));
    for (const auto game : {fls::ExportGameVersion::Horizon6, fls::ExportGameVersion::Horizon5,
            fls::ExportGameVersion::Motorsport2023, fls::ExportGameVersion::Horizon2,
            fls::ExportGameVersion::Horizon3, fls::ExportGameVersion::Horizon4,
            fls::ExportGameVersion::Motorsport5, fls::ExportGameVersion::Motorsport6,
            fls::ExportGameVersion::Motorsport7}) {
        const QString folder = QDir(root).filePath(QStringLiteral("group-%1").arg(static_cast<int>(game)));
        fls::exportGameGroup(project, folder, game);
        const auto imported = fls::importCGroupNested(folder);
        auto expected = project;
        if (!fls::exportGameSupportsMasks(game)) {
            static_cast<fls::scene::Group &>(*expected.root->children.front()).takeAt(0);
        }
        const int expectedCount = shapeCount(*expected.root);
        require(shapeCount(*imported.root) == expectedCount, "group shape count");
        compareArtwork(expected, imported, "generated group", true);
        const auto header = fls::parseHeader(readFile(QDir(folder).filePath(QStringLiteral("header"))));
        require(header.typeValue == expectedCount && header.carId == 0, "group header counts");
        require(fls::exportMaskedLayerCount(project) == 1 && shapeCount(*project.root) == 3, "group source masks preserved");
        require(!QFile::exists(QDir(folder).filePath(QStringLiteral("container.1"))), "no WGS descriptor");
    }

    const QString legacyFolder = QDir(root).filePath(QStringLiteral("group-%1").arg(
        static_cast<int>(fls::ExportGameVersion::Horizon3)));
    const auto legacyGroup = fls::importCGroupNested(legacyFolder);
    for (const auto game : {fls::ExportGameVersion::Horizon4, fls::ExportGameVersion::Horizon5,
            fls::ExportGameVersion::Horizon6, fls::ExportGameVersion::Motorsport2023}) {
        const QString folder = QDir(root).filePath(fls::exportGameCode(game) + "-from-legacy-group");
        fls::exportGameGroup(legacyGroup, folder, game);
        const auto imported = fls::importCGroupNested(folder);
        compareArtwork(legacyGroup, imported, "legacy singleton group placement", true);
        require(imported.root->children.size() == 2
            && imported.root->children.front()->kind() == fls::scene::LayerKind::Shape,
            "current group flattens the legacy wrapper");
    }
}

fls::Project expectedMotorsport2Artwork(const fls::Project &source) {
    auto expected = source;
    fls::prepareExportLayers(expected, fls::ExportGameVersion::Motorsport2, {});
    if (expected.isLivery) {
        for (const auto &child : expected.root->children) {
            auto &section = static_cast<fls::scene::Group &>(*child);
            if (section.liverySectionSlot == kWingSlot) {
                section.x = -section.x;
                section.y = -section.y;
                section.rotation += 180.0;
            }
        }
    }

    return expected;
}

void testMotorsport2FlattenedPlacement() {
    auto project = makeLivery(fls::kBodyLiverySectionCount);
    for (const auto &child : project.root->children) {
        auto &section = static_cast<fls::scene::Group &>(*child);
        section.x = 14;
        section.y = -9;
        section.takeAt(0);
        auto outer = std::make_unique<fls::scene::Group>();
        outer->transform = {42, 20, 1, 1, 90, 0};
        auto inner = std::make_unique<fls::scene::Group>();
        inner->transform = {7, 13, 1, 1, 0.49, 0};
        auto shape = makeShape(0);
        shape->scaleY = 80;
        shape->skew = 0.5;
        inner->append(std::move(shape));
        outer->append(std::move(inner));
        section.append(std::move(outer));
    }
    const QByteArray before = fls::encodeProjectDocument(project);
    const QByteArray raw = fls::encodeGameLiveryPayload(project, fls::ExportGameVersion::Motorsport2);
    constexpr int firstShape = 10;
    constexpr int leftShape = firstShape + (2 + 22) * kLeftSlot;
    constexpr int rightShape = firstShape + (2 + 22) * kRightSlot;
    constexpr int lastShape = firstShape + (2 + 22) * (fls::kBodyLiverySectionCount - 1);
    require(raw.mid(firstShape, 8) == QByteArray::fromHex("0065405905600240")
        && raw.mid(leftShape, 8) == raw.mid(firstShape, 8)
        && raw.mid(rightShape, 8) == raw.mid(firstShape, 8)
        && raw.mid(lastShape, 8) == QByteArray::fromHex("0065c058faa0fdc0")
        && raw.mid(firstShape + 16, 2) == QByteArray::fromHex("028f")
        && raw.mid(lastShape + 16, 2) == QByteArray::fromHex("028f"),
        "FM2 normalized rotation, position and skew fields");
    const auto decoded = fls::detail::readXbox360Livery(raw);
    const auto &wireShape = std::get<fls::VinylShape>(decoded.sections.front().subtree.items.front().value);
    constexpr double fm2SquareWidth = 216.0116119384765625;
    constexpr double editorSquareWidth = 128.0;
    require(std::abs(wireShape.scaleX * fm2SquareWidth - 0.25 * editorSquareWidth) < 0.001,
        "FM2 square must preserve artwork size against the native mesh");
    require(fls::encodeProjectDocument(project) == before, "FM2 export changed the scene hierarchy");
    const auto imported = fls::importCLiveryData(raw, {}, "FM2 flattened placement");
    const auto expected = expectedMotorsport2Artwork(project);
    compareArtwork(expected, imported, "FM2 flattened placement");
    auto legacyProject = project;
    fls::prepareExportLayers(legacyProject, fls::ExportGameVersion::Motorsport2, {});
    legacyProject.liverySource = raw;
    auto &legacyLeft = static_cast<fls::scene::Group &>(*legacyProject.root->children[kLeftSlot]);
    legacyLeft.x = -legacyLeft.x;
    legacyLeft.y = -legacyLeft.y;
    legacyLeft.rotation += 180.0;
    QJsonObject legacyDocument = fls::projectToJson(legacyProject);
    legacyDocument.insert(QStringLiteral("version"), 5);
    const auto migrated = fls::projectFromJson(legacyDocument);
    compareArtwork(expected, migrated, "FM2 legacy section orientation");
    require(fls::encodeGameLiveryPayload(migrated, fls::ExportGameVersion::Motorsport2) == raw,
        "reorienting a saved FM2 project must preserve its exported placement");
    for (const auto &section : imported.root->children) {
        const auto &group = static_cast<const fls::scene::Group &>(*section);
        require(group.children.size() == 1 && group.children.front()->kind() == fls::scene::LayerKind::Shape,
                "FM2 did not flatten the section to a shape");
        const auto matrix = group.children.front()->worldMatrix();
        const double direction = group.liverySectionSlot == kWingSlot ? -1.0 : 1.0;
        require(std::abs(matrix.m[0][2] - direction * 43) < 0.016
            && std::abs(matrix.m[1][2] - direction * 18) < 0.016,
                "FM2 changed the composed shape position");
    }
}

void testMotorsport2RightPlacement() {
    using Game = fls::ExportGameVersion;
    using Catalogue = fls::ShapeCatalogue;
    const std::array models{
        std::tuple{427, QStringLiteral("HON_S2000_03"), QByteArray::fromHex("077e4000fc00fe00")},
        std::tuple{408, QStringLiteral("ACU_NSX_97"), QByteArray::fromHex("077ebffffc000200")},
    };
    for (const auto &[carId, model, expectedRight] : models) {
        auto project = makeLivery(fls::kBodyLiverySectionCount);
        project.carId = carId;
        auto &section = static_cast<fls::scene::Group &>(*project.root->children[kRightSlot]);
        auto &marker = static_cast<fls::scene::Shape &>(*section.children.front());
        marker.setVectorShape(1918);
        marker.transform = {32.0, 16.0, -0.75, 1.25, 90.0, 0.2};

        const QByteArray raw = fls::encodeGameLiveryPayload(project, Game::Motorsport2);
        constexpr int rightRecord = 10 + kRightSlot * (2 + 22);
        require(raw.mid(rightRecord, expectedRight.size()) == expectedRight,
                model + " FM2 wire rotation and pivot");
        auto imported = fls::importCLiveryData(raw, {}, QStringLiteral("Livery - %1").arg(model));
        require(imported.carId == carId, model + " FM2 filename model identification");
        auto expected = project;
        fls::prepareExportLayers(expected, Game::Motorsport2, {});
        compareArtwork(expected, imported, model + " FM2 editor placement");
        require(fls::encodeGameLiveryPayload(imported, Game::Motorsport2) == raw,
                model + " FM2 native round trip");

        auto unassigned = fls::importCLiveryData(raw, {}, QStringLiteral("Livery"));
        require(unassigned.carId == 0 && fls::encodeGameLiveryPayload(unassigned, Game::Motorsport2) == raw,
                "FM2 model-free record round trip");
        unassigned.carId = carId;
        QJsonObject legacy = fls::projectToJson(unassigned);
        legacy.insert(QStringLiteral("version"), 6);
        compareArtwork(imported, fls::projectFromJson(legacy), model + " FM2 project migration");
        require(fls::detail::normalizeMotorsport2Sections(unassigned), model + " FM2 car assignment");
        compareArtwork(imported, unassigned, model + " FM2 model assignment");

        const auto fm3 = fls::importCLiveryData(fls::encodeGameLiveryPayload(imported, Game::Motorsport3),
                                              {}, model, Catalogue::Motorsport3);
        auto expectedFm3 = project;
        fls::prepareExportLayers(expectedFm3, Game::Motorsport3, {});
        compareArtwork(expectedFm3, fm3, model + " FM2 to FM3 orientation");
    }
}

void testMotorsport2SectionProfiles() {
    using Game = fls::ExportGameVersion;
    constexpr int sectionCount = fls::kBodyLiverySectionCount;
    const std::array models{
        std::tuple{305, QStringLiteral("CHE_COBALT_05"),
            std::array{"0200fc00", "fe000400", "04000200", "04000200", "fc00fe00", "fe000400"}},
        std::tuple{451, QStringLiteral("OPE_SPEEDSTER_04"),
            std::array{"04000200", "04000200", "fc00fe00", "fc00fe00", "04000200", "fe000400"}},
        std::tuple{398, QStringLiteral("TOY_MR2GT_95"),
            std::array{"04000200", "04000200", "04000200", "04000200", "fc00fe00", "0200fc00"}},
    };
    for (const auto &[carId, model, expectedPivots] : models) {
        auto project = makeLivery(sectionCount);
        project.carId = carId;
        for (const auto &node : project.root->children) {
            auto &section = static_cast<fls::scene::Group &>(*node);
            auto &marker = static_cast<fls::scene::Shape &>(*section.children.front());
            marker.setVectorShape(1918);
            marker.transform = {32.0, 16.0, 0.75, 1.25, 90.0, 0.2};
        }

        const QByteArray raw = fls::encodeGameLiveryPayload(project, Game::Motorsport2);
        for (int slot = 0; slot < sectionCount; ++slot) {
            const int position = 10 + slot * (2 + 22);
            require(raw.mid(position, 8) == QByteArray::fromHex("077e4000" + QByteArray(expectedPivots[slot])),
                    model + QStringLiteral(" FM2 wire rotation and pivot in slot %1").arg(slot));
        }

        const auto imported = fls::importCLiveryData(raw, {}, model);
        compareArtwork(project, imported, model + " FM2 section profiles");
        require(fls::encodeGameLiveryPayload(imported, Game::Motorsport2) == raw, model + " FM2 native round trip");

        auto old = fls::importCLiveryData(raw, {}, QStringLiteral("Livery"));
        old.carId = carId;
        old.root->takeAt(kRightSlot);
        old.root->insert(kRightSlot, imported.root->children[kRightSlot]->clone());
        auto document = fls::projectToJson(old);
        document.insert(QStringLiteral("version"), 7);
        const auto migrated = fls::projectFromJson(document);
        compareArtwork(imported, migrated, model + " FM2 right-only project migration");
        require(fls::encodeGameLiveryPayload(migrated, Game::Motorsport2) == raw, model + " FM2 migrated round trip");
    }
}

void testShapeCatalogueRemapping(const QString &directory) {
    using Catalogue = fls::ShapeCatalogue;
    using Game = fls::ExportGameVersion;
    constexpr quint16 legacyHexagon = 30136;
    const quint16 fm2Hexagon = fls::catalogueShapeId(Catalogue::Motorsport2, 136);
    const quint16 fm2Tribal = fls::catalogueShapeId(Catalogue::Motorsport2, 833);
    require(fm2Hexagon != legacyHexagon && fm2Hexagon != 136
        && fls::nativeShapeId(fm2Hexagon) == 136 && fls::nativeShapeId(legacyHexagon) == 136
        && fls::catalogueShapeId(Catalogue::XboxOnePc, 136) == 136,
        "FM2 shape variants must have distinct editor IDs and use native wire IDs");
    require(!fls::exportSupportsShape(136, Game::Motorsport2)
        && !fls::exportSupportsShape(fm2Hexagon, Game::Horizon6)
        && fls::exportSupportsShape(fm2Hexagon, Game::Motorsport2),
        "shape compatibility must use geometry as well as the wire ID");
    require(fls::canonicalEditorShapeId(legacyHexagon) == legacyHexagon
        && fls::exportSupportsShape(legacyHexagon, Game::Motorsport2),
        "saved normalized FM2 geometry must keep its editor ID and export to the native variant");

    fls::Project source;
    for (const quint16 id : {quint16(101), fm2Hexagon, fm2Tribal}) {
        auto shape = makeShape(id);
        shape->x = 0;
        shape->y = 0;
        shape->rotation = 0;
        shape->setVectorShape(id);
        source.root->append(std::move(shape));
    }
    const auto warnings = fls::exportLayerWarnings(source, Game::Horizon6);
    require(warnings.shapes == 2 && warnings.incompatibleShapeIds.value(fm2Hexagon) == 1
        && warnings.incompatibleShapeIds.value(fm2Tribal) == 1,
        "remapping rows identify incompatible editor shapes");

    auto discarded = source;
    fls::prepareExportLayers(discarded, Game::Horizon6, {});
    require(discarded.root->children.size() == 1, "Discard must drop even geometrically equivalent alternatives");

    fls::ExportLayerChoices remap;
    remap.remapShapes = true;
    auto suggested = source;
    fls::prepareExportLayers(suggested, Game::Horizon6, remap);
    require(suggested.root->children.size() == 2
        && static_cast<const fls::scene::Shape &>(*suggested.root->children.back()).shapeId == 813,
        "Remap must use a verified different ID and discard shapes without a match");

    auto manual = source;
    remap.shapeRemappings.insert(fm2Hexagon, 102);
    remap.shapeRemappings.insert(fm2Tribal, 0);
    fls::prepareExportLayers(manual, Game::Horizon6, remap);
    require(manual.root->children.size() == 2
        && static_cast<const fls::scene::Shape &>(*manual.root->children.back()).shapeId == 102,
        "an explicit remapping or discard overrides the proposed match");
    require(!fls::prepareExportLayers(manual, Game::Horizon6, remap),
        "preparing remapped artwork again must preserve the replacements");

    const auto saved = fls::decodeProjectDocument(fls::encodeProjectDocument(source));
    require(static_cast<const fls::scene::Shape &>(*saved.root->children[1]).shapeId == fm2Hexagon
        && static_cast<const fls::scene::Shape &>(*saved.root->children[2]).shapeId == fm2Tribal,
        "project files must preserve catalogue variants");

    const QString output = QDir(directory).filePath(QStringLiteral("catalogue.livgroup"));
    fls::exportXbox360Asset(source, output, Game::Motorsport2);
    const QByteArray bytes = readFile(output);
    const auto wire = fls::flattenGroup(fls::detail::readXbox360Group(bytes));
    require(wire.size() == 3 && wire[1].shapeId == 136 && wire[2].shapeId == 833,
        "FM2 export must strip catalogue IDs from the wire");
    const auto imported = fls::importCGroupNestedData(bytes, {}, QStringLiteral("catalogue"));
    require(static_cast<const fls::scene::Shape &>(*imported.root->children[1]).shapeId == fm2Hexagon
        && static_cast<const fls::scene::Shape &>(*imported.root->children[2]).shapeId == fm2Tribal,
        "FM2 import must restore the catalogue variants");
}

void testCorrectedXbox360Frames() {
    using Catalogue = fls::ShapeCatalogue;
    using Game = fls::ExportGameVersion;
    for (const quint16 id : {113, 114, 115, 116, 117}) {
        require(fls::catalogueShapeId(Catalogue::Motorsport3, id) == id
            && fls::catalogueShapeId(Catalogue::Motorsport4Horizon1, id) == id,
            "equivalent triangle-list geometry must reuse the shared shape ID");
    }
    const quint16 xbox360ForzaLogo = fls::catalogueShapeId(Catalogue::Motorsport3, 833);
    require(xbox360ForzaLogo != 0 && xbox360ForzaLogo != 833
        && fls::catalogueShapeId(Catalogue::Motorsport4Horizon1, 833) == xbox360ForzaLogo,
        "identical legacy meshes must share a variant across catalogues");
    constexpr quint16 defaultStreak = 427;
    const quint16 xbox360Streak = fls::catalogueShapeId(Catalogue::Motorsport3, defaultStreak);
    require(xbox360Streak != defaultStreak && fls::nativeShapeId(xbox360Streak) == defaultStreak
        && fls::catalogueShapeId(Catalogue::Motorsport4Horizon1, defaultStreak) == xbox360Streak
        && fls::exportSupportsShape(defaultStreak, Game::Motorsport3)
        && fls::exportSupportsShape(xbox360Streak, Game::Horizon6),
        "differently measured variants must share native meshes and preserve export compatibility");

    fls::Project oldProject;
    auto frame = makeShape(0);
    frame->shapeId = 32113;
    oldProject.root->append(std::move(frame));
    const auto migrated = fls::decodeProjectDocument(fls::encodeProjectDocument(oldProject));
    const auto &shape = static_cast<const fls::scene::Shape &>(*migrated.root->children.front());
    require(shape.shapeId == 113 && fls::exportSupportsShape(shape.shapeId, Game::Horizon6),
        "saved prefixed frame IDs must resolve to their corrected shared geometry");
}

void testFittedShapeRemapping(const QString &directory) {
    using Catalogue = fls::ShapeCatalogue;
    using Game = fls::ExportGameVersion;
    constexpr quint16 modern = 103;
    const quint16 fm2 = fls::catalogueShapeId(Catalogue::Motorsport2, modern);
    const std::array<QPointF, 3> modernVertices{{
        {-64.00548, -55.43041}, {64.00554, -55.43041}, {0.00003, 55.43039},
    }};
    const std::array<QPointF, 3> fm2Vertices{{
        {-107.71730, -107.71730}, {107.71730, -107.71730}, {0.49869, 107.71730},
    }};
    require(fls::suggestedExportShape(modern, Game::Motorsport2) == fm2
        && fls::suggestedExportShape(fm2, Game::Horizon6) == modern,
        "triangle equivalents must be suggested in both directions");
    require(fls::suggestedExportShape(32065, Game::Horizon6) == 2225
        && fls::suggestedExportShape(2225, Game::Motorsport4) == 32065,
        "close geometry variants must also be suggested in both directions");

    fls::Project source;
    auto group = std::make_unique<fls::scene::Group>();
    group->x = 19;
    group->rotation = 14;
    group->scaleX = 1.3;
    auto layer = makeShape(3);
    layer->setVectorShape(modern);
    layer->rotation = 27;
    layer->scaleX = -0.8;
    layer->skew = 0.37;
    group->append(std::move(layer));
    const auto authored = static_cast<const fls::scene::Shape &>(*group->children.front()).worldMatrix();
    source.root->append(std::move(group));

    const auto apply = [](const fls::Matrix3 &matrix, const QPointF &point) {
        return QPointF(matrix.m[0][0] * point.x() + matrix.m[0][1] * point.y() + matrix.m[0][2],
                       matrix.m[1][0] * point.x() + matrix.m[1][1] * point.y() + matrix.m[1][2]);
    };
    const auto checkVertices = [&](const fls::Matrix3 &placed, double tolerance) {
        for (size_t index = 0; index < fm2Vertices.size(); ++index) {
            const QPointF difference = apply(placed, fm2Vertices[index]) - apply(authored, modernVertices[index]);
            require(std::hypot(difference.x(), difference.y()) < tolerance,
                "fitted replacement moved a triangle vertex in world coordinates");
        }
    };

    fls::ExportLayerChoices remap;
    remap.remapShapes = true;
    auto prepared = source;
    require(fls::prepareExportLayers(prepared, Game::Motorsport2, remap), "fitted remap must change the export copy");
    QVector<const fls::scene::Shape *> shapes;
    collectShapes(*prepared.root, shapes);
    require(shapes.size() == 1 && shapes.front()->shapeId == fm2, "fitted remap must select the FM2 triangle");
    checkVertices(shapes.front()->worldMatrix(), 0.002);
    require(!fls::prepareExportLayers(prepared, Game::Motorsport2, remap), "fitted remap must apply only once");

    const auto output = QDir(directory).filePath(QStringLiteral("fitted-triangle.livgroup"));
    fls::exportXbox360Asset(source, output, Game::Motorsport2, nullptr, remap);
    const auto wire = fls::flattenGroup(fls::detail::readXbox360Group(readFile(output)));
    require(wire.size() == 1 && wire.front().shapeId == modern, "fitted remap must write the native triangle ID");
    const auto imported = fls::importCGroupNested(output);
    shapes.clear();
    collectShapes(*imported.root, shapes);
    require(shapes.size() == 1 && shapes.front()->shapeId == fm2, "FM2 round-trip must load the fitted triangle");
    checkVertices(shapes.front()->worldMatrix(), 0.09);
}

void testXbox360Assets(const QString &root) {
    using Game = fls::ExportGameVersion;
    using Kind = fls::Xbox360FileKind;
    using Envelope = fls::Xbox360Envelope;
    auto livery = makeLivery(fls::kBodyLiverySectionCount, true);
    for (auto &child : livery.root->children) {
        auto &section = static_cast<fls::scene::Group &>(*child);
        static_cast<fls::scene::Group &>(*section.children.front()).takeAt(0);
    }
    auto group = fls::Project{};
    group.root->append(livery.root->children.at(kLeftSlot)->clone());
    group.root->append(makeShape(19));
    livery.liveryPaint.setDefaultCarColorBgra({21, 43, 65, 255});

    const QString fm2Livery = QDir(root).filePath("FM2.liv");
    auto fm2Source = livery;
    const QByteArray creatorTag = QByteArray::fromHex("0807060504030201");
    fm2Source.headerMetadata->creatorTag = creatorTag;
    fls::exportXbox360Asset(fm2Source, fm2Livery, Game::Motorsport2);
    const auto fm2Payload = fls::readLiveryPayload(fm2Livery);
    const auto fm2Project = fls::importCLivery(fm2Livery);
    require(fm2Payload.sectionCounts == QVector<int>(6, 1) && fm2Project.carId == 0, "FM2 livery sections");
    require(fm2Payload.raw.right(8) == QByteArray::fromHex("0102030405060708"), "FM2 creator ID byte order");
    require(fm2Project.headerMetadata && fm2Project.headerMetadata->name == "FM2"
        && fm2Project.headerMetadata->creatorName == "0102030405060708", "FM2 livery metadata");
    auto storedProject = fls::projectToJson(fm2Project);
    const auto storedMetadata = storedProject.value("header_metadata").toObject();
    require(!storedMetadata.contains("creator_tag") && !storedMetadata.contains("creator_name"),
            "FM2 creator ID is not duplicated");
    const auto reopened = fls::projectFromJson(storedProject);
    require(reopened.headerMetadata && reopened.headerMetadata->creatorName == fm2Payload.creatorName,
            "FM2 project creator recovery");
    storedProject.remove("header_metadata");
    const auto recovered = fls::projectFromJson(storedProject);
    require(recovered.headerMetadata && recovered.headerMetadata->creatorName == fm2Payload.creatorName,
            "FM2 older project creator recovery");
    require(fm2Project.liveryPaint.defaultCarColorBgra() == livery.liveryPaint.defaultCarColorBgra(),
             "FM2 body paint");
    compareArtwork(expectedMotorsport2Artwork(livery), fm2Project, "FM2 livery");

    fls::Xbox360Credentials fm2Keys;
    fm2Keys.source = fls::Xbox360KeySource::BaseKeys;
    fm2Keys.profileId = QByteArray::fromHex("0102030405060708");
    fm2Keys.keyData.fill('q', 32);
    auto fm2SignedProject = fm2Source;
    constexpr quint32 fm2Guid = 0xfedcba98;
    fm2SignedProject.motorsport2LiveryGuid = fm2Guid;
    fm2SignedProject = fls::decodeProjectDocument(fls::encodeProjectDocument(fm2SignedProject));
    const QString fm2SignedPath = QDir(root).filePath("FM2-encrypted.liv");
    fls::exportXbox360Asset(fm2SignedProject, fm2SignedPath, Game::Motorsport2, &fm2Keys);
    const QByteArray fm2SignedBytes = readFile(fm2SignedPath);
    require(fls::xbox360Envelope(fm2SignedBytes) == Envelope::Motorsport2Encrypted,
            "FM2 encrypted livery envelope");
    std::optional<quint32> decodedGuid;
    const QByteArray fm2Plain = fls::decryptXbox360Asset(
        fm2SignedBytes, Game::Motorsport2, Kind::Livery, fm2Keys, &decodedGuid);
    require(decodedGuid == fm2Guid && fm2Plain == fm2Payload.raw, "FM2 encryption and GUID round trip");
    fm2Keys.profileId[0] ^= 1;
    bool wrongProfileRejected = false;
    try {
        fls::decryptXbox360Asset(fm2SignedBytes, Game::Motorsport2, Kind::Livery, fm2Keys);
    } catch (const std::exception &) {
        wrongProfileRejected = true;
    }
    require(wrongProfileRejected, "FM2 encrypted livery rejects an incorrect profile");
    require(!fls::xbox360SupportsEncryption(Game::Motorsport2, Kind::Group),
            "FM2 encrypted export requires a livery");

    fls::exportGameGroup(group, root, Game::Motorsport2);
    const auto fm2Group = fls::importCGroupNested(QDir(root).filePath("VinylGroup.livgroup"));
    require(fm2Group.headerMetadata && fm2Group.headerMetadata->name == "VinylGroup"
        && fm2Group.headerMetadata->creatorName.isEmpty(), "FM2 group metadata");
    require(fm2Group.root->children.size() == 2, "FM2 flattens nested groups");
    compareArtwork(expectedMotorsport2Artwork(group), fm2Group, "FM2 group");
    const QByteArray groupBytes = readFile(QDir(root).filePath("VinylGroup.livgroup"));
    const QByteArray padded = groupBytes + QByteArray(1504, '\x01');
    compareArtwork(fm2Group, fls::importCGroupNestedData(padded, {}, "FM2 padded group"), "FM2 padded group");
    bool rejected = false;
    try {
        fls::importCGroupNestedData(groupBytes.left(fls::detail::kMotorsport2GroupHeaderSize + 2 * 22 - 1),
                                   {}, "FM2 truncated group");
    } catch (const std::exception &) {
        rejected = true;
    }
    require(rejected, "FM2 accepted a truncated shape record");
    testMotorsport2FlattenedPlacement();
    testMotorsport2RightPlacement();
    testMotorsport2SectionProfiles();

    for (const auto game : {Game::Motorsport3, Game::Motorsport4, Game::Horizon1}) {
        const QString code = fls::exportGameCode(game);
        const QByteArray raw = fls::encodeGameLiveryPayload(livery, game);
        const auto payload = fls::parseLiveryAsset(raw);
        require(payload.carId == livery.carId && payload.sectionCounts == QVector<int>(6, 1), "Xbox 360 livery counters");
        auto imported = fls::importCLiveryData(raw, {}, code);
        compareArtwork(livery, imported, code);
        for (const auto &section : imported.root->children) {
            require(static_cast<const fls::scene::Group &>(*section).children.front()->kind()
                    == fls::scene::LayerKind::Group, "Xbox 360 section retains nested group");
        }
        require(imported.liveryPaint.defaultCarColorBgra() == livery.liveryPaint.defaultCarColorBgra(),
                "Xbox 360 body paint");
        imported = fls::decodeProjectDocument(fls::encodeProjectDocument(imported));
        const QByteArray exported = fls::encodeGameLiveryPayload(imported, game);
        const auto reimported = fls::importCLiveryData(exported, {}, code);
        compareArtwork(livery, reimported, code + " project round trip");

        fls::Xbox360Credentials keys;
        keys.keyData.fill('q', game == Game::Motorsport3 ? 32 : 48);
        const QString path = QDir(root).filePath(code + ".lvg");
        fls::exportXbox360Asset(group, path, game, &keys);
        QByteArray encrypted = readFile(path);
        require(fls::xbox360Envelope(encrypted) == (game == Game::Motorsport3 ? Envelope::Sha1 : Envelope::Sha256),
                "Xbox 360 encrypted file layout");
        const QByteArray plain = fls::decryptXbox360Asset(encrypted, game, Kind::Group, keys);
        compareArtwork(group, fls::importCGroupNestedData(plain, {}, code), code);

        encrypted[0] ^= 1;
        bool rejected = false;
        try {
            fls::decryptXbox360Asset(encrypted, game, Kind::Group, keys);
        } catch (const std::exception &) {
            rejected = true;
        }
        require(rejected, "Xbox 360 authentication rejects modified files");
    }
}

void testXbox360RasterDecals() {
    using Game = fls::ExportGameVersion;
    using Catalogue = fls::ShapeCatalogue;
    constexpr quint32 decalId = 378;
    constexpr quint16 wireId = 33146;
    auto livery = makeLivery(fls::kBodyLiverySectionCount);
    auto &section = static_cast<fls::scene::Group &>(*livery.root->children.front());
    auto &original = static_cast<fls::scene::Shape &>(*section.children.front());
    original.setRasterShape(decalId, 256, 256, QStringLiteral("FM3"));

    const QByteArray raw = fls::encodeGameLiveryPayload(livery, Game::Motorsport3);
    const auto decoded = fls::detail::readXbox360Livery(raw);
    const auto &record = std::get<fls::VinylShape>(decoded.sections.front().subtree.items.front().value);
    require(record.isLogo && record.shapeId == wireId && record.logoId == wireId && record.rasterId == decalId,
        "Xbox 360 raster records must preserve the wire flag and expose the decal ID");
    require(decoded.sectionCounts == QVector<int>(fls::kBodyLiverySectionCount, 1),
        "raster decal records must count as one shape");

    const auto checkImport = [&](Catalogue catalogue, const QString &sourceGame, const QString &rasterGame) {
        const auto project = fls::importCLiveryData(raw, {}, QStringLiteral("Decal"), catalogue, sourceGame);
        const auto &group = static_cast<const fls::scene::Group &>(*project.root->children.front());
        const auto &shape = static_cast<const fls::scene::Shape &>(*group.children.front());
        require(shape.isRaster() && shape.rasterId == decalId && shape.rasterGame == rasterGame
            && shape.rasterWidth == 256 && shape.rasterHeight == 256 && shape.sourceLogoId == wireId
            && fls::sharedRasterDecals().textureKey(decalId, rasterGame) != 0,
            "native decal must resolve against the selected game's texture catalogue");
        return project;
    };
    const auto fm3 = checkImport(Catalogue::Motorsport3, {}, QStringLiteral("FM3"));
    const auto &pack = fls::sharedRasterDecals();
    require(pack.textureKey(decalId, QStringLiteral("FM3")) != pack.textureKey(decalId, QStringLiteral("FH6")),
        "the regression fixture must have distinct source and destination textures");
    require(fls::exportLayerWarnings(fm3, Game::Motorsport3).logos == 0
        && fls::exportLayerWarnings(fm3, Game::Horizon6).logos == 1,
        "export compatibility must use the source decal texture");
    checkImport(Catalogue::Motorsport4Horizon1, QStringLiteral("FM4"), QStringLiteral("FM4"));
    checkImport(Catalogue::Motorsport4Horizon1, {}, QStringLiteral("FM4FH1"));
}

QByteArray normalizedMotorsport2Payload(const QByteArray &raw, const QVector<fls::LiverySection> &sections) {
    QByteArray normalized = raw;
    for (const auto &section : sections) {
        for (const auto &item : section.subtree.items) {
            const qsizetype rotationOffset = std::get<fls::VinylShape>(item.value).absPos + sizeof(quint16);
            if (qFromBigEndian<quint16>(raw.constData() + rotationOffset) == std::numeric_limits<quint16>::max()) {
                qToBigEndian<quint16>(0, normalized.data() + rotationOffset);
            }
        }
    }

    return normalized;
}

void testXbox360Samples(const QString &root, const QString &output) {
    using Game = fls::ExportGameVersion;
    using Kind = fls::Xbox360FileKind;
    using Envelope = fls::Xbox360Envelope;
    const QDir encryptedDirectory(QDir(root).filePath("encrypted"));
    const QHash<QString, QVector<int>> fm2Counts = {
        {"FM2@20261120161938.liv", {500, 500, 1000, 1000, 1000, 100}},
        {"FM2@20261120162058.liv", {1, 1, 1, 1, 1, 1}},
        {"NSX@20261129 02019.liv", {99, 54, 927, 800, 800, 0}},
        {"S2000@20261129 02121.liv", {91, 419, 580, 997, 997, 1}},
    };
    QDirIterator files(root, {"*.liv", "*.lvg", "*.livgroup"}, QDir::Files, QDirIterator::Subdirectories);
    int plaintext = 0;
    int encrypted = 0;
    while (files.hasNext()) {
        const QFileInfo file(files.next());
        const QByteArray bytes = readFile(file.absoluteFilePath());
        const auto kind = fls::xbox360FileKind(file.fileName());
        const auto envelope = fls::xbox360Envelope(bytes);
        if (envelope == Envelope::Motorsport2Encrypted) {
            require(kind == Kind::Livery, file.fileName() + " FM2 encryption envelope");
            ++encrypted;
            continue;
        }
        if (file.absoluteDir() == encryptedDirectory) {
            require(envelope == Envelope::Sha1 || envelope == Envelope::Sha256,
                    file.fileName() + " encryption envelope");
            ++encrypted;
            continue;
        }
        const bool motorsport2 = envelope == Envelope::Motorsport2 || file.suffix() == "livgroup";
        const auto game = motorsport2 ? Game::Motorsport2 : Game::Motorsport4;
        const QString destination = QDir(output).filePath(file.fileName());
        const auto import = kind == Kind::Livery ? fls::importCLivery : fls::importCGroupNested;
        const auto source = import(file.absoluteFilePath());
        const auto storedProject = fls::decodeProjectDocument(fls::encodeProjectDocument(source));
        fls::exportXbox360Asset(storedProject, destination, game);
        const auto roundTrip = import(destination);
        if (motorsport2 && kind == Kind::Livery) {
            compareArtwork(source, roundTrip, file.fileName());
            require(fls::isLiveryAsset(bytes) && source.liveryPaint.game == "FM2"
                && source.carId == fls::detail::motorsport2CarIdForName(file.completeBaseName()),
                    file.fileName() + " FM2 livery identification");
            const auto payload = fls::parseLiveryAsset(bytes);
            const auto expected = fm2Counts.constFind(file.fileName());
            require(expected == fm2Counts.cend() || payload.sectionCounts == *expected,
                    file.fileName() + " FM2 section counts");
            const auto roundTripPayload = fls::parseInflatedLiveryPayload(roundTrip.liverySource);
            require(normalizedMotorsport2Payload(payload.raw, payload.xbox360Sections)
                == normalizedMotorsport2Payload(roundTripPayload.raw, roundTripPayload.xbox360Sections),
                file.fileName() + " FM2 payload round trip");
            require(storedProject.headerMetadata && storedProject.headerMetadata->name == file.completeBaseName()
                && storedProject.headerMetadata->creatorName == payload.creatorName
                && storedProject.carId == source.carId, file.fileName() + " FM2 project metadata round trip");
        } else {
            compareArtwork(source, roundTrip, file.fileName());
            if (motorsport2) {
                const quint32 count = qFromBigEndian<quint32>(bytes.constData() + 8);
                const qsizetype artworkEnd = fls::detail::kMotorsport2GroupHeaderSize + count * 22;
                require(shapeCount(*source.root) == count && readFile(destination).left(artworkEnd) == bytes.left(artworkEnd),
                        file.fileName() + " FM2 group payload round trip");
            }
        }
        ++plaintext;
    }
    require(plaintext > 0 && encrypted > 0, "Xbox 360 samples found");
    qInfo() << plaintext << "plaintext Xbox 360 round trips and" << encrypted << "encrypted envelopes";
}

void testDiscardedMasks(const QString &root) {
    using Game = fls::ExportGameVersion;
    for (const auto game : {Game::Horizon2, Game::Horizon3, Game::Motorsport5, Game::Motorsport6,
            Game::Motorsport7}) {
        for (bool livery : {false, true}) {
            auto project = makeLivery(6, true);
            if (!livery) {
                project.root = std::unique_ptr<fls::scene::Group>(
                    static_cast<fls::scene::Group *>(project.root->takeAt(0).release()));
                project.root->isLiverySection = false;
                project.isLivery = false;
                project.carId = 0;
            }
            auto &section = livery
                ? static_cast<fls::scene::Group &>(*project.root->children.front()) : *project.root;
            auto inherited = std::make_unique<fls::scene::Group>();
            inherited->flags = 64;
            inherited->append(makeShape(40));
            auto descendant = std::make_unique<fls::scene::Group>();
            descendant->append(makeShape(41));
            inherited->append(std::move(descendant));
            section.append(std::move(inherited));
            auto emptyAfterDiscard = std::make_unique<fls::scene::Group>();
            auto mask = makeShape(42);
            mask->mask = true;
            emptyAfterDiscard->append(std::move(mask));
            emptyAfterDiscard->append(std::make_unique<fls::scene::GuideLayer>());
            section.append(std::move(emptyAfterDiscard));
            auto hidden = std::make_unique<fls::scene::Group>();
            hidden->visible = false;
            auto hiddenMask = makeShape(43);
            hiddenMask->mask = true;
            hidden->append(std::move(hiddenMask));
            section.append(std::move(hidden));
            require(fls::exportMaskedLayerCount(project) == (livery ? 9 : 4), "visible inherited mask count");
            const QString folder = QDir(root).filePath(QString("discard-masks-%1-%2").arg(int(game)).arg(livery));
            if (livery) {
                fls::exportGameLivery(project, folder, game);
            } else {
                fls::exportGameGroup(project, folder, game);
            }
            const auto imported = livery ? fls::importCLivery(folder) : fls::importCGroupNested(folder);
            const int expectedCount = livery ? 6 : 1;
            require(shapeCount(*imported.root) == expectedCount, "masked subtrees discarded");
            require(fls::exportMaskedLayerCount(imported) == 0, "export contains no masks");
            const auto header = fls::parseHeader(readFile(QDir(folder).filePath("header")));
            require(header.typeValue == expectedCount, "discarded masks excluded from header count");
            require(fls::exportMaskedLayerCount(project) == (livery ? 9 : 4), "source inherited masks preserved");
            if (livery) {
                for (auto &child : project.root->children) {
                    static_cast<fls::scene::Group &>(*child).flags = 64;
                }
                fls::exportGameLivery(project, folder, game);
                require(shapeCount(*fls::importCLivery(folder).root) == 0, "mask-only livery exports empty sections");
            }
        }
    }
}

void testIncompatibleShapes(const QString &root) {
    using Game = fls::ExportGameVersion;
    const QList<quint16> catalogProbe = {101, 1001, 1101, 1240, 2101, 2240, 2301, 2633, 3840};
    for (const auto game : {Game::Motorsport3, Game::Motorsport4, Game::Horizon1, Game::Horizon2,
            Game::Motorsport5, Game::Motorsport6, Game::Horizon3, Game::Motorsport7, Game::Horizon4,
            Game::Horizon5, Game::Motorsport2023, Game::Horizon6}) {
        const bool xbox360 = fls::isXbox360ExportGame(game);
        QList<quint16> expected = {101, 101};
        if (xbox360) {
            expected += {1001, 1101, 1240};
            if (game != Game::Motorsport3) {
                expected += {2101, 2240};
            }
        } else {
            expected += {2101, 2240, 2301, 3840};
            if (game == Game::Horizon2) {
                expected.append(1240);
            }
            if (game != Game::Motorsport2023) {
                expected.append(2633);
            }
        }
        std::sort(expected.begin(), expected.end());
        for (const bool livery : {false, true}) {
            fls::Project project = livery ? makeLivery(1) : fls::Project{};
            auto &artwork = livery ? static_cast<fls::scene::Group &>(*project.root->children.front()) : *project.root;
            artwork.children.clear();
            auto nested = std::make_unique<fls::scene::Group>();
            nested->x = 40.0;
            nested->append(makeShape(0));
            auto animal = makeShape(1);
            animal->setVectorShape(1001);
            nested->append(std::move(animal));
            artwork.append(std::move(nested));
            for (const quint16 id : catalogProbe) {
                if (id == 1001) {
                    continue;
                }
                auto shape = makeShape(id % 100);
                shape->setVectorShape(id);
                artwork.append(std::move(shape));
            }
            auto hidden = makeShape(20);
            hidden->setVectorShape(1050);
            hidden->visible = false;
            artwork.append(std::move(hidden));
            const QString code = fls::exportGameCode(game);
            const QString path = QDir(root).filePath(QString("compatibility-%1-%2").arg(code).arg(livery));
            require(fls::exportIncompatibleLayerCount(project, game) == quint64(catalogProbe.size() + 1 - expected.size()),
                    code + " incompatible layer warning");
            if (livery) {
                fls::exportGameLivery(project, path, game);
                const auto raw = fls::encodeGameLiveryPayload(project, game);
                const auto payload = xbox360 ? fls::parseLiveryAsset(raw) : fls::parseInflatedLiveryPayload(raw);
                require(payload.sectionCounts.front() == expected.size(), code + " raw livery count");
            } else {
                fls::exportGameGroup(project, path, game);
            }
            const QString asset = xbox360 ? QDir(path).filePath(livery ? "Livery.liv" : "VinylGroup.lvg") : path;
            const auto imported = livery ? fls::importCLivery(asset) : fls::importCGroupNested(asset);
            QVector<const fls::scene::Shape *> shapes;
            collectShapes(*imported.root, shapes);
            QList<quint16> ids;
            for (const auto *shape : shapes) {
                ids.append(shape->shapeId);
            }
            std::sort(ids.begin(), ids.end());
            require(ids == expected, code + " exported shape IDs");
            require(shapeCount(*project.root) == catalogProbe.size() + 2, code + " source artwork preserved");
            if (!xbox360 && (livery || game != Game::Horizon6)) {
                const auto header = fls::parseHeader(readFile(QDir(path).filePath("header")));
                require(header.typeValue == expected.size(), code + " compatible header count");
            }
            if (livery) {
                require(std::abs(shapes.front()->worldMatrix().m[0][2] - 40.0) < 0.01,
                        code + " surviving nested layer placement");
            }
        }
    }
}

void testBoundsAndBlocks(const QString &root) {
    for (const auto game : {fls::ExportGameVersion::Horizon5, fls::ExportGameVersion::Motorsport2023,
            fls::ExportGameVersion::Horizon2, fls::ExportGameVersion::Horizon3,
            fls::ExportGameVersion::Motorsport5, fls::ExportGameVersion::Motorsport6,
            fls::ExportGameVersion::Motorsport7}) {
        const int sections = 6;
        for (int populated = -1; populated < sections; ++populated) {
            auto sparse = makeLivery(sections);
            for (int slot = 0; slot < sections; ++slot) {
                if (slot != populated) {
                    static_cast<fls::scene::Group &>(*sparse.root->children[slot]).children.clear();
                }
            }
            const QString folder = QDir(root).filePath(QStringLiteral("sparse-%1-%2").arg(sections).arg(populated));
            fls::exportGameLivery(sparse, folder, game);
            const auto imported = fls::importCLivery(folder);
            require(shapeCount(*imported.root) == (populated < 0 ? 0 : 1), "sparse section framing");
            const auto payload = fls::readLiveryPayload(folder);
            if (payload.legacyRecords) {
                const auto stream = fls::detail::readVinylRecordStream(payload.body, true);
                require(stream.complete && stream.records.size() == sections * 2 - 1, "legacy section records");
                for (int slot = 0; slot < sections; ++slot) {
                    const auto &record = stream.records[slot * 2];
                    require(record.group && record.group->shapeCount == (slot == populated ? 1 : 0),
                            "legacy section child block");
                    if (slot + 1 < sections) {
                        require(stream.records[slot * 2 + 1].kind == fls::detail::VinylStreamRecord::Boundary,
                                "legacy section boundary follows its child block");
                    }
                }
            }
        }
    }
    auto unsupported = makeLivery(11);
    const auto stripped = fls::parseInflatedLiveryPayload(
        fls::encodeGameLiveryPayload(unsupported, fls::ExportGameVersion::Horizon5));
    require(stripped.sectionCounts.size() == 6
        && std::accumulate(stripped.sectionCounts.begin(), stripped.sectionCounts.end(), 0) == 6,
        "window artwork discarded and spoiler retained");
    auto painted = makeLivery(6);
    painted.liveryPaint.setDefaultCarColorBgra({20, 40, 80, 255});
    const auto paintedPayload = fls::parseInflatedLiveryPayload(
        fls::encodeGameLiveryPayload(painted, fls::ExportGameVersion::Horizon5));
    require(paintedPayload.paint.defaultCarColorBgra() == std::array<quint8, 4>{20, 40, 80, 255},
        "authored paint encoded for the destination");
    for (const auto game : {fls::ExportGameVersion::Horizon2, fls::ExportGameVersion::Horizon3,
            fls::ExportGameVersion::Motorsport5, fls::ExportGameVersion::Motorsport6,
            fls::ExportGameVersion::Motorsport7}) {
        for (const bool siblings : {false, true}) {
            auto scaled = makeLivery(6);
            auto &section = static_cast<fls::scene::Group &>(*scaled.root->children[2]);
            auto &shape = static_cast<fls::scene::Shape &>(*section.children.front());
            shape.scaleX = 150.0;
            shape.x = 60000.0;
            if (siblings) {
                section.append(makeShape(12));
            }
            const QString output = QDir(root).filePath(QStringLiteral("scaled-%1-%2")
                .arg(static_cast<int>(game)).arg(siblings));
            fls::exportGameLivery(scaled, output, game);
            const auto payload = fls::readLiveryPayload(output);
            const auto stream = fls::detail::readVinylRecordStream(payload.body, true);
            require(stream.complete && stream.records.size() == 11
                && stream.records[4].group && stream.records[4].group->shapeCount == (siblings ? 2 : 1),
                "scaled section physical framing");
            compareArtwork(scaled, fls::importCLivery(output), "section scale across siblings");
        }
    }
    auto large = makeLivery(6);
    auto &top = static_cast<fls::scene::Group &>(*large.root->children[2]);
    for (int index = 1; index < 1500; ++index) {
        top.append(makeShape(index));
    }
    const QString folder = QDir(root).filePath(QStringLiteral("blocks"));
    fls::exportGameLivery(large, folder, fls::ExportGameVersion::Motorsport2023);
    const QByteArray data = readFile(QDir(folder).filePath(QStringLiteral("data")));
    require(fls::isLiveryAsset(data), "block livery detection");
    require(!fls::isLiveryAsset(QByteArray::fromHex("1f8b0800ffffffff0000")), "unrelated file detection");
    QByteArray inflated;
    int blocks = 0;
    for (int offset = 0; offset < data.size(); ++blocks) {
        const int compressed = static_cast<int>(fls::detail::readLeU32(data, offset));
        require(fls::detail::readLeU32(data, offset + 4) <= 32768, "FM block limit");
        inflated.append(fls::inflateFirstContainer(data.mid(offset, compressed + 8)));
        offset += compressed + 8;
    }
    require(blocks > 1 && inflated == fls::encodeGameLiveryPayload(large, fls::ExportGameVersion::Motorsport2023), "block concatenation");
    require(shapeCount(*fls::importCLivery(folder).root) == 1505, "multi-block import");
    for (const QByteArray &truncated : {data.chopped(1), data.left(7)}) {
        bool rejected = false;
        try {
            fls::inflateContainerBlocks(truncated);
        } catch (const std::exception &) {
            rejected = true;
        }
        require(rejected, "truncated block stream accepted");
    }
    auto extended = fls::encodeGameLiveryPayload(makeLivery(6), fls::ExportGameVersion::Motorsport2023);
    const int artworkStart = extended.indexOf(QByteArray("gyvl", 4));
    const int artworkSize = fls::detail::readLeU32(extended, artworkStart - 4);
    const QByteArray empty = fls::detail::writeVinylChildHeader(0, {});
    extended.insert(artworkStart + artworkSize, empty);
    QByteArray size;
    fls::detail::appendLeU32(size, artworkSize + empty.size());
    extended.replace(artworkStart - 4, 4, size);
    const auto payload = fls::parseInflatedLiveryPayload(extended);
    require(payload.sectionCounts.size() == 7, "physical seventh section was discarded");
    const auto imported = fls::importCLiveryData(fls::deflateContainerBlocks(extended, 32768), {}, "extended");
    compareArtwork(makeLivery(6), imported, "physical seventh section");
    const auto reencoded = fls::parseInflatedLiveryPayload(
        fls::encodeGameLiveryPayload(imported, fls::ExportGameVersion::Motorsport2023));
    require(reencoded.sectionCounts.size() == 6, "canonical Motorsport section layout");
}

void testDiscardedLegacyLiveryGroups(const QString &root) {
    auto source = makeLivery(6);
    auto &section = static_cast<fls::scene::Group &>(*source.root->children[2]);
    auto outer = std::make_unique<fls::scene::Group>();
    auto inner = std::make_unique<fls::scene::Group>();
    outer->x = 30.0;
    inner->y = 20.0;
    auto unsupportedShape = makeShape(6);
    unsupportedShape->setVectorShape(1001);
    auto unsupportedLogo = makeShape(7);
    unsupportedLogo->setRasterShape(32767, 256, 256, "FH6");
    auto mask = makeShape(8);
    mask->mask = true;
    inner->append(makeShape(9));
    inner->append(std::move(unsupportedShape));
    outer->append(std::move(unsupportedLogo));
    outer->append(std::move(inner));
    outer->append(std::move(mask));
    section.append(std::move(outer));
    for (const auto game : {fls::ExportGameVersion::Horizon3, fls::ExportGameVersion::Motorsport7}) {
        const fls::ExportLayerChoices choices{false, false, false};
        const QString folder = QDir(root).filePath(fls::exportGameCode(game) + "-discarded-groups");
        fls::exportGameLivery(source, folder, game, choices);
        const auto payload = fls::readLiveryPayload(folder);
        const auto stream = fls::detail::readVinylRecordStream(payload.body, true);
        require(stream.complete && stream.records.size() == 11 && payload.sectionCounts[2] == 2,
                "discarded group section framing");
        const auto &top = stream.records[4].group;
        require(top && top->children.count == 2 && top->shapes.size() == 2 && top->groups.isEmpty(),
                "discarded children collapse nested group wrappers");
        auto expected = source;
        fls::prepareExportLayers(expected, game, choices);
        compareArtwork(expected, fls::importCLivery(folder), "discarded legacy group placement");
    }
}

int skippedShapes(const fls::VinylGroup &group) {
    int count = group.skippedChildren;
    for (const auto &item : group.items) {
        if (!item.isShape()) {
            count += skippedShapes(*std::get<fls::VinylGroupPtr>(item.value));
        }
    }
    return count;
}

void testEarlySamples(const QString &sampleRoot, const QString &outputRoot) {
    const std::array<std::pair<QString, fls::ExportGameVersion>, 4> games = {{
        {"PTG Stuzib85 - Forza Horizon 2", fls::ExportGameVersion::Horizon2},
        {"PTG Stuzib85 - Forza Horizon 3", fls::ExportGameVersion::Horizon3},
        {"PTG Stuzib85 - Forza Motorsport 5", fls::ExportGameVersion::Motorsport5},
        {"PTG Stuzib85 - Forza Motorsport 6", fls::ExportGameVersion::Motorsport6}}};
    int headers = 0;
    int roundTrips = 0;
    int locked = 0;
    for (const auto &[name, game] : games) {
        for (const auto &folder : QDir(QDir(sampleRoot).filePath(name)).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QString path = folder.absoluteFilePath();
            const QByteArray header = readFile(QDir(path).filePath("header"));
            require(fls::buildHeader(fls::parseHeader(header)) == header,
                name + "/" + folder.fileName() + " header round trip");
            ++headers;
            const bool livery = QFile::exists(QDir(path).filePath("C_livery"));
            const auto raw = fls::inflateContainer(readFile(QDir(path).filePath(livery ? "C_livery" : "C_group")));
            if ((livery && fls::detail::readLeU32(raw, 8) == 1)
                || (!livery && static_cast<quint8>(raw.at(29)) == 33)) {
                ++locked;
                continue;
            }
            qInfo().noquote() << name << folder.fileName();
            const auto project = livery ? fls::importCLivery(path) : fls::importCGroupNested(path);
            require(project.headerMetadata.has_value(), "native metadata imported");
            if (livery) {
                const auto payload = fls::parseInflatedLiveryPayload(raw);
                require(payload.sectionCounts.size() == 6, "six early sections");
                const int expected = std::accumulate(payload.sectionCounts.begin(), payload.sectionCounts.end(), 0);
                int skipped = 0;
                for (const auto &section : fls::decodeLiverySections(payload)) {
                    skipped += skippedShapes(section.subtree);
                }
                if (shapeCount(*project.root) + skipped != expected) {
                    qInfo() << "Declared sections" << payload.sectionCounts;
                    for (const auto &section : project.root->children) {
                        qInfo() << section->name << shapeCount(*section);
                    }
                }
                require(shapeCount(*project.root) + skipped == expected,
                    QStringLiteral("%1/%2 complete native artwork %3/%4")
                        .arg(name).arg(folder.fileName()).arg(shapeCount(*project.root)).arg(expected));
            }
            const QString output = QDir(outputRoot).filePath(QStringLiteral("early-%1-%2").arg(static_cast<int>(game)).arg(folder.fileName()));
            if (livery) {
                fls::exportGameLivery(project, output, game);
            } else {
                fls::exportGameGroup(project, output, game);
            }
            const auto imported = livery ? fls::importCLivery(output) : fls::importCGroupNested(output);
            compareArtwork(project, imported, name + "/" + folder.fileName(), !livery);
            if (livery) {
                require(paintBlock(raw) == paintBlock(imported.liverySource), "native paint preserved");
                testEditedLivery(project, output + "-edited", game);
            }
            ++roundTrips;
        }
    }
    qInfo() << "Early sample headers:" << headers << "round trips:" << roundTrips << "locked:" << locked;
}

void testSamples(const QString &sampleRoot, const QString &outputRoot) {
    int headerCount = 0;
    int exportCount = 0;
    int locked = 0;
    for (const QFileInfo &folder : QDir(QDir(sampleRoot).filePath(QStringLiteral("fh5"))).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        fls::WgsAsset asset;
        try {
            asset = fls::readWgsContainer(folder.absoluteFilePath());
        } catch (const std::exception &) {
            continue;
        }
        if (!asset.headerPath.isEmpty()) {
            const QByteArray header = readFile(asset.headerPath);
            require(fls::buildHeader(fls::parseHeader(header)) == header, QStringLiteral("FH5 header round trip: %1").arg(folder.fileName()));
            ++headerCount;
        }
        const QByteArray wrapped = readFile(asset.payloadPath);
        const QByteArray raw = fls::inflateContainer(wrapped);
        if ((asset.kind == fls::WgsAssetKind::Livery && fls::detail::readLeU32(raw, 8) == 1)
            || (asset.kind == fls::WgsAssetKind::Group && static_cast<quint8>(raw.at(29)) == 33)) {
            ++locked;
            continue;
        }
        const QByteArray header = asset.headerPath.isEmpty() ? QByteArray() : readFile(asset.headerPath);
        const auto project = asset.kind == fls::WgsAssetKind::Livery
            ? fls::importCLiveryData(wrapped, header, folder.fileName())
            : fls::importCGroupNestedData(wrapped, header, folder.fileName());
        const QString output = QDir(outputRoot).filePath(folder.fileName());
        if (project.isLivery) {
            fls::exportGameLivery(project, output, fls::ExportGameVersion::Horizon5);
        } else {
            fls::exportGameGroup(project, output, fls::ExportGameVersion::Horizon5);
        }
        const auto imported = project.isLivery ? fls::importCLivery(output) : fls::importCGroupNested(output);
        require(shapeCount(*project.root) == shapeCount(*imported.root), QStringLiteral("FH5 sample geometry count: %1").arg(folder.fileName()));
        compareArtwork(project, imported, folder.fileName());
        if (project.isLivery) {
            require(paintBlock(raw) == paintBlock(imported.liverySource), folder.fileName() + " FH5 native paint preservation");
            testEditedLivery(project, output + QStringLiteral("-edited"), fls::ExportGameVersion::Horizon5);
        }
        ++exportCount;
    }
    for (const QFileInfo &folder : QDir(QDir(sampleRoot).filePath(QStringLiteral("fm23"))).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QByteArray header = readFile(QDir(folder.absoluteFilePath()).filePath(QStringLiteral("header")));
        require(fls::buildHeader(fls::parseHeader(header)) == header, QStringLiteral("FM23 header round trip: %1").arg(folder.fileName()));
        ++headerCount;
        const auto payload = fls::readLiveryPayload(folder.absoluteFilePath());
        if (fls::detail::readLeU32(payload.raw, 8) == 1) {
            ++locked;
            continue;
        }
        const auto project = fls::importCLivery(folder.absoluteFilePath());
        const QString output = QDir(outputRoot).filePath(folder.fileName());
        fls::exportGameLivery(project, output, fls::ExportGameVersion::Motorsport2023);
        const auto imported = fls::importCLivery(output);
        require(shapeCount(*project.root) == shapeCount(*imported.root), QStringLiteral("FM23 sample geometry count: %1").arg(folder.fileName()));
        compareArtwork(project, imported, folder.fileName());
        require(paintBlock(project.liverySource) == paintBlock(imported.liverySource),
            QStringLiteral("FM23 native paint preservation %1: version %2 sizes %3/%4")
                .arg(folder.fileName()).arg(fls::detail::readLeU32(project.liverySource, 45))
                .arg(paintBlock(project.liverySource).size()).arg(paintBlock(imported.liverySource).size()));
        testEditedLivery(project, output + QStringLiteral("-edited"), fls::ExportGameVersion::Motorsport2023);
        ++exportCount;
    }
    qInfo() << "Sample headers:" << headerCount << "export/import:" << exportCount << "locked skipped:" << locked;
}

fls::Project saveReload(const fls::Project &project, const QString &path) {
    QFile file(path);
    require(file.open(QIODevice::WriteOnly), "project save");
    const auto bytes = fls::encodeProjectDocument(project);
    require(file.write(bytes) == bytes.size(), "project write");
    file.close();
    return fls::decodeProjectDocument(readFile(path));
}

QByteArray normalizedHeader(const QByteArray &bytes, bool discardTrailing = false) {
    auto header = fls::parseHeader(bytes);
    header.name.clear();
    header.description.clear();
    header.published = false;
    header.creatorName.clear();
    header.creatorTag.fill('\0');
    header.year = 0;
    header.month = 0;
    header.day = 0;
    header.fieldBlock.replace(0, 12, QByteArray(12, '\0'));
    header.guid.fill('\0');
    if (discardTrailing) {
        header.trailing.clear();
    }
    return fls::buildHeader(header);
}

void equalBytes(const QByteArray &expected, const QByteArray &actual, const QString &label) {
    if (expected == actual) {
        return;
    }
    int offset = 0;
    while (offset < std::min(expected.size(), actual.size()) && expected[offset] == actual[offset]) {
        ++offset;
    }
    require(false, QStringLiteral("%1 differs at %2, sizes %3/%4, expected %5 actual %6")
        .arg(label).arg(offset).arg(expected.size()).arg(actual.size())
        .arg(QString::fromLatin1(expected.mid(offset, 24).toHex()))
        .arg(QString::fromLatin1(actual.mid(offset, 24).toHex())));
}

QByteArray normalizedLivery(QByteArray bytes, bool fallback) {
    bytes.replace(33, 8, QByteArray(8, '\0'));
    if (!fallback) {
        return bytes;
    }
    const auto version = fls::detail::readLeU32(bytes, 29);
    int artwork = bytes.indexOf(QByteArray("gyvl", 4));
    if (version >= 5 && version <= 7) {
        const int entryOffset = version == 5 ? 41 : 42;
        const int count = fls::detail::readLeU32(bytes, entryOffset);
        require(entryOffset + 8 + count * 7 == artwork, "native entry table bounds");
        bytes.remove(entryOffset + 4, count * 7);
        bytes.replace(entryOffset, 4, QByteArray(4, '\0'));
        artwork = bytes.indexOf(QByteArray("gyvl", 4));
    }
    const int stats = artwork + fls::detail::readLeU32(bytes, artwork - 4);
    const int paint = stats + (version == 2 ? 28 : 36);
    const int end = version == 2 ? bytes.size() : bytes.indexOf(QByteArray("yrvl", 4), paint);
    require(end > paint && (end - paint - 3) % 40 == 0, "native paint bounds");
    for (int offset = paint + 1; offset < end - 2; offset += 40) {
        require(bytes.mid(offset, 2) == QByteArray("\x01\x01", 2), "native paint framing");
        bytes.replace(offset + 2, 10, QByteArray(10, '\0'));
        bytes.replace(offset + 27, 8, QByteArray(8, '\0'));
    }
    return bytes;
}

void testNativeReferences(const QString &referenceRoot, const QString &outputRoot) {
    using Game = fls::ExportGameVersion;
    const std::array<std::pair<QString, Game>, 7> games = {{
        {"1)FM5", Game::Motorsport5}, {"2)FH2", Game::Horizon2},
        {"3)FM6", Game::Motorsport6}, {"4)FH3", Game::Horizon3},
        {"5)FM7", Game::Motorsport7}, {"6)FH4", Game::Horizon4},
        {"7)FH5", Game::Horizon5}}};
    const std::array<quint32, 7> versions = {0, 0, 0, 1, 2, 4, 6};
    std::array<std::array<fls::Project, 2>, 7> projects;
    std::array<std::array<QByteArray, 2>, 7> payloads;
    std::array<std::array<QByteArray, 2>, 7> headers;
    for (int index = 0; index < games.size(); ++index) {
        std::array<bool, 2> found{};
        const auto &[name, game] = games[index];
        for (const auto &folder : QDir(QDir(referenceRoot).filePath(name)).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QString path = folder.absoluteFilePath();
            const bool livery = QFile::exists(QDir(path).filePath("C_livery"));
            const int kind = livery ? 1 : 0;
            require(!found[kind], name + " duplicate reference");
            found[kind] = true;
            const QString label = name + (livery ? " livery" : " group");
            const auto headerBytes = readFile(QDir(path).filePath("header"));
            const auto header = fls::parseHeader(headerBytes);
            equalBytes(headerBytes, fls::buildHeader(header), label + " header read/write");
            require(header.formatVersion == versions[index] && header.typeValue == (livery ? 5 : 2)
                && header.hasCarId == livery && header.carId == (livery ? 1668 : 0), label + " metadata");
            auto imported = livery ? fls::importCLivery(path) : fls::importCGroupNested(path);
            require(shapeCount(*imported.root) == (livery ? 5 : 2), label + " complete import");
            QVector<const fls::scene::Shape *> shapes;
            collectShapes(*imported.root, shapes);
            for (const auto *shape : shapes) {
                require(shape->shapeId == 101 && !shape->raster && !shape->mask
                    && shape->color == std::array<quint8, 4>{255, 255, 255, 255}, label + " reference shapes");
            }
            const auto raw = fls::inflateContainer(readFile(QDir(path).filePath(livery ? "C_livery" : "C_group")));
            if (livery) {
                const auto payload = fls::parseInflatedLiveryPayload(raw);
                require(payload.sectionCounts == QVector<int>({1, 1, 1, 1, 1, 0}), label + " declared sections");
                const auto sections = fls::decodeLiverySections(payload);
                require(sections.size() >= 6, label + " decoded sections");
                for (const auto &section : sections) {
                    const int expected = section.slot < 5 ? 1 : 0;
                    require(skippedShapes(section.subtree) == 0
                        && (expected == 0 || fls::validateTree(section.subtree).isEmpty()), label + " tree validity");
                    require(fls::flattenGroup(section.subtree).size() == expected, label + " section shapes");
                }
            } else {
                require(fls::validateTree(fls::VinylTreeDecoder{}.decodeGroup(raw)).isEmpty(), label + " tree validity");
            }
            projects[index][kind] = saveReload(imported, QDir(outputRoot).filePath(label + ".3so"));
            compareArtwork(imported, projects[index][kind], label + " saved project");
            headers[index][kind] = headerBytes;
            payloads[index][kind] = raw;
            qInfo().noquote() << "Read native reference:" << label;
        }
        require(found[0] && found[1], name + " missing reference");
    }
    for (int index = 0; index < games.size(); ++index) {
        const auto &[name, game] = games[index];
        for (int kind = 0; kind < 2; ++kind) {
            const bool livery = kind == 1;
            const QString label = name + (livery ? " livery" : " group");
            compareArtwork(projects.back()[kind], projects[index][kind], label + " consistency");
            for (const bool sameTitle : {true, false}) {
                const auto &source = sameTitle ? projects[index][kind] : projects.back()[kind];
                const QString output = QDir(outputRoot).filePath(label + (sameTitle ? " same-title" : " from-FH5"));
                if (livery) {
                    fls::exportGameLivery(source, output, game);
                } else {
                    fls::exportGameGroup(source, output, game);
                }
                const auto actual = fls::inflateContainer(readFile(QDir(output).filePath(livery ? "C_livery" : "C_group")));
                equalBytes(normalizedHeader(headers[index][kind]), normalizedHeader(readFile(QDir(output).filePath("header"))), label + " native header framing");
                equalBytes(livery ? normalizedLivery(payloads[index][kind], !sameTitle) : payloads[index][kind],
                    livery ? normalizedLivery(actual, !sameTitle) : actual, label + (sameTitle ? " same-title bytes" : " converted bytes"));
                const auto reimported = livery ? fls::importCLivery(output) : fls::importCGroupNested(output);
                compareArtwork(source, reimported, label + " second import");
                saveReload(reimported, output + ".3so");
                qInfo().noquote() << "Matched native encoding:" << output;
            }
        }
    }
}

int shapeSection(const fls::scene::Shape &shape) {
    for (auto *parent = shape.parent(); parent != nullptr; parent = parent->parent()) {
        if (parent->kind() == fls::scene::LayerKind::Group) {
            const auto &group = static_cast<const fls::scene::Group &>(*parent);
            if (group.isLiverySection) {
                return group.liverySectionSlot;
            }
        }
    }
    return -1;
}

bool effectiveMask(const fls::scene::Shape &shape) {
    if (shape.mask) {
        return true;
    }
    for (auto *parent = shape.parent(); parent != nullptr; parent = parent->parent()) {
        if (parent->kind() == fls::scene::LayerKind::Group
            && (static_cast<const fls::scene::Group &>(*parent).flags & 64) != 0) {
            return true;
        }
    }
    return false;
}

void compareComplexArtwork(const fls::Project &expected, const fls::Project &actual,
                           const QString &label) {
    compareArtwork(expected, actual, label, !expected.isLivery);
    QVector<const fls::scene::Shape *> before;
    QVector<const fls::scene::Shape *> after;
    collectShapes(*expected.root, before);
    collectShapes(*actual.root, after);
    for (int index = 0; index < before.size(); ++index) {
        require(shapeSection(*before[index]) == shapeSection(*after[index]), label + " section assignment");
        require(before[index]->visible == after[index]->visible, label + " visibility");
        require(effectiveMask(*before[index]) == effectiveMask(*after[index]),
            QStringLiteral("%1 shape %2 mask").arg(label).arg(index));
    }
}

void testMotorsportSamples(const QString &sampleRoot, const QString &outputRoot) {
    int checked = 0;
    int records = 0;
    for (const auto &folder : QDir(sampleRoot).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QString path = folder.absoluteFilePath();
        const auto payload = fls::readLiveryPayload(path);
        const auto physical = fls::detail::readVinylRecordStream(payload.body, payload.legacyRecords);
        const auto spans = fls::detail::mapVinylSections(physical, payload.sectionCounts,
            payload.sectionCounts.size());
        const QString label = folder.fileName();
        require(payload.motorsport && physical.complete && spans.size() == 6, label + " physical framing");
        const auto sections = fls::decodeLiverySections(payload);
        for (int slot = 0; slot < spans.size(); ++slot) {
            require(spans[slot].shapeCount == payload.sectionCounts[slot], label + " physical counters");
            require(fls::flattenGroup(sections[slot].subtree).size() == spans[slot].shapeCount,
                label + " complete artwork");
            require(skippedShapes(sections[slot].subtree) == 0
                && (spans[slot].shapeCount == 0 || fls::validateTree(sections[slot].subtree).isEmpty()),
                label + " complete hierarchy");
            records += spans[slot].shapeCount;
        }
        const auto project = fls::importCLivery(path);
        const int expected = std::accumulate(payload.sectionCounts.cbegin(), payload.sectionCounts.cend(), 0);
        require(shapeCount(*project.root) == expected, label + " scene occupancy");
        const QString output = QDir(outputRoot).filePath(label);
        fls::exportGameLivery(project, output, fls::ExportGameVersion::Motorsport2023);
        const auto imported = fls::importCLivery(output);
        compareComplexArtwork(project, imported, label + " round trip");
        require(paintBlock(project.liverySource) == paintBlock(imported.liverySource), label + " native paint");
        require(fls::readLiveryPayload(output).sectionCounts.size() == 6, label + " exported sections");
        testEditedLivery(project, output + "-edited", fls::ExportGameVersion::Motorsport2023);
        ++checked;
    }
    require(checked > 0, "Motorsport sample directory is empty");
    qInfo() << "Motorsport physical samples:" << checked << "records:" << records;
}

void testModernLiveryGroupTransitionMasks(const QString &root) {
    for (const auto game : {fls::ExportGameVersion::Horizon6, fls::ExportGameVersion::Horizon4,
            fls::ExportGameVersion::Horizon5, fls::ExportGameVersion::Motorsport2023}) {
        for (const bool nested : {false, true}) {
            for (const bool masked : {false, true}) {
                auto project = makeLivery(6);
                auto &section = static_cast<fls::scene::Group &>(*project.root->children[2]);
                section.children.clear();
                auto container = std::make_unique<fls::scene::Group>();
                auto first = makeShape(0);
                first->color = {0, 0, 0, 255};
                first->mask = masked;
                auto middle = std::make_unique<fls::scene::Group>();
                middle->append(makeShape(1));
                auto terminal = makeShape(2);
                terminal->color = {0, 0, 0, 255};
                terminal->mask = masked;
                middle->append(std::move(terminal));
                auto following = std::make_unique<fls::scene::Group>();
                following->append(makeShape(3));
                following->append(makeShape(4));
                auto &parent = nested ? *container : section;
                parent.append(std::move(first));
                parent.append(std::move(middle));
                parent.append(std::move(following));
                if (nested) {
                    section.append(std::move(container));
                }
                const QString label = QStringLiteral("group-transition-mask-%1-%2-%3")
                    .arg(static_cast<int>(game)).arg(nested).arg(masked);
                const QString folder = QDir(root).filePath(label);
                fls::exportGameLivery(project, folder, game);
                const auto imported = fls::importCLivery(folder);
                compareComplexArtwork(project, imported, label);
            }
        }
    }
}

void testHorizonLiveryGroupBoundaries(const QString &root) {
    for (const auto game : {fls::ExportGameVersion::Horizon6, fls::ExportGameVersion::Horizon4,
            fls::ExportGameVersion::Horizon5}) {
        for (int depth = 1; depth <= 3; ++depth) {
            auto project = makeLivery(6);
            auto &section = static_cast<fls::scene::Group &>(*project.root->children[1]);
            section.children.clear();
            auto nested = std::make_unique<fls::scene::Group>();
            nested->append(makeShape(0));
            nested->append(makeShape(1));
            for (int level = 1; level < depth; ++level) {
                auto parent = std::make_unique<fls::scene::Group>();
                parent->append(makeShape(0));
                parent->append(std::move(nested));
                nested = std::move(parent);
            }
            auto outer = std::make_unique<fls::scene::Group>();
            outer->append(std::move(nested));
            outer->append(makeShape(2));
            section.append(std::move(outer));
            section.append(makeShape(3));
            const QString label = QStringLiteral("group-boundaries-%1-%2").arg(static_cast<int>(game)).arg(depth);
            const QString folder = QDir(root).filePath(label);
            qInfo().noquote() << "Checking" << label;
            saveReload(project, folder + ".source.3so");
            fls::exportGameLivery(project, folder, game);
            const auto imported = fls::importCLivery(folder);
            compareComplexArtwork(project, saveReload(imported, folder + ".3so"), label);
            const auto sections = fls::decodeLiverySections(fls::readLiveryPayload(folder));
            const auto shapes = fls::flattenGroup(sections[1].subtree);
            require(shapes.size() == depth + 3, label + " Back artwork count");
            for (int index = shapes.size() - 3; index + 1 < shapes.size(); ++index) {
                const int terminalEnd = shapes[index].absPos + shapes[index].marker.size() + 30;
                require(shapes[index + 1].absPos == terminalEnd,
                    label + " shape following a completed group must start at the terminal payload end");
            }
        }
    }
}

void testComplexReferences(const QString &referenceRoot, const QString &outputRoot) {
    using Game = fls::ExportGameVersion;
    const std::array<std::pair<QString, Game>, 7> games = {{
        {"1)FM5", Game::Motorsport5}, {"2)FH2", Game::Horizon2},
        {"3)FM6", Game::Motorsport6}, {"4)FH3", Game::Horizon3},
        {"5)FM7", Game::Motorsport7}, {"6)FH4", Game::Horizon4},
        {"7)FH5", Game::Horizon5}}};
    const QVector<int> sectionCounts{1, 751, 2606, 2772, 2772, 0};
    std::array<std::array<fls::Project, 2>, 7> projects;
    std::array<std::array<QByteArray, 2>, 7> payloads;
    std::array<std::array<QByteArray, 2>, 7> headers;
    QJsonArray results;
    QStringList failures;
    for (int index = 0; index < games.size(); ++index) {
        const auto &[name, game] = games[index];
        std::array<bool, 2> found{};
        for (const auto &folder : QDir(QDir(referenceRoot).filePath(name)).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QString path = folder.absoluteFilePath();
            const bool livery = QFile::exists(QDir(path).filePath("C_livery"));
            const int kind = livery ? 1 : 0;
            require(!found[kind], name + " duplicate complex reference");
            found[kind] = true;
            const QString label = name + (livery ? " livery" : " group");
            const QByteArray raw = fls::inflateContainer(readFile(QDir(path).filePath(livery ? "C_livery" : "C_group")));
            const QByteArray headerBytes = readFile(QDir(path).filePath("header"));
            const auto header = fls::parseHeader(headerBytes);
            equalBytes(headerBytes, fls::buildHeader(header), label + " header round trip");
            require(header.typeValue == (livery ? 8902 : 1806)
                && header.carId == (livery ? 1668 : 0), label + " header count and car");
            if (livery) {
                const auto payload = fls::parseInflatedLiveryPayload(raw);
                require(payload.sectionCounts == sectionCounts, label + " declared sections");
                for (const auto &section : fls::decodeLiverySections(payload)) {
                    const int count = section.slot < sectionCounts.size() ? sectionCounts[section.slot] : 0;
                    require(skippedShapes(section.subtree) == 0
                        && fls::flattenGroup(section.subtree).size() == count
                        && (count == 0 || fls::validateTree(section.subtree).isEmpty()), label + " complete section tree");
                }
            } else {
                require(fls::validateTree(fls::VinylTreeDecoder{}.decodeGroup(raw)).isEmpty(), label + " complete group tree");
            }
            const auto imported = livery ? fls::importCLivery(path) : fls::importCGroupNested(path);
            require(shapeCount(*imported.root) == header.typeValue, label + " imported shapes");
            projects[index][kind] = saveReload(imported, QDir(outputRoot).filePath(label + ".3so"));
            compareComplexArtwork(imported, projects[index][kind], label + " saved project");
            payloads[index][kind] = raw;
            headers[index][kind] = headerBytes;
            qInfo().noquote() << "Read complex reference:" << label;
        }
        require(found[0] && found[1], name + " missing complex reference");
    }
    for (int target = 0; target < games.size(); ++target) {
        for (int kind = 0; kind < 2; ++kind) {
            const bool livery = kind == 1;
            const auto &[name, game] = games[target];
            const QString label = name + (livery ? " livery" : " group");
            compareComplexArtwork(projects.back()[kind], projects[target][kind], label + " reference consistency");
            for (int source = 0; source < games.size(); ++source) {
                const QString stage = games[source].first + " -> " + label;
                QJsonObject result{{"source", games[source].first}, {"target", name}, {"kind", livery ? "livery" : "group"}};
                try {
                    const QString output = QDir(outputRoot).filePath(label + " from-" + games[source].first);
                    const auto &project = projects[source][kind];
                    if (livery) {
                        fls::exportGameLivery(project, output, game);
                    } else {
                        fls::exportGameGroup(project, output, game);
                    }
                    const QByteArray raw = fls::inflateContainer(readFile(QDir(output).filePath(livery ? "C_livery" : "C_group")));
                    const auto imported = livery ? fls::importCLivery(output) : fls::importCGroupNested(output);
                    compareComplexArtwork(project, imported, stage + " second import");
                    compareComplexArtwork(projects[target][kind], imported, stage + " target artwork");
                    compareComplexArtwork(imported, saveReload(imported, output + ".3so"), stage + " second project");
                    equalBytes(normalizedHeader(headers[target][kind], true),
                        normalizedHeader(readFile(QDir(output).filePath("header")), true), stage + " header layout");
                    if (livery) {
                        require(fls::parseInflatedLiveryPayload(raw).sectionCounts == sectionCounts, stage + " exported sections");
                        if (source == target) {
                            equalBytes(paintBlock(payloads[source][kind]), paintBlock(raw), stage + " paint preservation");
                        }
                    }
                    result.insert("passed", true);
                    result.insert("native_payload_bytes_exact", raw == payloads[target][kind]);
                    if (livery) {
                        const auto expected = fls::parseInflatedLiveryPayload(payloads[target][kind]);
                        const auto actual = fls::parseInflatedLiveryPayload(raw);
                        result.insert("native_artwork_bytes_exact", expected.body == actual.body);
                        result.insert("native_artwork_size_matches", expected.body.size() == actual.body.size());
                        if (target < 5) {
                            require(expected.body.size() == actual.body.size(), stage + " native legacy artwork framing size");
                        }
                    } else {
                        require(raw.size() == payloads[target][kind].size(), stage + " native group framing size");
                    }
                    result.insert("expected_payload_bytes", payloads[target][kind].size());
                    result.insert("actual_payload_bytes", raw.size());
                    qInfo().noquote() << "Complex conversion passed:" << stage;
                } catch (const std::exception &error) {
                    const QString message = QString::fromUtf8(error.what());
                    result.insert("passed", false);
                    result.insert("error", message);
                    failures.append(stage + ": " + message);
                    qWarning().noquote() << "Complex conversion failed:" << stage << message;
                }
                results.append(result);
            }
        }
    }
    QFile report(QDir(outputRoot).filePath("report.json"));
    require(report.open(QIODevice::WriteOnly), "complex report");
    report.write(QJsonDocument(QJsonObject{{"conversions", results}}).toJson());
    require(failures.isEmpty(), failures.join('\n'));
}

} // namespace

int main(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    try {
        if (app.arguments().size() == 3 && app.arguments()[1] == "--xbox360-samples") {
            QTemporaryDir output;
            require(output.isValid(), "Xbox 360 output directory");
            testXbox360Samples(app.arguments()[2], output.path());
            return 0;
        }
        if (app.arguments().size() == 3 && app.arguments()[1] == "--fm23-samples") {
            QTemporaryDir output;
            require(output.isValid(), "Motorsport output directory");
            testMotorsportSamples(app.arguments()[2], output.path());
            return 0;
        }
        if (app.arguments().size() == 4 && app.arguments()[1] == "--fh5-framing-reference") {
            const auto project = fls::decodeProjectDocument(readFile(app.arguments()[2]));
            const QString reference = app.arguments()[3];
            const QStringList payloads = QDir(reference).entryList(
                {QStringLiteral("C_livery"), QStringLiteral("*.c_livery")}, QDir::Files);
            require(payloads.size() == 1, "framing reference must contain one livery payload");
            const auto expected = fls::readLiveryPayload(QDir(reference).filePath(payloads.front()));
            QTemporaryDir output;
            require(output.isValid(), "framing reference output directory");
            const auto reloaded = saveReload(project, QDir(output.path()).filePath("source.3so"));
            fls::exportGameLivery(reloaded, output.path(), fls::ExportGameVersion::Horizon5);
            const auto actual = fls::readLiveryPayload(output.path());
            equalBytes(expected.body, actual.body, "FH5 in-game validated artwork framing");
            require(expected.sectionCounts == actual.sectionCounts, "FH5 framing reference section counters");
            auto supported = saveReload(project, QDir(output.path()).filePath("supported.3so"));
            for (int index = static_cast<int>(supported.root->children.size()) - 1; index >= 0; --index) {
                const auto &child = supported.root->children[index];
                if (child->kind() == fls::scene::LayerKind::Group) {
                    const auto &group = static_cast<const fls::scene::Group &>(*child);
                    if (group.isLiverySection && group.liverySectionSlot >= 6) {
                        supported.root->takeAt(index);
                    }
                }
            }
            compareComplexArtwork(supported, fls::importCLivery(output.path()), "FH5 framing reference artwork");
            qInfo() << "FH5 framing reference passed";
            return 0;
        }
        if (app.arguments().size() == 4 && (app.arguments()[1] == "--export-fh5"
                || app.arguments()[1] == "--compare-livery")) {
            const auto project = fls::decodeProjectDocument(readFile(app.arguments()[2]));
            const QString output = app.arguments()[3];
            if (app.arguments()[1] == "--export-fh5") {
                fls::exportGameLivery(project, output, fls::ExportGameVersion::Horizon5);
            }
            const auto imported = fls::importCLivery(output);
            compareComplexArtwork(project, imported, "diagnostic livery");
            compareComplexArtwork(project, saveReload(imported, output + ".imported.3so"),
                "diagnostic saved project");
            qInfo() << "Diagnostic livery artwork comparison passed";
            return 0;
        }
        if (app.arguments().size() >= 3 && app.arguments()[1] == "--complex-references") {
            QTemporaryDir temporary;
            const QString output = app.arguments().size() == 4 ? app.arguments()[3] : temporary.path();
            require(QDir().mkpath(output), "complex output directory");
            testComplexReferences(app.arguments()[2], output);
            return 0;
        }
        if (app.arguments().size() >= 3 && app.arguments()[1] == "--references") {
            QTemporaryDir temporary;
            const QString output = app.arguments().size() == 4 ? app.arguments()[3] : temporary.path();
            require(QDir().mkpath(output), "reference output directory");
            testNativeReferences(app.arguments()[2], output);
            return 0;
        }
        if (app.arguments().size() == 3 && app.arguments()[1] == "--inspect") {
            const auto payload = fls::readLiveryPayload(app.arguments()[2]);
            qInfo() << "Artwork body bytes" << payload.body.size();
            for (const auto &section : fls::decodeLiverySections(payload)) {
                const auto layers = fls::flattenGroup(section.subtree);
                const int expected = section.slot < payload.sectionCounts.size() ? payload.sectionCounts[section.slot] : 0;
                qInfo() << section.name << "offset" << section.absPos << "shapes" << layers.size()
                    << "declared" << expected << "skipped" << skippedShapes(section.subtree)
                    << "errors" << fls::validateTree(section.subtree);
                if (!layers.isEmpty()) {
                    const auto &last = layers.back();
                    qInfo() << "Last record" << last.absPos << "remaining bytes" << payload.body.size() - last.absPos
                        << "last identifier" << last.shapeId;
                }
                if (qEnvironmentVariableIsSet("FLS_DUMP_RECORDS")) {
                    for (const auto &layer : layers) {
                        qInfo() << "RECORD" << section.slot << layer.absPos << layer.shapeId;
                    }
                }
            }
            return 0;
        }
        const QString root = QDir::current().filePath(QStringLiteral("tests"));
        require(QDir().mkpath(root), "temporary parent");
        QTemporaryDir temporary(QDir(root).filePath(QStringLiteral("export-XXXXXX")));
        require(temporary.isValid(), "temporary directory");
        if (qEnvironmentVariableIsSet("FLS_KEEP_TEST_OUTPUT")) {
            temporary.setAutoRemove(false);
            qInfo() << "Retained output:" << temporary.path();
        }
        qInfo() << "Testing generated liveries";
        testLiveries(temporary.path());
        qInfo() << "Testing thin sheared artwork";
        testThinShearedArtwork(temporary.path());
        qInfo() << "Testing Horizon livery group boundaries";
        testHorizonLiveryGroupBoundaries(temporary.path());
        qInfo() << "Testing livery group transition masks";
        testModernLiveryGroupTransitionMasks(temporary.path());
        qInfo() << "Testing generated groups";
        testGroups(temporary.path());
        qInfo() << "Testing Xbox 360 assets";
        testXbox360Assets(temporary.path());
        testXbox360RasterDecals();
        qInfo() << "Testing discarded masks";
        testDiscardedMasks(temporary.path());
        testDiscardedLegacyLiveryGroups(temporary.path());
        qInfo() << "Testing destination shape compatibility";
        testIncompatibleShapes(temporary.path());
        testExportWarningChoices();
        testHorizon2ShapeIds();
        testAzimuthSaveExports(temporary.path());
        testShapeCatalogueRemapping(temporary.path());
        testCorrectedXbox360Frames();
        testFittedShapeRemapping(temporary.path());
        qInfo() << "Testing sparse sections, bounds, and blocks";
        testBoundsAndBlocks(temporary.path());
        if (app.arguments().size() == 3 && app.arguments()[1] == QStringLiteral("--samples")) {
            qInfo() << "Testing native samples";
            testEarlySamples(app.arguments()[2], temporary.path());
            testSamples(app.arguments()[2], temporary.path());
        }
        qInfo() << "Game export tests passed";
        return 0;
    } catch (const std::exception &error) {
        qCritical() << "Game export test failed:" << error.what();
        return 1;
    }
}
