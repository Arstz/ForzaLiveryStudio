#include "car_preview_widget.h"

#include "car_scene.h"
#include "car_part_selection.h"
#include "car_preview_wheels.h"
#include "car_registry.h"
#include "editor_state.h"
#include "game_paths.h"
#include "gui_assets.h"
#include "material_hashes.h"
#include "matrix_math.h"
#include "model_material.h"
#include "paint_database.h"
#include "positional_paint.h"
#include "paint_color_popup.h"
#include "part_radial_selector.h"
#include "scene_view.h"
#include "theme_manager.h"
#include "xbox360_vinyl.h"
#include "xbox360_car.h"
#include "zip_extract.h"

#include <QActionGroup>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFrame>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QMenu>
#include <QPainter>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QScrollArea>
#include <QSet>
#include <QStackedWidget>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>

namespace gui {
namespace {

constexpr int kLiveryBaseTexWidth = 2048;
constexpr int kLiveryBaseTexHeight = 1024;
constexpr int kFinishColorCountRole = Qt::UserRole + 1;
constexpr int kFinishSpecialRole = Qt::UserRole + 2;
constexpr quint32 kDefaultManufacturerSelector = 0;
constexpr quint32 kCustomColorSelector = 0xffffffffu;
constexpr quint32 kGlossFinish = 1;
constexpr int kPreviewMenuIconExtent = 18;
constexpr int kPreviewMenuInset = kUiSpacing + kUiControlBorderWidth;
constexpr int kPreviewMenuHeaderHeight = kUiControlHeight + 2 * kUiSpacing;
constexpr int kPreviewPanelMinimumWidth = 220;
constexpr int kPreviewPanelMaximumWidth = 292;
constexpr int kFrontLiverySlot = 0;
constexpr int kBackLiverySlot = 1;
constexpr int kTopLiverySlot = 2;
constexpr int kSpoilerLiverySlot = 5;
constexpr int kLiverySectionMaskSlots[fls::kLiverySideCount] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10,
};

class PaintMaterialComboBox final : public QComboBox {
public:
    using QComboBox::QComboBox;

    void showPopup() override {
        if (popup_) return;
        auto *menu = new QMenu(this);
        auto *special = new QMenu(QStringLiteral("Special"), menu);
        auto *group = new QActionGroup(menu);
        menu->setObjectName(QStringLiteral("paintMaterialMenu"));
        special->setObjectName(QStringLiteral("paintSpecialMenu"));
        menu->setAttribute(Qt::WA_DeleteOnClose);
        popup_ = menu;
        for (int index = 0; index < count(); ++index) {
            QMenu *target = itemData(index, kFinishSpecialRole).toBool() ? special : menu;
            QAction *action = target->addAction(itemText(index));
            action->setData(itemData(index));
            action->setCheckable(true);
            action->setChecked(index == currentIndex());
            group->addAction(action);
            if (target == menu && action->isChecked()) menu->setActiveAction(action);
            connect(action, &QAction::triggered, this, [this, index]() {
                setCurrentIndex(index);
                Q_EMIT activated(index);
            });
        }
        if (!special->isEmpty()) menu->addMenu(special);
        connect(menu, &QMenu::aboutToHide, this, [this]() {
            popup_.clear();
            QComboBox::hidePopup();
        });
        menu->setMinimumWidth(width());
        menu->popup(mapToGlobal(QPoint(0, height())));
    }

    void hidePopup() override {
        if (popup_) popup_->close();
        QComboBox::hidePopup();
    }

protected:
    void wheelEvent(QWheelEvent *event) override {
        event->ignore();
    }

private:
    QPointer<QMenu> popup_;
};

bool transposedSection(int maskSlot) {
    return maskSlot == 5 || maskSlot == 6 || maskSlot == 7;
}

QTransform sectionPreviewOrientation(const fls::Project *project, int slot) {
    if (project == nullptr) {
        return {};
    }

    return toQTransform(fls::detail::liveryEditorOrientation(*project, slot));
}

QTransform sectionProjectionTransform(int slot, bool xbox360Model) {
    QTransform transform;
    const bool flipFrontOrBack = xbox360Model && (slot == kFrontLiverySlot || slot == kBackLiverySlot);

    if (flipFrontOrBack || (slot == kSpoilerLiverySlot && !xbox360Model) || slot == 6) {
        transform.scale(-1.0, 1.0);
    } else if (slot == 4 || slot == 10) {
        transform.scale(-1.0, -1.0);
    } else if ((slot == kTopLiverySlot && xbox360Model) || slot == 7) {
        transform.scale(1.0, -1.0);
    }

    return transform;
}

QTransform sectionToCenteredAtlasTransform(const fls::LiverySide &side, int maskSlot) {
    return liveryMaskToSectionTransform(side, maskSlot).inverted() * QTransform::fromScale(1.0, -1.0);
}

struct ProjectedLiverySection {
    fls::Project project;
    QRect clipRect;
};

struct PackedLiveryLayout {
    std::array<QRect, fls::kLiverySideCount> rects;
    QVector<QVector4D> uvRegions;
    QSize textureSize;
    bool valid = false;
};

PackedLiveryLayout packedLiveryLayout(const fls::LiveryMaskSet &masks, const QSize &baseTextureSize) {
    PackedLiveryLayout layout;
    layout.uvRegions.resize(fls::kLiverySideCount);
    struct Item {
        int slot = 0;
        QSize size;
    };
    QVector<Item> items;
    const double scale = static_cast<double>(baseTextureSize.width()) / kLiveryBaseTexWidth;
    for (int slot = 0; slot < fls::kLiverySideCount; ++slot) {
        const fls::LiverySide &side = masks.sides[slot];
        if (!side.valid) {
            continue;
        }
        QSize size(
            std::max(0, static_cast<int>(std::ceil(std::abs(side.right - side.left) * scale))),
            std::max(0, static_cast<int>(std::ceil(std::abs(side.bottom - side.top) * scale))));
        if (transposedSection(slot)) {
            size.transpose();
        }
        if (!size.isEmpty()) {
            items.push_back({slot, size});
        }
    }
    std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) {
        return a.size.height() != b.size.height()
            ? a.size.height() > b.size.height()
            : a.size.width() > b.size.width();
    });

    const int padding = std::max(1, baseTextureSize.width() / kLiveryBaseTexWidth);
    int x = padding;
    int y = padding;
    int rowHeight = 0;
    for (const Item &item : items) {
        if (x + item.size.width() + padding > baseTextureSize.width()) {
            x = padding;
            y += rowHeight + padding;
            rowHeight = 0;
        }
        if (item.size.width() + 2 * padding > baseTextureSize.width()) {
            return layout;
        }
        layout.rects[item.slot] = QRect(QPoint(x, y), item.size);
        x += item.size.width() + padding;
        rowHeight = std::max(rowHeight, item.size.height());
    }
    layout.textureSize = QSize(
        baseTextureSize.width(), std::max(baseTextureSize.height(), y + rowHeight + padding));

    for (int slot = 0; slot < fls::kLiverySideCount; ++slot) {
        const QRect rect = layout.rects[slot];
        layout.uvRegions[slot] = QVector4D(
            static_cast<float>(rect.left()) / layout.textureSize.width(),
            static_cast<float>(rect.left() + rect.width()) / layout.textureSize.width(),
            1.0f - static_cast<float>(rect.top()) / layout.textureSize.height(),
            1.0f - static_cast<float>(rect.top() + rect.height()) / layout.textureSize.height());
    }
    layout.valid = true;
    return layout;
}

fls::Matrix3 fromQTransform(const QTransform &t) {
    fls::Matrix3 m;
    m.m[0][0] = t.m11();
    m.m[1][0] = t.m12();
    m.m[0][1] = t.m21();
    m.m[1][1] = t.m22();
    m.m[0][2] = t.dx();
    m.m[1][2] = t.dy();
    return m;
}

void collectProjectedShapes(const fls::scene::Layer &node,
                            const QTransform &parentWorld,
                            double xOrigin,
                            double yOrigin,
                            fls::scene::Group &outRoot) {
    const QTransform world = sceneLocalTransform(node) * parentWorld;
    if (node.kind() == fls::scene::LayerKind::Group) {
        for (const auto &child : static_cast<const fls::scene::Group &>(node).children) {
            collectProjectedShapes(*child, world, xOrigin, yOrigin, outRoot);
        }
        return;
    }
    if (node.kind() != fls::scene::LayerKind::Shape) {
        return;
    }
    auto copy = node.clone();
    auto *shape = static_cast<fls::scene::Shape *>(copy.get());
    shape->transform = fls::decomposeTransform2D(fromQTransform(world));
    shape->transform.x += xOrigin;
    shape->transform.y += yOrigin;
    shape->visible = true;
    outRoot.append(std::move(copy));
}

std::optional<ProjectedLiverySection> buildProjectedLiverySection(const fls::Project &project,
                                                                  const fls::scene::Group &section,
                                                                  const fls::LiveryMaskSet &masks,
                                                                  const QSize &texSize,
                                                                  const PackedLiveryLayout &layout,
                                                                  bool xbox360Model) {
    if (!section.isLiverySection || !layout.valid) {
        return std::nullopt;
    }
    const int slot = section.liverySectionSlot;
    if (slot < 0 || slot >= fls::kLiverySideCount) {
        return std::nullopt;
    }
    const int maskSlot = kLiverySectionMaskSlots[slot];
    const fls::LiverySide &side = masks.sides[maskSlot];
    if (!side.valid) {
        return std::nullopt;
    }

    ProjectedLiverySection projected;
    projected.project.name = QStringLiteral("%1/%2").arg(project.name, section.name);
    projected.clipRect = layout.rects[maskSlot];
    const double scale = static_cast<double>(texSize.width()) / kLiveryBaseTexWidth;
    const bool transpose = transposedSection(maskSlot);
    const double left = transpose
        ? std::min(side.top, side.bottom)
        : std::min(side.left, side.right);
    const double top = transpose
        ? std::min(side.left, side.right)
        : std::min(side.top, side.bottom);
    const double originX = transpose ? side.yOrigin : side.xOrigin;
    const double originY = transpose ? side.xOrigin : side.yOrigin;
    const double originPixelX = projected.clipRect.x() + (originX - left) * scale;
    const double originPixelY = projected.clipRect.y() + (originY - top) * scale;
    const double packedOriginX = (originPixelX - layout.textureSize.width() * 0.5) / scale;
    const double packedOriginY = (originPixelY - layout.textureSize.height() * 0.5) / scale;
    const QTransform projectionTransform = sectionPreviewOrientation(&project, slot)
        * sectionProjectionTransform(slot, xbox360Model);
    collectProjectedShapes(
        section, projectionTransform, packedOriginX, packedOriginY, *projected.project.root);
    if (projected.project.root->children.empty()) {
        return std::nullopt;
    }
    return projected;
}

QString findMediaResource(const QString &sourcePath, const QString &relativePath) {
    QDir directory = QFileInfo(sourcePath).absoluteDir();
    do {
        if (directory.dirName().compare(QStringLiteral("media"), Qt::CaseInsensitive) == 0
            || QFileInfo(fls::gameAssetFilePath(directory, QStringLiteral("Cars"))).isDir()
            || directory.exists(QStringLiteral("pcfamily/Cars"))) {
            QStringList paths = fls::gameMediaResourcePaths(directory.absolutePath(), relativePath);
            paths.prepend(fls::gameAssetFilePath(directory, relativePath));
            for (const QString &path : paths) {
                if (QFileInfo(path).isFile()) {
                    return path;
                }
            }
            return {};
        }
    } while (directory.cdUp());

    return {};
}

QString findSharedCarAsset(const QString &sourcePath, const QString &relativePath) {
    QDir dir = QFileInfo(sourcePath).absoluteDir();
    for (int depth = 0; depth < 6; ++depth) {
        const QString candidate = fls::gameAssetFilePath(dir, relativePath);
        if (QFileInfo::exists(candidate)) {
            return candidate;
        }
        if (!dir.cdUp()) {
            break;
        }
    }

    return findMediaResource(sourcePath, QStringLiteral("Cars/") + relativePath);
}

QString findCarResourceArchive(const fls::CarAssetIndex &assets, const QString &sourcePath,
                               const QString &relativePath) {
    const QString packagedPath = assets.resolve(relativePath);

    return packagedPath.isEmpty() ? findSharedCarAsset(sourcePath, relativePath) : packagedPath;
}

struct CarGameSource {
    QString game;
    QString folder;
};

CarGameSource carGameSource(const QString &path, const QString &game) {
    const QString archive = findMediaResource(path, QStringLiteral("_library/Textures.zip"));
    if (!archive.isEmpty()) {
        QDir media = QFileInfo(archive).absoluteDir();
        if (media.cdUp()) {
            const QString mediaPath = fls::gameMediaDir(media.absolutePath());
            if (!game.isEmpty()) return {game, mediaPath};
            if (fls::hasFh3ObfuscatedNames(mediaPath)) return {QStringLiteral("FH3"), mediaPath};
            QDir install(mediaPath);
            if (install.cdUp()) {
                if (install.exists(QStringLiteral("forzahorizon6.exe"))) return {QStringLiteral("FH6"), mediaPath};
                if (install.exists(QStringLiteral("ForzaHorizon5.exe"))) return {QStringLiteral("FH5"), mediaPath};
                if (install.exists(QStringLiteral("ForzaHorizon4.exe"))) return {QStringLiteral("FH4"), mediaPath};
                if (install.exists(QStringLiteral("forzamotorsport7.exe"))) return {QStringLiteral("FM7"), mediaPath};
            }
        }
    }

    return {game, game.isEmpty() ? QString() : loadBehaviorSettings().gameFolders.value(game)};
}

QString gameResourceSource(const QString &sourcePath, const QString &gameFolder) {
    const QStringList directories = fls::gameCarsDirs(gameFolder);
    const QString absoluteSource = QFileInfo(sourcePath).absoluteFilePath();
    if (directories.isEmpty() || std::any_of(directories.cbegin(), directories.cend(),
        [&](const QString &directory) {
            return absoluteSource.startsWith(QDir(directory).absolutePath() + QLatin1Char('/'), Qt::CaseInsensitive);
        })) {
        return sourcePath;
    }

    return QDir(directories.front()).filePath(QFileInfo(sourcePath).fileName());
}

fls::WheelSizing wheelSizingForModelCode(const QString &modelCode, const QString &game) {
    static const auto table = [] {
        QHash<QString, fls::WheelSizing> sizes;
        fls::WheelSizing fallback;
        const QString appDir = QCoreApplication::applicationDirPath();
        const QString cwd = QDir::currentPath();
        const QStringList candidates = {
            QDir(appDir).filePath(QStringLiteral("assets/cars/wheel_sizes.json")),
            QDir(cwd).filePath(QStringLiteral("assets/cars/wheel_sizes.json")),
            QDir(cwd).filePath(QStringLiteral("cpp-port/assets/cars/wheel_sizes.json")),
        };
        for (const QString &path : candidates) {
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly)) {
                continue;
            }
            const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
            const auto parseAxle = [](const QJsonValue &value, fls::AxleSizing def) {
                const QJsonObject o = value.toObject();
                fls::AxleSizing axle = def;
                axle.tireWidthMillimetres = static_cast<float>(
                    o.value(QStringLiteral("width")).toDouble(def.tireWidthMillimetres));
                axle.tireAspectPercent = static_cast<float>(
                    o.value(QStringLiteral("aspect")).toDouble(def.tireAspectPercent));
                axle.rimDiameterInches = static_cast<float>(
                    o.value(QStringLiteral("rim")).toDouble(def.rimDiameterInches));
                axle.trackOuterMetres = static_cast<float>(
                    o.value(QStringLiteral("track")).toDouble(def.trackOuterMetres));
                axle.rideHeightMetres = static_cast<float>(
                    o.value(QStringLiteral("ride")).toDouble(def.rideHeightMetres));
                return axle;
            };
            const auto parse = [&parseAxle](const QJsonObject &o, fls::WheelSizing def) {
                fls::WheelSizing w;
                w.front = parseAxle(o.value(QStringLiteral("front")), def.front);
                w.rear = parseAxle(o.value(QStringLiteral("rear")), def.rear);
                return w;
            };
            if (root.value(QStringLiteral("_default")).isObject()) {
                fallback = parse(root.value(QStringLiteral("_default")).toObject(), fallback);
            }
            for (auto it = root.begin(); it != root.end(); ++it) {
                if (it.key().startsWith(QLatin1Char('_')) || !it.value().isObject()) {
                    continue;
                }
                const QJsonObject entry = it.value().toObject();
                const fls::WheelSizing sizing = parse(entry, fallback);
                const QJsonObject games = entry.value(QStringLiteral("games")).toObject();
                sizes.insert(it.key().toLower(), sizing);
                for (auto version = games.begin(); version != games.end(); ++version) {
                    sizes.insert(it.key().toLower() + QLatin1Char('|') + version.key().toUpper(),
                                 parse(version.value().toObject(), sizing));
                }
            }
            break;
        }
        return std::make_pair(sizes, fallback);
    }();
    const fls::WheelSizing canonical = table.first.value(modelCode.toLower(), table.second);

    return table.first.value(modelCode.toLower() + QLatin1Char('|') + game.toUpper(), canonical);
}

