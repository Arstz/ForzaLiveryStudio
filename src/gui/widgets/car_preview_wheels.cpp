#include "car_preview_wheels.h"

#include "car_preview_widget.h"
#include "car_registry.h"
#include "game_paths.h"
#include "gui_assets.h"
#include "model_bundle.h"
#include "theme_manager.h"
#include "zip_extract.h"

#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFormLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QMessageBox>
#include <QRegularExpression>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>

namespace gui {
namespace {

constexpr float kMetresPerInch = 0.0254f;
constexpr float kMetresPerMillimetre = 0.001f;
constexpr float kPercent = 0.01f;
constexpr int kWheelTemplateCacheLimit = 64;
constexpr int kFrontRimDiameterPart = 10;
constexpr int kRearRimDiameterPart = 11;
constexpr int kFrontTireWidthPart = 38;
constexpr int kRearTireWidthPart = 39;
const QString kFallbackStockTire = QStringLiteral("tire_b");

QJsonObject readCatalog(const QString &name) {
    QFile file(assetPath(QStringLiteral("cars/") + name));
    if (!file.open(QIODevice::ReadOnly)) return {};

    return QJsonDocument::fromJson(file.readAll()).object();
}

const QJsonObject &rimCatalog() {
    static const QJsonObject catalog = readCatalog(QStringLiteral("rim_ids.json"));

    return catalog;
}

QJsonObject forGame(QJsonObject entry, const QString &game) {
    const auto overrides = entry.value(QStringLiteral("games")).toObject().value(game).toObject();
    for (auto field = overrides.begin(); field != overrides.end(); ++field) entry.insert(field.key(), field.value());

    return entry;
}

QStringList wheelLibraries(const QString &sourcePath, const QString &gameFolder) {
    QStringList libraries;
    QStringList carsDirectories = fls::gameCarsDirs(gameFolder);
    QString mediaDirectory = fls::gameMediaDir(gameFolder);
    QDir sourceDirectory = QFileInfo(sourcePath).absoluteDir();
    const auto addLibrary = [&libraries](const QString &carsDirectory) {
        const QString path = fls::gameAssetFilePath(QDir(carsDirectory), QStringLiteral("_library/scene"));
        if (QFileInfo(path).isDir() && !libraries.contains(path, Qt::CaseInsensitive)) {
            libraries.push_back(path);
        }
    };

    if (carsDirectories.isEmpty()) {
        do {
            addLibrary(sourceDirectory.absolutePath());
            if (sourceDirectory.dirName().compare(QStringLiteral("media"), Qt::CaseInsensitive) == 0) {
                mediaDirectory = sourceDirectory.absolutePath();
                carsDirectories = fls::gameCarsDirs(mediaDirectory);
                break;
            }
        } while (sourceDirectory.cdUp());
    } else {
        const QString source = sourceDirectory.absolutePath() + QLatin1Char('/');
        const auto loadedCarsDirectory = std::find_if(carsDirectories.begin(), carsDirectories.end(),
            [&source](const QString &path) { return source.startsWith(path + QLatin1Char('/'), Qt::CaseInsensitive); });
        if (loadedCarsDirectory != carsDirectories.end()) {
            std::rotate(carsDirectories.begin(), loadedCarsDirectory, loadedCarsDirectory + 1);
        }
    }
    for (const QString &carsDirectory : carsDirectories) {
        addLibrary(carsDirectory);
    }
    if (!mediaDirectory.isEmpty()) {
        addLibrary(fls::gameAssetFilePath(QDir(mediaDirectory), QStringLiteral("base/Cars")));
    }

    return libraries;
}

QString tireArchive(const QString &name) {
    static const std::array<std::pair<const char *, const char *>, 12> kCompounds = {{
        {"Hot Wheels", "tire_semi_slick_Horizon"},
        {"Horizon", "tire_semi_slick_Horizon"},
        {"Semi.Slick", "tire_semi_slick"},
        {"Slick", "tire_slick"},
        {"Offroad", "tire_offRoad"},
        {"Rally", "tire_rally"},
        {"Snow", "tire_snow"},
        {"Drag", "tire_drag"},
        {"Drift", "tire_sport"},
        {"White.Wall", "tire_vintage_WhiteWall"},
        {"Vintage", "tire_vintage_race"},
        {"Sport", "tire_sport"},
    }};
    for (const auto &[pattern, archive] : kCompounds) {
        if (name.contains(QRegularExpression(QString::fromLatin1(pattern), QRegularExpression::CaseInsensitiveOption))) {
            return QString::fromLatin1(archive);
        }
    }
    if (name.contains(QStringLiteral("Race"), Qt::CaseInsensitive)) return QStringLiteral("tire_semi_slick");
    if (name.contains(QStringLiteral("Road"), Qt::CaseInsensitive)) return QStringLiteral("tire_road");

    return QStringLiteral("tire_street");
}

QString stockTireArchive(const QString &label) {
    static const QRegularExpression kStockCompound(
        QStringLiteral(R"(^Stock Tire Compound \(([A-Za-z0-9_]+)\)$)"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = kStockCompound.match(label);

    return match.hasMatch() ? QStringLiteral("tire_") + match.captured(1) : QString();
}

QString wheelArchivePath(const QStringList &libraries, const QString &archive, bool rim) {
    const QString relativePath = (rim ? QStringLiteral("wheels/") : QStringLiteral("tires/"))
        + archive + QStringLiteral(".zip");

    for (const QString &library : libraries) {
        const QString path = fls::gameAssetFilePath(QDir(library), relativePath);
        if (QFileInfo(path).isFile()) {
            return path;
        }
    }

    return {};
}

std::shared_ptr<const fls::CarModel> cacheWheelTemplate(WheelTemplateCache &cache, const QString &key,
    std::shared_ptr<const fls::CarModel> model) {
    const QMutexLocker lock(&cache.mutex);
    const auto cached = cache.models.constFind(key);

    if (cached != cache.models.cend()) return *cached;
    if (cache.models.size() >= kWheelTemplateCacheLimit) cache.models.erase(cache.models.begin());
    cache.models.insert(key, model);

    return model;
}

std::shared_ptr<const fls::CarModel> wheelTemplate(const WheelPreviewState &state, const QString &archive,
                                                  bool left, bool rim, QString *error) {
    QString path = wheelArchivePath(state.libraryPaths, archive, rim);
    if (path.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("Wheel archive %1.zip was not found.").arg(archive);
        }
        return {};
    }
    const QString key = path + (left ? QStringLiteral("|L") : QStringLiteral("|R"));

    {
        const QMutexLocker lock(&state.templates->mutex);
        const auto cached = state.templates->models.constFind(key);

        if (cached != state.templates->models.cend()) return *cached;
    }
    QStringList entries = fls::listZipEntries(path, error);
    const auto findEntry = [rim, left](const QStringList &names) {
        const QString suffix = rim ? QStringLiteral("WheelLF.modelbin")
            : (left ? QStringLiteral("L_") : QStringLiteral("R_"));
        const auto found = std::find_if(names.cbegin(), names.cend(), [&suffix, rim](const QString &name) {
            return name.endsWith(QStringLiteral(".modelbin"), Qt::CaseInsensitive)
                && (rim ? name.endsWith(suffix, Qt::CaseInsensitive) : name.contains(suffix, Qt::CaseInsensitive));
        });

        return found == names.cend() ? QString() : *found;
    };
    QString entry = findEntry(entries);
    if (entry.isEmpty() && !rim && !left) {
        const QString rightPath = wheelArchivePath(state.libraryPaths,
            QString(archive).replace(QStringLiteral("tire_"), QStringLiteral("tireR_")), rim);
        if (!rightPath.isEmpty()) {
            path = rightPath;
            entries = fls::listZipEntries(path, error);
            entry = findEntry(entries);
        }
    }
    if (entry.isEmpty() && !rim && !left) {
        const auto fallback = wheelTemplate(state, archive, true, false, error);
        if (fallback) {
            if (error != nullptr) error->clear();
            return cacheWheelTemplate(*state.templates, key, fallback);
        }

        return {};
    }
    if (entry.isEmpty()) return {};
    try {
        auto model = std::make_shared<fls::CarModel>(fls::decodeModel(fls::parseModelBundle(
            fls::readZipEntry(path, entry, error))));
        if (model->meshes.empty()) return {};
        if (!rim) {
            for (auto &mesh : model->meshes) mesh.sourceModelPath = path;
            resolveTireTemplateMaterials(*model, path, state.loadCarTextures);
        }
        return cacheWheelTemplate(*state.templates, key, std::move(model));
    } catch (const std::exception &failure) {
        if (error != nullptr) *error = QString::fromUtf8(failure.what());
    }

    return {};
}

const WheelStyleOption *styleOption(const QVector<WheelStyleOption> &options, int id) {
    const auto found = std::find_if(options.cbegin(), options.cend(), [id](const auto &option) { return option.id == id; });

    return found == options.cend() ? nullptr : &*found;
}

bool wheelMesh(const fls::CarMesh &mesh) {
    QString path = mesh.sourceModelPath;
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));

