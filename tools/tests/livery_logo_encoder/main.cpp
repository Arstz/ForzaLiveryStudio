#include "binary_io.h"
#include "cgroup_codec.h"
#include "header_codec.h"
#include "layer.h"
#include "livery_codec.h"
#include "material_hashes.h"
#include "project_codec.h"
#include "vinyl_decoder.h"
#include "vinyl_framing.h"

#include <QtCore>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <stdexcept>

namespace {

constexpr int kSectionCount = 11;
constexpr quint16 kVectorShapeId = 101;

struct ArtworkStats {
    QVector<quint32> logoIds;
    int vectors = 0;
    int groups = 0;
};

struct RawPlacement {
    quint16 shapeId = 0;
    double x = 0.0;
    double y = 0.0;
    bool mask = false;
};

std::unique_ptr<fls::scene::Shape> makeVector(const QString &id, double x, double y) {
    auto shape = std::make_unique<fls::scene::Shape>();
    shape->id = id;
    shape->setVectorShape(kVectorShapeId);
    shape->x = x;
    shape->y = y;
    shape->scaleX = 0.25;
    shape->scaleY = 0.25;
    return shape;
}

std::unique_ptr<fls::scene::Shape> makeLogo(const QString &id, quint32 rasterId,
                                            double x, double y, double scale = 0.35) {
    auto logo = std::make_unique<fls::scene::Shape>();
    logo->id = id;
    logo->name = QStringLiteral("Logo %1").arg(rasterId);
    logo->setRasterShape(rasterId);
    logo->sourceLogoId = static_cast<quint16>(0x8000u | rasterId);
    logo->x = x;
    logo->y = y;
    logo->scaleX = scale;
    logo->scaleY = scale;
    return logo;
}

fls::scene::Group *appendSection(fls::Project &project, int slot) {
    auto section = std::make_unique<fls::scene::Group>();
    section->id = QStringLiteral("section-%1").arg(slot);
    section->name = QString::fromLatin1(fls::kFH6LiverySlots[slot].name);
    section->isLiverySection = true;
    section->liverySectionSlot = slot;
    auto *result = section.get();
    project.root->append(std::move(section));
    return result;
}

fls::Project makeEncoderProject() {
    fls::Project project;
    project.name = QStringLiteral("Logo encoder test");
    project.isLivery = true;
    project.carId = 1069;
    project.root = std::make_unique<fls::scene::Group>();
    project.root->id = QStringLiteral("__root__");

    fls::scene::Group *front = appendSection(project, 0);
    front->append(makeLogo(QStringLiteral("front-logo-first"), 12, -72.0, -24.0));
    front->append(makeVector(QStringLiteral("front-vector"), 4.0, 18.0));
    auto sponsorGroup = std::make_unique<fls::scene::Group>();
    sponsorGroup->id = QStringLiteral("front-sponsor-group");
    sponsorGroup->x = 48.0;
    sponsorGroup->append(makeLogo(QStringLiteral("front-group-logo"), 47, -18.0, 12.0));
    sponsorGroup->append(makeVector(QStringLiteral("front-group-vector"), 22.0, -14.0));
    front->append(std::move(sponsorGroup));

    fls::scene::Group *top = appendSection(project, 2);
    auto logoGroup = std::make_unique<fls::scene::Group>();
    logoGroup->id = QStringLiteral("top-logo-group");
    logoGroup->append(makeLogo(QStringLiteral("top-logo-a"), 114, -34.0, 0.0));
    logoGroup->append(makeLogo(QStringLiteral("top-logo-b"), 129, 34.0, 0.0));
    top->append(std::move(logoGroup));

    return project;
}

fls::Project makeVectorCounterProject() {
    fls::Project project;
    project.name = QStringLiteral("Source counter test");
    project.isLivery = true;
    project.carId = 1069;
    project.root = std::make_unique<fls::scene::Group>();
    project.root->id = QStringLiteral("__root__");
    fls::scene::Group *top = appendSection(project, 2);
    top->append(makeVector(QStringLiteral("counter-vector-a"), -24.0, 0.0));
    top->append(makeVector(QStringLiteral("counter-vector-b"), 24.0, 0.0));
    return project;
}

void writeLeU32(QByteArray &bytes, int offset, quint32 value) {
    bytes[offset] = static_cast<char>(value & 0xff);
    bytes[offset + 1] = static_cast<char>((value >> 8) & 0xff);
    bytes[offset + 2] = static_cast<char>((value >> 16) & 0xff);
    bytes[offset + 3] = static_cast<char>((value >> 24) & 0xff);
}

void collectArtwork(const fls::VinylGroup &group, ArtworkStats &stats) {
    for (const fls::VinylItem &item : group.items) {
        if (item.isShape()) {
            const fls::VinylShape &shape = std::get<fls::VinylShape>(item.value);
            if (shape.isLogo) {
                stats.logoIds.push_back(shape.rasterId);
            } else {
                ++stats.vectors;
            }
        } else {
            ++stats.groups;
            collectArtwork(*std::get<fls::VinylGroupPtr>(item.value), stats);
        }
    }
}

const fls::VinylShape *firstShape(const fls::VinylGroup &group) {
    for (const fls::VinylItem &item : group.items) {
        if (item.isShape()) {
            return &std::get<fls::VinylShape>(item.value);
        }
        if (const fls::VinylShape *shape = firstShape(*std::get<fls::VinylGroupPtr>(item.value))) {
            return shape;
        }
    }
    return nullptr;
}

const fls::VinylShape *terminalShape(const fls::VinylGroup &group) {
    if (group.items.isEmpty()) {
        return nullptr;
    }
    const fls::VinylItem &item = group.items.back();
    if (item.isShape()) {
        return &std::get<fls::VinylShape>(item.value);
    }
    return terminalShape(*std::get<fls::VinylGroupPtr>(item.value));
}

void collectRawPlacements(const fls::VinylGroup &group, double parentX, double parentY,
                          bool parentMask, QVector<RawPlacement> &out) {
    const double groupX = parentX + group.px;
    const double groupY = parentY + group.py;
    const bool groupMask = parentMask || group.isMask;
    for (const fls::VinylItem &item : group.items) {
        if (item.isShape()) {
            const fls::VinylShape &shape = std::get<fls::VinylShape>(item.value);
            out.push_back({shape.shapeId, groupX + shape.posX, groupY + shape.posY,
                           groupMask || shape.isMask});
        } else {
            collectRawPlacements(*std::get<fls::VinylGroupPtr>(item.value), groupX, groupY,
                                 groupMask, out);
        }
    }
}

int sceneLogoCount(const fls::scene::Layer &layer) {
    if (layer.kind() == fls::scene::LayerKind::Shape) {
        return static_cast<const fls::scene::Shape &>(layer).raster ? 1 : 0;
    }
    if (layer.kind() != fls::scene::LayerKind::Group) {
        return 0;
    }
    int count = 0;
    for (const auto &child : static_cast<const fls::scene::Group &>(layer).children) {
        count += sceneLogoCount(*child);
    }
    return count;
}

fls::scene::Group *section(fls::Project &project, int slot) {
    if (!project.root) {
        return nullptr;
    }
    for (const auto &child : project.root->children) {
        if (child->kind() != fls::scene::LayerKind::Group) {
            continue;
        }
        auto *group = static_cast<fls::scene::Group *>(child.get());
        if (group->isLiverySection && group->liverySectionSlot == slot) {
            return group;
        }
    }
    return nullptr;
}

bool testLogoEncoding() {
    fls::Project project = makeEncoderProject();
    std::array<int, kSectionCount> counts{};
    const QByteArray gyvl = fls::buildLiveryGyvl(project, &counts);
    if (counts[0] != 4 || counts[2] != 2) {
        qCritical() << "logo placements were not included in section counts";
        return false;
    }
    QVector<int> decodedCounts;
    decodedCounts.reserve(kSectionCount);
    for (const int count : counts) {
        decodedCounts.push_back(count);
    }
    const QByteArray body = gyvl.mid(0x15);
    const QVector<fls::LiverySection> sections =
        fls::buildLiverySections(body, decodedCounts);
    if (sections.size() != kSectionCount) {
        qCritical() << "encoded livery did not decode into all sections";
        return false;
    }
    ArtworkStats front;
    ArtworkStats top;
    collectArtwork(sections[0].subtree, front);
    collectArtwork(sections[2].subtree, top);
    std::sort(front.logoIds.begin(), front.logoIds.end());
    std::sort(top.logoIds.begin(), top.logoIds.end());
    if (front.logoIds != QVector<quint32>{12, 47} || front.vectors != 2
        || top.logoIds != QVector<quint32>{114, 129} || top.groups == 0) {
        qCritical() << "encoded logo identities or hierarchy did not round trip"
                    << "front logos" << front.logoIds << "vectors" << front.vectors
                    << "groups" << front.groups << "top logos" << top.logoIds
                    << "vectors" << top.vectors << "groups" << top.groups;
        return false;
    }
    const fls::VinylShape *firstFrontShape = firstShape(sections[0].subtree);
    if (firstFrontShape == nullptr || !firstFrontShape->isLogo
        || firstFrontShape->marker != QByteArray("\x02", 1)) {
        qCritical() << "first-child logo did not use its bare record";
        return false;
    }
    const auto stream = fls::detail::readVinylRecordStream(body, false);
    const auto spans = fls::detail::mapVinylSections(stream, decodedCounts, kSectionCount);
    if (!stream.complete || spans.size() != kSectionCount || !spans[2].boundary) {
        qCritical() << "grouped section boundary was not framed";
        return false;
    }
    const auto boundary = fls::detail::readVinylBoundary(
        body, spans[2].boundary->start, spans[2].boundary->end);
    if (!boundary || boundary->scalar != 1.0f || boundary->orientation != 0.0f) {
        qCritical() << "grouped section boundary metadata did not round trip";
        return false;
    }
    const QByteArray payload = fls::encodeCLiveryPayload(project);
    const fls::LiveryPayload decodedPayload = fls::parseInflatedLiveryPayload(payload);
    if (decodedPayload.sectionCounts.size() != kSectionCount
        || decodedPayload.sectionCounts[0] != 4 || decodedPayload.sectionCounts[2] != 2) {
        qCritical() << "full livery payload did not retain logo section counts";
        return false;
    }
    return true;
}

bool testLogoShapeLimit() {
    if (!fls::kEnforceLiveryShapeLimits) {
        return true;
    }
    fls::Project project;
    project.isLivery = true;
    project.root = std::make_unique<fls::scene::Group>();
    fls::scene::Group *front = appendSection(project, 0);
    for (int i = 0; i < fls::liverySectionShapeLimit(0) - 1; ++i) {
        front->append(makeVector(QStringLiteral("limit-vector-%1").arg(i), 0.0, 0.0));
    }
    front->append(makeLogo(QStringLiteral("limit-logo-a"), 12, 0.0, 0.0));
    front->append(makeLogo(QStringLiteral("limit-logo-b"), 47, 0.0, 0.0));
    try {
        fls::buildLiveryGyvl(project);
    } catch (const std::runtime_error &) {
        return true;
    }
    qCritical() << "logo placements did not contribute to the livery shape limit";
    return false;
}

bool testMovedBareShapeFraming() {
    // Imported first-child markers must not follow shapes into later positions.
    // Cover vector/logo records, preceding groups, and trailing mask state.
    for (bool logo : {false, true}) {
        for (bool precedingGroup : {false, true}) {
            for (bool mask : {false, true}) {
                QTemporaryDir temporary;
                fls::Project project;
                project.isLivery = true;
                project.carId = 1069;
                project.root = std::make_unique<fls::scene::Group>();
                auto *top = appendSection(project, 2);
                auto first = makeVector(QStringLiteral("first"), 12.0, 24.0);
                first->mask = mask;
                if (precedingGroup) {
                    auto group = std::make_unique<fls::scene::Group>();
                    group->append(makeVector(QStringLiteral("inner"), 4.0, 8.0));
                    group->append(std::move(first));
                    top->append(std::move(group));
                } else {
                    first->marker = QByteArray("\x00\x02", 2);
                    top->append(std::move(first));
                }
                auto moved = logo ? makeLogo(QStringLiteral("moved"), 204, 36.0, 48.0)
                                  : makeVector(QStringLiteral("moved"), 36.0, 48.0);
                moved->marker = QByteArray("\x02", 1);
                top->append(std::move(moved));
                fls::exportCLivery(project, temporary.path());
                const auto clean = fls::readLiveryPayload(temporary.path());
                const auto sections = fls::buildLiverySections(clean.body, clean.sectionCounts);
                const auto *initial = firstShape(sections[2].subtree);
                if (!precedingGroup && (!initial || initial->marker != QByteArray("\x02", 1))) {
                    qCritical() << "shape moved to section start retained sibling state";
                    return false;
                }
                const auto *terminal = terminalShape(sections[2].subtree);
                const QByteArray expectedMarker = mask ? QByteArray("\x01\x02", 2)
                                                      : QByteArray("\x00\x02", 2);
                if (!terminal || terminal->marker != expectedMarker) {
                    qCritical() << "moved first-child marker omitted sibling state"
                                << logo << precedingGroup << mask;
                    return false;
                }
                // Reproduce an already exported malformed noninitial bare record.
                // Leave mask recovery to explicit scene state; a missing mask bit
                // cannot be inferred from an unmasked damaged record.
                if (!mask) {
                    QByteArray damaged = clean.raw;
                    damaged.remove(clean.gyvlOffset + 0x15 + terminal->absPos, 1);
                    writeLeU32(damaged, clean.gyvlOffset - 4,
                               fls::detail::readLeU32(damaged, clean.gyvlOffset - 4) - 1);
                    fls::writeCGroupFile(QDir(temporary.path()).filePath("C_livery"), damaged);
                    auto reopened = fls::importCLivery(temporary.path());
                    if (fls::encodeCLiveryPayload(reopened) != clean.raw) {
                        qCritical() << "unchanged export failed to repair missing sibling state"
                                    << logo << precedingGroup;
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

bool testEmptySectionRepair() {
    // Exercise every positional section, including an empty final section.
    for (int emptySlot = 0; emptySlot < kSectionCount; ++emptySlot) {
        QTemporaryDir temporary;
        fls::Project seed;
        seed.name = QStringLiteral("Empty section repair");
        seed.isLivery = true;
        seed.carId = 1069;
        seed.root = std::make_unique<fls::scene::Group>();
        for (int slot = 0; slot < kSectionCount; ++slot) {
            auto *group = appendSection(seed, slot);
            if (slot != emptySlot) {
                group->append(makeVector(QString::number(slot), 10.0, 20.0));
            }
        }
        fls::exportCLivery(seed, temporary.path());
        for (bool editArtwork : {false, true}) {
            auto project = fls::importCLivery(temporary.path());
            if (editArtwork) {
                auto *group = section(project, (emptySlot + 1) % kSectionCount);
                group->append(makeVector(QStringLiteral("added"), 30.0, 40.0));
            }
            const auto payload = fls::parseInflatedLiveryPayload(project.liverySource);
            const auto spans = fls::detail::mapVinylSections(
                fls::detail::readVinylRecordStream(payload.body, false), payload.sectionCounts, kSectionCount);
            if (spans.size() != kSectionCount) {
                qCritical() << "empty-section fixture has incomplete physical framing";
                return false;
            }
            const auto &span = spans[emptySlot];
            const int bodyOffset = payload.gyvlOffset + 0x15;
            const int offset = bodyOffset + (span.boundary ? span.boundary->start : span.artwork.start);
            const QByteArray cleanSource = project.liverySource;
            const QByteArray expected = fls::encodeCLiveryPayload(project);
            // Copied decal tail, NaN-only rotation, and nonzero reserved padding.
            for (int corruption = 0; corruption < 3; ++corruption) {
                project.liverySource = cleanSource;
                if (!span.boundary) {
                    project.liverySource[offset + corruption] = '\x7f';
                } else if (corruption == 0) {
                    project.liverySource.replace(offset, 16,
                        QByteArray::fromHex("5f29c7c0bed94e3f32310d25a100ffff"));
                } else if (corruption == 1) {
                    writeLeU32(project.liverySource, offset + 12, 0x7fc00000u);
                } else {
                    writeLeU32(project.liverySource, offset + 8, 0x40000000u);
                }
                const QByteArray actual = fls::encodeCLiveryPayload(project);
                if (actual != expected) {
                    int difference = 0;
                    while (difference < std::min(actual.size(), expected.size())
                           && actual[difference] == expected[difference]) {
                        ++difference;
                    }
                    qCritical() << "empty section repair changed artwork or retained corruption"
                                << emptySlot << editArtwork << corruption << "offset" << difference
                                << "expected" << expected.mid(difference, 24).toHex()
                                << "actual" << actual.mid(difference, 24).toHex();
                    return false;
                }
            }
            // A valid source-specific rotation must survive unchanged export.
            if (!editArtwork && span.boundary) {
                project.liverySource = cleanSource;
                writeLeU32(project.liverySource, offset + 12, 0x42340000u); // 45 degrees
                const auto rebuilt = fls::parseInflatedLiveryPayload(
                    fls::encodeCLiveryPayload(project));
                const auto rebuiltSpans = fls::detail::mapVinylSections(
                    fls::detail::readVinylRecordStream(rebuilt.body, false), rebuilt.sectionCounts, kSectionCount);
                if (!rebuiltSpans[emptySlot].boundary || fls::detail::readLeFloat(rebuilt.body,
                        rebuiltSpans[emptySlot].boundary->start + 12) != 45.0f) {
                    qCritical() << "valid empty-section rotation was discarded" << emptySlot;
                    return false;
                }
                if (emptySlot + 1 < kSectionCount) {
                    // Native empty sections before later artwork have their
                    // six-byte group header before, rather than after, the transform.
                    const QByteArray native = QByteArray(14, '\0')
                        + QByteArray::fromHex("0000803f0000344200");
                    project.liverySource = cleanSource;
                    project.liverySource.replace(offset, 23, native);
                    const auto nativeResult = fls::parseInflatedLiveryPayload(
                        fls::encodeCLiveryPayload(project));
                    if (nativeResult.body.mid(span.span.start, 23) != native) {
                        qCritical() << "valid native empty section was discarded" << emptySlot;
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

bool testTerminalSectionRemnant() {
    // A one-byte terminal state must never be expanded by copying shape bytes.
    for (int lastSlot = 0; lastSlot < kSectionCount - 1; ++lastSlot) {
        QTemporaryDir temporary;
        fls::Project seed;
        seed.name = QStringLiteral("Terminal section remnant");
        seed.isLivery = true;
        seed.carId = 1069;
        seed.root = std::make_unique<fls::scene::Group>();
        auto *group = appendSection(seed, lastSlot);
        auto shape = makeVector(QStringLiteral("terminal"), 13.0, 27.0);
        shape->color = {0xa1, 0, 0xff, 0xff};
        group->append(std::move(shape));
        fls::exportCLivery(seed, temporary.path());
        auto project = fls::importCLivery(temporary.path());
        section(project, lastSlot)->append(makeVector(QStringLiteral("added"), 37.0, 41.0));
        const auto payload = fls::parseInflatedLiveryPayload(fls::encodeCLiveryPayload(project));
        const auto sections = fls::buildLiverySections(payload.body, payload.sectionCounts);
        const auto spans = fls::detail::mapVinylSections(
            fls::detail::readVinylRecordStream(payload.body, false), payload.sectionCounts, kSectionCount);
        ArtworkStats artwork;
        collectArtwork(sections[lastSlot].subtree, artwork);
        if (artwork.vectors != 2) {
            qCritical() << "terminal rebuild lost artwork" << lastSlot;
            return false;
        }
        for (int slot = lastSlot + 1; slot < kSectionCount; ++slot) {
            if (spans.size() != kSectionCount) {
                qCritical() << "terminal rebuild has incomplete physical framing";
                return false;
            }
            const auto &span = spans[slot];
            const auto block = fls::detail::readVinylChildBlock(payload.body, span.artwork.start, false);
            const auto boundary = span.boundary ? fls::detail::readVinylBoundary(
                payload.body, span.boundary->start, payload.body.size()) : std::nullopt;
            if (!block || block->children.count != 0
                || (span.boundary && (!boundary || boundary->opaque != QByteArray(8, '\0')))) {
                qCritical() << "terminal rebuild leaked shape bytes into empty section"
                            << lastSlot << slot;
                return false;
            }
        }
    }
    return true;
}

bool testOpaqueBoundaryPreservation() {
    fls::Project project = makeEncoderProject();
    project.liverySource = fls::encodeCLiveryPayload(project);
    const auto payload = fls::parseInflatedLiveryPayload(project.liverySource);
    const auto spans = fls::detail::mapVinylSections(
        fls::detail::readVinylRecordStream(payload.body, false), payload.sectionCounts, kSectionCount);
    if (spans.size() != kSectionCount || !spans[1].boundary) {
        qCritical() << "opaque boundary fixture could not be framed";
        return false;
    }
    const int offset = payload.gyvlOffset + 0x15 + spans[1].boundary->start;
    project.liverySource.replace(offset, 8, QByteArray::fromHex("6500000000000000"));
    project.liverySource[offset + 16] = '\x80';
    if (fls::encodeCLiveryPayload(project) != project.liverySource) {
        qCritical() << "unchanged artwork lost opaque boundary state";
        return false;
    }
    const QByteArray boundary = project.liverySource.mid(offset, fls::detail::kVinylBoundaryBytes);
    section(project, 2)->append(makeVector(QStringLiteral("opaque-boundary-neighbor"), 30.0, 40.0));
    if (!fls::parseInflatedLiveryPayload(fls::encodeCLiveryPayload(project)).body.contains(boundary)) {
        qCritical() << "neighboring artwork edit lost opaque boundary state";
        return false;
    }
    return true;
}

bool testEntirelyEmptySource() {
    QTemporaryDir temporary;
    fls::Project seed;
    seed.name = QStringLiteral("Entirely empty source");
    seed.isLivery = true;
    seed.carId = 1069;
    seed.root = std::make_unique<fls::scene::Group>();
    for (int slot = 0; slot < kSectionCount; ++slot) {
        appendSection(seed, slot);
    }
    fls::exportCLivery(seed, temporary.path());
    auto project = fls::importCLivery(temporary.path());
    // Native empty files use ten complete leading frames and a six-byte tail.
    const QByteArray frame = QByteArray(14, '\0') + QByteArray::fromHex("0000803f0000000000");
    auto payload = fls::parseInflatedLiveryPayload(project.liverySource);
    const QByteArray body = frame.repeated(10) + QByteArray(6, '\0');
    if (body.size() != payload.body.size()) {
        qCritical() << "empty source fixture has unexpected size";
        return false;
    }
    project.liverySource.replace(payload.gyvlOffset + 0x15, body.size(), body);
    const auto rebuilt = fls::parseInflatedLiveryPayload(fls::encodeCLiveryPayload(project));
    if (rebuilt.body != body) {
        qCritical() << "empty source gained padding or lost native frames"
                    << body.size() << rebuilt.body.size();
        return false;
    }
    return true;
}

bool testPartialSourceRebuild() {
    constexpr int kTopSlot = 2;
    constexpr int kNativeLogicalCount = 5;
    fls::Project project = makeVectorCounterProject();
    QByteArray source = fls::encodeCLiveryPayload(project);
    const int gyvl = source.indexOf(QByteArray("gyvl", 4));
    const int stats = source.indexOf(QByteArray("yrvl", 4), gyvl + 4);
    if (gyvl < 0 || stats < 0) {
        qCritical() << "counter test payload is missing livery chunks";
        return false;
    }
    writeLeU32(source, stats + 4 + kTopSlot * 4, kNativeLogicalCount);
    project.liverySource = source;

    std::array<int, kSectionCount> counts{};
    const QByteArray rebuilt = fls::buildLiveryGyvl(project, &counts);
    const QVector<int> decodedCounts(counts.cbegin(), counts.cend());
    const auto sections = fls::buildLiverySections(rebuilt.mid(0x15), decodedCounts);
    ArtworkStats artwork;
    collectArtwork(sections[kTopSlot].subtree, artwork);
    if (counts[kTopSlot] != 2 || artwork.vectors != 2) {
        qCritical() << "partially decoded source section was not rebuilt from editable artwork";
        return false;
    }
    return true;
}

bool testCanonicalFh6Envelope() {
    constexpr int kLegacySectionCount = 7;
    constexpr int kStatsTableSize = 52;
    fls::Project project = makeEncoderProject();
    QByteArray legacySource = fls::encodeCLiveryPayload(project);
    const int sourceGyvl = legacySource.indexOf(QByteArray("gyvl", 4));
    const int sourceStats = legacySource.indexOf(QByteArray("yrvl", 4), sourceGyvl + 4);
    const int sourceDescriptors = legacySource.indexOf(QByteArray("yrvl", 4), sourceStats + 4);
    if (sourceGyvl < 0 || sourceStats < 0 || sourceDescriptors < 0) {
        qCritical() << "canonical envelope fixture is missing livery chunks";
        return false;
    }
    writeLeU32(legacySource, 4, 1);
    const int legacyStatsEnd = sourceStats + 4 + kLegacySectionCount * 4;
    legacySource.remove(legacyStatsEnd, sourceDescriptors - legacyStatsEnd);
    project.liverySource = legacySource;
    project.headerMetadata = fls::defaultDraftHeader(project.name, QString(), project.carId);
    project.headerMetadata->formatVersion = 4;

    const QByteArray encoded = fls::encodeCLiveryPayload(project);
    const int gyvl = encoded.indexOf(QByteArray("gyvl", 4));
    const int stats = encoded.indexOf(QByteArray("yrvl", 4), gyvl + 4);
    const int descriptors = encoded.indexOf(QByteArray("yrvl", 4), stats + 4);
    const int terminator = encoded.indexOf(QByteArray("yrvl", 4), descriptors + 4);
    const fls::LiveryPayload decoded = fls::parseInflatedLiveryPayload(encoded);
    if (fls::detail::readLeU32(encoded, 4) != 2
        || encoded.indexOf(QByteArray("yrvl", 4)) != 26
        || gyvl != 51
        || descriptors != stats + kStatsTableSize
        || descriptors + 6 > encoded.size()
        || static_cast<quint8>(encoded[descriptors + 5]) != 2
        || terminator < descriptors
        || decoded.sectionCounts.size() != kSectionCount) {
        qCritical() << "legacy source did not export with the canonical FH6 envelope";
        return false;
    }

    QTemporaryDir temporary;
    if (!temporary.isValid()) {
        qCritical() << "could not create the canonical envelope test folder";
        return false;
    }
    fls::exportCLivery(project, temporary.path());
    QFile headerFile(QDir(temporary.path()).filePath(QStringLiteral("header")));
    if (!headerFile.open(QIODevice::ReadOnly)) {
        qCritical() << "canonical FH6 header was not exported";
        return false;
    }
    const fls::HeaderMetadata header = fls::parseHeader(headerFile.readAll());
    if (header.formatVersion != fls::kCurrentHeaderFormatVersion
        || header.carId != static_cast<quint32>(project.carId)) {
        qCritical() << "legacy header metadata did not export as the current FH6 version";
        return false;
    }
    return true;
}

bool testLegacyFivePanelSourcePreservation() {
    constexpr int kLegacyStatsCount = 7;
    fls::Project project;
    project.name = QStringLiteral("Legacy five-panel source test");
    project.isLivery = true;
    project.carId = 1069;
    project.root = std::make_unique<fls::scene::Group>();
    project.root->id = QStringLiteral("__root__");
    for (int slot = 0; slot < 5; ++slot) {
        auto shape = makeVector(QStringLiteral("panel-%1").arg(slot), slot * 20.0, 0.0);
        shape->setVectorShape(static_cast<quint16>(kVectorShapeId + slot));
        appendSection(project, slot)->append(std::move(shape));
    }
    for (int slot = 5; slot < kSectionCount; ++slot) {
        appendSection(project, slot);
    }

    QByteArray source = fls::encodeCLiveryPayload(project);
    const int gyvl = source.indexOf(QByteArray("gyvl", 4));
    const int stats = source.indexOf(QByteArray("yrvl", 4), gyvl + 4);
    const int descriptors = source.indexOf(QByteArray("yrvl", 4), stats + 4);
    if (gyvl < 0 || stats < 0 || descriptors < 0) {
        qCritical() << "legacy panel fixture is missing livery chunks";
        return false;
    }
    const int legacyStatsEnd = stats + 4 + kLegacyStatsCount * 4;
    source.remove(legacyStatsEnd, descriptors - legacyStatsEnd);
    project.liverySource = source;

    std::array<int, kSectionCount> counts{};
    const QByteArray rebuilt = fls::buildLiveryGyvl(project, &counts);
    QVector<int> decodedCounts;
    decodedCounts.reserve(kSectionCount);
    for (int count : counts) {
        decodedCounts.push_back(count);
    }
    const QVector<fls::LiverySection> sections =
        fls::buildLiverySections(rebuilt.mid(0x15), decodedCounts);
    if (sections.size() != kSectionCount) {
        qCritical() << "legacy panel source did not rebuild as eleven sections";
        return false;
    }
    for (int slot = 0; slot < kSectionCount; ++slot) {
        ArtworkStats stats;
        collectArtwork(sections[slot].subtree, stats);
        const int expected = slot < 5 ? 1 : 0;
        if (counts[slot] != expected || stats.vectors != expected
            || !stats.logoIds.isEmpty()) {
            qCritical() << "rebuilt section does not match its declared count"
                        << "slot" << slot << "declared" << counts[slot]
                        << "vectors" << stats.vectors << "logos" << stats.logoIds.size();
            return false;
        }
        if (slot > 0 && sections[slot].absPos <= sections[slot - 1].absPos) {
            qCritical() << "rebuilt section offsets are not strictly increasing"
                        << "slot" << slot << "offset" << sections[slot].absPos;
            return false;
        }
    }
    return true;
}

bool testLegacyArtworkRebuild() {
    QTemporaryDir temporary;
    if (!temporary.isValid()) {
        qCritical() << "could not create the legacy artwork test folder";
        return false;
    }
    fls::Project seed;
    seed.name = QStringLiteral("Legacy artwork test");
    seed.isLivery = true;
    seed.carId = 1069;
    seed.root = std::make_unique<fls::scene::Group>();
    seed.root->id = QStringLiteral("__root__");
    fls::scene::Group *front = appendSection(seed, 0);
    auto legacyVector = std::make_unique<fls::scene::Shape>();
    legacyVector->id = QStringLiteral("legacy-vector");
    legacyVector->setVectorShape(kVectorShapeId);
    front->append(std::move(legacyVector));
    auto trailingVector = std::make_unique<fls::scene::Shape>();
    trailingVector->id = QStringLiteral("legacy-trailing-vector");
    trailingVector->setVectorShape(kVectorShapeId);
    appendSection(seed, 2)->append(std::move(trailingVector));
    fls::exportCLivery(seed, temporary.path());
    fls::Project project = fls::importCLivery(temporary.path());
    QByteArray legacySource = project.liverySource;
    const int gyvl = legacySource.indexOf(QByteArray("gyvl", 4));
    const int stats = legacySource.indexOf(QByteArray("yrvl", 4), gyvl + 4);
    if (gyvl < 4 || stats < 0) {
        qCritical() << "legacy artwork fixture is missing livery chunks";
        return false;
    }
    const QByteArray trailingArtwork(
        "legacy-artwork-tail-5d7364d54f3344d8a0f947f7c534ac16", 52);
    const QByteArray trailingFrame = trailingArtwork + QByteArray(17, '\0');
    legacySource.insert(stats, trailingFrame);
    writeLeU32(legacySource, gyvl - 4,
               fls::detail::readLeU32(legacySource, gyvl - 4)
                   + static_cast<quint32>(trailingFrame.size()));
    writeLeU32(legacySource, 4, 1);

    fls::LiveryPayload sourcePayload = fls::parseInflatedLiveryPayload(legacySource);
    QVector<fls::LiverySection> sourceSections =
        fls::buildLiverySections(sourcePayload.body, sourcePayload.sectionCounts);
    const fls::VinylShape *sourceTerminal = sourceSections.size() == kSectionCount
        ? terminalShape(sourceSections[2].subtree)
        : nullptr;
    const QByteArray trailingSlotBytes("legacy-tail-bleed", 17);
    if (sourceTerminal == nullptr) {
        qCritical() << "legacy artwork fixture has no populated terminal shape";
        return false;
    }
    const int trailingSlotOffset = gyvl + 0x15 + sourceTerminal->absPos
        + sourceTerminal->marker.size() + 31;
    legacySource.replace(trailingSlotOffset, trailingSlotBytes.size(), trailingSlotBytes);
    project.liverySource = legacySource;
    sourcePayload = fls::parseInflatedLiveryPayload(legacySource);
    sourceSections = fls::buildLiverySections(sourcePayload.body, sourcePayload.sectionCounts);

    std::array<int, kSectionCount> counts{};
    const QByteArray rebuilt = fls::buildLiveryGyvl(project, &counts);
    QVector<int> decodedCounts;
    decodedCounts.reserve(kSectionCount);
    for (int count : counts) {
        decodedCounts.push_back(count);
    }
    const QVector<fls::LiverySection> sections =
        fls::buildLiverySections(rebuilt.mid(0x15), decodedCounts);
    const auto slotBytes = [](const QByteArray &body,
                              const QVector<fls::LiverySection> &decoded,
                              int slot) {
        const int start = decoded[slot].absPos;
        const int end = slot + 1 < decoded.size() ? decoded[slot + 1].absPos : body.size();
        return body.mid(start, end - start);
    };
    if (rebuilt.contains(trailingArtwork) || rebuilt.contains(trailingSlotBytes)
        || sections.size() != kSectionCount
        || sourceSections.size() != kSectionCount
        || counts[0] != 1 || counts[2] != 1) {
        qCritical() << "legacy artwork did not migrate to current section framing";
        return false;
    }
    const QByteArray rebuiltBody = rebuilt.mid(0x15);
    const QByteArray rebuiltFront = slotBytes(rebuiltBody, sections, 0);
    const QByteArray sourceFront = slotBytes(sourcePayload.body, sourceSections, 0);
    if (rebuiltFront != sourceFront) {
        int firstDifference = 0;
        while (firstDifference < std::min(rebuiltFront.size(), sourceFront.size())
               && rebuiltFront[firstDifference] == sourceFront[firstDifference]) {
            ++firstDifference;
        }
        qCritical() << "unchanged legacy artwork records were structurally rewritten"
                    << "sizes" << sourceFront.size() << rebuiltFront.size()
                    << "first difference" << firstDifference;
        return false;
    }
    return true;
}

bool testNestedMaskGroupTransforms() {
    fls::Project project;
    project.isLivery = true;
    project.carId = 1069;
    project.root = std::make_unique<fls::scene::Group>();
    project.root->id = QStringLiteral("__root__");
    fls::scene::Group *top = appendSection(project, 2);

    auto outer = std::make_unique<fls::scene::Group>();
    outer->id = QStringLiteral("outer");
    auto ordinary = makeVector(QStringLiteral("ordinary"), -120.0, -30.0);
    ordinary->setVectorShape(101);
    outer->append(std::move(ordinary));

    auto firstMask = std::make_unique<fls::scene::Group>();
    firstMask->id = QStringLiteral("first-mask");
    auto secondMask = std::make_unique<fls::scene::Group>();
    secondMask->id = QStringLiteral("second-mask");
    auto nestedA = makeVector(QStringLiteral("nested-a"), -24.0, 16.0);
    nestedA->setVectorShape(102);
    nestedA->mask = true;
    secondMask->append(std::move(nestedA));
    auto nestedB = makeVector(QStringLiteral("nested-b"), 28.0, -12.0);
    nestedB->setVectorShape(127);
    nestedB->mask = true;
    secondMask->append(std::move(nestedB));
    firstMask->append(std::move(secondMask));
    auto maskedSibling = makeVector(QStringLiteral("masked-sibling"), 76.0, 34.0);
    maskedSibling->setVectorShape(128);
    maskedSibling->mask = true;
    firstMask->append(std::move(maskedSibling));
    outer->append(std::move(firstMask));
    top->append(std::move(outer));

    std::array<int, kSectionCount> counts{};
    const QByteArray body = fls::buildLiveryGyvl(project, &counts).mid(0x15);
    QVector<int> decodedCounts;
    decodedCounts.reserve(kSectionCount);
    for (int count : counts) {
        decodedCounts.push_back(count);
    }
    const QVector<fls::LiverySection> sections = fls::buildLiverySections(body, decodedCounts);
    QVector<RawPlacement> placements;
    collectRawPlacements(sections[2].subtree, 0.0, 0.0, false, placements);
    const QVector<RawPlacement> expected = {
        {101, -120.0, -30.0, false},
        {102, -24.0, 16.0, true},
        {127, 28.0, -12.0, true},
        {128, 76.0, 34.0, true},
    };
    if (placements.size() != expected.size()) {
        qCritical() << "nested mask groups changed the artwork count";
        return false;
    }
    for (int i = 0; i < expected.size(); ++i) {
        if (placements[i].shapeId != expected[i].shapeId
            || std::abs(placements[i].x - expected[i].x) > 0.001
            || std::abs(placements[i].y - expected[i].y) > 0.001
            || placements[i].mask != expected[i].mask) {
            qCritical() << "nested mask group transform did not round trip at" << i;
            return false;
        }
    }
    return true;
}

fls::scene::Group *findSceneShapePair(fls::scene::Layer &layer, quint16 first, quint16 second) {
    if (layer.kind() != fls::scene::LayerKind::Group) {
        return nullptr;
    }
    auto &group = static_cast<fls::scene::Group &>(layer);
    if (group.children.size() >= 2
        && group.children[0]->kind() == fls::scene::LayerKind::Shape
        && group.children[1]->kind() == fls::scene::LayerKind::Shape
        && static_cast<fls::scene::Shape &>(*group.children[0]).shapeId == first
        && static_cast<fls::scene::Shape &>(*group.children[1]).shapeId == second) {
        return &group;
    }
    for (const auto &child : group.children) {
        if (fls::scene::Group *match = findSceneShapePair(*child, first, second)) {
            return match;
        }
    }
    return nullptr;
}

const fls::VinylGroup *findRawShapePair(const fls::VinylGroup &group,
                                       quint16 first, quint16 second) {
    if (group.items.size() >= 2 && group.items[0].isShape() && group.items[1].isShape()
        && std::get<fls::VinylShape>(group.items[0].value).shapeId == first
        && std::get<fls::VinylShape>(group.items[1].value).shapeId == second) {
        return &group;
    }
    for (const fls::VinylItem &item : group.items) {
        if (!item.isShape()) {
            if (const fls::VinylGroup *match = findRawShapePair(
                    *std::get<fls::VinylGroupPtr>(item.value), first, second)) {
                return match;
            }
        }
    }
    return nullptr;
}

bool testSourceGroupHeaderPreservation() {
    fls::Project source;
    source.name = QStringLiteral("Source group header test");
    source.isLivery = true;
    source.carId = 1069;
    source.root = std::make_unique<fls::scene::Group>();
    source.root->id = QStringLiteral("__root__");
    fls::scene::Group *top = appendSection(source, 2);

    auto firstGroup = std::make_unique<fls::scene::Group>();
    firstGroup->id = QStringLiteral("first-group");
    firstGroup->append(makeVector(QStringLiteral("first-a"), -80.0, -20.0));
    auto firstB = makeVector(QStringLiteral("first-b"), -40.0, 20.0);
    firstB->setVectorShape(102);
    firstGroup->append(std::move(firstB));
    top->append(std::move(firstGroup));

    auto secondGroup = std::make_unique<fls::scene::Group>();
    secondGroup->id = QStringLiteral("second-group");
    auto secondA = makeVector(QStringLiteral("second-a"), 40.0, -20.0);
    secondA->setVectorShape(127);
    secondGroup->append(std::move(secondA));
    auto secondB = makeVector(QStringLiteral("second-b"), 80.0, 20.0);
    secondB->setVectorShape(128);
    secondGroup->append(std::move(secondB));
    top->append(std::move(secondGroup));

    QTemporaryDir temporary;
    if (!temporary.isValid()) {
        qCritical() << "could not create the source group header test folder";
        return false;
    }
    fls::exportCLivery(source, temporary.path());
    const fls::LiveryPayload original = fls::readLiveryPayload(temporary.path());
    const QVector<fls::LiverySection> originalSections =
        fls::buildLiverySections(original.body, original.sectionCounts);
    const fls::VinylGroup *originalFirst = findRawShapePair(
        originalSections[2].subtree, 101, 102);
    const fls::VinylGroup *originalSecond = findRawShapePair(
        originalSections[2].subtree, 127, 128);
    if (originalFirst == nullptr || originalSecond == nullptr) {
        qCritical() << "source group header fixture did not decode";
        return false;
    }

    if (originalFirst->headerMarker != QByteArray("\x20", 1)
        || originalSecond->headerMarker != QByteArray("\x20", 1)) {
        qCritical() << "group header fixture did not use counted source framing";
        return false;
    }

    QByteArray framedSource = original.raw;
    QByteArray mirroredScaleX;
    fls::detail::appendLeFloat(mirroredScaleX, -1.0f);
    QByteArray mirroredScaleY("\x30", 1);
    fls::detail::appendLeFloat(mirroredScaleY, 1.0f);
    const int bodyStart = original.gyvlOffset + 0x15;
    framedSource.replace(bodyStart + originalFirst->absPos - 8, 4, mirroredScaleX);
    framedSource.insert(bodyStart + originalFirst->absPos, mirroredScaleY);
    framedSource.remove(bodyStart + originalSecond->absPos + mirroredScaleY.size(), 1);
    QByteArray artworkSize;
    fls::detail::appendLeU32(artworkSize,
        fls::detail::readLeU32(original.raw, original.gyvlOffset - 4) + mirroredScaleY.size() - 1);
    framedSource.replace(original.gyvlOffset - 4, 4, artworkSize);
    fls::writeCGroupFile(
        QDir(temporary.path()).filePath(QStringLiteral("C_livery")), framedSource);

    const fls::LiveryPayload framedPayload = fls::readLiveryPayload(temporary.path());
    const QVector<fls::LiverySection> framedSections =
        fls::buildLiverySections(framedPayload.body, framedPayload.sectionCounts);
    const fls::VinylGroup *framedFirst = findRawShapePair(
        framedSections[2].subtree, 101, 102);
    const fls::VinylGroup *framedSecond = findRawShapePair(
        framedSections[2].subtree, 127, 128);
    if (framedFirst == nullptr || framedSecond == nullptr
        || framedFirst->source != QStringLiteral("count_stack")
        || framedFirst->sx * framedFirst->sy >= 0.0
        || framedSecond->source != QStringLiteral("markerless_count_stack")
        || framedSecond->sx * framedSecond->sy < 0.0) {
        qCritical() << "group handedness fixture did not decode";
        return false;
    }

    fls::Project edited = fls::importCLivery(temporary.path());
    edited = fls::decodeProjectDocument(fls::encodeProjectDocument(edited));
    fls::scene::Group *editedSecond = edited.root
        ? findSceneShapePair(*edited.root, 127, 128)
        : nullptr;
    if (editedSecond == nullptr) {
        qCritical() << "source-backed groups did not survive project serialization";
        return false;
    }
    static_cast<fls::scene::Shape &>(*editedSecond->children.front()).x += 10.0;

    std::array<int, kSectionCount> rebuiltCounts{};
    const QByteArray rebuilt = fls::buildLiveryGyvl(edited, &rebuiltCounts);
    QVector<int> decodedRebuiltCounts;
    decodedRebuiltCounts.reserve(kSectionCount);
    for (int count : rebuiltCounts) {
        decodedRebuiltCounts.push_back(count);
    }
    const QVector<fls::LiverySection> rebuiltSections =
        fls::buildLiverySections(rebuilt.mid(0x15), decodedRebuiltCounts);
    const fls::VinylGroup *rebuiltFirst = findRawShapePair(
        rebuiltSections[2].subtree, 101, 102);
    const fls::VinylGroup *rebuiltSecond = findRawShapePair(
        rebuiltSections[2].subtree, 127, 128);
    const QByteArray framedGyvl = framedPayload.raw.mid(
        framedPayload.gyvlOffset, 0x15 + framedPayload.body.size());
    if (rebuiltFirst == nullptr || rebuiltSecond == nullptr
        || rebuiltFirst->source != QStringLiteral("markerless_count_stack")
        || rebuiltFirst->sx * rebuiltFirst->sy >= 0.0
        || rebuiltSecond->source != QStringLiteral("count_stack")
        || rebuiltSecond->sx * rebuiltSecond->sy < 0.0
        || !rebuiltFirst->headerMarker.isEmpty()
        || rebuiltSecond->headerMarker != QByteArray("\x20", 1)
        || rebuiltFirst->items.isEmpty() || rebuiltSecond->items.isEmpty()
        || !rebuiltFirst->items.front().isShape() || !rebuiltSecond->items.front().isShape()
        || std::get<fls::VinylShape>(rebuiltFirst->items.front().value).marker
            != QByteArray("\x01\x02", 2)
        || std::get<fls::VinylShape>(rebuiltSecond->items.front().value).marker
            != QByteArray("\x01\x02", 2)
        || rebuilt.size() != framedGyvl.size()) {
        qCritical() << "group framing did not follow transform handedness"
                    << "source positions"
                    << (framedFirst != nullptr ? framedFirst->absPos : -1)
                    << (framedSecond != nullptr ? framedSecond->absPos : -1)
                    << "rebuilt positions"
                    << (rebuiltFirst != nullptr ? rebuiltFirst->absPos : -1)
                    << (rebuiltSecond != nullptr ? rebuiltSecond->absPos : -1)
                    << "sources"
                    << (rebuiltFirst != nullptr ? rebuiltFirst->source : QString())
                    << (rebuiltSecond != nullptr ? rebuiltSecond->source : QString())
                    << "headers"
                    << (rebuiltFirst != nullptr ? rebuiltFirst->headerMarker.toHex() : QByteArray())
                    << (rebuiltSecond != nullptr ? rebuiltSecond->headerMarker.toHex() : QByteArray())
                    << "first markers"
                    << (rebuiltFirst != nullptr && !rebuiltFirst->items.isEmpty()
                            && rebuiltFirst->items.front().isShape()
                        ? std::get<fls::VinylShape>(rebuiltFirst->items.front().value).marker.toHex()
                        : QByteArray())
                    << (rebuiltSecond != nullptr && !rebuiltSecond->items.isEmpty()
                            && rebuiltSecond->items.front().isShape()
                        ? std::get<fls::VinylShape>(rebuiltSecond->items.front().value).marker.toHex()
                        : QByteArray())
                    << "sizes" << framedGyvl.size() << rebuilt.size();
        return false;
    }
    return true;
}

bool testDeletedSiblingSourceFraming() {
    fls::Project source;
    source.name = QStringLiteral("Deleted sibling framing test");
    source.isLivery = true;
    source.carId = 1069;
    source.root = std::make_unique<fls::scene::Group>();
    source.root->id = QStringLiteral("__root__");
    fls::scene::Group *top = appendSection(source, 2);

    auto container = std::make_unique<fls::scene::Group>();
    container->id = QStringLiteral("container");
    auto outer = std::make_unique<fls::scene::Group>();
    outer->id = QStringLiteral("outer");
    auto inner = std::make_unique<fls::scene::Group>();
    inner->id = QStringLiteral("inner");
    inner->append(makeVector(QStringLiteral("removed"), -40.0, 0.0));
    auto retained = makeVector(QStringLiteral("retained"), 0.0, 0.0);
    retained->setVectorShape(102);
    inner->append(std::move(retained));
    outer->append(std::move(inner));
    auto sibling = makeVector(QStringLiteral("sibling"), 40.0, 0.0);
    sibling->setVectorShape(127);
    outer->append(std::move(sibling));
    container->append(std::move(outer));
    auto containerSibling = makeVector(QStringLiteral("container-sibling"), 80.0, 0.0);
    containerSibling->setVectorShape(128);
    container->append(std::move(containerSibling));
    top->append(std::move(container));

    QTemporaryDir temporary;
    if (!temporary.isValid()) {
        qCritical() << "could not create the deletion test folder";
        return false;
    }
    fls::exportCLivery(source, temporary.path());
    fls::Project edited = fls::importCLivery(temporary.path());
    fls::scene::Group *sourcePair = edited.root
        ? findSceneShapePair(*edited.root, 101, 102)
        : nullptr;
    if (sourcePair == nullptr) {
        qCritical() << "could not locate the source sibling pair";
        return false;
    }
    sourcePair->takeAt(0);

    std::array<int, kSectionCount> counts{};
    const QByteArray body = fls::buildLiveryGyvl(edited, &counts).mid(0x15);
    QVector<int> decodedCounts;
    for (int count : counts) {
        decodedCounts.push_back(count);
    }
    const QVector<fls::LiverySection> sections = fls::buildLiverySections(body, decodedCounts);
    const fls::VinylGroup *pair = findRawShapePair(sections[2].subtree, 102, 127);
    if (pair == nullptr
        || std::get<fls::VinylShape>(pair->items[0].value).marker != QByteArray("\x00\x02", 2)
        || std::get<fls::VinylShape>(pair->items[1].value).marker != QByteArray("\x00\x02", 2)) {
        qCritical() << "shape framing did not retain source markers after deletion";
        return false;
    }
    return true;
}

bool testDefaultCarColorRoundTrip() {
    fls::Project project = makeEncoderProject();
    fls::LiveryPaintMaterial &body = project.liveryPaint.ensure(
        fls::material_hashes::binding::kBodyPaint);
    body.secondary.enabled = true;
    body.secondary.bgra = {0x20, 0x40, 0x60, 0xff};
    body.manufacturerSelector = 7;
    body.finish = 51;
    const fls::LiveryPaintColor expectedBodySecondary = body.secondary;

    fls::LiveryPaintMaterial unrelated;
    unrelated.materialHash = 0x123456789abcdef0ULL;
    unrelated.primary.enabled = true;
    unrelated.primary.bgra = {9, 8, 7, 6};
    unrelated.secondary.enabled = true;
    unrelated.secondary.bgra = {5, 4, 3, 2};
    unrelated.manufacturerSelector = 17;
    unrelated.finish = 51;
    project.liveryPaint.materials.push_back(unrelated);

    const std::array<quint8, 4> selected = {0x31, 0x72, 0xc4, 0x08};
    const std::array<quint8, 4> expected = {0x31, 0x72, 0xc4, 0xff};
    project.liveryPaint.setDefaultCarColorBgra(selected);
    if (project.liveryPaint.defaultCarColorBgra() != expected) {
        qCritical() << "default car color was not stored as opaque BGRA";
        return false;
    }
    for (quint64 hash : fls::material_hashes::binding::kDefaultCarPaintGroups) {
        const fls::LiveryPaintMaterial *paint = project.liveryPaint.find(hash);
        if (paint == nullptr || !paint->primary.enabled
            || paint->primary.bgra != expected
            || paint->manufacturerSelector != 0xffffffffu) {
            qCritical() << "default car color did not update paint binding"
                        << QString::number(hash, 16);
            return false;
        }
    }
    const fls::LiveryPaintMaterial *updatedBody = project.liveryPaint.find(
        fls::material_hashes::binding::kBodyPaint);
    if (updatedBody == nullptr || updatedBody->secondary != expectedBodySecondary
        || updatedBody->finish != 51) {
        qCritical() << "default car color did not retain the decoded finish";
        return false;
    }

    const std::array<quint8, 4> frontWheelPrimary = {0x12, 0x34, 0x56, 0xff};
    const std::array<quint8, 4> frontWheelSecondary = {0x65, 0x43, 0x21, 0xff};
    const std::array<quint8, 4> rearWheelPrimary = {0x09, 0x18, 0x27, 0xff};
    for (quint64 hash : fls::material_hashes::binding::kFrontWheelPaint) {
        project.liveryPaint.setColorBgra(hash, false, frontWheelPrimary);
        project.liveryPaint.setColorBgra(hash, true, frontWheelSecondary);
        project.liveryPaint.ensure(hash).finish = 50;
    }
    for (quint64 hash : fls::material_hashes::binding::kRearWheelPaint) {
        project.liveryPaint.setColorBgra(hash, false, rearWheelPrimary);
        project.liveryPaint.ensure(hash).finish = 4;
    }
    const auto hasAxlePaint = [&](const fls::LiveryPaintState &paintState) {
        for (quint64 hash : fls::material_hashes::binding::kFrontWheelPaint) {
            const fls::LiveryPaintMaterial *paint = paintState.find(hash);
            if (paint == nullptr || paint->primary.bgra != frontWheelPrimary
                || !paint->secondary.enabled
                || paint->secondary.bgra != frontWheelSecondary
                || paint->finish != 50) {
                return false;
            }
        }
        for (quint64 hash : fls::material_hashes::binding::kRearWheelPaint) {
            const fls::LiveryPaintMaterial *paint = paintState.find(hash);
            if (paint == nullptr || paint->primary.bgra != rearWheelPrimary
                || paint->secondary.enabled || paint->finish != 4) {
                return false;
            }
        }
        return true;
    };
    if (project.liveryPaint.find(unrelated.materialHash) == nullptr
        || *project.liveryPaint.find(unrelated.materialHash) != unrelated) {
        qCritical() << "default car color changed an unrelated paint binding";
        return false;
    }

    const fls::Project reopened = fls::decodeProjectDocument(
        fls::encodeProjectDocument(project));
    if (reopened.liveryPaint.defaultCarColorBgra() != expected) {
        qCritical() << "project document lost the selected car color";
        return false;
    }
    if (!hasAxlePaint(reopened.liveryPaint)) {
        qCritical() << "project document lost independent axle paint";
        return false;
    }

    const fls::LiveryPayload exported = fls::parseInflatedLiveryPayload(
        fls::encodeCLiveryPayload(reopened));
    for (quint64 hash : fls::material_hashes::binding::kDefaultCarPaintGroups) {
        const fls::LiveryPaintMaterial *paint = exported.paint.find(hash);
        if (paint == nullptr || !paint->primary.enabled
            || paint->primary.bgra != expected
            || paint->manufacturerSelector != 0xffffffffu) {
            qCritical() << "C_livery export lost the selected car color"
                        << QString::number(hash, 16);
            return false;
        }
    }
    if (!hasAxlePaint(exported.paint)) {
        qCritical() << "C_livery export lost independent axle paint";
        return false;
    }

    fls::Project legacyRimProject = makeEncoderProject();
    const std::array<quint8, 4> legacyRimColor = {0x30, 0x2e, 0x2e, 0xff};
    legacyRimProject.liveryPaint.setColorBgra(
        fls::material_hashes::binding::kRims, false, legacyRimColor);
    legacyRimProject.liveryPaint.ensure(
        fls::material_hashes::binding::kRims).finish = 4;
    const fls::LiveryPaintState migratedPaint = fls::parseInflatedLiveryPayload(
        fls::encodeCLiveryPayload(legacyRimProject)).paint;
    const auto migratedAxle = [&](const auto &hashes) {
        for (quint64 hash : hashes) {
            const fls::LiveryPaintMaterial *paint = migratedPaint.find(hash);
            if (paint == nullptr || !paint->primary.enabled
                || paint->primary.bgra != legacyRimColor || paint->finish != 4) {
                return false;
            }
        }
        return true;
    };
    if (!migratedAxle(fls::material_hashes::binding::kFrontWheelPaint)
        || !migratedAxle(fls::material_hashes::binding::kRearWheelPaint)) {
        qCritical() << "C_livery export did not migrate legacy generic rim paint";
        return false;
    }

    fls::Project defaultFinishProject = makeEncoderProject();
    defaultFinishProject.liveryPaint.setColorBgra(
        fls::material_hashes::binding::kBodyPaint, false, expected);
    defaultFinishProject.liveryPaint.setColorBgra(
        fls::material_hashes::binding::kWindowGlass, false, expected);
    defaultFinishProject.liveryPaint.ensure(
        fls::material_hashes::binding::kWindowGlass).finish = 3;
    const fls::LiveryPaintState defaultFinishPaint = fls::parseInflatedLiveryPayload(
        fls::encodeCLiveryPayload(defaultFinishProject)).paint;
    const fls::LiveryPaintMaterial *defaultGloss = defaultFinishPaint.find(
        fls::material_hashes::binding::kBodyPaint);
    const fls::LiveryPaintMaterial *finishlessWindow = defaultFinishPaint.find(
        fls::material_hashes::binding::kWindowGlass);
    if (defaultGloss == nullptr || defaultGloss->finish != 1
        || finishlessWindow == nullptr || finishlessWindow->finish != 0) {
        qCritical() << "default gloss or finishless window export was incorrect";
        return false;
    }
    return true;
}

fls::scene::Group &fixtureSection(fls::Project &project, int slot) {
    fls::scene::Group *target = section(project, slot);
    if (target == nullptr) {
        throw std::runtime_error("source livery is missing a section group");
    }
    return *target;
}

std::unique_ptr<fls::scene::Group> fixtureLogoGroup(const QString &id) {
    auto group = std::make_unique<fls::scene::Group>();
    group->id = id;
    group->name = QStringLiteral("Encoded Logo Group");
    group->x = 36.0;
    group->y = 22.0;
    group->rotation = 12.0;
    group->append(makeLogo(id + QStringLiteral("-a"), 12, -28.0, 0.0, 0.30));
    group->append(makeLogo(id + QStringLiteral("-b"), 47, 28.0, 0.0, 0.30));
    return group;
}

std::unique_ptr<fls::scene::Group> fixtureNestedMixedGroup(const QString &id) {
    auto outer = std::make_unique<fls::scene::Group>();
    outer->id = id;
    outer->name = QStringLiteral("Nested Mixed Group");
    outer->x = 42.0;
    outer->y = -18.0;
    outer->rotation = 17.0;
    outer->scaleX = 0.85;
    outer->scaleY = 1.15;
    outer->append(makeLogo(id + QStringLiteral("-outer-a"), 12, -56.0, -24.0, 0.28));

    auto inner = std::make_unique<fls::scene::Group>();
    inner->id = id + QStringLiteral("-inner");
    inner->name = QStringLiteral("Nested Mixed Inner Group");
    inner->x = 18.0;
    inner->y = 30.0;
    inner->rotation = -31.0;
    inner->scaleX = 1.2;
    inner->scaleY = 0.75;
    inner->append(makeVector(id + QStringLiteral("-inner-vector"), -32.0, 0.0));
    inner->append(makeLogo(id + QStringLiteral("-inner-logo"), 47, 12.0, 16.0, 0.24));
    outer->append(std::move(inner));

    outer->append(makeLogo(id + QStringLiteral("-outer-b"), 114, 62.0, 20.0, 0.32));
    return outer;
}

void generateFixture(const QString &sourceRoot, const QString &outputRoot,
                     const QString &sourceName, const QString &outputName, int expectedAddedLogos,
                     const std::function<void(fls::Project &)> &edit) {
    constexpr int kFixtureCarId = 1069;
    const QString sourceFolder = QDir(sourceRoot).filePath(sourceName);
    const QString outputFolder = QDir(outputRoot).filePath(outputName);
    fls::Project project = fls::importCLivery(sourceFolder);
    const int originalLogos = project.root ? sceneLogoCount(*project.root) : 0;
    edit(project);
    project.name = outputName;
    project.carId = kFixtureCarId;
    fls::exportCLivery(project, outputFolder);

    const fls::Project decoded = fls::importCLivery(outputFolder);
    const int decodedLogos = decoded.root ? sceneLogoCount(*decoded.root) : 0;
    if (decoded.carId != kFixtureCarId || decodedLogos != originalLogos + expectedAddedLogos) {
        throw std::runtime_error("generated fixture did not retain every appended logo");
    }
    qInfo().noquote() << QStringLiteral("WROTE %1 car=%2 logos=%3")
                             .arg(QDir::toNativeSeparators(outputFolder))
                             .arg(decoded.carId)
                             .arg(decodedLogos);
}

int generateFixtures(const QString &sourceRoot, const QString &outputRoot) {
    QDir().mkpath(outputRoot);
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Livery_1069_20260604101353"),
        QStringLiteral("Livery_Logo_00_Control_1069"), 0, [](fls::Project &) {});
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Empty"),
        QStringLiteral("Livery_Logo_01_SingleFront_1069"), 1, [](fls::Project &project) {
            fixtureSection(project, 0).append(
                makeLogo(QStringLiteral("fixture-single-front"), 12, 0.0, 0.0));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Empty"),
        QStringLiteral("Livery_Logo_02_TwoFront_1069"), 2, [](fls::Project &project) {
            fls::scene::Group &front = fixtureSection(project, 0);
            front.append(makeLogo(QStringLiteral("fixture-front-a"), 12, -36.0, 0.0));
            front.append(makeLogo(QStringLiteral("fixture-front-b"), 47, 36.0, 0.0));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("OneFront"),
        QStringLiteral("Livery_Logo_03_VectorThenLogo_1069"), 1, [](fls::Project &project) {
            fixtureSection(project, 0).append(
                makeLogo(QStringLiteral("fixture-after-vector"), 12, 52.0, 0.0));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("OneFront"),
        QStringLiteral("Livery_Logo_04_LogoThenVector_1069"), 1, [](fls::Project &project) {
            fixtureSection(project, 0).insert(
                0, makeLogo(QStringLiteral("fixture-before-vector"), 12, -52.0, 0.0));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Empty"),
        QStringLiteral("Livery_Logo_05_GroupedPairFront_1069"), 2, [](fls::Project &project) {
            fixtureSection(project, 0).append(
                fixtureLogoGroup(QStringLiteral("fixture-front-group")));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Empty"),
        QStringLiteral("Livery_Logo_06_TwoSections_1069"), 2, [](fls::Project &project) {
            fixtureSection(project, 0).append(
                makeLogo(QStringLiteral("fixture-front-boundary"), 12, 0.0, 0.0));
            fixtureSection(project, 1).append(
                makeLogo(QStringLiteral("fixture-back-boundary"), 47, 0.0, 0.0));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Livery_1069_20260604101353"),
        QStringLiteral("Livery_Logo_07_ExistingFrontAppend_1069"), 1, [](fls::Project &project) {
            fixtureSection(project, 0).append(
                makeLogo(QStringLiteral("fixture-existing-front"), 12, 72.0, -34.0));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Livery_1069_20260604101353"),
        QStringLiteral("Livery_Logo_08_ExistingBackGroup_1069"), 2, [](fls::Project &project) {
            fixtureSection(project, 1).append(
                fixtureLogoGroup(QStringLiteral("fixture-existing-back-group")));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Empty"),
        QStringLiteral("Livery_Logo_09_AlternatingFront_1069"), 3,
        [](fls::Project &project) {
            fls::scene::Group &front = fixtureSection(project, 0);
            front.append(makeLogo(QStringLiteral("fixture-alternating-logo-a"), 12, -96.0, -28.0));
            front.append(makeVector(QStringLiteral("fixture-alternating-vector-a"), -34.0, 24.0));
            front.append(makeLogo(QStringLiteral("fixture-alternating-logo-b"), 47, 24.0, -18.0));
            front.append(makeVector(QStringLiteral("fixture-alternating-vector-b"), 72.0, 30.0));
            front.append(makeLogo(QStringLiteral("fixture-alternating-logo-c"), 114, 118.0, -10.0));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Empty"),
        QStringLiteral("Livery_Logo_10_NestedMixedFront_1069"), 3,
        [](fls::Project &project) {
            fixtureSection(project, 0).append(
                fixtureNestedMixedGroup(QStringLiteral("fixture-nested-front")));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Empty"),
        QStringLiteral("Livery_Logo_11_SiblingGroupsFront_1069"), 5,
        [](fls::Project &project) {
            fls::scene::Group &front = fixtureSection(project, 0);
            front.append(fixtureLogoGroup(QStringLiteral("fixture-sibling-group-a")));
            front.append(makeLogo(QStringLiteral("fixture-sibling-direct"), 114, 0.0, -58.0));
            front.append(makeVector(QStringLiteral("fixture-sibling-vector"), 0.0, 54.0));
            front.append(fixtureLogoGroup(QStringLiteral("fixture-sibling-group-b")));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Empty"),
        QStringLiteral("Livery_Logo_12_AllSections_1069"), 11,
        [](fls::Project &project) {
            constexpr std::array<quint32, kSectionCount> logoIds = {
                12, 47, 114, 129, 12, 47, 114, 129, 12, 47, 114,
            };
            for (int slot = 0; slot < kSectionCount; ++slot) {
                fixtureSection(project, slot).append(makeLogo(
                    QStringLiteral("fixture-section-%1").arg(slot), logoIds[slot],
                    slot * 9.0 - 45.0, slot * 5.0 - 25.0, 0.22 + slot * 0.01));
            }
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Empty"),
        QStringLiteral("Livery_Logo_13_TransformStressTop_1069"), 5,
        [](fls::Project &project) {
            fls::scene::Group &top = fixtureSection(project, 2);
            auto logoA = makeLogo(QStringLiteral("fixture-transform-a"), 12, -128.0, -64.0, 0.18);
            logoA->rotation = 137.0;
            logoA->scaleY = 0.42;
            logoA->skew = 0.35;
            top.append(std::move(logoA));
            auto logoB = makeLogo(QStringLiteral("fixture-transform-b"), 47, 104.0, 72.0, 0.56);
            logoB->rotation = -223.0;
            logoB->scaleX = -0.56;
            logoB->opacity = 0.55;
            top.append(std::move(logoB));
            top.append(fixtureNestedMixedGroup(QStringLiteral("fixture-transform-nested")));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Empty"),
        QStringLiteral("Livery_Logo_14_MaskSequenceFront_1069"), 3,
        [](fls::Project &project) {
            fls::scene::Group &front = fixtureSection(project, 0);
            auto mask = makeLogo(QStringLiteral("fixture-logo-mask"), 12, -48.0, 0.0, 0.48);
            mask->mask = true;
            front.append(std::move(mask));
            front.append(makeLogo(QStringLiteral("fixture-after-logo-mask"), 47, 0.0, 0.0, 0.42));
            auto vectorMask = makeVector(QStringLiteral("fixture-vector-mask"), 48.0, 0.0);
            vectorMask->mask = true;
            front.append(std::move(vectorMask));
            front.append(makeLogo(QStringLiteral("fixture-after-vector-mask"), 114, 96.0, 0.0, 0.36));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Livery_1069_20260604101353"),
        QStringLiteral("Livery_Logo_15_ExistingTopAppend_1069"), 3,
        [](fls::Project &project) {
            fls::scene::Group &top = fixtureSection(project, 2);
            top.append(makeLogo(QStringLiteral("fixture-existing-top-a"), 12, -92.0, -46.0));
            top.append(makeVector(QStringLiteral("fixture-existing-top-vector"), 0.0, 62.0));
            top.append(makeLogo(QStringLiteral("fixture-existing-top-b"), 47, 92.0, -46.0));
            top.append(makeLogo(QStringLiteral("fixture-existing-top-c"), 114, 0.0, -96.0));
        });
    generateFixture(
        sourceRoot, outputRoot, QStringLiteral("Livery_1069_20260604101353"),
        QStringLiteral("Livery_Logo_16_ExistingTopNested_1069"), 3,
        [](fls::Project &project) {
            fixtureSection(project, 2).append(
                fixtureNestedMixedGroup(QStringLiteral("fixture-existing-top-nested")));
        });
    return 0;
}

} // namespace

int main(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments();
    if (args.size() == 4 && args[1] == QStringLiteral("--generate-fixtures")) {
        try {
            return generateFixtures(args[2], args[3]);
        } catch (const std::exception &error) {
            qCritical() << "fixture generation failed:" << error.what();
            return 1;
        }
    }
    if (args.size() == 2 && args[1] == QStringLiteral("--canonical-envelope")) {
        return testCanonicalFh6Envelope() ? 0 : 1;
    }
    if (args.size() != 1) {
        qCritical() << "usage: fls_livery_logo_encoder_tests"
                       " [--canonical-envelope]"
                       " [--generate-fixtures <source-root> <output-root>]";
        return 2;
    }
    return testLogoEncoding() && testLogoShapeLimit() && testMovedBareShapeFraming()
            && testEmptySectionRepair() && testTerminalSectionRemnant() && testOpaqueBoundaryPreservation()
            && testEntirelyEmptySource() && testPartialSourceRebuild()
            && testCanonicalFh6Envelope() && testLegacyFivePanelSourcePreservation()
            && testLegacyArtworkRebuild()
            && testNestedMaskGroupTransforms() && testSourceGroupHeaderPreservation()
            && testDeletedSiblingSourceFraming() && testDefaultCarColorRoundTrip()
        ? 0
        : 1;
}