std::optional<fls::CarModel> loadArchivedModel(
    const QString &archivePath, const QString &modelName) {
    if (archivePath.isEmpty()) {
        return std::nullopt;
    }
    QTemporaryDir extracted;
    QString error;
    if (!extracted.isValid()
        || !fls::extractZipArchive(archivePath, extracted.path(), &error)) {
        return std::nullopt;
    }
    QDirIterator it(
        extracted.path(), QStringList{modelName}, QDir::Files, QDirIterator::Subdirectories);
    if (!it.hasNext()) {
        return std::nullopt;
    }
    fls::CarModel model = fls::loadModelBin(it.next(), &error);
    return model.meshes.empty() ? std::nullopt
                                : std::optional<fls::CarModel>(std::move(model));
}

void appendSharedTireB(
    fls::CarModel &model, const QString &sourcePath, const fls::WheelSizing &wheels) {
    const QString leftArchive = findSharedCarAsset(
        sourcePath, QStringLiteral("_library/scene/tires/tire_b.zip"));
    const QString rightArchive = findSharedCarAsset(
        sourcePath, QStringLiteral("_library/scene/tires/tireR_b.zip"));
    std::optional<fls::CarModel> left = loadArchivedModel(
        leftArchive, QStringLiteral("tireL_b.modelbin"));
    std::optional<fls::CarModel> right = loadArchivedModel(
        rightArchive, QStringLiteral("tireR_b.modelbin"));
    if (!right) {
        right = loadArchivedModel(leftArchive, QStringLiteral("tireR_b.modelbin"));
    }
    // Tag the shared tire meshes with a /tires/ path so their rubber material resolves from
    // the _library like the exterior parts (appendApproximateTires copies these meshes).
    const auto tagTires = [](std::optional<fls::CarModel> &tire, const QString &path) {
        if (tire) {
            for (fls::CarMesh &mesh : tire->meshes) {
                mesh.sourceModelPath = path;
            }
        }
    };
    tagTires(left, QStringLiteral("_library/scene/tires/tireL_b.modelbin"));
    tagTires(right, QStringLiteral("_library/scene/tires/tireR_b.modelbin"));
    if (left && right) {
        const size_t firstAddedMesh = model.meshes.size();
        fls::appendApproximateTires(model, *left, *right, wheels);
        for (std::vector<fls::CarMesh> &lodMeshes : model.additionalLodMeshes) {
            lodMeshes.insert(
                lodMeshes.end(),
                model.meshes.begin() + static_cast<std::ptrdiff_t>(firstAddedMesh),
                model.meshes.end());
        }
    }
}

std::vector<std::vector<fls::CarMesh> *> renderMeshSets(fls::CarModel &model) {
    std::vector<std::vector<fls::CarMesh> *> meshSets;
    meshSets.reserve(
        2 + model.additionalLodMeshes.size() + model.additionalVariantLodMeshes.size());
    meshSets.push_back(&model.meshes);
    for (std::vector<fls::CarMesh> &lodMeshes : model.additionalLodMeshes) {
        meshSets.push_back(&lodMeshes);
    }
    meshSets.push_back(&model.variantMeshes);
    for (std::vector<fls::CarMesh> &lodMeshes : model.additionalVariantLodMeshes) {
        meshSets.push_back(&lodMeshes);
    }
    return meshSets;
}

QColor defaultPreviewCarColor() {
    return QColor(180, 182, 190);
}

QColor colorFromBgra(const std::array<quint8, 4> &bgra) {
    return QColor(bgra[2], bgra[1], bgra[0], bgra[3]);
}

std::array<quint8, 4> opaqueBgra(const QColor &color) {
    return {
        static_cast<quint8>(color.blue()),
        static_cast<quint8>(color.green()),
        static_cast<quint8>(color.red()),
        255,
    };
}

QString materialArchiveEntry(QString resourcePath) {
    resourcePath.replace(QLatin1Char('\\'), QLatin1Char('/'));
    resourcePath.prepend(QLatin1Char('/'));
    const int materials = resourcePath.indexOf(
        QStringLiteral("/materials/"), 0, Qt::CaseInsensitive);
    return materials < 0 ? QString() : resourcePath.mid(materials + 11);
}

// Wheel slots follow the shared library's material naming convention.
QString sharedSlotMaterialEntry(const QString &materialName) {
    const QString n = materialName.toLower();
    if (n == QStringLiteral("rim") || n == QStringLiteral("rim2")) {
        return QStringLiteral("_fmnext/wheel/wheelpaint.materialbin");
    }
    if (n == QStringLiteral("black")) {
        return QStringLiteral("_fmnext/specialcase/blackhole.materialbin");
    }
    if (n == QStringLiteral("lip") || n == QStringLiteral("hub") || n == QStringLiteral("lug")
        || n == QStringLiteral("inner_rim") || n == QStringLiteral("detail")
        || n == QStringLiteral("detail2") || n == QStringLiteral("valve_cap")) {
        return QStringLiteral("wheelmaterials/aluminum_machined_satin.materialbin");
    }
    return QString();
}

void assignSharedSlotMaterials(fls::CarModel &model) {
    for (std::vector<fls::CarMesh> *meshes : renderMeshSets(model)) {
        for (fls::CarMesh &mesh : *meshes) {
            if (!mesh.material) {
                continue;
            }
            QString path = mesh.sourceModelPath.toLower();
            path.replace(QLatin1Char('\\'), QLatin1Char('/'));
            const bool wheel = path.contains(QStringLiteral("/wheels/"));
            if (!wheel || !materialArchiveEntry(mesh.material->resourcePath).isEmpty()) {
                continue;
            }
            const QString entry = sharedSlotMaterialEntry(mesh.materialName);
            if (entry.isEmpty()) {
                continue;
            }
            mesh.material->resourcePath =
                QStringLiteral("game:/media/cars/_library/materials/") + entry;
        }
    }
}

QString assetFileIdentity(const QString &path) {
    const QFileInfo info(path);
    return QDir::cleanPath(info.absoluteFilePath()).toLower()
        + QLatin1Char('|') + QString::number(info.size())
        + QLatin1Char('|') + QString::number(info.lastModified().toMSecsSinceEpoch());
}

QHash<QString, std::shared_ptr<fls::ModelMaterial>> &materialDefaultsCache() {
    static QHash<QString, std::shared_ptr<fls::ModelMaterial>> cache;
    return cache;
}

class NativeTextureCache {
public:
    std::shared_ptr<const fls::ModelMaterialTexture> find(const QString &key, bool &known) {
        const auto it = entries_.find(key);
        known = it != entries_.end();
        if (!known) {
            return {};
        }
        it->lastUse = ++clock_;
        return it->texture;
    }

    void insert(const QString &key,
                const std::shared_ptr<const fls::ModelMaterialTexture> &texture) {
        Entry entry;
        entry.texture = texture;
        entry.bytes = texture ? static_cast<qsizetype>(texture->image.rgba.size()) : 0;
        entry.lastUse = ++clock_;
        entries_.insert(key, std::move(entry));
        bytes_ += entries_.value(key).bytes;
    }

    void trim() {
        constexpr qsizetype budget = 256ll * 1024 * 1024;
        while (bytes_ > budget) {
            auto oldest = entries_.end();
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if (!it->texture || it->texture.use_count() != 1) {
                    continue;
                }
                if (oldest == entries_.end() || it->lastUse < oldest->lastUse) {
                    oldest = it;
                }
            }
            if (oldest == entries_.end()) {
                break;
            }
            bytes_ -= oldest->bytes;
            entries_.erase(oldest);
        }
    }

private:
    struct Entry {
        std::shared_ptr<const fls::ModelMaterialTexture> texture;
        qsizetype bytes = 0;
        quint64 lastUse = 0;
    };

    QHash<QString, Entry> entries_;
    qsizetype bytes_ = 0;
    quint64 clock_ = 0;
};

NativeTextureCache &nativeTextureCache() {
    static NativeTextureCache cache;
    return cache;
}

enum class NativeTextureSlot {
    Diffuse,
    Alpha,
    Normal,
    TireDiffuse,
    TireNormal,
    TireNormalHeight,
    TireHeight,
    Surface,
    Gloss,
    MetalBlendMask,
    TireSurface,
    Emissive,
    EmissiveMask,
    GlassTint,
    WeaveMask,
    Unknown,
};

NativeTextureSlot tireTextureSlot(quint32 hash) {
    using namespace fls::material_hashes;
    if (hash == parameter::kLegacyTireDiffuseTexture) return NativeTextureSlot::TireDiffuse;
    if (hash == parameter::kTireNormalHeightTexture) return NativeTextureSlot::TireNormalHeight;
    if (contains(parameter::kSeparateTireNormalTextures, hash)) return NativeTextureSlot::TireNormal;
    if (contains(parameter::kSeparateTireHeightTextures, hash)) return NativeTextureSlot::TireHeight;
    if (hash == parameter::kTireSurfaceMasks) return NativeTextureSlot::TireSurface;

    return NativeTextureSlot::Unknown;
}

NativeTextureSlot authoredTextureSlot(quint32 hash) {
    using namespace fls::material_hashes;
    using namespace fls::material_hashes::parameter;
    if (hash == kEmissiveMaskTexture || hash == kLegacyEmissionMaskTexture) return NativeTextureSlot::EmissiveMask;
    if (hash == kGlassTintMaskTexture) return NativeTextureSlot::GlassTint;
    if (hash == kNormalTexture || hash == kGlassBackNormal || hash == kLegacyGlassNormal
        || hash == kFirstGenerationGlassNormal || hash == kSecondUvGlassNormal) {
        return NativeTextureSlot::Normal;
    }
    if (hash == kSurfaceTexture) return NativeTextureSlot::Surface;
    if (hash == kColorTexture) return NativeTextureSlot::Diffuse;
    if (hash == kLegacyEmissionTexture || contains(kEmissiveTexture, hash)) return NativeTextureSlot::Emissive;
    if (contains(kAlphaTexture, hash)) return NativeTextureSlot::Alpha;

    return NativeTextureSlot::Unknown;
}

NativeTextureSlot legacyTextureSlot(const fls::LegacyMaterialSurface &surface, quint32 hash) {
    if (hash == 0) return NativeTextureSlot::Unknown;
    if (hash == surface.diffuseMap) return NativeTextureSlot::Diffuse;
    if (hash == surface.normalMap) return NativeTextureSlot::Normal;
    if (hash == surface.opacityMap) return NativeTextureSlot::Alpha;
    if (hash == surface.glossMap) return NativeTextureSlot::Gloss;
    if (hash == surface.metalBlendMaskMap) return NativeTextureSlot::MetalBlendMask;
    if (hash == surface.ambientOcclusionMap) return NativeTextureSlot::Surface;
    if (hash == surface.emissionMap) return NativeTextureSlot::Emissive;
    if (hash == surface.emissionMaskMap) return NativeTextureSlot::EmissiveMask;

    return NativeTextureSlot::Unknown;
}

NativeTextureSlot weaveTextureSlot(const fls::ModelMaterial &material, quint32 hash) {
    using namespace fls::material_hashes::parameter;
    if (hash == kWeaveMask) return NativeTextureSlot::WeaveMask;
    if (hash == kWeaveNormalTexture) return NativeTextureSlot::Normal;
    if (material.useDiffuseTexture.value_or(false)) {
        if (hash == kColorTexture) return NativeTextureSlot::Diffuse;
        if (hash == kSurfaceTexture) return NativeTextureSlot::Surface;
        if (hash == kAlphaTexture.front() && material.weave->maskedLivery) return NativeTextureSlot::Alpha;
    }

    return NativeTextureSlot::Unknown;
}

NativeTextureSlot fallbackTextureSlot(const fls::ModelMaterialParameter &parameter) {
    QString path = parameter.texturePath.toLower();
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (path.contains(QStringLiteral("normal"))
        || path.contains(QStringLiteral("nrml"))) {
        return NativeTextureSlot::Normal;
    }
    if (path.contains(QStringLiteral("rmao"))
        || path.contains(QStringLiteral("roughmetal"))
        || path.contains(QStringLiteral("metalrough"))) {
        return NativeTextureSlot::Surface;
    }
    if (path.contains(QStringLiteral("emissive"))
        || path.contains(QStringLiteral("emission"))) {
        return NativeTextureSlot::Emissive;
    }
    if (path.contains(QStringLiteral("basecolor"))
        || path.contains(QStringLiteral("diffuse"))
        || path.contains(QStringLiteral("albedo"))) {
        return NativeTextureSlot::Diffuse;
    }
    if (path.contains(QStringLiteral("opacity"))
        || path.contains(QStringLiteral("opac"))
        || path.contains(QStringLiteral("alpha"))) {
        return NativeTextureSlot::Alpha;
    }
    return NativeTextureSlot::Unknown;
}

QString normalizedTexturePath(QString path) {
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return path.toLower();
}

QString sharedTextureEntry(const QString &path) {
    const QString normalized = QLatin1Char('/') + normalizedTexturePath(path);
    const QString marker = QStringLiteral("/_library/textures/");
    const int offset = normalized.indexOf(marker);
    return offset < 0 ? QString() : normalized.mid(offset + marker.size());
}

bool isDiagnosticSwatch(const QString &path) {
    constexpr auto kDiagnosticSuffixes = std::array{
        QLatin1StringView("_9bc78e78-12e9-45b7-a907-3e62b84af58c.swatchbin"),
        QLatin1StringView("_c595a526-f754-40c4-95ae-493d5d4aa351.swatchbin"),
        QLatin1StringView("_b4d7a9dd-3d1b-489c-94ba-17de943ad80f.swatchbin"),
        QLatin1StringView("_9fe16d5d-c41d-4be6-a49d-4b93d63527b9.swatchbin"),
        QLatin1StringView("_dea978ce-60d6-4df7-93db-4a4cca12a5b8.swatchbin"),
        QLatin1StringView("_562303fa-94b9-44d0-aa78-7cdd8845774c.swatchbin"),
        QLatin1StringView("_2f30156b-934e-4602-a540-fd72e692d6a6.swatchbin"),
        QLatin1StringView("_c19ceeb7-6b14-4d13-824c-65615c5b3e42.swatchbin"),
        QLatin1StringView("_34b98759-5371-46f7-8d59-db900a7ef1ad.swatchbin"),
        QLatin1StringView("_49f9fdc2-e399-4f2a-8ed0-9f2828075429.swatchbin"),
        QLatin1StringView("_9fc5e80e-981f-44b4-9db5-621a7695ef83.swatchbin"),
        QLatin1StringView("_25aa514b-7832-4c92-809f-cfce8f2bc9e3.swatchbin"),
        QLatin1StringView("_737c4cc3-e216-4ec2-b1a4-10038d655e26.swatchbin"),
        QLatin1StringView("_eb8686ca-e4e5-49a5-8c0b-4696efdef72f.swatchbin"),
        QLatin1StringView("_61f59799-fce2-4986-b314-c689054d0992.swatchbin"),
        QLatin1StringView("_28ff5540-d949-4b20-a153-4988f6f16a55.swatchbin"),
        QLatin1StringView("_3f5b86bd-eed7-4cbb-90f1-4d83df5e78ef.swatchbin"),
        QLatin1StringView("_95db65f5-2a39-4170-b9a0-c3ca72834a97.swatchbin"),
    };
    const QString entry = sharedTextureEntry(path);

    return std::any_of(kDiagnosticSuffixes.cbegin(), kDiagnosticSuffixes.cend(),
        [&entry](QLatin1StringView suffix) { return entry.endsWith(suffix); });
}