    return isWheelSelector(mesh.carPartType) || path.contains(QStringLiteral("/wheels/"), Qt::CaseInsensitive)
        || path.contains(QStringLiteral("/tires/"), Qt::CaseInsensitive);
}

float tireRadius(const fls::AxleSizing &sizing) {
    return sizing.rimDiameterInches * kMetresPerInch * 0.5f
        + sizing.tireWidthMillimetres * kMetresPerMillimetre * sizing.tireAspectPercent * kPercent;
}

void fitTireAspect(const fls::AxleSizing &stock, fls::AxleSizing &sizing) {
    sizing.tireAspectPercent = std::max(1.0f,
        (tireRadius(stock) - sizing.rimDiameterInches * kMetresPerInch * 0.5f)
            / (sizing.tireWidthMillimetres * kMetresPerMillimetre * kPercent));
}

void resizeStockRim(fls::CarMesh &mesh, const fls::CarWheelMount &mount,
                    const fls::AxleSizing &stock, const fls::AxleSizing &sizing) {
    const QVector3D center(mount.transform.m[12], mount.transform.m[13], mount.transform.m[14]);
    const float side = mount.left ? -1.0f : 1.0f;
    const QVector3D target(side * (sizing.trackOuterMetres - sizing.tireWidthMillimetres * kMetresPerMillimetre) * 0.5f,
        center.y() + tireRadius(sizing) - tireRadius(stock), center.z());
    const float widthScale = sizing.tireWidthMillimetres / stock.tireWidthMillimetres;
    const float radiusScale = sizing.rimDiameterInches / stock.rimDiameterInches;

    for (auto &point : mesh.positions) {
        point = mesh.boneTransform.transformPoint(point);
        point = {target.x() + (point.x - center.x()) * widthScale,
            target.y() + (point.y - center.y()) * radiusScale, target.z() + (point.z - center.z()) * radiusScale};
    }
    for (auto &normal : mesh.normals) {
        normal = mesh.boneTransform.transformVector(normal);
        const QVector3D scaled = QVector3D(normal.x / widthScale, normal.y / radiusScale, normal.z / radiusScale).normalized();
        normal = {scaled.x(), scaled.y(), scaled.z()};
    }
    mesh.tangentChannels.clear();
    mesh.boneTransform = {};
}

fls::CarModel buildRimPreviewGeometry(const WheelPreviewState &state, bool front, int rimId, QString *error = nullptr) {
    const auto *option = styleOption(state.rims, rimId);
    const auto &stock = front ? state.stockSizing.front : state.stockSizing.rear;
    const auto &sizing = front ? state.sizing.front : state.sizing.rear;
    fls::CarModel result;
    const bool stockRim = rimId == kStockRimStyle;

    if (option == nullptr) return result;
    const auto rim = stockRim ? std::shared_ptr<const fls::CarModel>{}
        : wheelTemplate(state, option->archive, true, true, error);
    if (!stockRim && !rim) return result;
    for (auto mount : state.mounts) {
        if (mount.front != front) continue;
        if (stockRim) {
            for (const auto &source : state.stockRims) {
                if (source.modelInstanceId != mount.instanceId) continue;
                auto mesh = source;
                resizeStockRim(mesh, mount, stock, sizing);
                result.meshes.push_back(std::move(mesh));
            }
        } else {
            mount.transform.m[12] = (mount.left ? -1.0f : 1.0f)
                * (sizing.trackOuterMetres - sizing.tireWidthMillimetres * kMetresPerMillimetre) * 0.5f;
            mount.transform.m[13] += tireRadius(sizing) - tireRadius(stock);
            fls::appendCarRim(result, *rim, mount, sizing);
        }
        result.wheelMounts.push_back(mount);
    }
    for (auto &mesh : result.meshes) {
        mesh.carPartType = front ? kFrontRimSelector : kRearRimSelector;
        mesh.partOptionIds = {rimId};
        mesh.stockPart = true;
        if (stockRim) continue;
        mesh.sourceModelPath = QStringLiteral("_library/scene/wheels/") + option->archive;
        for (const auto &source : state.stockRims) {
            if (source.materialName.compare(mesh.materialName, Qt::CaseInsensitive) == 0 && source.material) {
                mesh.material = source.material;
                break;
            }
        }
    }

    return result;
}

} // namespace

