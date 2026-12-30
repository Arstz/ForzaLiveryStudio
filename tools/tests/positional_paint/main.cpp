#include "binary_io.h"
#include "cgroup_codec.h"
#include "game_export.h"
#include "layer.h"
#include "livery_codec.h"
#include "material_hashes.h"
#include "paint_database.h"
#include "positional_paint.h"
#include "project_codec.h"

#include <QtCore>

#include <algorithm>
#include <array>
#include <stdexcept>

namespace {

using namespace fls::material_hashes::binding;
using Color = std::array<quint8, 4>;
constexpr Color kCyan = {255, 255, 0, 255};
constexpr Color kMagenta = {255, 0, 255, 255};
constexpr Color kBlue = {255, 0, 0, 255};
constexpr Color kGreen = {0, 255, 0, 255};
constexpr Color kYellow = {0, 255, 255, 255};

struct PositionalGame {
    fls::ExportGameVersion version;
    const char *code;
};

constexpr std::array<PositionalGame, 8> kPositionalGames = {{
    {fls::ExportGameVersion::Horizon2, "FH2"},
    {fls::ExportGameVersion::Horizon3, "FH3"},
    {fls::ExportGameVersion::Horizon4, "FH4"},
    {fls::ExportGameVersion::Horizon5, "FH5"},
    {fls::ExportGameVersion::Motorsport5, "FM5"},
    {fls::ExportGameVersion::Motorsport6, "FM6"},
    {fls::ExportGameVersion::Motorsport7, "FM7"},
    {fls::ExportGameVersion::Motorsport2023, "FM2023"},
}};

void require(bool condition, const QString &message) {
    if (!condition) {
        throw std::runtime_error(message.toStdString());
    }
}

QByteArray read(const QString &path) {
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "read " + path);
    return file.readAll();
}

void write(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    require(file.open(QIODevice::WriteOnly), "write " + path);
    require(file.write(bytes) == bytes.size(), "write size " + path);
}

fls::Project authoredProject() {
    fls::Project project;
    project.isLivery = true;
    project.carId = 368;
    project.name = "Legacy paint validation";
    project.liveryPaint.game = "FH5";
    project.liveryPaint.setDefaultCarColorBgra(kCyan);
    for (quint64 hash : {kHoodPaint, kHoodSecondaryPaint, kHoodTertiaryPaint}) {
        project.liveryPaint.setColorBgra(hash, false, kMagenta);
    }
    for (quint64 hash : {kMirrorPaint, kMirrorSecondaryPaint, kMirrorTertiaryPaint}) {
        project.liveryPaint.setColorBgra(hash, false, kBlue);
    }
    project.liveryPaint.setColorBgra(kRims, false, kGreen);
    project.liveryPaint.setColorBgra(kBrakeCaliper, false, kYellow);
    project.liveryPaint.setColorBgra(kWindowGlass, false, {0, 0, 0, 255});
    return project;
}

void verifyColor(const fls::LiveryPaintState &state, quint64 hash, Color color) {
    const fls::LiveryPaintMaterial *material = state.find(hash);
    require(material && material->primary.enabled && material->primary.bgra == color,
        QStringLiteral("paint color %1").arg(hash, 16, 16, QLatin1Char('0')));
}