QByteArray readLocalAsset(const QString &path) {
    if (path.isEmpty()) return {};
    QFile file(path);

    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

std::shared_ptr<fls::ModelMaterial> loadLocalMaterial(const QString &path) {
    try {
        return fls::decodeMaterialBundle(readLocalAsset(path));
    } catch (const std::exception &) {
        return {};
    }
}

void assignNativeTexture(fls::ModelMaterial &material,
                         NativeTextureSlot slot,
                         const std::shared_ptr<const fls::ModelMaterialTexture> &texture) {
    const bool hasPackedTireRelief = material.normalTexture && material.normalTexture == material.tireHeightTexture;

    switch (slot) {
    case NativeTextureSlot::Diffuse:
    case NativeTextureSlot::TireDiffuse:
        material.diffuseTexture = texture;
        break;
    case NativeTextureSlot::Alpha:
        material.alphaTexture = texture;
        break;
    case NativeTextureSlot::Normal:
        material.normalTexture = texture;
        break;
    case NativeTextureSlot::TireNormal:
        if (!hasPackedTireRelief) material.normalTexture = texture;
        break;
    case NativeTextureSlot::TireNormalHeight:
        if (texture) {
            material.normalTexture = texture;
            material.tireHeightTexture = texture;
        }
        break;
    case NativeTextureSlot::TireHeight:
        if (!hasPackedTireRelief) material.tireHeightTexture = texture;
        break;
    case NativeTextureSlot::Surface:
    case NativeTextureSlot::TireSurface:
        material.surfaceTexture = texture;
        break;
    case NativeTextureSlot::Gloss:
        material.glossTexture = texture;
        break;
    case NativeTextureSlot::MetalBlendMask:
        material.metalBlendMaskTexture = texture;
        break;
    case NativeTextureSlot::Emissive:
        material.emissiveTexture = texture;
        break;
    case NativeTextureSlot::EmissiveMask:
        material.emissiveMaskTexture = texture;
        break;
    case NativeTextureSlot::GlassTint:
        material.glassTintTexture = texture;
        break;
    case NativeTextureSlot::WeaveMask:
        material.weaveMaskTexture = texture;
        break;
    case NativeTextureSlot::Unknown:
        break;
    }
}

std::shared_ptr<const fls::ModelMaterialTexture> missingColorTexture() {
    static const std::shared_ptr<const fls::ModelMaterialTexture> texture = []() {
        QImage image(assetPath(QStringLiteral("raster/MissingTexture.png")));
        image = image.convertToFormat(QImage::Format_RGBA8888);
        if (image.isNull()) {
            return std::shared_ptr<const fls::ModelMaterialTexture>{};
        }
        auto result = std::make_shared<fls::ModelMaterialTexture>();
        result->path = QStringLiteral("raster/MissingTexture.png");
        result->image.width = image.width();
        result->image.height = image.height();
        result->image.rgba.resize(static_cast<size_t>(image.width()) * image.height() * 4);
        for (int row = 0; row < image.height(); ++row) {
            std::memcpy(
                result->image.rgba.data() + static_cast<size_t>(row) * image.width() * 4,
                image.constScanLine(row),
                static_cast<size_t>(image.width()) * 4);
        }
        return std::shared_ptr<const fls::ModelMaterialTexture>(std::move(result));
    }();

    return texture;
}

void assignNativeTextureOrFallback(
    fls::ModelMaterial &material,
    NativeTextureSlot slot,
    const std::shared_ptr<const fls::ModelMaterialTexture> &texture) {
    assignNativeTexture(
        material, slot,
        texture || slot != NativeTextureSlot::Diffuse ? texture : missingColorTexture());
}

void cacheMaterialDefaults(const QString &archivePath, const QString &archiveKey,
                            const QStringList &entries) {
    auto &defaults = materialDefaultsCache();
    const QHash<QString, QByteArray> missingMaterialData =
        fls::readZipEntries(archivePath, entries);

    for (const QString &entry : entries) {
        std::shared_ptr<fls::ModelMaterial> decoded;
        const QByteArray bytes = missingMaterialData.value(entry.toLower());
        if (!bytes.isEmpty()) {
            try {
                decoded = fls::decodeMaterialBundle(bytes);
            } catch (const std::exception &) {
            }
        }
        defaults.insert(archiveKey + QLatin1Char('|') + entry.toLower(), decoded);
    }
}

QMutex &materialCacheMutex() {
    static QMutex mutex;

    return mutex;
}

QString materialShaderPath(const fls::ModelMaterial &material) {
    for (auto it = material.linkedPaths.crbegin(); it != material.linkedPaths.crend(); ++it) {
        if (it->endsWith(QStringLiteral(".shaderbin"), Qt::CaseInsensitive)) {
            return normalizedTexturePath(*it);
        }
    }

    return {};
}

QHash<QString, std::shared_ptr<fls::ModelMaterial>> loadShaderDefaults(
    const QSet<QString> &paths, const fls::CarAssetIndex &assets, const QString &sourcePath) {
    struct ArchiveEntry {
        QString archiveKey;
        QString entry;
    };
    QHash<QString, ArchiveEntry> archiveEntries;
    QHash<QString, QStringList> requests;
    QHash<QString, QString> archiveKeys;
    QHash<QString, std::shared_ptr<fls::ModelMaterial>> shaders;
    auto &defaults = materialDefaultsCache();
    for (const QString &path : paths) {
        const QString localPath = assets.resolve(path);
        if (auto shader = loadLocalMaterial(localPath)) {
            shaders.insert(path, std::move(shader));
            continue;
        }
        for (const auto &location : fls::shaderArchiveLocations(path)) {
            const QString archive = location.carLibrary
                ? findCarResourceArchive(assets, sourcePath, location.relativeArchive)
                : findMediaResource(sourcePath, location.relativeArchive);
            if (archive.isEmpty()) continue;
            if (!archiveKeys.contains(archive)) archiveKeys.insert(archive, assetFileIdentity(archive));
            const QString archiveKey = archiveKeys.value(archive);
            if (!defaults.contains(archiveKey + QLatin1Char('|') + location.entry)
                && !requests[archive].contains(location.entry)) {
                requests[archive].push_back(location.entry);
            }
            archiveEntries.insert(path, {archiveKey, location.entry});
            break;
        }
    }
    for (auto it = requests.cbegin(); it != requests.cend(); ++it) {
        if (!it.value().isEmpty()) cacheMaterialDefaults(it.key(), archiveKeys.value(it.key()), it.value());
    }
    for (auto it = archiveEntries.cbegin(); it != archiveEntries.cend(); ++it) {
        if (auto shader = defaults.value(it->archiveKey + QLatin1Char('|') + it->entry)) {
            shaders.insert(it.key(), std::move(shader));
        }
    }

    return shaders;
}

void resolveModelMaterials(
    fls::CarModel &model, const QString &sourcePath, const QString &carRoot,
    const fls::CarAssetIndex &assets, const QString &resourceSource, bool includeTextures) {
    QMutexLocker lock(&materialCacheMutex());
    const QString archivePath = findCarResourceArchive(
        assets, resourceSource, QStringLiteral("_library/Materials.zip"));
    const QString mediaArchivePath = findMediaResource(resourceSource, QStringLiteral("_library/Materials.zip"));
    const QString materialArchiveKey = archivePath.isEmpty() ? QString() : assetFileIdentity(archivePath);
    const QString mediaMaterialKey = mediaArchivePath.isEmpty() ? QString() : assetFileIdentity(mediaArchivePath);
    const auto usesMediaMaterials = [](const QString &path) {
        return normalizedTexturePath(path).startsWith(QStringLiteral("game:/media/_library/materials/"));
    };
    QHash<QString, std::shared_ptr<fls::ModelMaterial>> &defaults = materialDefaultsCache();
    QHash<const fls::ModelMaterial *, QString> localPaths;
    QHash<const fls::ModelMaterial *, QString> modelDirectories;
    QHash<QString, std::shared_ptr<fls::ModelMaterial>> localDefaults;
    QStringList missingMaterialEntries;
    QStringList missingMediaEntries;
    QSet<QString> requestedMaterials;
    const auto meshSets = renderMeshSets(model);
    for (std::vector<fls::CarMesh> *meshes : meshSets) {
        for (fls::CarMesh &mesh : *meshes) {
            if (!mesh.material || modelDirectories.contains(mesh.material.get())) {
                continue;
            }
            const QString meshPath = assets.resolve(mesh.sourceModelPath, carRoot);
            const QString origin = meshPath.isEmpty() ? carRoot : QFileInfo(meshPath).absolutePath();
            modelDirectories.insert(mesh.material.get(), origin);
            const QString localPath = assets.resolve(mesh.material->resourcePath, origin);
            if (!localPath.isEmpty()) {
                localPaths.insert(mesh.material.get(), localPath);
                if (!localDefaults.contains(localPath)) {
                    localDefaults.insert(localPath, loadLocalMaterial(localPath));
                }
                if (localDefaults.value(localPath)) continue;
            }
            const QString entry = materialArchiveEntry(mesh.material->resourcePath);
            const bool media = usesMediaMaterials(mesh.material->resourcePath);
            const QString &archiveKey = media ? mediaMaterialKey : materialArchiveKey;
            if (entry.isEmpty() || archiveKey.isEmpty()) continue;
            const QString key = archiveKey + QLatin1Char('|') + entry.toLower();
            if (!defaults.contains(key) && !requestedMaterials.contains(key)) {
                requestedMaterials.insert(key);
                (media ? missingMediaEntries : missingMaterialEntries).push_back(entry);
            }
        }
    }
    if (!missingMaterialEntries.isEmpty()) {
        cacheMaterialDefaults(archivePath, materialArchiveKey, missingMaterialEntries);
    }
    if (!missingMediaEntries.isEmpty()) {
        cacheMaterialDefaults(mediaArchivePath, mediaMaterialKey, missingMediaEntries);
    }
    QHash<const fls::ModelMaterial *, std::shared_ptr<fls::ModelMaterial>> templates;
    QSet<QString> shaderPaths;
    for (auto it = modelDirectories.cbegin(); it != modelDirectories.cend(); ++it) {
        const auto *instance = it.key();
        auto materialDefaults = localDefaults.value(localPaths.value(instance));
        const QString entry = materialArchiveEntry(instance->resourcePath);
        const QString &archiveKey = usesMediaMaterials(instance->resourcePath) ? mediaMaterialKey : materialArchiveKey;
        if (!materialDefaults && !archiveKey.isEmpty() && !entry.isEmpty()) {
            materialDefaults = defaults.value(archiveKey + QLatin1Char('|') + entry.toLower());
        }
        templates.insert(instance, materialDefaults);
        const QString instanceShader = materialShaderPath(*instance);
        const QString shaderPath = instanceShader.isEmpty() && materialDefaults
            ? materialShaderPath(*materialDefaults) : instanceShader;
        if (!shaderPath.isEmpty()) shaderPaths.insert(shaderPath);
    }
    const auto shaderDefaults = loadShaderDefaults(shaderPaths, assets, resourceSource);
    QHash<const fls::ModelMaterial *, std::shared_ptr<fls::ModelMaterial>> resolved;
    for (std::vector<fls::CarMesh> *meshes : meshSets) {
        for (fls::CarMesh &mesh : *meshes) {
            if (!mesh.material) continue;
            const auto instance = mesh.material;
            const auto existing = resolved.constFind(instance.get());
            if (existing != resolved.cend()) {
                mesh.material = *existing;
                continue;
            }
            const QString localPath = localPaths.value(instance.get());
            const auto materialDefaults = templates.value(instance.get());
            if (materialDefaults) {
                mesh.material = fls::mergeModelMaterialDefaults(*materialDefaults, *instance);
                mesh.material->resolvedFromResource = true;
            }
            if (const auto shader = shaderDefaults.value(materialShaderPath(*mesh.material))) {
                mesh.material = fls::mergeModelMaterialDefaults(*shader, *mesh.material);
                mesh.material->resolvedFromShader = true;
            }
            if (mesh.material != instance) {
                modelDirectories.insert(mesh.material.get(), modelDirectories.value(instance.get()));
                if (!localPath.isEmpty()) localPaths.insert(mesh.material.get(), localPath);
            }
            resolved.insert(instance.get(), mesh.material);
        }
    }

    struct PendingTexture {
        std::shared_ptr<fls::ModelMaterial> material;
        NativeTextureSlot slot = NativeTextureSlot::Unknown;
        QString path;
        QString sharedEntry;
        QString sharedArchive;
        QString localPath;
        QString cacheKey;
    };
    const QString textureArchive = findCarResourceArchive(
        assets, resourceSource, QStringLiteral("_library/Textures.zip"));
    const QString mediaTextures = findMediaResource(resourceSource, QStringLiteral("_library/Textures.zip"));
    QVector<PendingTexture> pending;
    const auto appendPending = [&](const std::shared_ptr<fls::ModelMaterial> &material,
                                   NativeTextureSlot slot, const QString &path) {
        PendingTexture item;
        item.material = material;
        item.slot = slot;
        item.path = path;
        const QString materialPath = localPaths.value(material.get());
        if (!materialPath.isEmpty()) {
            item.localPath = assets.resolve(path, QFileInfo(materialPath).absolutePath());
        }
        if (item.localPath.isEmpty()) item.localPath = assets.resolve(path, modelDirectories.value(material.get()));
        if (item.localPath.isEmpty()) {
            item.sharedEntry = sharedTextureEntry(item.path);
            item.sharedArchive = normalizedTexturePath(path).contains(QStringLiteral("/cars/_library/textures/"))
                ? textureArchive : mediaTextures;
        }
        pending.push_back(std::move(item));
    };
    QSet<const fls::ModelMaterial *> visited;
    for (std::vector<fls::CarMesh> *meshes : meshSets) {
        for (fls::CarMesh &mesh : *meshes) {
            const bool factoryLivery = fls::material_hashes::binding::isFactoryLiveryBinding(mesh.paintMaterialHash);
            if (!mesh.material || visited.contains(mesh.material.get())
                || (!includeTextures && !factoryLivery)
                || (!factoryLivery && !mesh.material->useDiffuseTexture.has_value()
                    && mesh.materialName.startsWith(QStringLiteral("carPaint"), Qt::CaseInsensitive))) {
                continue;
            }
            visited.insert(mesh.material.get());
            const auto &parameters = mesh.material->parameters;
            const bool tire = mesh.isTire() && std::any_of(parameters.cbegin(), parameters.cend(),
                [](const auto &parameter) {
                    const NativeTextureSlot slot = tireTextureSlot(parameter.nameHash);

                    return parameter.type == fls::ModelMaterialParameterType::Texture2D
                        && slot != NativeTextureSlot::Unknown && slot != NativeTextureSlot::TireDiffuse;
                });
            const auto &legacySurface = mesh.material->legacySurface;
            const bool weave = mesh.material->weave.has_value();
            const auto textureSlot = [&](quint32 hash) {
                if (weave) return weaveTextureSlot(*mesh.material, hash);
                if (tire) return tireTextureSlot(hash);
                if (legacySurface) return legacyTextureSlot(*legacySurface, hash);

                return authoredTextureSlot(hash);
            };
            QSet<NativeTextureSlot> authored;
            for (const auto &parameter : parameters) {
                if (parameter.type == fls::ModelMaterialParameterType::Texture2D
                    && !parameter.texturePath.isEmpty() && !isDiagnosticSwatch(parameter.texturePath)) {
                    if (const auto shaderParameter = fls::shaderTextureParameter(*mesh.material, parameter)) {
                        authored.insert(textureSlot(*shaderParameter));
                    }
                }
            }
            QSet<NativeTextureSlot> assigned;
            for (auto it = parameters.crbegin(); it != parameters.crend(); ++it) {
                const auto &parameter = *it;
                if (parameter.type != fls::ModelMaterialParameterType::Texture2D || parameter.texturePath.isEmpty()
                    || isDiagnosticSwatch(parameter.texturePath)) {
                    continue;
                }
                const auto shaderParameter = fls::shaderTextureParameter(*mesh.material, parameter);
                if (!shaderParameter) continue;
                NativeTextureSlot slot = textureSlot(*shaderParameter);
                if (slot == NativeTextureSlot::Unknown && !tire && !legacySurface && !weave && !mesh.material->glass
                    && !parameter.shaderDefault) {
                    const NativeTextureSlot fallback = fallbackTextureSlot(parameter);
                    if (!authored.contains(fallback)) slot = fallback;
                }
                if (slot == NativeTextureSlot::Unknown || assigned.contains(slot)) {
                    continue;
                }
                if (!includeTextures && slot != NativeTextureSlot::Alpha) continue;
                if ((slot == NativeTextureSlot::Diffuse
                        && (!mesh.material->useDiffuseTexture.value_or(true)
                            || (legacySurface && legacySurface->manufacturerLivery)))
                    || (slot == NativeTextureSlot::Alpha && !weave
                        && (!mesh.material->opacityTextureEnabled
                            || !mesh.material->glassOpacity.useAlphaTexture.value_or(true)))
                    || ((slot == NativeTextureSlot::Emissive || slot == NativeTextureSlot::EmissiveMask)
                        && !mesh.material->emissionEnabled.value_or(true))
                    || (slot == NativeTextureSlot::EmissiveMask && !mesh.material->emissionMaskEnabled.value_or(true))
                    || (slot == NativeTextureSlot::GlassTint && !mesh.material->useGlassTintMask
                        && !mesh.material->useGlassTintForOpacity)) continue;
                // Flat placeholder swatches (e.g. the wheel paint's green base) are solid colours the
                // game replaces with the chosen paint; loaded as real maps they tint painted parts
                // (green rims) and skew their shading, so drop them and let the paint colour stand.
                if (normalizedTexturePath(parameter.texturePath)
                        .contains(QStringLiteral("globaltexture/swatches/flat_texture"))) {
                    continue;
                }
                assigned.insert(slot);
                appendPending(mesh.material, slot, parameter.texturePath);
            }
        }
    }

    const bool sourceIsArchive = fls::gameAssetFileName(QFileInfo(sourcePath)).endsWith(
        QStringLiteral(".zip"), Qt::CaseInsensitive);
    const QString sourceArchiveKey = sourceIsArchive
        ? assetFileIdentity(sourcePath)
        : QString();
    NativeTextureCache &textureCache = nativeTextureCache();
    QHash<QString, QString> archiveKeys;
    QHash<QString, QSet<QString>> missingSharedEntries;
    for (PendingTexture &item : pending) {
        if (!archiveKeys.contains(item.sharedArchive)) {
            archiveKeys.insert(item.sharedArchive, item.sharedArchive.isEmpty()
                ? QString() : assetFileIdentity(item.sharedArchive));
        }
        item.cacheKey = !item.sharedEntry.isEmpty()
            ? archiveKeys.value(item.sharedArchive) + QLatin1Char('|') + item.sharedEntry.toLower()
            : (sourceIsArchive
                ? sourceArchiveKey + QLatin1Char('|') + (item.localPath.isEmpty()
                    ? normalizedTexturePath(item.path)
                    : QDir(carRoot).relativeFilePath(item.localPath))
                : !item.localPath.isEmpty()
                ? assetFileIdentity(item.localPath)
                : QDir::cleanPath(carRoot).toLower() + QLatin1Char('|')
                    + normalizedTexturePath(item.path));
        if (item.slot == NativeTextureSlot::TireSurface) item.cacheKey += QStringLiteral("|tireSurface");
        bool known = false;
        const auto texture = textureCache.find(item.cacheKey, known);
        if (known) {
            assignNativeTextureOrFallback(*item.material, item.slot, texture);
            item.cacheKey.clear();
        } else if (!item.sharedEntry.isEmpty() && !item.sharedArchive.isEmpty()) {
            missingSharedEntries[item.sharedArchive].insert(item.sharedEntry.toLower());
        }
    }
    QHash<QString, QHash<QString, QByteArray>> sharedData;
    for (auto it = missingSharedEntries.cbegin(); it != missingSharedEntries.cend(); ++it) {
        sharedData.insert(it.key(), fls::readZipEntries(it.key(), it.value().values()));
    }
    for (const PendingTexture &item : pending) {
        if (item.cacheKey.isEmpty()) {
            continue;
        }
        bool known = false;
        std::shared_ptr<const fls::ModelMaterialTexture> texture =
            textureCache.find(item.cacheKey, known);
        if (!known) {
            QByteArray bytes;
            if (!item.sharedEntry.isEmpty()) {
                const auto entries = sharedData.constFind(item.sharedArchive);
                if (entries != sharedData.cend()) bytes = entries->value(item.sharedEntry.toLower());
            } else if (!item.localPath.isEmpty()) {
                bytes = readLocalAsset(item.localPath);
            }
            if (!bytes.isEmpty()) {
                fls::SwatchImage image = fls::decodeSwatchImage(bytes);
                if (image.valid()) {
                    if (item.slot == NativeTextureSlot::TireSurface) {
                        // The tyre shader packs roughness in green and occlusion in alpha.
                        for (size_t i = 0; i < image.rgba.size(); i += 4) {
                            image.rgba[i] = image.rgba[i + 1];
                            image.rgba[i + 1] = 0;
                            image.rgba[i + 2] = image.rgba[i + 3];
                            image.rgba[i + 3] = 255;
                        }
                    }
                    auto decoded = std::make_shared<fls::ModelMaterialTexture>();
                    decoded->path = item.path;
                    decoded->image = std::move(image);
                    texture = std::move(decoded);
                }
            }
            textureCache.insert(item.cacheKey, texture);
        }
        assignNativeTextureOrFallback(*item.material, item.slot, texture);
    }
    textureCache.trim();
}

fls::ManufacturerColorPalette loadManufacturerColors(
    const QString &carRoot, const QString &sourcePath, const fls::CarAssetIndex &assets, const QString &game) {
    QMutexLocker lock(&materialCacheMutex());
    const QString palettePath = assets.resolve(QStringLiteral("ManufacturerColors.bin"), carRoot);
    const auto materialColors = game.isEmpty() ? QJsonObject{} : fls::manufacturerMaterialColors(game);
    if (palettePath.isEmpty()) return {};

    fls::ManufacturerColorPalette palette;
    try {
        palette = fls::decodeManufacturerColors(readLocalAsset(palettePath), materialColors);
    } catch (const std::exception &) {
        return {};
    }

    const QString paletteDirectory = QFileInfo(palettePath).absolutePath();
    for (fls::ManufacturerColor &color : palette.colors) {
        color.material = loadLocalMaterial(assets.resolve(color.materialPath, paletteDirectory));
    }
    const QString archivePath = findCarResourceArchive(
        assets, sourcePath, QStringLiteral("_library/Materials.zip"));
    if (archivePath.isEmpty()) {
        return palette;
    }

    const QString archiveKey = assetFileIdentity(archivePath);
    QHash<QString, std::shared_ptr<fls::ModelMaterial>> &defaults = materialDefaultsCache();
    QStringList missingEntries;
    QSet<QString> requestedEntries;
    for (const fls::ManufacturerColor &color : std::as_const(palette.colors)) {
        if (color.material) continue;
        const QString entry = materialArchiveEntry(color.materialPath);
        const QString lowerEntry = entry.toLower();
        const QString key = archiveKey + QLatin1Char('|') + lowerEntry;
        if (!entry.isEmpty() && !defaults.contains(key)
            && !requestedEntries.contains(lowerEntry)) {
            requestedEntries.insert(lowerEntry);
            missingEntries.push_back(entry);
        }
    }

    cacheMaterialDefaults(archivePath, archiveKey, missingEntries);
    for (fls::ManufacturerColor &color : palette.colors) {
        if (color.material) continue;
        const QString entry = materialArchiveEntry(color.materialPath);
        color.material = defaults.value(
            archiveKey + QLatin1Char('|') + entry.toLower());
    }

    return palette;
}

void loadManufacturerLiveries(fls::ManufacturerColorPalette &palette, fls::CarModel &model,
                              const QString &path, const QString &carRoot, const fls::CarAssetIndex &assets,
                              const QString &resourceSource) {
    const auto meshSets = renderMeshSets(model);
    const bool hasLiveryMeshes = std::any_of(meshSets.cbegin(), meshSets.cend(), [](const auto *meshes) {
        return std::any_of(meshes->cbegin(), meshes->cend(), usesManufacturerLivery);
    });
    if (!hasLiveryMeshes) return;

    fls::CarModel liveryMaterials;
    std::vector<fls::ManufacturerColor *> colors;
    for (auto &color : palette.colors) {
        if (color.liveryMaterialPath.isEmpty()) continue;
        auto &mesh = liveryMaterials.meshes.emplace_back();
        mesh.material = std::make_shared<fls::ModelMaterial>();
        mesh.material->resourcePath = color.liveryMaterialPath;
        colors.push_back(&color);
    }
    if (colors.empty()) return;

    resolveModelMaterials(liveryMaterials, path, carRoot, assets, resourceSource, true);
    for (size_t index = 0; index < colors.size(); ++index) {
        colors[index]->liveryMaterial = std::move(liveryMaterials.meshes[index].material);
    }
}

QString previewModelCode(const fls::CarModel &model, const QString &path) {
    if (!model.mediaName.isEmpty()) return model.mediaName;

    return QFileInfo(fls::gameAssetFileName(QFileInfo(path))).completeBaseName();
}

int previewModelCarId(const fls::CarModel &model, const QString &path, const QString &game) {
    if (game.isEmpty()) return 0;

    const CarRegistry &registry = sharedCarRegistry();
    const QString modelCode = previewModelCode(model, path);
    const auto &entries = registry.entries();
    const auto entry = std::find_if(entries.cbegin(), entries.cend(), [&](const CarRegistry::Entry &candidate) {
        return registry.modelCode(candidate.id, game).compare(modelCode, Qt::CaseInsensitive) == 0
            && registry.isSupported(candidate.id, game);
    });

    return entry == entries.cend() ? 0 : entry->id;
}

bool matchesTargetCar(int carId, const fls::CarModel &model, const QString &path, const QString &game) {
    const QString target = sharedCarRegistry().modelCode(carId, game);
    if (target.isEmpty()) return false;
    const QFileInfo source(path);
    const QFileInfo assetName(fls::gameAssetFileName(source));
    const QString directoryName = fls::gameAssetFileName(QFileInfo(source.absolutePath()));

    return model.mediaName.compare(target, Qt::CaseInsensitive) == 0
        || assetName.completeBaseName().compare(target, Qt::CaseInsensitive) == 0
        || directoryName.compare(target, Qt::CaseInsensitive) == 0;
}

const fls::LiveryCarParts *partsForModel(const std::optional<fls::LiveryCarParts> &parts, int carId,
    const fls::CarModel &model, const QString &path, const QString &game) {
    return parts && parts->matchesModel(game, previewModelCode(model, path))
        && matchesTargetCar(carId, model, path, game) ? &*parts : nullptr;
}

struct PreparedCar {
    fls::CarModel model;
    std::optional<fls::PaintFinishLibrary> paintFinishes;
    std::shared_ptr<WheelPreviewState> wheels;
    fls::LiveryMaskSet liveryMasks;
    fls::ManufacturerColorPalette manufacturerColors;
    std::vector<CarUnwrapOverlaySet> carUnwrapOverlaySets;
    std::shared_ptr<QTemporaryDir> extractedCarDir;
    QString loadedCarPath;
    QString game;
    QString liveryMasksDir;
};

std::shared_ptr<PreparedCar> prepareCar(
    const QString &path, bool loadCarTextures, QString *error, QJsonObject *timings = nullptr,
    const std::function<bool()> &cancelled = {}, const QString &game = {}, const QString &gameFolder = {},
    const std::optional<fls::LiveryCarParts> &projectParts = {}, int carId = 0) {
    static QMutex loadMutex;
    QElapsedTimer timer;
    qint64 previousTime = 0;
    timer.start();
    const auto checkpoint = [&](const QString &stage) {
        const qint64 currentTime = timer.nsecsElapsed();
        if (timings != nullptr) {
            timings->insert(stage, (currentTime - previousTime) / 1000000.0);
        }
        previousTime = currentTime;
    };
    QMutexLocker lock(&loadMutex);
    checkpoint(QStringLiteral("wait_ms"));
    if (cancelled && cancelled()) {
        return {};
    }
    const QFileInfo source(path);
    const QFileInfo assetName(fls::gameAssetFileName(source));
    QString modelGame = game.isEmpty() && fls::hasFh3ObfuscatedNames(source.absolutePath())
        ? QStringLiteral("FH3") : game;
    std::shared_ptr<QTemporaryDir> extracted;
    bool extractionReused = false;
    if (assetName.suffix().compare(QStringLiteral("zip"), Qt::CaseInsensitive) == 0) {
        extracted = fls::sharedZipExtraction(path, error, &extractionReused, fls::ZipExtractionContents::CarPreview);
        if (!extracted) {
            return {};
        }
    }
    const fls::CarAssetIndex assets(extracted ? extracted->path() : source.absolutePath());
    const QString loadPath = extracted ? assets.scene(assetName.completeBaseName()) : path;
    const QString resourceSource = gameResourceSource(path, gameFolder);
    if (loadPath.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("zip: no unique car scene found in %1").arg(assetName.fileName());
        }
        return {};
    }
    checkpoint(QStringLiteral("extract_ms"));
    if (timings != nullptr) {
        timings->insert(QStringLiteral("extraction_reused"), extractionReused);
    }

    const QFileInfo modelName(fls::gameAssetFileName(QFileInfo(loadPath)));
    fls::WheelSizing wheelSizing = wheelSizingForModelCode(modelName.completeBaseName(), modelGame);
    wheelSizing.stockRimModel = stockRimModel(modelName.completeBaseName(), modelGame);
    fls::CarModel model = modelName.suffix().compare(QStringLiteral("carbin"), Qt::CaseInsensitive) == 0
        ? fls::loadCarBin(loadPath, assets, error, wheelSizing, resourceSource)
        : fls::loadModelBin(loadPath, error);
    if (model.meshes.empty()) {
        return {};
    }
    checkpoint(QStringLiteral("geometry_ms"));
    std::shared_ptr<WheelPreviewState> wheelPreview;
    if (model.xbox360Game.isEmpty()) {
        appendSharedTireB(model, resourceSource, wheelSizing);
        checkpoint(QStringLiteral("tires_ms"));
        assignSharedSlotMaterials(model);
        resolveModelMaterials(model, path, QFileInfo(loadPath).absolutePath(), assets, resourceSource, loadCarTextures);
        wheelPreview = prepareWheelPreview(model, path, modelGame, wheelSizing, gameFolder);
    } else {
        if (modelGame.isEmpty()) modelGame = model.xbox360Game;
        if (loadCarTextures) fls::loadXbox360CarTextures(model, assets, resourceSource);
    }
    if (wheelPreview) {
        wheelPreview->loadCarTextures = loadCarTextures;
        const auto *parts = partsForModel(projectParts, carId, model, path, modelGame);
        const auto *wheels = parts && parts->wheels ? &*parts->wheels : nullptr;
        const int body = wheels ? fls::restoreCarPartSelections(model, parts->partOptions)
            .active.value(fls::car_part_types::CarBody, -1) : -1;
        restoreWheelGeometry(model, *wheelPreview, wheels, body, true);
        installWheelPartOptions(model, *wheelPreview);
    }
    checkpoint(QStringLiteral("materials_ms"));

    const QDir carDir = QFileInfo(loadPath).absoluteDir();
    auto prepared = std::make_shared<PreparedCar>();
    prepared->model = std::move(model);
    prepared->wheels = std::move(wheelPreview);
    prepared->manufacturerColors = loadManufacturerColors(carDir.absolutePath(), resourceSource, assets, modelGame);
    if (loadCarTextures) {
        loadManufacturerLiveries(prepared->manufacturerColors, prepared->model, path, carDir.absolutePath(),
                                 assets, resourceSource);
    }
    checkpoint(QStringLiteral("manufacturer_ms"));
    prepared->extractedCarDir = std::move(extracted);
    prepared->loadedCarPath = path;
    prepared->game = modelGame;
    lock.unlock();
    if (cancelled && cancelled()) {
        return {};
    }

    const QString masksPath = assets.resolve(QStringLiteral("LiveryMasks/Masks.xml"), carDir.absolutePath());
    if (!masksPath.isEmpty()) {
        prepared->liveryMasks = fls::loadLiveryMasks(masksPath, assets);
        checkpoint(QStringLiteral("masks_ms"));
        prepared->liveryMasksDir = QFileInfo(masksPath).absolutePath();
        QSet<int> selectablePartTypes;
        for (int partType : fls::kSelectableCarPartTypes) {
            selectablePartTypes.insert(partType);
        }
        QJsonObject unwrapTimings;
        prepared->carUnwrapOverlaySets = buildCarUnwrapOverlaySets(
            prepared->model, prepared->liveryMasks, selectablePartTypes,
            timings != nullptr ? &unwrapTimings : nullptr, cancelled);
        if (timings != nullptr) {
            timings->insert(QStringLiteral("unwrap_stages"), unwrapTimings);
        }
        checkpoint(QStringLiteral("unwrap_ms"));
    }
    if (cancelled && cancelled()) {
        return {};
    }
    if (timings != nullptr) {
        timings->insert(QStringLiteral("total_ms"), timer.nsecsElapsed() / 1000000.0);
    }

    return prepared;
}

} // namespace