bool isWheelSelector(int partType) {
    return std::find(kWheelSelectors.cbegin(), kWheelSelectors.cend(), partType) != kWheelSelectors.cend();
}

bool isFrontWheelSelector(int partType) {
    return partType == kFrontRimSelector || partType == kTireSelector;
}

bool isRimSelector(int partType) {
    return partType == kFrontRimSelector || partType == kRearRimSelector;
}

bool selectWheelPreviewStyle(WheelPreviewState &state, int partType, int optionId) {
    if (!isWheelSelector(partType)) return false;
    if (partType == kTireSelector) {
        if (state.tireId == optionId || styleOption(state.tires, optionId) == nullptr) return false;
        state.tireId = optionId;

        return true;
    }
    if (styleOption(state.rims, optionId) == nullptr) return false;
    if (!state.independentRimStyles) {
        if (state.axles[0].rimId == optionId && state.axles[1].rimId == optionId) return false;
        for (auto &axle : state.axles) axle.rimId = optionId;

        return true;
    }
    auto &axle = state.axles[isFrontWheelSelector(partType) ? 0 : 1];
    if (axle.rimId == optionId) return false;
    axle.rimId = optionId;

    return true;
}

namespace {

fls::CarModel buildSelectedWheelGeometry(const WheelPreviewState &state, QString *error = nullptr) {
    auto front = buildWheelPreviewGeometry(state, true, state.axles[0].rimId, state.tireId, error);
    if (front.meshes.empty()) return {};
    auto rear = buildWheelPreviewGeometry(state, false, state.axles[1].rimId, state.tireId, error);
    if (rear.meshes.empty()) return {};
    front.meshes.insert(front.meshes.end(), std::make_move_iterator(rear.meshes.begin()),
        std::make_move_iterator(rear.meshes.end()));

    return front;
}

} // namespace