void testAuthored() {
    for (const auto &[game, code] : kPositionalGames) {
        const auto project = authoredProject();
        const QByteArray raw = fls::encodeGameLiveryPayload(project, game);
        const auto payload = fls::parseInflatedLiveryPayload(raw);
        require(payload.carId == 368 && payload.paint.game == QLatin1String(code)
            && payload.paint.materials.size() == 15, "authored paint metadata");
        verifyColor(payload.paint, kBodyPaint, kCyan);
        verifyColor(payload.paint, kHoodPaint, kMagenta);
        verifyColor(payload.paint, kMirrorPaint, kBlue);
        verifyColor(payload.paint, kBrakeCaliper, kYellow);
        verifyColor(payload.paint, kRims, kGreen);
        require(payload.paint.find(kBodyPaint)->finish == 1, "authored default gloss");
        require(payload.paint.find(kWindowGlass)->finish == 0, "authored window finish");
        const auto reloaded = fls::decodeProjectDocument(fls::encodeProjectDocument(project));
        require(reloaded.liveryPaint == project.liveryPaint, "authored project persistence");
        const QByteArray block = fls::positionalPaintBlock(raw);
        require(fls::encodePositionalPaint(fls::importCLiveryData(
            fls::deflateContainer(raw), {}, "authored"), (block.size() - 3) / 40,
            payload.paint.game) == block, "authored native paint roundtrip");
        auto nativeProject = fls::importCLiveryData(fls::deflateContainer(raw), {}, "authored");
        const QByteArray hashed = fls::encodeCLiveryPayload(nativeProject);
        verifyColor(fls::parseInflatedLiveryPayload(hashed).paint, kBodyPaint, kCyan);
    }
    require(fls::matchingPaintFinish(4, "FH5", "FH6") == 4, "metallic finish compatibility");
    require(fls::matchingPaintFinish(72, "FH5", "FH6") == -1, "Spectraflame cannot become glitter");
    bool rejected = false;
    try {
        auto project = authoredProject();
        project.liveryPaint.ensure(kBodyPaint).finish = 72;
        fls::encodeGameLiveryPayload(project, fls::ExportGameVersion::Horizon4);
    } catch (const std::exception &) {
        rejected = true;
    }
    require(rejected, "unsupported destination finish rejected");
    auto splitWheels = authoredProject();
    for (quint64 hash : kFrontWheelPaint) {
        splitWheels.liveryPaint.setColorBgra(hash, false, kBlue);
    }
    rejected = false;
    try {
        fls::encodeGameLiveryPayload(splitWheels, fls::ExportGameVersion::Horizon5);
    } catch (const std::exception &) {
        rejected = true;
    }
    require(rejected, "independent axle paint cannot silently become shared paint");
}

void testSharedWheelPaint() {
    auto project = authoredProject();
    project.liveryPaint = fls::parseInflatedLiveryPayload(fls::encodeCLiveryPayload(project)).paint;
    auto &paint = project.liveryPaint;
    QVector<fls::LiveryPaintMaterial> wheels;
    for (const auto &axle : {kFrontWheelPaint, kRearWheelPaint}) {
        for (quint64 hash : axle) {
            if (hash == kRearWheelPaint[3]) continue;
            paint.setColorBgra(hash, false, kBlue);
            auto &material = paint.ensure(hash);
            material.finish = 2;
            wheels.push_back(material);
        }
    }
    wheels.front().secondary.bgra = kYellow;
    fls::applySharedWheelPaint(paint, wheels);
    for (const auto &target : kPositionalGames) {
        const auto raw = fls::encodeGameLiveryPayload(project, target.version);
        const auto exported = fls::parseInflatedLiveryPayload(raw).paint;
        verifyColor(exported, kRims, kBlue);
        require(exported.find(kRims)->finish == 2, "shared wheel finish changed");
    }
    paint.setColorBgra(kRims2, false, kGreen);
    paint.setColorBgra(kRimsInner, false, kYellow);
    const auto block = fls::encodePositionalPaint(project, 34, "FH5");
    auto expanded = fls::decodePositionalPaint(block, "FH5");
    fls::expandPositionalWheelPaint(expanded);
    verifyColor(expanded, kRims, kBlue);
    verifyColor(expanded, kRims2, kGreen);
    verifyColor(expanded, kRimsInner, kYellow);
    auto converted = project;
    converted.liveryPaint = fls::decodePositionalPaint(block, "FH5");
    const auto hashed = fls::parseInflatedLiveryPayload(fls::encodeCLiveryPayload(converted)).paint;
    for (const auto &axle : {kFrontWheelPaint, kRearWheelPaint}) {
        verifyColor(hashed, axle[1], kGreen);
        verifyColor(hashed, axle[2], kYellow);
    }
    const auto hash = kRearWheelPaint.front();
    paint.ensure(hash) = {hash, {}, {}, 0, 0};
    const auto reopened = fls::parseInflatedLiveryPayload(fls::encodeCLiveryPayload(project)).paint;
    require(*reopened.find(hash) == *paint.find(hash), "generic rims replaced explicit manufacturer paint");
}