void resolveTireTemplateMaterials(fls::CarModel &model, const QString &archivePath, bool loadTextures) {
    const QString root = QFileInfo(archivePath).absolutePath();
    const fls::CarAssetIndex assets(root);
    resolveModelMaterials(model, archivePath, root, assets, archivePath, loadTextures);
}

QJsonObject profileCarLoading(const QString &path, bool loadTextures, int repetitions, bool verifyUnwrap,
                              const QString &gameFolder) {
    QJsonArray runs;
    std::shared_ptr<QTemporaryDir> extraction;
    for (int repetition = 0; repetition < repetitions; ++repetition) {
        QJsonObject timings;
        QString error;
        std::shared_ptr<PreparedCar> prepared = prepareCar(path, loadTextures, &error, &timings, {}, {}, gameFolder);
        if (!prepared) {
            return {{QStringLiteral("error"), error}, {QStringLiteral("runs"), runs}};
        }
        extraction = prepared->extractedCarDir;
        timings.insert(QStringLiteral("meshes"), static_cast<qint64>(prepared->model.meshes.size()));
        timings.insert(QStringLiteral("variant_meshes"), static_cast<qint64>(prepared->model.variantMeshes.size()));
        timings.insert(QStringLiteral("lods"), prepared->model.lodCount());
        timings.insert(QStringLiteral("livery_masks"), prepared->liveryMasks.loadedMasks);
        timings.insert(QStringLiteral("unresolved_model_paths"),
            QJsonArray::fromStringList(prepared->model.unresolvedModelPaths));
        QSet<const fls::ModelMaterialTexture *> emissiveMasks;
        QSet<const fls::ModelMaterial *> seenMaterials;
        int sceneOverrides = 0;
        int shaderMaterials = 0;
        int authoredGlass = 0;
        int texturedGlass = 0;
        int glassTintMasks = 0;
        int secondaryUvGlass = 0;
        for (const fls::CarMesh &mesh : prepared->model.meshes) {
            if (!mesh.material || seenMaterials.contains(mesh.material.get())) continue;
            seenMaterials.insert(mesh.material.get());
            if (mesh.material->emissiveMaskTexture) {
                emissiveMasks.insert(mesh.material->emissiveMaskTexture.get());
            }
            sceneOverrides += mesh.material->overriddenByScene;
            shaderMaterials += mesh.material->resolvedFromShader;
            authoredGlass += mesh.material->glass && mesh.material->glassOpacity.primary.has_value();
            texturedGlass += mesh.material->glass && (mesh.material->normalTexture || mesh.material->alphaTexture);
            glassTintMasks += mesh.material->glassTintTexture != nullptr;
            secondaryUvGlass += mesh.material->glass && (mesh.material->materialUvChannel == 1
                || (mesh.material->normalUv && mesh.material->normalUv->channel == 1));
        }
        timings.insert(QStringLiteral("emissive_masks"), emissiveMasks.size());
        timings.insert(QStringLiteral("scene_material_overrides"), sceneOverrides);
        timings.insert(QStringLiteral("shader_default_materials"), shaderMaterials);
        timings.insert(QStringLiteral("authored_glass_materials"), authoredGlass);
        timings.insert(QStringLiteral("textured_glass_materials"), texturedGlass);
        timings.insert(QStringLiteral("glass_tint_masks"), glassTintMasks);
        timings.insert(QStringLiteral("secondary_uv_glass_materials"), secondaryUvGlass);
        timings.insert(QStringLiteral("manufacturer_colors"), prepared->manufacturerColors.colors.size());
        if (verifyUnwrap && prepared->liveryMasks.valid()) {
            QSet<int> partTypes;
            bool matches = true;
            for (int partType : fls::kSelectableCarPartTypes) {
                partTypes.insert(partType);
            }
            for (int lod = 0; lod < prepared->model.lodCount(); ++lod) {
                matches = matches && buildCarUnwrapOverlaySet(
                    prepared->model, prepared->liveryMasks, partTypes, lod)
                    == prepared->carUnwrapOverlaySets[lod];
            }
            timings.insert(QStringLiteral("unwrap_matches_serial"), matches);
            if (!matches) {
                runs.append(timings);
                return {{QStringLiteral("error"), QStringLiteral("parallel unwrap differs from serial calculation")},
                        {QStringLiteral("runs"), runs}};
            }
        }
        runs.append(timings);
    }

    return {{QStringLiteral("path"), path}, {QStringLiteral("textures"), loadTextures},
            {QStringLiteral("runs"), runs}};
}