QString stockRimModel(const QString &carModel, const QString &game) {
    const auto &catalog = rimCatalog();
    const QString version = game.isEmpty() ? QStringLiteral("FH1") : game.toUpper();
    const QJsonObject assignments = catalog.value(QStringLiteral("games")).toObject()
        .value(version).toObject().value(QStringLiteral("stock_rims")).toObject();
    const auto &cars = sharedCarRegistry();
    for (auto car = assignments.begin(); car != assignments.end(); ++car) {
        if (cars.modelCode(car.key().toInt(), version).compare(carModel, Qt::CaseInsensitive) != 0) continue;
        const auto rim = catalog.value(QStringLiteral("rims")).toObject()
            .value(QString::number(car.value().toInt())).toObject();

        return forGame(rim, version).value(QStringLiteral("model")).toString();
    }

    return {};
}

std::shared_ptr<WheelPreviewState> prepareWheelPreview(
    const fls::CarModel &model, const QString &sourcePath, const QString &game, const fls::WheelSizing &sizing,
    const QString &gameFolder) {
    auto state = std::make_shared<WheelPreviewState>();
    const auto &catalog = rimCatalog();
    const auto parts = readCatalog(QStringLiteral("part_names.json"));
    const auto cars = readCatalog(QStringLiteral("car_ids.json"));
    const QString version = game.isEmpty() ? QStringLiteral("FH6") : game.toUpper();
    QString carId;

    state->stockSizing = sizing;
    state->independentRimStyles = !game.isEmpty() && version == QStringLiteral("FH6");
    state->sizing = sizing;
    state->mounts = model.wheelMounts;
    state->libraryPaths = wheelLibraries(sourcePath, gameFolder);
    if (state->mounts.empty() || state->libraryPaths.isEmpty()) return {};
    for (const auto &mesh : model.meshes) {
        QString path = mesh.sourceModelPath;
        path.replace(QLatin1Char('\\'), QLatin1Char('/'));
        if (path.contains(QStringLiteral("/wheels/"), Qt::CaseInsensitive)) state->stockRims.push_back(mesh);
    }
    for (const auto &option : model.partOptions) {
        if (option.partType == fls::car_part_types::CarBody) state->bodyIds.push_back(option.id);
    }
    std::sort(state->bodyIds.begin(), state->bodyIds.end());
    for (auto car = cars.begin(); car != cars.end(); ++car) {
        if (forGame(car.value().toObject(), version).value(QStringLiteral("model")).toString()
            .compare(model.mediaName, Qt::CaseInsensitive) == 0) {
            carId = car.key();
            break;
        }
    }
    for (auto car = parts.begin(); car != parts.end(); ++car) {
        if (car.key().compare(model.mediaName, Qt::CaseInsensitive) == 0) {
            state->partNames = forGame(car.value().toObject(), version);
            break;
        }
    }
    state->rims.push_back({QStringLiteral("Stock"), {}, kStockRimStyle});
    const auto gameRules = catalog.value(QStringLiteral("games")).toObject().value(version).toObject();
    const bool locked = gameRules.value(QStringLiteral("car_restrictions")).toObject().value(carId).toObject()
        .value(QStringLiteral("no_rim_styles")).toInt() != 0;
    const auto rims = catalog.value(QStringLiteral("rims")).toObject();
    if (!locked) {
        for (auto rim = rims.begin(); rim != rims.end(); ++rim) {
            const auto value = forGame(rim.value().toObject(), version);
            const QString archive = value.value(QStringLiteral("model")).toString();
            const QStringList versions = value.value(QStringLiteral("version")).toString().split(QStringLiteral(", "));
            if (value.value(QStringLiteral("stock")).toBool() || !versions.contains(version)
                || wheelArchivePath(state->libraryPaths, archive, true).isEmpty()) continue;
            const auto manufacturer = forGame(catalog.value(QStringLiteral("manufacturers")).toObject()
                .value(QString::number(value.value(QStringLiteral("manufacturer")).toInt())).toObject(), version);
            const QString brand = manufacturer.value(QStringLiteral("name")).toString();
            QString name = value.value(QStringLiteral("name")).toString();
            if (name.isEmpty()) name = archive;
            if (!brand.isEmpty() && !name.startsWith(brand, Qt::CaseInsensitive)) name.prepend(brand + QLatin1Char(' '));
            state->rims.push_back({name, archive, rim.key().toInt()});
        }
    }
    std::sort(state->rims.begin() + 1, state->rims.end(), [](const auto &first, const auto &second) {
        return first.name.localeAwareCompare(second.name) < 0;
    });
    static const QRegularExpression kCompound(QStringLiteral(R"(^8:(\d+)$)"));
    bool selectedAuthoredStock = false;
    for (auto part = state->partNames.begin(); part != state->partNames.end(); ++part) {
        const auto match = kCompound.match(part.key());
        if (!match.hasMatch()) continue;
        const QString name = part.value().toString();
        const QString authoredArchive = stockTireArchive(name);
        const bool authoredStock = !authoredArchive.isEmpty()
            && !wheelArchivePath(state->libraryPaths, authoredArchive, false).isEmpty();
        QString archive = authoredStock ? authoredArchive : tireArchive(name);
        const bool stock = name.startsWith(QStringLiteral("Stock"), Qt::CaseInsensitive);
        const int id = match.captured(1).toInt();

        if (wheelArchivePath(state->libraryPaths, archive, false).isEmpty()) {
            if (!stock || wheelArchivePath(state->libraryPaths, kFallbackStockTire, false).isEmpty()) continue;
            archive = kFallbackStockTire;
        }
        state->tires.push_back({name, archive, id});
        if (stock && (authoredStock || !selectedAuthoredStock)) {
            state->tireId = id;
            selectedAuthoredStock = authoredStock;
        }
    }
    if (styleOption(state->tires, state->tireId) == nullptr) {
        state->tires.push_back({QStringLiteral("Stock"), kFallbackStockTire, state->tireId});
    }
    std::sort(state->tires.begin(), state->tires.end(), [&state](const auto &first, const auto &second) {
        if ((first.id == state->tireId) != (second.id == state->tireId)) return first.id == state->tireId;
        return first.name.localeAwareCompare(second.name) < 0;
    });
    state->stockTireId = state->tireId;

    return state;
}