void testPreservation(const QString &root) {
    int checked = 0;
    const QStringList directories = QDir(root).entryList({"PTG*"}, QDir::Dirs);
    for (const QString &directory : directories) {
        QDirIterator files(QDir(root).filePath(directory), {"C_livery"}, QDir::Files, QDirIterator::Subdirectories);
        while (files.hasNext()) {
            const auto payload = fls::readLiveryPayload(files.next());
            fls::Project project;
            project.liverySource = payload.raw;
            project.liveryPaint = payload.paint;
            const QByteArray block = fls::positionalPaintBlock(payload.raw);
            require(!block.isEmpty() && payload.paint.materials.size() == 15, "native paint decoded");
            require(fls::encodePositionalPaint(project, (block.size() - 3) / 40,
                payload.paint.game) == block, "PTG native bytes preserved");
            const auto reloaded = fls::decodeProjectDocument(fls::encodeProjectDocument(project));
            require(reloaded.liveryPaint == project.liveryPaint, "PTG paint project persistence");
            ++checked;
        }
    }
    qInfo() << "Preserved native paint blocks:" << checked;
}

void testOpaqueFields() {
    auto project = authoredProject();
    auto block = fls::encodePositionalPaint(project, 34, "FH5");
    const int body = 1;
    const int unknown = 1 + 29 * 40;
    block[body + 12] = '\x01';
    block.replace(body + 13, 4, QByteArray::fromHex("0000003f"));
    block.replace(body + 35, 5, QByteArray::fromHex("01deadbeef"));
    block.replace(unknown + 12, 15, QByteArray(15, '\x5a'));
    project.liveryPaint = fls::decodePositionalPaint(block, "FH5");
    project.liveryPaint.setColorBgra(kBodyPaint, false, kBlue);
    const QByteArray changed = fls::encodePositionalPaint(project, 34, "FH5");
    require(changed.mid(body + 12, 15) == block.mid(body + 12, 15), "opaque scalar bytes preserved");
    require(changed.mid(body + 35, 5) == block.mid(body + 35, 5), "opaque record tail preserved");
    require(changed.mid(unknown, 40) == block.mid(unknown, 40), "unknown slot preserved");
    const auto solid = block;
    block[block.size() - 1] = '\0';
    project.liveryPaint = fls::decodePositionalPaint(block, "FH5");
    require(fls::positionalPaintBlock(fls::encodeGameLiveryPayload(project, fls::ExportGameVersion::Horizon5)) == solid,
            "solid FH5 paint normalization changed more than the overlay flag");
    auto malformed = block;
    malformed[1] = '\x02';
    bool rejected = false;
    try {
        fls::decodePositionalPaint(malformed, "FH5");
    } catch (const std::exception &) {
        rejected = true;
    }
    require(rejected, "malformed record rejected");
}