CarPreviewWidget::CarPreviewWidget(QWidget *parent)
    : QOpenGLWidget(parent) {
    QSurfaceFormat format;
    format.setVersion(3, 3);
    format.setProfile(QSurfaceFormat::CoreProfile);
    format.setDepthBufferSize(24);
    format.setAlphaBufferSize(8);
    format.setSamples(4);
    setFormat(format);
    setFocusPolicy(Qt::StrongFocus);

    referenceNote_ = new QLabel(QStringLiteral("Only for reference, ingame render may differ"), this);
    referenceNote_->setObjectName(QStringLiteral("previewReference"));
    referenceNote_->setAttribute(Qt::WA_TransparentForMouseEvents);
    referenceNote_->move(kUiMargin, kPreviewMenuInset);

    modelStatus_ = new QLabel(this);
    modelStatus_->setObjectName(QStringLiteral("previewStatus"));
    modelStatus_->setAttribute(Qt::WA_TransparentForMouseEvents);
    modelStatus_->setAlignment(Qt::AlignCenter);

    initializePreviewMenus();
    initializePartControls();
    resetPartSelections();
    updateCarColorControl();
    updateModelStatus();
    refreshTheme();
    connect(this, &QOpenGLWidget::frameSwapped, this, [this]() {
        if (!carLoadTimings_.contains(QStringLiteral("render_submit_ms"))
            || carLoadTimings_.contains(QStringLiteral("first_frame_ms"))) {
            return;
        }
        carLoadTimings_.insert(QStringLiteral("first_frame_ms"), carLoadTimer_.nsecsElapsed() / 1000000.0);
        if (qEnvironmentVariableIsSet("FLS_PERF_LOG") || qEnvironmentVariableIsSet("FORZA_PERF_LOG")) {
            qInfo().noquote() << "[car-load]" << QJsonDocument(carLoadTimings_).toJson(QJsonDocument::Compact);
        }
        const QString reportPath = qEnvironmentVariable("FLS_MODEL_LOAD_REPORT");
        if (!reportPath.isEmpty()) {
            QFile report(reportPath);
            if (report.open(QIODevice::WriteOnly)) {
                report.write(QJsonDocument(carLoadTimings_).toJson());
            }
        }
    });
}

CarPreviewWidget::~CarPreviewWidget() {
    cancelCarLoad();
    makeCurrent();
    carRenderer_.release();
    partDepthVao_.destroy();
    wheelRenderer_.release();
    shapeRenderer_.release();
    doneCurrent();
}

void CarPreviewWidget::loadCarAsync(const QString &path, CarLoadCallback callback, const QString &game) {
    const auto source = carGameSource(path, game);
    const auto projectParts = project_ && project_->isLivery ? project_->liveryCarParts : std::nullopt;
    const int carId = project_ && project_->isLivery ? project_->carId : 0;
    const bool loadCarTextures = loadCarTextures_;
    const bool replacePaintFinishes = source.folder != paintFinishes_.folder()
        || (!source.folder.isEmpty() && (source.game != paintFinishes_.game() || !paintFinishes_.loaded()));
    const QString key = assetFileIdentity(path) + QLatin1Char('|') + QString::number(loadCarTextures)
        + QLatin1Char('|') + source.game + QLatin1Char('|') + source.folder;
    if (modelLoadPending_ && pendingCarKey_ == key) {
        if (callback) {
            carLoadCallbacks_.push_back(std::move(callback));
        }
        return;
    }
    if (!modelLoadPending_ && hasModel() && loadedCarKey_ == key && !replacePaintFinishes) {
        if (callback) {
            callback(true, {});
        }
        return;
    }
    clearModel();
    carLoadTimer_.start();
    carLoadTimings_ = {};
    pendingCarKey_ = key;
    carLoadCancelled_ = std::make_shared<std::atomic_bool>(false);
    const auto cancellation = carLoadCancelled_;
    if (callback) {
        carLoadCallbacks_.push_back(std::move(callback));
    }
    const quint64 generation = ++carLoadGeneration_;

    modelLoadPending_ = true;
    updateModelStatus();
    QPointer<CarPreviewWidget> guard(this);
    QThreadPool::globalInstance()->start(
        [guard, path, key, source, projectParts, carId, loadCarTextures, replacePaintFinishes,
         generation, cancellation, started = carLoadTimer_]() mutable {
            QString error;
            QJsonObject timings;
            const auto cancelled = [cancellation]() { return cancellation->load(std::memory_order_relaxed); };
            timings.insert(QStringLiteral("worker_start_ms"), started.nsecsElapsed() / 1000000.0);
            std::shared_ptr<PreparedCar> prepared =
                prepareCar(path, loadCarTextures, &error, &timings, cancelled, source.game, source.folder, projectParts, carId);
            if (prepared && replacePaintFinishes && !cancelled()) {
                const qint64 finishStart = started.nsecsElapsed();
                prepared->paintFinishes.emplace();
                if (!source.folder.isEmpty()) prepared->paintFinishes->load(source.folder, source.game);
                timings.insert(QStringLiteral("paint_finishes_ms"), (started.nsecsElapsed() - finishStart) / 1000000.0);
            }
            timings.insert(QStringLiteral("cpu_ready_ms"), started.nsecsElapsed() / 1000000.0);
            if (!guard || cancelled()) {
                return;
            }
            QMetaObject::invokeMethod(
                guard,
                [guard, key, projectParts, carId, prepared = std::move(prepared), error = std::move(error),
                 generation, timings = std::move(timings)]() mutable {
                    if (!guard || guard->carLoadGeneration_ != generation) {
                        return;
                    }
                    QElapsedTimer adoption;
                    adoption.start();
                    timings.insert(QStringLiteral("gui_dispatch_ms"), guard->carLoadTimer_.nsecsElapsed() / 1000000.0
                        - timings.value(QStringLiteral("cpu_ready_ms")).toDouble());
                    guard->carLoadTimings_ = std::move(timings);
                    guard->carLoadTimings_.insert(QStringLiteral("path"), prepared ? prepared->loadedCarPath : QString());
                    std::vector<CarLoadCallback> callbacks = std::move(guard->carLoadCallbacks_);
                    guard->pendingCarKey_.clear();
                    guard->modelLoadPending_ = false;
                    if (!prepared) {
                        guard->updateModelStatus();
                        for (const CarLoadCallback &callback : callbacks) {
                            callback(false, error);
                        }
                        return;
                    }

                    if (prepared->paintFinishes) {
                        guard->paintFinishes_.replace(std::move(*prepared->paintFinishes));
                    }
                    guard->model_ = std::move(prepared->model);
                    guard->wheelPreview_ = std::move(prepared->wheels);
                    guard->wheelPreviewBakeState_.reset();
                    guard->invalidatePartPreviews();
                    guard->manufacturerColors_ = std::move(prepared->manufacturerColors);
                    guard->extractedCarDir_ = std::move(prepared->extractedCarDir);
                    guard->loadedCarPath_ = std::move(prepared->loadedCarPath);
                    guard->loadedCarId_ = previewModelCarId(guard->model_, guard->loadedCarPath_, prepared->game);
                    guard->setLoadedCarGame(prepared->game);
                    guard->loadedCarKey_ = key;
                    guard->liveryMasks_ = std::move(prepared->liveryMasks);
                    guard->carUnwrapOverlaySets_ = std::move(
                        prepared->carUnwrapOverlaySets);
                    guard->liveryMasksDir_ = std::move(prepared->liveryMasksDir);
                    guard->selectedLodIndex_ = 0;
                    const auto *project = guard->project_;
                    const auto *parts = project && project->isLivery
                        ? partsForModel(project->liveryCarParts, project->carId, guard->model_,
                            guard->loadedCarPath_, guard->loadedCarGame_)
                        : nullptr;
                    const bool partsChanged = project && project->isLivery
                        && (project->carId != carId || project->liveryCarParts != projectParts);
                    guard->resetPartSelections(parts, partsChanged);
                    guard->switchCarUnwrapOverlay();
                    guard->paintControls_.clear();
                    guard->updateCarColorControl();
                    guard->modelUploadPending_ = true;
                    guard->modelFitPending_ = true;
                    guard->liveryMasksPending_ = true;
                    guard->invalidateCachedLivery();

                    guard->updateModelStatus();
                    Q_EMIT guard->unwrapOverlayChanged();
                    guard->update();
                    guard->carLoadTimings_.insert(QStringLiteral("gui_adopt_ms"), adoption.nsecsElapsed() / 1000000.0);
                    for (const CarLoadCallback &callback : callbacks) {
                        callback(true, {});
                    }
                },
                Qt::QueuedConnection);
        });
}

void CarPreviewWidget::cancelCarLoad() {
    if (partSelector_ != nullptr) partSelector_->cancelSelection();
    if (carLoadCancelled_) {
        carLoadCancelled_->store(true, std::memory_order_relaxed);
    }
    pendingCarKey_.clear();
    carLoadCallbacks_.clear();
    carLoadTimings_ = {};
    ++carLoadGeneration_;
    modelLoadPending_ = false;
    updateModelStatus();
}

bool CarPreviewWidget::hasModel() const {
    return !model_.meshes.empty();
}

void CarPreviewWidget::setLoadedCarGame(const QString &game) {
    if (loadedCarGame_ == game) return;
    loadedCarGame_ = game;
    Q_EMIT loadedCarGameChanged(loadedCarGame_);
}

void CarPreviewWidget::initializePreviewMenus() {
    sidePanel_ = new QFrame(this);
    sidePanel_->setObjectName(QStringLiteral("previewSidePanel"));
    sidePanel_->setAttribute(Qt::WA_StyledBackground, true);

    auto *panelLayout = new QVBoxLayout(sidePanel_);
    panelLayout->setContentsMargins(kUiControlBorderWidth, kUiControlBorderWidth,
        kUiControlBorderWidth, kUiControlBorderWidth);
    panelLayout->setSpacing(0);

    menuHeading_ = new QLabel(sidePanel_);
    menuHeading_->setObjectName(QStringLiteral("previewMenuHeading"));
    menuHeading_->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    panelLayout->addWidget(menuHeading_);

    menuPages_ = new QStackedWidget(sidePanel_);
    panelLayout->addWidget(menuPages_, 1);

    const auto addPage = [this](QVBoxLayout *&pageLayout) {
        auto *scroll = new QScrollArea(menuPages_);
        auto *page = new QWidget(scroll);
        pageLayout = new QVBoxLayout(page);
        pageLayout->setContentsMargins(kUiMargin, kUiMargin, kUiMargin, kUiMargin);
        pageLayout->setSpacing(kUiSpacing);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroll->setWidget(page);
        menuPages_->addWidget(scroll);

        return scroll;
    };
    paintScroll_ = addPage(paintLayout_);
    partsScroll_ = addPage(partsLayout_);
    QVBoxLayout *lodLayout = nullptr;
    lodScroll_ = addPage(lodLayout);
    lodCombo_ = new QComboBox(lodScroll_->widget());
    lodCombo_->setObjectName(QStringLiteral("previewLodCombo"));
    lodCombo_->setAccessibleName(QStringLiteral("Level of detail"));
    lodCombo_->setPlaceholderText(QStringLiteral("No model loaded"));
    lodLayout->addWidget(lodCombo_);
    lodLayout->addStretch();
    connect(lodCombo_, qOverload<int>(&QComboBox::activated), this, &CarPreviewWidget::selectLod);

    const auto addButton = [this](const QString &name, const QString &label, PreviewMenu menu) {
        auto *button = new QToolButton(this);
        button->setObjectName(name);
        button->setText(label);
        button->setToolTip(label);
        button->setAccessibleName(label);
        button->setToolButtonStyle(Qt::ToolButtonIconOnly);
        button->setCheckable(true);
        button->setProperty("uiSquareButton", true);
        button->setFixedSize(kUiControlHeight, kUiControlHeight);
        button->setIconSize(QSize(kPreviewMenuIconExtent, kPreviewMenuIconExtent));
        connect(button, &QToolButton::clicked, this, [this, menu](bool checked) {
            setPreviewMenu(checked ? menu : PreviewMenu::None);
        });

        return button;
    };
    paintMenuButton_ = addButton(QStringLiteral("previewPaintMenu"), QStringLiteral("Paint"), PreviewMenu::Paint);
    partsMenuButton_ = addButton(QStringLiteral("previewPartsMenu"), QStringLiteral("Parts"), PreviewMenu::Parts);
    lodMenuButton_ = addButton(QStringLiteral("previewLodMenu"), QStringLiteral("LODs"), PreviewMenu::Lod);
}