void installWheelPartOptions(fls::CarModel &model, const WheelPreviewState &state) {
    model.partOptions.erase(std::remove_if(model.partOptions.begin(), model.partOptions.end(), [](const auto &option) {
        return isWheelSelector(option.partType);
    }), model.partOptions.end());
    for (int partType : kWheelSelectors) {
        if (partType == kRearRimSelector && !state.independentRimStyles) continue;
        const auto &options = isRimSelector(partType) ? state.rims : state.tires;
        for (qsizetype index = 0; index < options.size(); ++index) {
            fls::CarPartOption option;
            option.partType = partType;
            option.id = options[index].id;
            option.level = static_cast<int>(index);
            option.stock = option.id == (isRimSelector(partType) ? kStockRimStyle : state.stockTireId);
            option.parentIsStock = true;
            option.modelPaths.push_back(options[index].archive.isEmpty() ? QStringLiteral("stock") : options[index].archive);
            model.partOptions.push_back(std::move(option));
        }
    }
    const auto tag = [&state](std::vector<fls::CarMesh> &meshes) {
        for (auto &mesh : meshes) {
            if (!wheelMesh(mesh)) continue;
            QString path = mesh.sourceModelPath;
            path.replace(QLatin1Char('\\'), QLatin1Char('/'));
            fls::ModelBounds bounds;
            bounds.include(mesh);
            const bool front = bounds.minimum.z + bounds.maximum.z >= 0.0f;
            const bool rim = path.contains(QStringLiteral("/wheels/"), Qt::CaseInsensitive);
            const auto &axle = state.axles[front ? 0 : 1];
            mesh.carPartType = rim ? (front ? kFrontRimSelector : kRearRimSelector)
                : kTireSelector;
            mesh.partOptionIds = {rim ? axle.rimId : state.tireId};
        }
    };
    tag(model.meshes);
    for (auto &meshes : model.additionalLodMeshes) tag(meshes);
}