void testColorModes() {
    auto project = authoredProject();
    project.liveryPaint.setColorBgra(kBodyPaint, true, kMagenta);
    project.liveryPaint.ensure(kBodyPaint).finish = 51;
    auto paint = fls::parseInflatedLiveryPayload(
        fls::encodeGameLiveryPayload(project, fls::ExportGameVersion::Horizon5)).paint;
    const auto *body = paint.find(kBodyPaint);
    require(body && body->secondary.enabled && body->secondary.bgra == kMagenta
        && body->finish == 51, "two-tone color and finish decoded");
    auto &spoiler = project.liveryPaint.ensure(kSpoilerPaint);
    spoiler.primary = {true, {0, 0, 255, 255}};
    spoiler.manufacturerSelector = 0;
    spoiler.finish = 0;
    paint = fls::parseInflatedLiveryPayload(
        fls::encodeGameLiveryPayload(project, fls::ExportGameVersion::Horizon5)).paint;
    const auto *factory = paint.find(kSpoilerPaint);
    require(factory && factory->primary.enabled && factory->primary.bgra == spoiler.primary.bgra
        && factory->manufacturerSelector == 0 && factory->finish == 0, "factory selection retains stale custom bytes");
    paint = fls::parseInflatedLiveryPayload(fls::encodeCLiveryPayload(project)).paint;
    factory = paint.find(kSpoilerPaint);
    require(factory && factory->manufacturerSelector == 0 && factory->finish == 0,
        "factory selection survives hashed export");
    project.liveryPaint.ensure(kBodyPaint).manufacturerSelector = 0;
    require(!project.liveryPaint.defaultCarColorBgra(), "factory selection takes precedence over stored body color");
}

void testPositionalStripeTail(const PositionalGame &target) {
    const auto [game, code] = target;
    auto project = authoredProject();
    project.carId = 1654;
    project.liveryPaint.game = QLatin1String(code);
    const QByteArray solidBlock = fls::positionalPaintBlock(fls::encodeGameLiveryPayload(project, game));
    require(solidBlock.endsWith(QByteArray("\0\x01", 2)), "authored solid paint suppresses stripes");

    for (quint64 hash : kPositionalPaintSlots) {
        if (!fls::material_hashes::contains(kDefaultCarPaintGroups, hash)) continue;
        auto &material = project.liveryPaint.ensure(hash);
        material.primary = {};
        material.manufacturerSelector = 3;
    }
    const auto striped = fls::parseInflatedLiveryPayload(fls::encodeGameLiveryPayload(project, game));
    const QByteArray stripeBlock = striped.paint.positionalSource;
    require(stripeBlock.endsWith(QByteArray(2, '\0')), "authored stripe paint tail");
    project.liveryPaint = striped.paint;
    require(fls::positionalLiveryOverlaySelector(project.liveryPaint) == 3
        && fls::positionalPaintBlock(fls::encodeGameLiveryPayload(project, game)) == stripeBlock,
        "active native stripes should round-trip");

    project.liveryPaint.ensure(kBodyPaint).manufacturerSelector = 7;
    require(!fls::positionalLiveryOverlaySelector(project.liveryPaint)
        && fls::positionalPaintBlock(fls::encodeGameLiveryPayload(project, game)).back() == '\x01',
        "changing the factory body selector should suppress its retained overlay");

    QByteArray suppressed = stripeBlock;
    suppressed[suppressed.size() - 1] = '\x01';
    project.liveryPaint = fls::decodePositionalPaint(suppressed, QLatin1String(code));
    require(!fls::positionalLiveryOverlaySelector(project.liveryPaint)
        && fls::positionalPaintBlock(fls::encodeGameLiveryPayload(project, game)) == suppressed,
        "a striped selector alone should preserve suppression");

    fls::applyManufacturerStripePaint(project.liveryPaint, project.carId, QLatin1String(code), 3, {kBodyPaint});
    require(fls::positionalPaintBlock(fls::encodeGameLiveryPayload(project, game)) == stripeBlock,
        "explicit stripe selection should restore the overlay");
    project.liveryPaint = striped.paint;
    project.liveryPaint.setColorBgra(kBodyPaint, false, kCyan);
    require(fls::positionalPaintBlock(fls::encodeGameLiveryPayload(project, game)).back() == '\x01',
        "custom paint should suppress a retained active overlay");
}