QImage CarPreviewWidget::renderThumbnail(const QSize &size, fls::Project *artwork) {
    if (!hasModel() || !size.isValid() || size.isEmpty()) {
        return {};
    }
    const int debugMode = carRenderer_.debugMode();
    const bool wireframeVisible = carRenderer_.wireframeVisible();
    const int selectedLodIndex = selectedLodIndex_;
    const bool temporaryArtwork = artwork != nullptr && artwork != project_;
    if (selectedLodIndex != 0) {
        selectedLodIndex_ = 0;
        modelUploadPending_ = true;
    }
    carRenderer_.setDebugMode(0);
    carRenderer_.setWireframeVisible(false);
    transparentBackground_ = true;
    QImage framebuffer;
    {
        const QScopedValueRollback artworkScope(project_, temporaryArtwork ? artwork : project_);
        if (temporaryArtwork) {
            invalidateCachedLivery();
        }
        repaint();
        framebuffer = grabFramebuffer();
    }
    if (temporaryArtwork) {
        invalidateCachedLivery();
    }
    transparentBackground_ = false;
    carRenderer_.setDebugMode(debugMode);
    carRenderer_.setWireframeVisible(wireframeVisible);
    if (selectedLodIndex != 0) {
        selectedLodIndex_ = selectedLodIndex;
        modelUploadPending_ = true;
    }
    update();
    if (framebuffer.isNull()) {
        return {};
    }
    const QImage scaled = framebuffer.scaled(
        size, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
    const int x = std::max(0, (scaled.width() - size.width()) / 2);
    const int y = std::max(0, (scaled.height() - size.height()) / 2);
    return scaled.copy(x, y, size.width(), size.height());
}

void CarPreviewWidget::clearModel() {
    if (paintPopup_) paintPopup_->close();
    cancelCarLoad();
    loadedCarPath_.clear();
    loadedCarKey_.clear();
    loadedCarId_ = 0;
    model_ = {};
    manufacturerColors_ = {};
    wheelPreview_.reset();
    wheelPreviewBakeState_.reset();
    invalidatePartPreviews();
    selectedLodIndex_ = 0;
    paintControls_.clear();
    resetPartSelections();
    updateCarColorControl();

    liveryMasks_ = {};
    carUnwrapOverlay_ = {};
    carUnwrapOverlaySets_.clear();
    liveryMasksDir_.clear();
    modelUploadPending_ = false;
    modelFitPending_ = false;
    liveryMasksPending_ = false;
    invalidateCachedLivery();
    if (carRenderer_.hasModel()) {
        makeCurrent();
        carRenderer_.clearModel();
        doneCurrent();
    }
    updateModelStatus();
    setLoadedCarGame({});
    Q_EMIT unwrapOverlayChanged();
    update();
}

CarUnwrapOverlay CarPreviewWidget::unwrapOverlay(int liverySectionSlot) const {
    if (!hasModel() || liverySectionSlot >= fls::kLiverySideCount) {
        return {};
    }

    CarUnwrapOverlay overlay;
    if (liverySectionSlot >= 0) {
        const int maskSlot = kLiverySectionMaskSlots[liverySectionSlot];
        const CarUnwrapSide &side = carUnwrapOverlay_.sides[maskSlot];
        const QTransform orientation = sectionPreviewOrientation(project_, liverySectionSlot);
        overlay.sides[maskSlot] = {orientation.map(side.path), orientation.map(side.wireframe)};

        return overlay;
    }

    for (int maskSlot = 0; maskSlot < fls::kLiverySideCount; ++maskSlot) {
        const CarUnwrapSide &side = carUnwrapOverlay_.sides[maskSlot];
        if (!side.valid()) {
            continue;
        }
        const QTransform transform = sectionToCenteredAtlasTransform(liveryMasks_.sides[maskSlot], maskSlot);
        overlay.sides[maskSlot] = {transform.map(side.path), transform.map(side.wireframe)};
    }

    return overlay;
}

std::optional<QTransform> CarPreviewWidget::liverySectionToAtlasTransform(int liverySectionSlot) const {
    if (modelLoadPending_ || !hasModel() || !liveryMasks_.valid()
        || liverySectionSlot < 0 || liverySectionSlot >= fls::kLiverySideCount) {
        return std::nullopt;
    }
    const int maskSlot = kLiverySectionMaskSlots[liverySectionSlot];
    const fls::LiverySide &side = liveryMasks_.sides[maskSlot];

    if (!side.valid || !side.mask.valid()) {
        return std::nullopt;
    }

    const QTransform orientation = sectionPreviewOrientation(project_, liverySectionSlot);

    return orientation * sectionToCenteredAtlasTransform(side, maskSlot)
        * QTransform::fromTranslate(fls::kLiveryCanvasHalfWidth, fls::kLiveryCanvasHalfHeight);
}

void CarPreviewWidget::setSectionWireframeVisible(bool visible) {
    if (carRenderer_.wireframeVisible() == visible) {
        return;
    }
    carRenderer_.setWireframeVisible(visible);
    update();
}

void CarPreviewWidget::cycleLod() {
    if (model_.lodCount() < 2) {
        return;
    }
    selectLod((selectedLodIndex_ + 1) % model_.lodCount());
}

void CarPreviewWidget::syncLodControl() {
    const int lodCount = model_.lodCount();

    if (lodCombo_->count() != lodCount) {
        lodCombo_->clear();
        for (int lodIndex = 0; lodIndex < lodCount; ++lodIndex) {
            lodCombo_->addItem(QStringLiteral("LOD %1").arg(lodIndex));
        }
    }
    lodCombo_->setCurrentIndex(lodCount > 0 ? selectedLodIndex_ : -1);
    lodCombo_->setEnabled(!modelLoadPending_ && lodCount > 1);
}

void CarPreviewWidget::selectLod(int lodIndex) {
    if (lodIndex < 0 || lodIndex >= model_.lodCount()
        || selectedLodIndex_ == lodIndex) {
        return;
    }
    partSelector_->cancelSelection();
    selectedLodIndex_ = lodIndex;
    syncLodControl();
    invalidateExteriorPartPreviews();
    switchCarUnwrapOverlay();
    modelUploadPending_ = true;

    rebuildColorsPanel();
    Q_EMIT unwrapOverlayChanged();
    update();
}

void CarPreviewWidget::setCarUnwrapSection(int liverySectionSlot) {
    const int maskSlot = liverySectionSlot < 0
        ? -1
        : liverySectionSlot < fls::kLiverySideCount
            ? kLiverySectionMaskSlots[liverySectionSlot]
            : fls::kLiverySideCount;
    carRenderer_.setWireframeSide(maskSlot);
    update();
}

void CarPreviewWidget::setProject(fls::Project *project) {
    if (paintPopup_) paintPopup_->close();
    project_ = project;
    paintControls_.clear();
    invalidatePartPreviews();
    invalidateCachedLivery();
    restoreProjectPartSelections();
    updateCarColorControl();
    update();
}

void CarPreviewWidget::setEditorState(EditorState *state) {
    if (state_ == state) {
        return;
    }
    if (state_ != nullptr) {
        disconnect(state_, nullptr, this, nullptr);
    }
    state_ = state;
    if (state_ != nullptr) {
        connect(state_, &EditorState::projectGeometryChanged, this, &CarPreviewWidget::onProjectGeometryChanged);
        connect(state_, &EditorState::transformLiveChanged, this, &CarPreviewWidget::markLiverySectionsDirty);
        connect(state_, &EditorState::canvasRepaintRequested, this, &CarPreviewWidget::markLiveryDirtyImmediate);
        connect(state_, &EditorState::projectPaintChanged, this, [this]() {
            updateCarColorControl();
            invalidatePartPreviews();
            update();
        });
        connect(state_, &EditorState::projectPartsChanged, this, &CarPreviewWidget::restoreProjectPartSelections);
        connect(state_, &EditorState::projectStructureChanged, this, [this]() {
            updateCarColorControl();
            markLiveryDirty();
        });
    }
    updateCarColorControl();
}

QColor CarPreviewWidget::basePaint() const {
    return basePaint_;
}

void CarPreviewWidget::setBasePaint(const QColor &color) {
    if (!color.isValid() || color == basePaint_) {
        return;
    }
    basePaint_ = color;
    invalidatePartPreviews();
    update();
}

void CarPreviewWidget::prepareSharedWheelPaint(fls::Project &destination) const {
    QVector<fls::LiveryPaintMaterial> wheels;
    const auto &paint = destination.liveryPaint;
    if (!hasModel() || project_ == nullptr || project_->carId != destination.carId) return;
    if (paint.positionalSource.isEmpty()
        && !matchesTargetCar(destination.carId, model_, loadedCarPath_, loadedCarGame_)) return;

    for (const auto &controls : paintControls_) {
        if (!controls.slot.wheel) continue;
        auto material = slotPaint(controls.slot);
        const auto finish = std::find_if(paintFinishChoices_.cbegin(), paintFinishChoices_.cend(),
            [&material](const CarPaintFinish &choice) { return choice.code == material.finish; });
        if (finish != paintFinishChoices_.cend()) {
            if (finish->colorCount < 2) material.secondary = {};
            if (finish->colorCount == 0) material.primary = {};
        }
        wheels.push_back(material);
    }
    fls::applySharedWheelPaint(destination.liveryPaint, wheels);
}

fls::LiveryPaintMaterial CarPreviewWidget::slotPaint(const CarPaintSlot &slot) const {
    if (project_ == nullptr) return {slot.hash()};
    const auto &paint = previewPaint_ ? *previewPaint_ : project_->liveryPaint;
    auto result = fls::resolvePaint(&paint, slot.bindings).value_or(fls::LiveryPaintMaterial{});
    result.materialHash = slot.hash();
    if (!slot.window && result.finish == 0 && result.manufacturerSelector == kCustomColorSelector
        && (result.primary.enabled || result.secondary.enabled)) result.finish = kGlossFinish;

    return result;
}

QVector<PaintColorPreset> CarPreviewWidget::slotManufacturerColors(const CarPaintSlot &slot, bool secondary) const {
    if (loadedCarId_ == 0) return {};

    return carManufacturerColors(loadedCarGame_, loadedCarId_, slot.hash(), secondary);
}

PaintColorSwatch CarPreviewWidget::slotSwatch(const CarPaintSlot &slot, bool secondary) const {
    const fls::LiveryPaintMaterial material = slotPaint(slot);
    const bool stockBody = project_ != nullptr && !secondary && slot.hash() == fls::material_hashes::binding::kBodyPaint
        && project_->liveryPaint.find(slot.hash()) == nullptr;
    const quint32 selector = stockBody ? kDefaultManufacturerSelector : material.manufacturerSelector;
    if (project_ && selector != kCustomColorSelector && (!material.primary.enabled
        || fls::usesPositionalPaintSelectors(previewPaint_ ? *previewPaint_ : project_->liveryPaint))) {
        const auto &paint = previewPaint_ ? *previewPaint_ : project_->liveryPaint;
        for (const PaintColorPreset &preset : slotManufacturerColors(slot, secondary)) {
            if (preset.index != static_cast<int>(selector)) continue;
            if (!preset.swatch.stripeColors.isEmpty() && !paint.positionalSource.isEmpty()
                && !fls::positionalLiveryOverlaySelector(paint)) return {preset.swatch.color};
            return preset.swatch;
        }
    }
    const auto &color = secondary && material.secondary.enabled ? material.secondary : material.primary;
    if (color.enabled) return {colorFromBgra(color.bgra)};

    if (slot.window) return {QColor(Qt::black)};

    return {slot.hash() == fls::material_hashes::binding::kBodyPaint
        || slot.inheritsBody() ? basePaint_ : defaultPreviewCarColor()};
}

void CarPreviewWidget::chooseSlotColor(const CarPaintSlot &slot, bool secondary, QWidget *anchor) {
    if (!state_ || project_ == nullptr || !project_->isLivery || state_->project() != project_) return;
    if (paintPopup_) paintPopup_->close();
    auto manufacturerColors = slotManufacturerColors(slot, secondary);
    QVector<PaintColorPreset> swatches;
    const bool bodyPrimary = slot.hash() == fls::material_hashes::binding::kBodyPaint && !secondary;
    if (bodyPrimary) {
        for (auto &preset : manufacturerColors) {
            if (!preset.dependentSlots.isEmpty()) preset.enabled = loadedCarId_ == project_->carId;
        }
    } else {
        QSet<QRgb> colors;
        manufacturerColors.removeIf([&colors](const PaintColorPreset &preset) {
            const QRgb color = preset.swatch.color.rgb();
            if (colors.contains(color)) return true;
            colors.insert(color);

            return false;
        });
    }
    for (const auto &color : project_->colorSwatches) {
        const QColor swatch = colorFromBgra(color);
        swatches.push_back({swatch.name(), {swatch}});
    }
    auto *popup = new PaintColorPopup(slotSwatch(slot, secondary).color, manufacturerColors, swatches, this);
    paintPopup_ = popup;
    popup->setWindowTitle(slot.name + (secondary ? QStringLiteral(" / Secondary") : QStringLiteral(" / Primary")));
    const fls::LiveryPaintState before = project_->liveryPaint;
    const QString paletteGame = loadedCarGame_;
    const QString modelKey = loadedCarKey_;
    const auto *root = project_->root.get();
    const QPointer<EditorState> editor = state_;
    const auto valid = [this, root, editor]() {
        return editor && state_ == editor && project_ != nullptr && state_->project() == project_
            && project_->root.get() == root;
    };
    state_->beginProjectEdit();
    const auto setRgb = [this, popup, slot, secondary, bodyPrimary, valid](const QColor &color) {
        if (!valid()) {
            popup->close();
            return;
        }
        if (!releaseBodyStripes(slot.hash())
            && color.rgb() == slotSwatch(slot, secondary).color.rgb()) return;
        const auto previous = slotPaint(slot);
        const bool manufacturer = previous.manufacturerSelector != kCustomColorSelector && (!previous.primary.enabled
            || fls::usesPositionalPaintSelectors(previewPaint_ ? *previewPaint_ : project_->liveryPaint));
        const QColor primary = slotSwatch(slot, false).color;
        const QColor otherColor = manufacturer ? slotSwatch(slot, true).color : QColor();
        if (bodyPrimary) {
            for (const PaintControls &controls : paintControls_) {
                if (!controls.slot.inheritsBody()) continue;
                const quint64 hash = controls.slot.hash();
                const auto *child = project_->liveryPaint.find(hash);
                if (child == nullptr || (!child->primary.enabled && child->manufacturerSelector == kCustomColorSelector)) {
                    project_->liveryPaint.setColorBgra(hash, false, opaqueBgra(slotSwatch(controls.slot, false).color));
                }
            }
        }
        auto &material = project_->liveryPaint.ensure(slot.hash());
        if (slot.wheel && !material.primary.enabled && material.manufacturerSelector == kCustomColorSelector
            && material.finish == 0) material = previous;
        if (secondary && (!material.primary.enabled || manufacturer)) material.primary = {true, opaqueBgra(primary)};
        if (!secondary && manufacturer && material.secondary.enabled) material.secondary.bgra = opaqueBgra(otherColor);
        project_->liveryPaint.setColorBgra(slot.hash(), secondary, opaqueBgra(color));
        if (!slot.window && material.finish == 0) {
            material.finish = previous.finish != 0 ? previous.finish : kGlossFinish;
        }
        state_->noteProjectPaintChanged();
    };
    connect(popup, &PaintColorPopup::colorChanged, this, setRgb);
    connect(popup, &PaintColorPopup::presetSelected, this, [this, setRgb, valid, paletteGame, modelKey](const PaintColorPreset &preset) {
        if (!valid() || !preset.enabled || loadedCarKey_ != modelKey) return;
        if (preset.dependentSlots.isEmpty()) {
            setRgb(preset.swatch.color);
            return;
        }
        fls::applyManufacturerStripePaint(project_->liveryPaint, project_->carId, paletteGame,
            static_cast<quint32>(preset.index), preset.dependentSlots);
        state_->noteProjectPaintChanged();
    });
    connect(popup, &PaintColorPopup::finished, this, [this, popup, before, valid](bool accepted) {
        if (valid()) {
            if (!accepted) project_->liveryPaint = before;
            state_->commitProjectEdit();
            state_->noteProjectPaintChanged();
        }
        if (paintPopup_ == popup) paintPopup_.clear();
        popup->deleteLater();
    });
    popup->adjustSize();
    const QRect available = anchor->screen()->availableGeometry();
    QPoint position = anchor->mapToGlobal(QPoint(0, anchor->height()));
    position.setX(std::clamp(position.x(), available.left(), std::max(available.left(), available.right() - popup->width() + 1)));
    position.setY(std::clamp(position.y(), available.top(), std::max(available.top(), available.bottom() - popup->height() + 1)));
    popup->move(position);
    popup->show();
}

void CarPreviewWidget::chooseSlotFinish(quint64 hash, quint32 finish) {
    if (!state_ || project_ == nullptr || !project_->isLivery || state_->project() != project_) return;
    const auto found = std::find_if(paintControls_.cbegin(), paintControls_.cend(), [hash](const PaintControls &controls) {
        return controls.slot.hash() == hash;
    });
    if (found == paintControls_.cend() || found->slot.window) return;
    if (finish != 0 && finish == slotPaint(found->slot).finish) return;
    state_->beginProjectEdit();
    releaseBodyStripes(hash);
    const QColor primary = slotSwatch(found->slot, false).color;
    const QColor secondary = slotSwatch(found->slot, true).color;
    auto &material = project_->liveryPaint.ensure(hash);
    if (finish == 0) {
        material = {hash, {}, {}, kDefaultManufacturerSelector, 0};
    } else {
        const int index = found->material->findData(finish);
        const int colorCount = found->material->itemData(index, kFinishColorCountRole).toInt();
        material = {hash, {}, {}, kCustomColorSelector, finish};
        if (colorCount > 0) material.primary = {true, opaqueBgra(primary)};
        if (colorCount > 1) material.secondary = {true, opaqueBgra(secondary)};
    }
    state_->commitProjectEdit();
    state_->noteProjectPaintChanged();
}

bool CarPreviewWidget::releaseBodyStripes(quint64 hash) {
    auto &paint = project_->liveryPaint;
    const int carId = project_->carId;
    if (!fls::releaseManufacturerStripePaint(paint, carId, hash)) {
        if (!previewPaint_ || !fls::releaseManufacturerStripePaint(*previewPaint_, carId, hash)) return false;
        fls::releaseManufacturerStripePaint(paint, carId, fls::material_hashes::binding::kBodyPaint);
    }
    previewPaint_.reset();

    return true;
}

void CarPreviewWidget::rebuildColorsPanel() {
    QWidget *page = paintScroll_->widget();

    paintControls_.clear();
    while (QLayoutItem *item = paintLayout_->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    if (project_ == nullptr || !project_->isLivery || !state_ || state_->project() != project_) {
        auto *empty = new QLabel(QStringLiteral("Open a livery project to edit paint slots."), page);
        empty->setWordWrap(true);
        empty->setProperty("secondary", true);
        paintLayout_->addWidget(empty);
        paintLayout_->addStretch();
        return;
    }
    paintControlsGame_ = project_->liveryPaint.game;
    paintFinishChoices_ = carPaintFinishes(paintControlsGame_);
    const auto paintSlots = carPaintSlots(model_, project_->liveryPaint, selectedLodIndex_, selectedPartOptions_);
    if (paintSlots.isEmpty()) {
        auto *empty = new QLabel(hasModel() ? QStringLiteral("This model has no paintable surfaces.")
                                           : QStringLiteral("Load a car to see its paint slots."), page);
        empty->setWordWrap(true);
        empty->setProperty("secondary", true);
        paintLayout_->addWidget(empty);
    }
    for (const CarPaintSlot &slot : paintSlots) {
        PaintControls controls;
        controls.slot = slot;
        auto *row = new QWidget(page);
        row->setObjectName(QStringLiteral("paintSlot.") + slot.name);
        auto *layout = new QVBoxLayout(row);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(kUiSpacing);
        auto *label = new QLabel(slot.name, row);
        label->setProperty("previewSectionHeading", true);
        label->setWordWrap(true);
        layout->addWidget(label);
        controls.material = new PaintMaterialComboBox(row);
        label->setBuddy(controls.material);
        controls.material->setObjectName(QStringLiteral("paintMaterial.") + slot.name);
        controls.material->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        controls.material->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        controls.material->setMinimumContentsLength(10);
        controls.material->addItem(slot.window ? QStringLiteral("Tint") : QStringLiteral("Manufacturer / default"), 0u);
        controls.material->setItemData(0, 1, kFinishColorCountRole);
        if (!slot.window) {
            for (const CarPaintFinish &finish : paintFinishChoices_) {
                if (finish.code == 0 || (slot.wheel && !finish.wheelsAllowed)) continue;
                controls.material->addItem(finish.name, finish.code);
                controls.material->setItemData(controls.material->count() - 1, finish.colorCount, kFinishColorCountRole);
                controls.material->setItemData(controls.material->count() - 1, finish.special, kFinishSpecialRole);
            }
        }
        layout->addWidget(controls.material);
        const auto addColorButton = [this, &slot, row, layout](bool secondary) {
            auto *button = new QPushButton(secondary ? QStringLiteral("Secondary") : QStringLiteral("Primary"), row);
            button->setObjectName((secondary ? QStringLiteral("paintSecondary.") : QStringLiteral("paintPrimary.")) + slot.name);
            button->setAccessibleName(slot.name + (secondary ? QStringLiteral(" secondary color") : QStringLiteral(" primary color")));
            button->setFixedHeight(kUiControlHeight);
            button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            layout->addWidget(button);
            connect(button, &QPushButton::clicked, this, [this, slot, secondary, button]() { chooseSlotColor(slot, secondary, button); });
            return button;
        };
        controls.primary = addColorButton(false);
        controls.secondary = addColorButton(true);
        connect(controls.material, qOverload<int>(&QComboBox::activated), this, [this, combo = controls.material, hash = slot.hash()](int index) {
            chooseSlotFinish(hash, combo->itemData(index).toUInt());
        });
        paintLayout_->addWidget(row);
        paintControls_.push_back(std::move(controls));
    }
    paintLayout_->addStretch();
    syncPaintControls();
}

void CarPreviewWidget::syncPaintControls() {
    if (project_ == nullptr || !project_->isLivery || !state_ || state_->project() != project_) return;
    for (const PaintControls &controls : paintControls_) {
        const auto material = slotPaint(controls.slot);
        const quint32 finish = controls.slot.window ? 0 : material.finish;
        int index = controls.material->findData(finish);
        if (index < 0) {
            controls.material->addItem(QStringLiteral("Material %1").arg(finish), finish);
            index = controls.material->count() - 1;
            controls.material->setItemData(index, material.secondary.enabled ? 2 : 1, kFinishColorCountRole);
            controls.material->setItemData(index, true, kFinishSpecialRole);
        }
        const QSignalBlocker blocker(controls.material);
        controls.material->setCurrentIndex(index);
        const int colorCount = controls.material->itemData(index, kFinishColorCountRole).toInt();
        const bool editableColors = !controls.material->itemData(index, kFinishSpecialRole).toBool();
        const PaintColorSwatch primary = slotSwatch(controls.slot, false);
        const PaintColorSwatch secondary = colorCount > 1 ? slotSwatch(controls.slot, true) : PaintColorSwatch{primary.color};
        stylePaintColorButton(controls.primary, primary);
        stylePaintColorButton(controls.secondary, secondary);
        controls.primary->setVisible(editableColors && colorCount > 0);
        controls.primary->setToolTip(QStringLiteral("Primary color / %1").arg(paintColorDescription(primary)));
        controls.secondary->setToolTip(QStringLiteral("Secondary color / %1").arg(paintColorDescription(secondary)));
        controls.secondary->setVisible(editableColors && colorCount > 1);
    }
}

void CarPreviewWidget::updateCarColorControl() {
    const auto *paint = project_ != nullptr && project_->isLivery ? &project_->liveryPaint : nullptr;
    previewPaint_ = paint != nullptr && loadedCarId_ == project_->carId && !loadedCarGame_.isEmpty()
        ? fls::manufacturerPaintForGame(*paint, project_->carId, loadedCarGame_) : std::nullopt;
    if (paint && !paint->positionalSource.isEmpty()) {
        if (!previewPaint_) previewPaint_ = *paint;
        fls::expandPositionalWheelPaint(*previewPaint_);
    }
    if (previewPaint_) paint = &*previewPaint_;
    const auto color = paint != nullptr ? paint->defaultCarColorBgra() : std::nullopt;
    basePaint_ = color ? colorFromBgra(*color) : defaultPreviewCarColor();
    basePaint_.setAlpha(255);
    if (paintControls_.isEmpty() || (project_ != nullptr && paintControlsGame_ != project_->liveryPaint.game)) rebuildColorsPanel();
    else syncPaintControls();
}

int CarPreviewWidget::liveryTextureScale() const {
    return liveryTextureScale_;
}

void CarPreviewWidget::setLiveryTextureScale(int scale) {
    scale = std::clamp(scale, 1, 8);
    if (liveryTextureScale_ == scale) {
        return;
    }
    liveryTextureScale_ = scale;
    projectedSectionCache_.clear();
    liveryTexture_ = 0;
    liveryDirty_ = true;
    liveLiveryFullDirty_ = true;
    invalidateExteriorPartPreviews();
    update();
}

void CarPreviewWidget::markLiveryDirty() {
    liveLiveryFullDirty_ = true;
    invalidateCachedLivery();
    update();
}

void CarPreviewWidget::markLiveryDirtyImmediate() {
    if (!hasModel()) {
        return;
    }
    markLiveryDirty();
}

void CarPreviewWidget::onProjectGeometryChanged(bool, const QVector<QString> &changedNodeIds) {
    if (changedNodeIds.isEmpty()) {
        markLiveryDirty();
        return;
    }
    markLiverySectionsDirty(changedNodeIds);
}

void CarPreviewWidget::markLiverySectionsDirty(const QVector<QString> &nodeIds) {
    if (!hasModel() || state_ == nullptr || project_ == nullptr || !project_->isLivery || !liveryMasks_.valid()) {
        markLiveryDirtyImmediate();
        return;
    }
    const QSet<QString> sections = state_->sectionIdsForNodes(nodeIds);
    if (sections.isEmpty()) {
        markLiveryDirtyImmediate();
        return;
    }
    dirtySectionIds_.unite(sections);
    liveLiveryFullDirty_ = false;
    liveryDirty_ = true;
    invalidateExteriorPartPreviews();
    update();
}

void CarPreviewWidget::initializeGL() {
    graphicsInitializationAttempted_ = true;
    context()->functions()->glEnable(GL_MULTISAMPLE);
    geometryLoaded_ = geometry_.loadDefault();
    shapeRenderer_.initialize();
    if (geometryLoaded_ && shapeRenderer_.isInitialized()) {
        shapeRenderer_.uploadGeometry(geometry_);
    }
    carRenderer_.initialize();
    graphicsApiSuitable_ = carRenderer_.isInitialized();
    if (graphicsApiSuitable_) initializePartDepthTest();
    liveryTexture_ = 0;
    liveLiveryFullDirty_ = true;
    liveryDirty_ = true;
    updateModelStatus();
}

void CarPreviewWidget::paintGL() {
    QOpenGLContext *ctx = context();
    if (ctx == nullptr) {
        return;
    }
    QOpenGLFunctions *functions = ctx->functions();
    const bool traceLoad = modelUploadPending_ && carLoadTimings_.contains(QStringLiteral("cpu_ready_ms"))
        && !carLoadTimings_.contains(QStringLiteral("first_frame_ms"));
    QElapsedTimer frameTimer;
    qint64 previousTime = 0;
    if (traceLoad) {
        frameTimer.start();
    }
    const auto checkpoint = [&](const QString &stage) {
        if (traceLoad) {
            const qint64 time = frameTimer.nsecsElapsed();
            carLoadTimings_.insert(stage, (time - previousTime) / 1000000.0);
            previousTime = time;
        }
    };

    if (modelUploadPending_ && carRenderer_.isInitialized()) {
        partDepthViewProjection_.reset();
        carRenderer_.uploadModel(model_, selectedLodIndex_, &manufacturerColors_);
        modelUploadPending_ = false;
        if (modelFitPending_) {
            fitCameraToModel();
            modelFitPending_ = false;
        }
        updateModelStatus();
    }
    checkpoint(QStringLiteral("gpu_model_upload_ms"));
    if (liveryMasksPending_ && carRenderer_.isInitialized()) {
        carRenderer_.setLivery(model_, liveryMasks_);
        liveryMasksPending_ = false;
    }
    checkpoint(QStringLiteral("gpu_masks_ms"));

    GLuint liveryTexture = 0;
    if (project_ != nullptr && geometryLoaded_ && shapeRenderer_.isInitialized()) {
        if (liveryDirty_ || liveryTexture_ == 0) {
            const QSize texSize = liveryTextureSize();
            const bool projectImportedLivery = project_->isLivery && liveryMasks_.valid();
            const PackedLiveryLayout paintLayout = projectImportedLivery
                ? packedLiveryLayout(liveryMasks_, texSize)
                : PackedLiveryLayout{};
            const QSize paintTextureSize = paintLayout.valid ? paintLayout.textureSize : texSize;
            carRenderer_.setPackedPaintRegions(
                paintLayout.valid ? paintLayout.uvRegions : QVector<QVector4D>{});
            const bool fullRebuild = liveLiveryFullDirty_ || liveryTexture_ == 0
                || projectedSectionCache_.isEmpty() || dirtySectionIds_.isEmpty();
            QVector<ProjectedLiverySection> projectedSections;
            QVector<int> dirtyIndices;
            if (projectImportedLivery && project_->root) {
                QSet<QString> liveSectionIds;
                const bool xbox360Model = !model_.xbox360Game.isEmpty();
                for (const auto &rootChild : project_->root->children) {
                    if (rootChild->kind() != fls::scene::LayerKind::Group) {
                        continue;
                    }
                    const auto *section = static_cast<const fls::scene::Group *>(rootChild.get());
                    if (!section->isLiverySection) {
                        continue;
                    }
                    liveSectionIds.insert(section->id);
                    const bool sectionDirty = fullRebuild || dirtySectionIds_.contains(section->id)
                        || !projectedSectionCache_.contains(section->id);
                    if (sectionDirty) {
                        if (const std::optional<ProjectedLiverySection> projected = buildProjectedLiverySection(
                                *project_, *section, liveryMasks_, texSize, paintLayout, xbox360Model)) {
                            projectedSectionCache_.insert(section->id, {projected->project, projected->clipRect});
                        } else {
                            projectedSectionCache_.remove(section->id);
                        }
                    }
                    const auto cached = projectedSectionCache_.constFind(section->id);
                    if (cached != projectedSectionCache_.constEnd()) {
                        if (!fullRebuild && sectionDirty) {
                            dirtyIndices.push_back(projectedSections.size());
                        }
                        projectedSections.push_back({cached->project, cached->clipRect});
                    }
                }
                for (auto it = projectedSectionCache_.begin(); it != projectedSectionCache_.end();) {
                    if (!liveSectionIds.contains(it.key())) {
                        it = projectedSectionCache_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            if (!projectedSections.isEmpty()) {
                const auto collect = [](const QVector<ProjectedLiverySection> &sections,
                                        QVector<fls::Project> &projects, QVector<QRect> &clips) {
                    projects.reserve(sections.size());
                    clips.reserve(sections.size());
                    for (const ProjectedLiverySection &section : sections) {
                        projects.push_back(section.project);
                        clips.push_back(section.clipRect);
                    }
                };
                GLuint tex = 0;
                if (!fullRebuild && liveryTexture_ != 0 && !dirtyIndices.isEmpty()) {
                    const int n = projectedSections.size();
                    QVector<bool> inCluster(n, false);
                    QVector<int> stack;
                    for (const int i : dirtyIndices) {
                        if (!projectedSections[i].clipRect.isEmpty() && !inCluster[i]) {
                            inCluster[i] = true;
                            stack.push_back(i);
                        }
                    }
                    while (!stack.isEmpty()) {
                        const int i = stack.takeLast();
                        for (int j = 0; j < n; ++j) {
                            if (!inCluster[j] && !projectedSections[j].clipRect.isEmpty()
                                && projectedSections[i].clipRect.intersects(projectedSections[j].clipRect)) {
                                inCluster[j] = true;
                                stack.push_back(j);
                            }
                        }
                    }
                    int nonEmptyCount = 0;
                    QVector<ProjectedLiverySection> cluster;
                    for (int i = 0; i < n; ++i) {
                        if (projectedSections[i].clipRect.isEmpty()) {
                            continue;
                        }
                        ++nonEmptyCount;
                        if (inCluster[i]) {
                            cluster.push_back(projectedSections[i]);
                        }
                    }
                    if (!cluster.isEmpty() && cluster.size() < nonEmptyCount) {
                        QVector<fls::Project> clusterProjects;
                        QVector<QRect> clusterClips;
                        collect(cluster, clusterProjects, clusterClips);
                        tex = shapeRenderer_.renderScenesToTexture(
                            clusterProjects, clusterClips, geometry_, liveryWorldToScreen(paintTextureSize),
                            paintTextureSize, /*preserveExisting=*/true);
                    }
                }
                if (tex == 0) {
                    QVector<fls::Project> sectionProjects;
                    QVector<QRect> clipRects;
                    collect(projectedSections, sectionProjects, clipRects);
                    tex = shapeRenderer_.renderScenesToTexture(
                        sectionProjects, clipRects, geometry_, liveryWorldToScreen(paintTextureSize), paintTextureSize);
                }
                liveryTexture_ = tex;
            } else {
                liveryTexture_ = shapeRenderer_.renderSceneToTexture(
                    *project_, geometry_, liveryWorldToScreen(paintTextureSize), paintTextureSize);
            }
            liveryDirty_ = false;
            liveLiveryFullDirty_ = false;
            dirtySectionIds_.clear();
        }
        liveryTexture = liveryTexture_;
    }
    checkpoint(QStringLiteral("livery_texture_ms"));
    const qreal dpr = devicePixelRatioF();
    const int pw = std::max(
        1, static_cast<int>(std::lround(previewViewportWidth() * dpr)));
    const int ph = std::max(1, static_cast<int>(std::lround(height() * dpr)));
    functions->glBindFramebuffer(GL_FRAMEBUFFER, defaultFramebufferObject());
    functions->glViewport(0, 0, pw, ph);
    if (transparentBackground_) {
        functions->glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    } else {
        const QColor background = uiColors(currentUiTheme()).carPreview;
        functions->glClearColor(background.redF(), background.greenF(), background.blueF(), 1.0f);
    }
    functions->glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    if (!carRenderer_.hasModel()) {
        return;
    }
    carRenderer_.render(
        cameraView(), cameraProjection(), liveryTexture, basePaint_,
        previewPaint_ ? &*previewPaint_ : project_ != nullptr ? &project_->liveryPaint : nullptr,
        manufacturerColors_.colors.isEmpty() ? nullptr : &manufacturerColors_,
        paintFinishes_.loaded() ? &paintFinishes_ : nullptr);
    checkpoint(QStringLiteral("render_submit_ms"));
    updatePartVisibility();
}

void CarPreviewWidget::paintEvent(QPaintEvent *event) {
    QOpenGLWidget::paintEvent(event);
    if (!graphicsInitializationAttempted_) {
        graphicsInitializationAttempted_ = true;
        graphicsApiSuitable_ = false;
        updateModelStatus();
    }
    layoutPartControls();
}

void CarPreviewWidget::resizeEvent(QResizeEvent *event) {
    partDepthViewProjection_.reset();
    layoutOverlayControls();
    QOpenGLWidget::resizeEvent(event);
    framebufferBackingStore_ = isValid() && !event->size().isEmpty() ? backingStore() : nullptr;
}

void CarPreviewWidget::showEvent(QShowEvent *event) {
    QOpenGLWidget::showEvent(event);
    QTimer::singleShot(0, this, &CarPreviewWidget::refreshFramebufferForWindow);
}

void CarPreviewWidget::setLoadCarTextures(bool enabled) {
    if (loadCarTextures_ == enabled) {
        return;
    }
    loadCarTextures_ = enabled;
    if (loadedCarPath_.isEmpty()) {
        return;
    }
    const QString path = loadedCarPath_;
    const QString game = loadedCarGame_;
    loadCarAsync(path, [](bool loaded, const QString &error) {
        if (!loaded) {
            qWarning().noquote() << error;
        }
    }, game);
}

void CarPreviewWidget::refreshTheme() {
    paintMenuButton_->setIcon(assetIcon(QStringLiteral("ToolBucket.xpm")));
    partsMenuButton_->setIcon(assetIcon(QStringLiteral("PropertyDebug.xpm")));
    lodMenuButton_->setIcon(assetIcon(QStringLiteral("ImportCar.xpm")));
    layoutOverlayControls();
    update();
}

QMatrix4x4 CarPreviewWidget::cameraView() const {
    const float cp = std::cos(pitch_);
    const float sp = std::sin(pitch_);
    const float cy = std::cos(yaw_);
    const float sy = std::sin(yaw_);
    const QVector3D eye = target_ + distance_ * QVector3D(cp * sy, sp, cp * cy);
    QMatrix4x4 view;
    view.lookAt(eye, target_, QVector3D(0.0f, 1.0f, 0.0f));
    return view;
}

QMatrix4x4 CarPreviewWidget::cameraProjection() const {
    QMatrix4x4 projection;
    const int viewportWidth = previewViewportWidth();
    const int framingWidth = std::min(width(), height());
    const float aspect = height() > 0
        ? static_cast<float>(viewportWidth) / static_cast<float>(height())
        : 1.0f;
    const float nearPlane = std::max(0.01f, modelRadius_ * 0.02f);
    const float farPlane = modelRadius_ * 8.0f + distance_ * 2.0f;

    projection.perspective(45.0f, aspect, nearPlane, farPlane);
    if (activeMenu_ == PreviewMenu::Parts && viewportWidth < framingWidth) {
        const float scale = static_cast<float>(viewportWidth) / static_cast<float>(framingWidth);
        projection(0, 0) *= scale;
        projection(1, 1) *= scale;
    }

    return projection;
}

QSize CarPreviewWidget::liveryTextureSize() const {
    return QSize(kLiveryBaseTexWidth * liveryTextureScale_, kLiveryBaseTexHeight * liveryTextureScale_);
}

QTransform CarPreviewWidget::liveryWorldToScreen(const QSize &textureSize) const {
    QTransform transform;
    transform.translate(textureSize.width() * 0.5, textureSize.height() * 0.5);
    transform.scale(liveryTextureScale_, liveryTextureScale_);
    return transform;
}

void CarPreviewWidget::refreshFramebufferForWindow() {
    if (!isVisible() || size().isEmpty() || framebufferBackingStore_ == backingStore()) {
        return;
    }

    // The framebuffer texture belongs to the window's compositor even when the GL context is shared.
    QResizeEvent event(size(), size());
    resizeEvent(&event);
    update();
}

void CarPreviewWidget::fitCameraToModel() {
    const fls::ModelVec3 &mn = model_.boundsMin;
    const fls::ModelVec3 &mx = model_.boundsMax;
    target_ = QVector3D(-(mn.x + mx.x) * 0.5f, (mn.y + mx.y) * 0.5f, (mn.z + mx.z) * 0.5f);
    const QVector3D extent(mx.x - mn.x, mx.y - mn.y, mx.z - mn.z);
    modelRadius_ = std::max(0.001f, 0.5f * extent.length());
    distance_ = modelRadius_ * 2.6f;
    yaw_ = 0.6f;
    pitch_ = 0.25f;
}

void CarPreviewWidget::invalidateCachedLivery() {
    dirtySectionIds_.clear();
    projectedSectionCache_.clear();
    liveryDirty_ = true;
    invalidateExteriorPartPreviews();
}

void CarPreviewWidget::layoutOverlayControls() {
    if (lodMenuButton_ == nullptr) {
        return;
    }
    const int preferredWidth = std::clamp(width() * 2 / 5, kPreviewPanelMinimumWidth, kPreviewPanelMaximumWidth);
    const int minimumViewportWidth = std::max(width() / 2, kUiControlHeight + 2 * kPreviewMenuInset);
    const int panelWidth = std::min(preferredWidth, std::max(0, width() - minimumViewportWidth));

    sidePanel_->setGeometry(width() - panelWidth, 0, panelWidth, height());
    sidePanel_->setVisible(activeMenu_ != PreviewMenu::None);
    partsScroll_->setEnabled(!modelLoadPending_);

    lodMenuButton_->move(width() - kPreviewMenuInset - lodMenuButton_->width(), kPreviewMenuInset);
    partsMenuButton_->move(lodMenuButton_->x() - kUiSpacing - partsMenuButton_->width(), kPreviewMenuInset);
    paintMenuButton_->move(partsMenuButton_->x() - kUiSpacing - paintMenuButton_->width(), kPreviewMenuInset);

    const int headingRightInset = width() - paintMenuButton_->x() + kUiSpacing;
    const int headingWidth = menuHeading_->fontMetrics().horizontalAdvance(menuHeading_->text());
    const bool headingFits = headingWidth + kUiMargin + headingRightInset <= panelWidth;

    menuHeading_->setContentsMargins(kUiMargin, headingFits ? 0 : kPreviewMenuHeaderHeight,
        headingFits ? headingRightInset : kUiMargin, 0);
    menuHeading_->setFixedHeight(kPreviewMenuHeaderHeight + (headingFits ? 0 : kUiControlHeight));

    referenceNote_->setWordWrap(false);
    const QSize singleLineSize = referenceNote_->sizeHint();
    const int viewportWidth = previewViewportWidth();
    const int noteWidth = std::min(singleLineSize.width(),
        std::min(viewportWidth, paintMenuButton_->x()) - referenceNote_->x() - kUiSpacing);

    referenceNote_->setVisible(noteWidth >= kUiControlHeight);
    if (noteWidth >= kUiControlHeight) {
        const bool wrap = noteWidth < singleLineSize.width();

        referenceNote_->setWordWrap(wrap);
        referenceNote_->resize(noteWidth, wrap ? referenceNote_->heightForWidth(noteWidth) : singleLineSize.height());
    }

    if (modelStatus_ != nullptr) {
        modelStatus_->adjustSize();
        modelStatus_->move(
            std::max(0, (viewportWidth - modelStatus_->width()) / 2),
            std::max(0, (height() - modelStatus_->height()) / 2));
        modelStatus_->raise();
    }

    sidePanel_->raise();
    paintMenuButton_->raise();
    partsMenuButton_->raise();
    lodMenuButton_->raise();
    layoutPartControls();
}

void CarPreviewWidget::updateModelStatus() {
    if (modelStatus_ == nullptr) {
        return;
    }

    QString status;
    if (graphicsInitializationAttempted_ && !graphicsApiSuitable_) {
        status = QStringLiteral("No suitable graphics API");
    } else if (!carRenderer_.hasModel()) {
        status = modelLoadPending_ || modelUploadPending_
            ? QStringLiteral("Loading model")
            : QStringLiteral("No model found");
    }

    modelStatus_->setText(status);
    modelStatus_->setVisible(!status.isEmpty());
    if (!transparentBackground_) {
        syncLodControl();
    }
    layoutOverlayControls();
}

void CarPreviewWidget::setPreviewMenu(PreviewMenu menu) {
    if (activeMenu_ == menu) {
        return;
    }
    if (paintPopup_) {
        paintPopup_->close();
    }
    activeMenu_ = menu;
    partSelector_->cancelSelection();
    partDepthViewProjection_.reset();
    paintMenuButton_->setChecked(menu == PreviewMenu::Paint);
    partsMenuButton_->setChecked(menu == PreviewMenu::Parts);
    lodMenuButton_->setChecked(menu == PreviewMenu::Lod);
    switch (menu) {
    case PreviewMenu::None:
        break;
    case PreviewMenu::Paint:
        menuHeading_->setText(QStringLiteral("Paint slots"));
        menuPages_->setCurrentWidget(paintScroll_);
        break;
    case PreviewMenu::Parts:
        menuHeading_->setText(QStringLiteral("Parts"));
        menuPages_->setCurrentWidget(partsScroll_);
        break;
    case PreviewMenu::Lod:
        menuHeading_->setText(QStringLiteral("Level of detail"));
        menuPages_->setCurrentWidget(lodScroll_);
        break;
    }
    layoutOverlayControls();
    update();
}

int CarPreviewWidget::previewViewportWidth() const {
    if (transparentBackground_ || activeMenu_ == PreviewMenu::None) {
        return width();
    }
    return std::max(1, width() - sidePanel_->width());
}

void CarPreviewWidget::resetPartSelections(const fls::LiveryCarParts *parts, bool restoreWheels) {
    auto selections = fls::restoreCarPartSelections(model_, parts ? parts->partOptions : QHash<int, int>{});
    individualPartOptions_ = std::move(selections.individual);
    selectedPartOptions_ = std::move(selections.active);
    if (wheelPreview_ && restoreWheels) {
        const auto *wheels = parts && parts->wheels ? &*parts->wheels : nullptr;
        const int body = selectedPartOptions_.value(fls::car_part_types::CarBody, -1);
        if (restoreWheelGeometry(model_, *wheelPreview_, wheels, body, false)) {
            wheelPreviewBakeState_.reset();
            modelUploadPending_ = true;
        }
    }
    syncWheelPartSelections();
    carRenderer_.setPartSelections(selectedPartOptions_);
    rebuildPartControls();
    rebuildWheelSizingControls();
}

void CarPreviewWidget::syncWheelPartSelections() {
    if (!wheelPreview_) return;
    for (int partType : kWheelSelectors) {
        const auto &axle = wheelPreview_->axles[isFrontWheelSelector(partType) ? 0 : 1];
        const int id = isRimSelector(partType) ? axle.rimId : wheelPreview_->tireId;
        selectedPartOptions_.insert(partType, id);
        individualPartOptions_.insert(partType, id);
    }
}

void CarPreviewWidget::restoreProjectPartSelections() {
    if (!hasModel() || !project_ || !project_->isLivery
        || !matchesTargetCar(project_->carId, model_, loadedCarPath_, loadedCarGame_)) {
        return;
    }
    const auto *parts = partsForModel(project_->liveryCarParts, project_->carId, model_, loadedCarPath_, loadedCarGame_);
    resetPartSelections(parts, true);
    invalidatePartPreviews();
    switchCarUnwrapOverlay();
    rebuildColorsPanel();
    Q_EMIT unwrapOverlayChanged();
    update();
}

void CarPreviewWidget::saveProjectPartSelections() {
    if (!state_ || !project_ || state_->project() != project_ || !project_->isLivery
        || !matchesTargetCar(project_->carId, model_, loadedCarPath_, loadedCarGame_)) {
        return;
    }
    fls::LiveryCarParts parts;
    parts.game = loadedCarGame_;
    parts.modelCode = previewModelCode(model_, loadedCarPath_);
    for (int partType : fls::kSelectableCarPartTypes) {
        const int id = (partType == fls::car_part_types::CarBody ? selectedPartOptions_ : individualPartOptions_)
            .value(partType, -1);
        if (id >= 0) parts.partOptions.insert(partType, id);
    }
    if (wheelPreview_) {
        parts.wheels = wheelPartSelections(*wheelPreview_);
    } else if (project_->liveryCarParts && project_->liveryCarParts->matchesModel(parts.game, parts.modelCode)) {
        parts.wheels = project_->liveryCarParts->wheels;
    }
    if (project_->liveryCarParts == parts) return;
    state_->beginProjectEdit();
    project_->liveryCarParts = std::move(parts);
    state_->commitProjectEdit();
}

void CarPreviewWidget::switchCarUnwrapOverlay() {
    if (selectedLodIndex_ < 0
        || selectedLodIndex_ >= static_cast<int>(carUnwrapOverlaySets_.size())) {
        carUnwrapOverlay_ = {};
        return;
    }
    carUnwrapOverlay_ = carUnwrapOverlaySets_[
        static_cast<size_t>(selectedLodIndex_)].selected(selectedPartOptions_);
}

void CarPreviewWidget::mousePressEvent(QMouseEvent *event) {
    lastMousePos_ = event->pos();
}

void CarPreviewWidget::mouseMoveEvent(QMouseEvent *event) {
    const QPoint delta = event->pos() - lastMousePos_;
    lastMousePos_ = event->pos();
    if (event->buttons() & Qt::LeftButton) {
        yaw_ -= delta.x() * 0.01f;
        pitch_ = std::clamp(pitch_ + delta.y() * 0.01f, -1.5f, 1.5f);
        update();
    } else if (event->buttons() & Qt::MiddleButton) {
        const QMatrix4x4 view = cameraView();
        const QVector3D right(view(0, 0), view(0, 1), view(0, 2));
        const QVector3D up(view(1, 0), view(1, 1), view(1, 2));
        const float k = distance_ * 0.0025f;
        target_ += right * (-delta.x() * k) + up * (delta.y() * k);
        update();
    }
}

void CarPreviewWidget::wheelEvent(QWheelEvent *event) {
    const double steps = event->angleDelta().y() / 120.0;
    distance_ = std::clamp(distance_ * static_cast<float>(std::pow(0.88, steps)),
                           modelRadius_ * 0.1f, modelRadius_ * 40.0f);
    update();
}

void CarPreviewWidget::cycleDebugMode() {
    carRenderer_.setDebugMode((carRenderer_.debugMode() + 1) % 3);
    update();
}

} // namespace gui