QVector<WheelSizeOption> wheelSizeOptions(const WheelPreviewState &state, bool front, bool diameter, int bodyOptionId) {
    const fls::AxleSizing &stock = front ? state.stockSizing.front : state.stockSizing.rear;
    const int partType = diameter ? (front ? kFrontRimDiameterPart : kRearRimDiameterPart)
        : (front ? kFrontTireWidthPart : kRearTireWidthPart);
    const QString prefix = QString::number(partType) + QLatin1Char(':');
    const float stockValue = diameter ? stock.rimDiameterInches : stock.tireWidthMillimetres;
    QVector<WheelSizeOption> options;
    const QRegularExpression number(diameter ? QStringLiteral(R"(^([\d.]+)\s+in\b)") : QStringLiteral(R"(^([\d.]+)\s+mm\b)"));
    QVector<int> stockIds;
    int familyStart = 0;
    int familyEnd = std::numeric_limits<int>::max();

    for (auto part = state.partNames.begin(); part != state.partNames.end(); ++part) {
        if (!part.key().startsWith(prefix) || !part.value().toString().startsWith(QStringLiteral("Stock"))) continue;
        const int id = part.key().mid(prefix.size()).toInt();
        stockIds.push_back(id);
    }
    std::sort(stockIds.begin(), stockIds.end());
    const qsizetype bodyIndex = state.bodyIds.indexOf(bodyOptionId);
    if (!stockIds.isEmpty()) {
        const qsizetype index = stockIds.size() == state.bodyIds.size() && bodyIndex >= 0 ? bodyIndex : 0;
        familyStart = stockIds[index];
        if (index + 1 < stockIds.size()) familyEnd = stockIds[index + 1];
    }
    options.push_back({QStringLiteral("Stock (%1 %2)").arg(stockValue).arg(diameter ? QStringLiteral("in") : QStringLiteral("mm")), familyStart, stockValue});
    for (auto part = state.partNames.begin(); part != state.partNames.end(); ++part) {
        if (!part.key().startsWith(prefix)) continue;
        const int id = part.key().mid(prefix.size()).toInt();
        const auto match = number.match(part.value().toString());
        if (!match.hasMatch() || id < familyStart || id >= familyEnd) continue;
        const float value = match.captured(1).toFloat();
        const bool present = std::any_of(options.cbegin(), options.cend(), [value](const auto &option) {
            return qFuzzyCompare(value, option.value);
        });
        if (value > 0 && !present) {
            options.push_back({QStringLiteral("%1 %2").arg(value).arg(diameter ? QStringLiteral("in") : QStringLiteral("mm")), id, value});
        }
    }
    std::sort(options.begin() + 1, options.end(), [](const auto &first, const auto &second) { return first.value < second.value; });

    return options;
}

bool normalizeWheelPreviewSizing(WheelPreviewState &state, int bodyOptionId) {
    bool changed = false;

    for (bool front : {true, false}) {
        auto &sizing = front ? state.sizing.front : state.sizing.rear;
        const auto &stock = front ? state.stockSizing.front : state.stockSizing.rear;
        for (bool diameter : {true, false}) {
            const auto options = wheelSizeOptions(state, front, diameter, bodyOptionId);
            float &value = diameter ? sizing.rimDiameterInches : sizing.tireWidthMillimetres;
            const bool available = std::any_of(options.cbegin(), options.cend(), [value](const auto &option) {
                return qFuzzyCompare(value, option.value);
            });
            if (!available && !options.isEmpty()) {
                value = options.front().value;
                changed = true;
            }
        }
        fitTireAspect(stock, sizing);
    }

    return changed;
}

fls::LiveryWheelParts wheelPartSelections(const WheelPreviewState &state) {
    return {
        {state.axles[0].rimId, state.sizing.front.rimDiameterInches, state.sizing.front.tireWidthMillimetres},
        {state.axles[1].rimId, state.sizing.rear.rimDiameterInches, state.sizing.rear.tireWidthMillimetres},
        state.tireId,
    };
}

bool restoreWheelGeometry(fls::CarModel &model, WheelPreviewState &state,
    const fls::LiveryWheelParts *parts, int bodyOptionId, bool initialLoad) {
    const auto previous = wheelPartSelections(state);
    const auto previousAxles = state.axles;
    const auto previousSizing = state.sizing;
    bool geometryChanged = false;
    const auto restore = [&](const fls::LiveryWheelParts *saved) {
        state.axles = {};
        state.tireId = state.stockTireId;
        state.sizing = state.stockSizing;
        if (saved != nullptr) {
            selectWheelPreviewStyle(state, kFrontRimSelector, saved->front.rimId);
            if (state.independentRimStyles) selectWheelPreviewStyle(state, kRearRimSelector, saved->rear.rimId);
            selectWheelPreviewStyle(state, kTireSelector, saved->tireId);
            if (saved->front.rimDiameterInches > 0.0f) state.sizing.front.rimDiameterInches = saved->front.rimDiameterInches;
            if (saved->rear.rimDiameterInches > 0.0f) state.sizing.rear.rimDiameterInches = saved->rear.rimDiameterInches;
            if (saved->front.tireWidthMillimetres > 0.0f) state.sizing.front.tireWidthMillimetres = saved->front.tireWidthMillimetres;
            if (saved->rear.tireWidthMillimetres > 0.0f) state.sizing.rear.tireWidthMillimetres = saved->rear.tireWidthMillimetres;
            normalizeWheelPreviewSizing(state, bodyOptionId);
        }
        if (!initialLoad && wheelPartSelections(state) == previous) return true;
        const auto geometry = buildSelectedWheelGeometry(state);
        if (geometry.meshes.empty()) return false;
        replaceWheelPreviewGeometry(model, geometry);
        geometryChanged = true;

        return true;
    };

    if (!restore(parts) && (parts == nullptr || !restore(nullptr))) {
        state.axles = previousAxles;
        state.tireId = previous.tireId;
        state.sizing = previousSizing;
    }

    return geometryChanged;
}