void testNativeStripeConversion() {
    constexpr auto kSourceGame = fls::ExportGameVersion::Horizon4;
    constexpr auto kTargetGame = fls::ExportGameVersion::Horizon5;
    auto project = authoredProject();
    auto &paint = project.liveryPaint;
    project.carId = 1654;
    paint.game = QStringLiteral("FH4");
    fls::applyManufacturerStripePaint(paint, project.carId, paint.game, 3, {kBodyPaint});

    const auto imported = fls::parseInflatedLiveryPayload(fls::encodeGameLiveryPayload(project, kSourceGame));
    paint = imported.paint;
    const auto positional = fls::parseInflatedLiveryPayload(fls::encodeGameLiveryPayload(project, kTargetGame)).paint;
    const auto named = fls::parseInflatedLiveryPayload(fls::encodeCLiveryPayload(project)).paint;
    require(fls::positionalLiveryOverlaySelector(positional) == 3
        && named.find(kLiveryPanels.front())->manufacturerSelector == 3,
        "an imported active stripe preset should map onto destination paint");

    paint.positionalSource[paint.positionalSource.size() - 1] = '\x01';
    const auto suppressed = fls::parseInflatedLiveryPayload(fls::encodeGameLiveryPayload(project, kTargetGame)).paint;
    const auto suppressedNamed = fls::parseInflatedLiveryPayload(fls::encodeCLiveryPayload(project)).paint;
    require(!fls::positionalLiveryOverlaySelector(suppressed)
        && suppressedNamed.find(kLiveryPanels.front())->manufacturerSelector == 0xffffffffu,
        "stripe suppression should survive conversion");
}

void testStripePaletteFromModel() {
    auto project = authoredProject();
    auto &paint = project.liveryPaint;
    paint.game = QStringLiteral("FH6");
    project.carId = 1654;
    const auto presets = fls::manufacturerPaintPresets(QStringLiteral("FH5"), project.carId, kBodyPaint, false);
    const auto preset = std::find_if(presets.cbegin(), presets.cend(), [](const auto &color) { return color.index == 3; });
    require(preset != presets.cend() && !preset->dependentSlots.isEmpty(), "FH5 model stripe preset missing");
    const auto rimPaint = *paint.find(kRims);
    fls::applyManufacturerStripePaint(paint, project.carId, QStringLiteral("FH5"), preset->index, preset->dependentSlots);
    require(paint.game == QStringLiteral("FH6") && paint.manufacturerGame == QStringLiteral("FH5")
        && *paint.find(kRims) == rimPaint, "changing manufacturer palette changed imported paint metadata");
    const auto saved = fls::decodeProjectDocument(fls::encodeProjectDocument(project));
    require(saved.liveryPaint == paint, "saved project lost the model palette");
    const QByteArray positional = fls::positionalPaintBlock(
        fls::encodeGameLiveryPayload(saved, fls::ExportGameVersion::Horizon5));
    require(positional.endsWith(QByteArray(2, '\0'))
        && fls::detail::readLeU32(positional, 1 + fls::kPositionalPaintRecordSize + 27) == 3,
        "FH5 export lost the imported project's stripe overlay");
    const auto fh6Paint = fls::parseInflatedLiveryPayload(fls::encodeCLiveryPayload(saved)).paint;
    require(fh6Paint.find(kBodyPaint)->manufacturerSelector == 3
        && fh6Paint.find(kLiveryPanels.front())->manufacturerSelector == 3, "FH6 export lost the equivalent stripe preset");
    require(fls::releaseManufacturerStripePaint(paint, project.carId, kHoodPaint)
        && paint.manufacturerGame.isEmpty() && paint.find(kBodyPaint)->finish == 3, "dependent edit kept the model stripe palette");
}