fls::CarModel buildWheelPreviewGeometry(const WheelPreviewState &state, bool front, int rimId, int tireId, QString *error) {
    const auto *tireOption = styleOption(state.tires, tireId);

    if (tireOption == nullptr) return {};
    auto result = buildRimPreviewGeometry(state, front, rimId, error);
    if (result.meshes.empty()) return result;
    const auto left = wheelTemplate(state, tireOption->archive, true, false, error);
    const auto right = wheelTemplate(state, tireOption->archive, false, false, error);
    if (!left || !right) return {};
    const size_t firstTire = result.meshes.size();
    fls::appendApproximateTires(result, *left, *right, state.sizing);
    for (size_t index = firstTire; index < result.meshes.size(); ++index) {
        auto &mesh = result.meshes[index];
        mesh.carPartType = kTireSelector;
        mesh.partOptionIds = {tireId};
        mesh.sourceModelPath = QStringLiteral("_library/scene/tires/") + tireOption->archive;
    }

    return result;
}

WheelOptionPreview buildWheelOptionPreview(const WheelPreviewState &state, int partType, int optionId) {
    WheelOptionPreview preview;
    const bool front = isFrontWheelSelector(partType);

    preview.model = isRimSelector(partType) ? buildRimPreviewGeometry(state, front, optionId)
        : buildWheelPreviewGeometry(state, front, state.axles[0].rimId, optionId);
    auto &meshes = preview.model.meshes;
    meshes.erase(std::remove_if(meshes.begin(), meshes.end(), [partType](const fls::CarMesh &mesh) {
        if (mesh.carPartType != partType) return true;
        fls::ModelBounds bounds;
        bounds.include(mesh);

        return bounds.minimum.x + bounds.maximum.x > 0.0f;
    }), meshes.end());
    for (const auto &mesh : meshes) preview.bounds.include(mesh);

    return preview;
}

void replaceWheelPreviewGeometry(fls::CarModel &model, const fls::CarModel &wheels) {
    const auto replace = [&wheels](std::vector<fls::CarMesh> &meshes, bool append) {
        meshes.erase(std::remove_if(meshes.begin(), meshes.end(), wheelMesh), meshes.end());
        if (append) meshes.insert(meshes.end(), wheels.meshes.cbegin(), wheels.meshes.cend());
    };
    replace(model.meshes, true);
    for (auto &meshes : model.additionalLodMeshes) replace(meshes, true);
    replace(model.variantMeshes, false);
    for (auto &meshes : model.additionalVariantLodMeshes) replace(meshes, false);
}

QImage CarPreviewWidget::renderWheelOptionPreview(int partType, int optionId, const WheelOptionPreview &preview) {
    if (preview.model.meshes.empty() || !context()) return {};
    makeCurrent();
    if (!wheelRenderer_.isInitialized()) wheelRenderer_.initialize();
    wheelRenderer_.uploadModel(preview.model);
    doneCurrent();

    return renderGeometryPreview(wheelRenderer_, preview.bounds, {{partType, optionId}}, partType, false);
}

void CarPreviewWidget::selectWheelOption(int partType, int optionId) {
    if (!wheelPreview_ || modelLoadPending_ || modelUploadPending_) return;
    const auto previousAxles = wheelPreview_->axles;
    const int previousTire = wheelPreview_->tireId;

    if (!selectWheelPreviewStyle(*wheelPreview_, partType, optionId)) return;
    if (!applyWheelGeometry()) {
        wheelPreview_->axles = previousAxles;
        wheelPreview_->tireId = previousTire;
        return;
    }
    saveProjectPartSelections();
    rebuildColorsPanel();
}

bool CarPreviewWidget::applyWheelGeometry(bool sizingChanged) {
    QString error;
    const auto geometry = buildSelectedWheelGeometry(*wheelPreview_, &error);

    if (geometry.meshes.empty()) {
        qWarning().noquote() << error;
        QMessageBox::warning(this, QStringLiteral("Wheels"), QStringLiteral("The selected wheel model could not be loaded."));
        return false;
    }
    replaceWheelPreviewGeometry(model_, geometry);
    wheelPreviewBakeState_.reset();
    invalidatePartPreview(fls::car_part_types::CarBody);
    invalidatePartPreview(kTireSelector);
    if (sizingChanged) {
        invalidatePartPreview(kFrontRimSelector);
        invalidatePartPreview(kRearRimSelector);
    }
    syncWheelPartSelections();
    carRenderer_.setPartSelections(selectedPartOptions_);
    modelUploadPending_ = true;
    syncPartControls();
    update();

    return true;
}

void CarPreviewWidget::rebuildWheelSizingControls() {
    QWidget *page = partsLayout_->parentWidget();

    while (QLayoutItem *item = partsLayout_->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    if (!wheelPreview_) {
        auto *empty = new QLabel(hasModel() ? QStringLiteral("Wheel sizing is unavailable for this model.")
            : QStringLiteral("Load a car to choose parts and adjust wheel sizing."), page);
        empty->setWordWrap(true);
        empty->setProperty("secondary", true);
        partsLayout_->addWidget(empty);
        partsLayout_->addStretch();
        return;
    }
    auto *heading = new QLabel(QStringLiteral("Wheel sizing"), page);
    heading->setProperty("previewSectionHeading", true);
    partsLayout_->addWidget(heading);
    for (bool front : {true, false}) {
        auto *axleLabel = new QLabel(front ? QStringLiteral("Front axle") : QStringLiteral("Rear axle"), page);
        axleLabel->setProperty("secondary", true);
        partsLayout_->addWidget(axleLabel);
        auto *row = new QWidget(page);
        auto *layout = new QFormLayout(row);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(kUiSpacing);
        layout->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        layout->setRowWrapPolicy(QFormLayout::WrapLongRows);
        for (bool diameter : {true, false}) {
            auto *combo = new QComboBox(row);
            const auto options = wheelSizeOptions(*wheelPreview_, front, diameter,
                selectedPartOptions_.value(fls::car_part_types::CarBody, -1));
            const auto &axle = front ? wheelPreview_->sizing.front : wheelPreview_->sizing.rear;
            const float current = diameter ? axle.rimDiameterInches : axle.tireWidthMillimetres;
            int selectedIndex = -1;
            combo->setObjectName(QStringLiteral("previewWheelSize.%1.%2")
                .arg(front ? QStringLiteral("front") : QStringLiteral("rear"),
                    diameter ? QStringLiteral("diameter") : QStringLiteral("width")));
            combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            combo->setMinimumContentsLength(5);
            for (const auto &option : options) {
                combo->addItem(option.name, option.id);
                if (qFuzzyCompare(current, option.value)) selectedIndex = combo->count() - 1;
            }
            if (selectedIndex < 0) {
                combo->addItem(QStringLiteral("%1 %2 (current)").arg(current)
                    .arg(diameter ? QStringLiteral("in") : QStringLiteral("mm")), -1);
                selectedIndex = combo->count() - 1;
            }
            combo->setCurrentIndex(selectedIndex);
            combo->setEnabled(options.size() > 1);
            auto *label = new QLabel(diameter ? QStringLiteral("Rim diameter") : QStringLiteral("Tire width"), row);
            label->setProperty("uiControlLabel", true);
            label->setBuddy(combo);
            layout->addRow(label, combo);
            connect(combo, qOverload<int>(&QComboBox::activated), this, [this, front, diameter, options](int index) {
                if (index >= 0 && index < options.size()) {
                    selectWheelSize(front, diameter, options[index].id, options[index].value);
                }
            });
        }
        partsLayout_->addWidget(row);
    }
    partsLayout_->addStretch();
}

void CarPreviewWidget::selectWheelSize(bool front, bool diameter, int optionId, float value) {
    if (!wheelPreview_ || modelLoadPending_ || value <= 0.0f) return;
    auto &sizing = front ? wheelPreview_->sizing.front : wheelPreview_->sizing.rear;
    auto &axle = wheelPreview_->axles[front ? 0 : 1];
    float &selected = diameter ? sizing.rimDiameterInches : sizing.tireWidthMillimetres;
    const auto previous = sizing;
    const auto &stock = front ? wheelPreview_->stockSizing.front : wheelPreview_->stockSizing.rear;

    if (qFuzzyCompare(selected, value)) return;
    selected = value;
    fitTireAspect(stock, sizing);
    if (!applyWheelGeometry(true)) {
        sizing = previous;
        QMetaObject::invokeMethod(this, &CarPreviewWidget::rebuildWheelSizingControls, Qt::QueuedConnection);
        return;
    }
    (diameter ? axle.diameterId : axle.widthId) = optionId;
    saveProjectPartSelections();
}

} // namespace gui