void prepare(const QString &source, const QString &output) {
    auto original = fls::importCLivery(source);
    require(original.carId == 368, "controlled sample car");
    require(original.liveryPaint.find(kSpoilerPaint)->manufacturerSelector == 0, "manufacturer spoiler selector");
    const QString control = QDir(output).filePath("roundtrip");
    const QString edited = QDir(output).filePath("edited");
    fls::exportGameLivery(original, control, fls::ExportGameVersion::Horizon5);
    require(fls::positionalPaintBlock(fls::readLiveryPayload(control).raw)
        == original.liveryPaint.positionalSource, "controlled native paint byte preservation");
    write(QDir(control).filePath("project.3so"), fls::encodeProjectDocument(original));
    auto changed = authoredProject();
    changed.liverySource = original.liverySource;
    changed.sourceHeader = original.sourceHeader;
    changed.headerMetadata = original.headerMetadata;
    changed.liveryPaint.positionalSource = original.liveryPaint.positionalSource;
    for (quint64 hash : {kSpoilerPaint, kWingSecondaryPaint, kWingTertiaryPaint}) {
        changed.liveryPaint.ensure(hash) = *original.liveryPaint.find(hash);
    }
    for (quint64 hash : {kBodyPaint, kBodySecondaryPaint, kBodyTertiaryPaint}) {
        changed.liveryPaint.ensure(hash).finish = 3;
    }
    for (quint64 hash : {kHoodPaint, kHoodSecondaryPaint, kHoodTertiaryPaint}) {
        changed.liveryPaint.ensure(hash).finish = 2;
    }
    fls::exportGameLivery(changed, edited, fls::ExportGameVersion::Horizon5);
    const auto reimported = fls::importCLivery(edited);
    verifyColor(reimported.liveryPaint, kBodyPaint, kCyan);
    verifyColor(reimported.liveryPaint, kHoodPaint, kMagenta);
    verifyColor(reimported.liveryPaint, kMirrorPaint, kBlue);
    verifyColor(reimported.liveryPaint, kRims, kGreen);
    verifyColor(reimported.liveryPaint, kBrakeCaliper, kYellow);
    require(reimported.liveryPaint.find(kSpoilerPaint)->manufacturerSelector == 0, "edited factory spoiler retained");
    const QByteArray paint = reimported.liveryPaint.positionalSource;
    for (int slot : {30, 31, 32, 33}) {
        require(paint.mid(1 + slot * 40, 40) == paint.mid(1 + 6 * 40, 40), "edited whole-wheel channels");
    }
    write(QDir(edited).filePath("project.3so"), fls::encodeProjectDocument(changed));
    auto fresh = changed;
    fresh.liverySource.clear();
    fresh.liveryPaint.positionalSource.clear();
    const QString authored = QDir(output).filePath("authored");
    fls::exportGameLivery(fresh, authored, fls::ExportGameVersion::Horizon5);
    verifyColor(fls::readLiveryPayload(authored).paint, kBodyPaint, kCyan);
    write(QDir(authored).filePath("project.3so"), fls::encodeProjectDocument(fresh));
    const QJsonObject expected = {
        {"car_id", 368}, {"roundtrip", "Body red, hood blue, mirrors green, rims yellow, brakes magenta, glass black, spoiler manufacturer color 0 (black)."},
        {"edited", "Body cyan matte, hood magenta semigloss, mirrors blue gloss, rims green gloss, brakes yellow gloss, glass black, spoiler manufacturer color 0 (black)."},
        {"authored", "Same appearance as edited; paint and artwork generated without the native livery source."},
    };
    write(QDir(output).filePath("expected.json"), QJsonDocument(expected).toJson());
    qInfo().noquote() << "Prepared FH5 visual checks:" << output;
}

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    try {
        testAuthored();
        testSharedWheelPaint();
        testOpaqueFields();
        testColorModes();
        for (const auto &target : kPositionalGames) testPositionalStripeTail(target);
        testNativeStripeConversion();
        testStripePaletteFromModel();
        testPreservation(QDir(QStringLiteral(FLS_SOURCE_DIR)).filePath("tests"));
        if (app.arguments().size() == 4 && app.arguments()[1] == "--prepare") {
            prepare(app.arguments()[2], app.arguments()[3]);
        }
        qInfo() << "Positional paint checks passed";
        return 0;
    } catch (const std::exception &error) {
        qCritical() << error.what();
        return 1;
    }
}
