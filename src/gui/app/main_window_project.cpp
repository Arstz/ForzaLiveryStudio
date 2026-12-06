#include "main_window.h"

#include "main_window_internal.h"

#include "car_preview_widget.h"
#include "car_registry.h"
#include "game_paths.h"
#include "clipboard_buffer_widget.h"
#include "color_palette_widget.h"
#include "header_codec.h"
#include "header_metadata_widget.h"
#include "livery_codec.h"
#include "livery_section_bar.h"
#include "material_hashes.h"
#include "paint_database.h"
#include "perf_utils.h"
#include "property_panel.h"
#include "shapes_browser_widget.h"
#include "xbox360_vinyl.h"

#include <QMessageBox>

#include <array>
#include <exception>
#include <functional>
#include <utility>

namespace gui {

using namespace mw_detail;

namespace {

constexpr int kSectionBarLabelSlots[fls::kLiverySideCount] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 9,
};

} // namespace

void MainWindow::setProject(fls::Project project, ProjectPreviewMode previewMode) {
    clearScratchCopy();
    if (carPreview_ != nullptr) {
        const bool discardModel = !project.isLivery || previewMode == ProjectPreviewMode::Clear
            || (previewMode == ProjectPreviewMode::Automatic && loadBehaviorSettings().discardModelOnLiveryOpen);
        if (discardModel) {
            carPreview_->clearModel();
        } else {
            carPreview_->cancelCarLoad();
        }
    }
    state_->setProject(std::move(project));
    projectJsonPath_.clear();
    autoExpandedTreeIndexes_.clear();
    autoExpandedGroupIds_.clear();
    if (canvas_ != nullptr) {
        canvas_->setProject(&state_->project_);
    }
    if (state_->project_.isLivery) {
        treeModel_->resetSections();
        rebuildSectionBar();
        prebakeLiverySectionCaches();
    } else {
        sectionBar_->setSections({});
        treeModel_->setProject(&state_->project_);
    }
    if (shapesBrowser_ != nullptr) {
        shapesBrowser_->setLiveryContext(state_->project_.isLivery);
    }
    updateColorPaletteWidget();
    updateClipboardWidget();
    updateStatus();
    if (carUnwrapAction_ != nullptr) {
        carUnwrapAction_->setChecked(state_->project_.isLivery);
    }
    if (previewMode == ProjectPreviewMode::Automatic) {
        maybeAutoLoadCarForProject();
    }
    updateCarUnwrapOverlay();
}

void MainWindow::loadCarModel(const QString &path, bool automatic, const QString &game) {
    constexpr int kAutomaticLoadMessageDuration = 4000;
    QString modelGame = game;
    const int duration = automatic ? kAutomaticLoadMessageDuration : 0;

    if (modelGame.isEmpty()) {
        const BehaviorSettings settings = loadBehaviorSettings();
        const QString absolutePath = QFileInfo(path).absoluteFilePath();
        for (const QString &candidateGame : fls::carModelGames()) {
            for (const QString &directory : fls::gameCarsDirs(settings.gameFolders.value(candidateGame))) {
                if (absolutePath.startsWith(QDir(directory).absolutePath() + QLatin1Char('/'), Qt::CaseInsensitive)) {
                    modelGame = candidateGame;
                    break;
                }
            }
            if (!modelGame.isEmpty()) break;
        }
    }
    const QString modelFileName = fls::gameAssetFileName(QFileInfo(path));
    canvasStatusBar_->showMessage(QStringLiteral("Loading car model: %1").arg(modelFileName));
    carPreview_->loadCarAsync(path, [this, modelFileName, automatic, duration](bool loaded, const QString &error) {
        if (headerMetadata_ != nullptr) {
            headerMetadata_->setTargetCarLabel(targetCarLabel());
        }
        if (!loaded) {
            const QString fallback = automatic ? QStringLiteral("Failed to auto-load car model")
                                               : QStringLiteral("Failed to load car model");
            canvasStatusBar_->showMessage(error.isEmpty() ? fallback : error, duration);
            return;
        }
        if (carPreviewDock_ != nullptr) {
            carPreviewDock_->show();
            carPreviewDock_->raise();
        }
        canvasStatusBar_->showMessage(
            (automatic ? QStringLiteral("Auto-loaded car model: %1") : QStringLiteral("Loaded car model: %1"))
                .arg(modelFileName), duration);
    }, modelGame);
}

void MainWindow::maybeAutoLoadCarForProject(bool replaceLoadedModel, bool offerGameFolderSetup) {
    if (carPreview_ == nullptr || state_ == nullptr || !state_->hasProject_) {
        return;
    }
    const fls::Project &project = state_->project_;
    if (!project.isLivery) {
        return;
    }

    BehaviorSettings settings = loadBehaviorSettings();
    if (replaceLoadedModel) carPreview_->cancelCarLoad();
    if (carPreview_->hasModel()) {
        if (!replaceLoadedModel && !settings.discardModelOnLiveryOpen) {
            return;
        }
        carPreview_->clearModel();
        if (headerMetadata_ != nullptr) {
            headerMetadata_->setTargetCarLabel(targetCarLabel());
        }
    }
    const int carId = project.carId;
    if (carId == 0) {
        return;
    }
    const CarRegistry &registry = sharedCarRegistry();
    const QString savedPartsGame = project.liveryCarParts ? project.liveryCarParts->game : QString();
    const QString savedModelGame = savedPartsGame.isEmpty() ? project.liveryPaint.manufacturerGame : savedPartsGame;
    const QString preferredGame = savedModelGame.isEmpty() ? project.liveryPaint.game : savedModelGame;
    const QString modelName = registry.displayName(carId, preferredGame);
    const QString modelCode = registry.modelCode(carId, preferredGame);

    if (modelCode.isEmpty()) {
        return;
    }

    auto sources = registry.findModels(carId, settings.gameFolders, preferredGame);
    if (sources.isEmpty() && offerGameFolderSetup) {
        for (const QString &game : fls::carModelGames(preferredGame)) {
            if (!registry.isModelSource(carId, game, preferredGame)
                || !fls::gameCarsDirs(settings.gameFolders.value(game)).isEmpty()
                || promptedGameFolders_.contains(game)) continue;
            promptedGameFolders_.insert(game);
            const QMessageBox::StandardButton choice = QMessageBox::question(
                this, QStringLiteral("%1 Game Folder").arg(game),
                QStringLiteral("This livery targets \"%1\".\n\nChoose your %2 install folder so the "
                               "matching car and its paint materials can be loaded automatically? "
                               "(You can also set it later under Settings > General.)")
                    .arg(registry.displayName(carId, game), game),
                QMessageBox::Yes | QMessageBox::No);
            if (choice == QMessageBox::Yes) {
                const QString picked = QFileDialog::getExistingDirectory(this, QStringLiteral("%1 Game Folder").arg(game));
                if (!picked.isEmpty()) {
                    settings.gameFolders.insert(game, picked);
                    saveBehaviorSettings(settings);
                    sources = registry.findModels(carId, settings.gameFolders, preferredGame);
                }
            }
            break;
        }
    }

    if (sources.isEmpty()) {
        canvasStatusBar_->showMessage(
            QStringLiteral("No car model matching \"%1\" found in the configured game folders").arg(modelCode), 4000);
        return;
    }
    const auto savedSource = std::find_if(sources.cbegin(), sources.cend(), [&savedModelGame](const auto &source) {
        return source.game == savedModelGame;
    });
    const auto source = savedSource != sources.cend() ? *savedSource : chooseCarModelSource(this, modelName, sources);
    if (!source.path.isEmpty()) {
        loadCarModel(source.path, true, source.game);
    }
}

void MainWindow::rebuildSectionBar() {
    if (sectionBar_ == nullptr) {
        return;
    }
    std::array<fls::scene::Group *, fls::kLiverySideCount> sectionsBySlot{};
    const QVector<fls::scene::Group *> projectSections = liverySections(state_->project_);
    for (fls::scene::Group *group : projectSections) {
        if (group->liverySectionSlot >= 0 && group->liverySectionSlot < fls::kLiverySideCount) {
            sectionsBySlot[group->liverySectionSlot] = group;
        }
    }

    QVector<LiverySectionBar::SectionInfo> sections;
    sections.reserve(projectSections.size());
    for (fls::scene::Group *projectGroup : projectSections) {
        const int projectSlot = projectGroup->liverySectionSlot;
        fls::scene::Group *labelGroup = projectGroup;
        if (projectSlot >= 0 && projectSlot < fls::kLiverySideCount) {
            if (fls::scene::Group *mappedGroup = sectionsBySlot[kSectionBarLabelSlots[projectSlot]];
                mappedGroup != nullptr) {
                labelGroup = mappedGroup;
            }
        }
        const QVector<QString> leafIds = state_->leafLayerIdsForEntry(projectGroup->id);
        const int shapeCount = static_cast<int>(std::count_if(leafIds.cbegin(), leafIds.cend(), [this](const QString &id) {
            return dynamic_cast<const fls::scene::Shape *>(state_->sceneNode(id)) != nullptr;
        }));
        sections.push_back({projectGroup->id, labelGroup->name, shapeCount,
                            fls::kEnforceLiveryShapeLimits
                                && shapeCount > fls::liverySectionShapeLimit(projectGroup->liverySectionSlot)});
    }
    sectionBar_->setSections(sections);
}

void MainWindow::setActiveSection(const QString &sectionGroupId) {
    state_->setActiveSectionId(sectionGroupId);

    treeModel_->setProjectSection(&state_->project_, sectionGroupId);

    state_->clearSelection();
    if (canvas_ != nullptr) {
        canvas_->refitView();
        canvas_->invalidateSelectionCache();
        canvas_->update();
    }
    refreshSelectionProperties();
    updateCarUnwrapOverlay();
}

void MainWindow::prebakeLiverySectionCaches() {
    if (state_ == nullptr || !state_->hasProject_ || !state_->project_.isLivery || canvas_ == nullptr || treeModel_ == nullptr) {
        return;
    }
    const QString restoreSectionId = activeLiverySectionId();
    if (restoreSectionId.isEmpty()) {
        return;
    }

    QVector<QString> sectionIds;
    const QVector<fls::scene::Group *> sections = liverySections(state_->project_);
    sectionIds.reserve(sections.size());
    for (const fls::scene::Group *group : sections) {
        sectionIds.push_back(group->id);
    }

    const QSet<QString> restoreLayerSelection = state_->selectedLayerIds_;
    const QSet<QString> restoreGuideSelection = state_->selectedGuideLayerIds_;
    for (const QString &sectionId : sectionIds) {
        state_->setActiveSectionId(sectionId);
        treeModel_->setProjectSection(&state_->project_, sectionId);
        canvas_->refitView();
        canvas_->invalidateSelectionCache();
        canvas_->repaint();
    }

    state_->setActiveSectionId(restoreSectionId);
    treeModel_->setProjectSection(&state_->project_, restoreSectionId);
    state_->selectedLayerIds_ = restoreLayerSelection;
    state_->selectedGuideLayerIds_ = restoreGuideSelection;
    canvas_->refitView();
    canvas_->invalidateSelectionCache();
    canvas_->update();
    refreshSelectionProperties();
}

QString MainWindow::activeLiverySectionId() const {
    if (state_ == nullptr || !state_->hasProject_ || !state_->project_.isLivery) {
        return {};
    }
    const QVector<fls::scene::Group *> sections = liverySections(state_->project_);
    const bool activeSectionExists = std::any_of(
        sections.cbegin(), sections.cend(), [this](const fls::scene::Group *group) {
            return group->id == state_->activeSectionId_;
        });
    if (activeSectionExists) {
        return state_->activeSectionId_;
    }
    if (!sections.isEmpty()) {
        state_->setActiveSectionId(sections.front()->id);
        return sections.front()->id;
    }
    return {};
}

int MainWindow::activeLiverySectionSlot() const {
    if (state_ == nullptr || !state_->hasProject_ || !state_->project_.isLivery) {
        return -1;
    }
    const QString sectionId = activeLiverySectionId();
    if (sectionId.isEmpty()) {
        return -1;
    }
    for (const fls::scene::Group *section : liverySections(state_->project_)) {
        if (section->id == sectionId) {
            return section->liverySectionSlot;
        }
    }
    return -1;
}

void MainWindow::updateStatus() {
    if (!state_->hasProject_) {
        details_->setText(QStringLiteral("No project loaded"));
        return;
    }

    const auto &metadata = state_->project_.headerMetadata;
    const QString creator = metadata ? metadata->creatorName : creatorName_;
    int shapeCount = 0;
    int guideCount = 0;
    int groupCount = 0;
    forEachLayer(state_->project_, [&](fls::scene::Layer &node) {
        switch (node.kind()) {
        case fls::scene::LayerKind::Shape:
            ++shapeCount;
            break;
        case fls::scene::LayerKind::Guide:
            ++guideCount;
            break;
        case fls::scene::LayerKind::Group:
            ++groupCount;
            break;
        }
    });
    QString text = QStringLiteral("%1\nCreator: %2\nSource: %3\nLayers: %4\nGroups: %5")
                          .arg(state_->project_.name)
                          .arg(creator.isEmpty() ? QStringLiteral("(unset)") : creator)
                          .arg(state_->project_.sourceFolder.isEmpty() ? QStringLiteral("(new project)") : state_->project_.sourceFolder)
                          .arg(shapeCount)
                          .arg(groupCount)
                      + QStringLiteral("\nGuide layers: %1").arg(guideCount);
    if (state_->project_.isLivery) {
        const QString car = state_->project_.carId != 0
            ? sharedCarRegistry().displayName(state_->project_.carId, state_->project_.liveryPaint.game)
            : QStringLiteral("(unset)");
        text += QStringLiteral("\nCar: %1").arg(car);
    }
    details_->setText(text);
}

void MainWindow::updateClipboardWidget() {
    if (clipboardWidget_ == nullptr) {
        return;
    }
    clipboardWidget_->setClipboard(state_->clipboard());
}

void MainWindow::updateColorPaletteWidget() {
    if (colorPalette_ == nullptr) {
        return;
    }
    colorPalette_->setSwatches(state_ != nullptr && state_->hasProject()
                                   ? &state_->project_.colorSwatches
                                   : nullptr);
}

void MainWindow::updateLastSelectedShapeDefaults() {
    const QVector<fls::scene::Shape *> selected = state_->selectedLayers();
    if (selected.isEmpty() || selected.front() == nullptr) {
        return;
    }
    const fls::scene::Shape *layer = selected.front();
    lastSelectedShapeColor_ = layer->color;
    lastSelectedShapeScaleX_ = layer->scaleX;
    lastSelectedShapeScaleY_ = layer->scaleY;
    haveLastSelectedShapeDefaults_ = true;
}

void MainWindow::updateSelectionFromTree() {
    if (syncingSelection_) {
        return;
    }
    EditorCommand command;
    command.type = EditorCommandType::Selection;
    for (const QModelIndex &index : tree_->selectionModel()->selectedRows()) {
        command.entries.push_back(index.data(LayerTreeModel::EntryIdRole).toString());
    }
    const QScopedValueRollback<bool> treeSelectionGuard(updatingSelectionFromTree_, true);
    state_->executeCommand(command);
    if (canvas_ != nullptr) {
        canvas_->setFocus();
    }
}

void MainWindow::syncTreeSelectionFromIds() {
    if (updatingSelectionFromTree_ || tree_->selectionModel() == nullptr) {
        return;
    }
    ScopedPerf perf("syncTreeSelectionFromIds");
    const QScopedValueRollback<bool> selectionGuard(syncingSelection_, true);

    QItemSelection selection;
    QModelIndex firstSelected;
    QModelIndex firstExactLeaf;
    QModelIndex firstFullGroup;
    QHash<QString, bool> coveredById;
    const QString selectedGroupId = state_->selectedEntryIds_.size() == 1
        && state_->entryIsGroup(state_->selectedEntryIds_.front())
        ? state_->selectedEntryIds_.front() : QString();
    std::function<bool(const QModelIndex &)> coveredFor = [&](const QModelIndex &index) -> bool {
        if (!index.isValid()) {
            return false;
        }
        const QString id = index.data(LayerTreeModel::EntryIdRole).toString();
        const auto cached = coveredById.constFind(id);
        if (cached != coveredById.constEnd()) {
            return cached.value();
        }
        bool result = false;
        if (index.data(LayerTreeModel::IsGuideRole).toBool()) {
            const QStringList guideIds = index.data(LayerTreeModel::GuideIdsRole).toStringList();
            result = guideIds.size() == 1 && state_->selectedGuideLayerIds_.contains(guideIds.front());
        } else if (index.data(LayerTreeModel::IsGroupRole).toBool()) {
            const int childRows = treeModel_->rowCount(index);
            const bool exactContour = state_->selectedLayerIds().size() == 1
                && dynamic_cast<const fls::scene::ContourFigure *>(
                    state_->sceneNode(*state_->selectedLayerIds().constBegin())) != nullptr
                && !state_->selectedEntryIds_.contains(id);
            result = childRows > 0 && !exactContour;
            for (int r = 0; r < childRows && result; ++r) {
                result = coveredFor(treeModel_->index(r, 0, index));
            }
        } else {
            const QStringList leafIds = index.data(LayerTreeModel::LeafIdsRole).toStringList();
            result = leafIds.size() == 1 && state_->selectedLayerIds_.contains(leafIds.front());
        }
        coveredById.insert(id, result);
        return result;
    };
    std::function<void(const QModelIndex &)> visit = [&](const QModelIndex &parent) {
        const int rows = treeModel_->rowCount(parent);
        const bool parentCovered = coveredFor(parent);
        for (int row = 0; row < rows; ++row) {
            const QModelIndex index = treeModel_->index(row, 0, parent);
            visit(index);
            if (!index.isValid()) {
                continue;
            }
            const bool selected = selectedGroupId.isEmpty()
                ? coveredFor(index) && !parentCovered
                : index.data(LayerTreeModel::EntryIdRole).toString() == selectedGroupId;
            if (selected) {
                selection.select(index, index);
                if (!firstSelected.isValid()) {
                    firstSelected = index;
                }
                const bool isGroup = index.data(LayerTreeModel::IsGroupRole).toBool();
                if (!firstFullGroup.isValid() && isGroup
                    && index.data(LayerTreeModel::LeafIdsRole).toStringList().size() > 1) {
                    firstFullGroup = index;
                } else if (!firstExactLeaf.isValid() && !isGroup) {
                    firstExactLeaf = index;
                }
            }
        }
    };
    visit(QModelIndex());
    const QModelIndex revealIndex = firstFullGroup.isValid() ? firstFullGroup : (firstExactLeaf.isValid() ? firstExactLeaf : firstSelected);
    const QModelIndex current = selection.contains(tree_->currentIndex()) ? tree_->currentIndex() : revealIndex;
    tree_->setExternalSelection(selection, current);
    revealTreeIndex(revealIndex);
}

void MainWindow::revealTreeIndex(const QModelIndex &index) {
    if (!index.isValid()) {
        return;
    }
    QVector<QModelIndex> parents;
    QStringList parentIds;
    for (QModelIndex parent = index.parent(); parent.isValid(); parent = parent.parent()) {
        parents.push_front(parent);
        parentIds.push_front(parent.data(LayerTreeModel::EntryIdRole).toString());
    }

    if (parentIds != autoExpandedGroupIds_) {
        for (auto it = autoExpandedTreeIndexes_.crbegin(); it != autoExpandedTreeIndexes_.crend(); ++it) {
            if (it->isValid()) {
                tree_->collapse(*it);
            }
        }
        autoExpandedTreeIndexes_.clear();
        autoExpandedGroupIds_.clear();
    }
    for (const QModelIndex &parent : parents) {
        if (!tree_->isExpanded(parent)) {
            autoExpandedTreeIndexes_.push_back(QPersistentModelIndex(parent));
        }
        tree_->expand(parent);
    }
    autoExpandedGroupIds_ = parentIds;
    tree_->scrollTo(index, QAbstractItemView::PositionAtCenter);
}

QVector<QString> MainWindow::selectedEntryIds() const {
    QVector<QString> ids;
    QSet<QString> seen;
    if (tree_ != nullptr && tree_->selectionModel() != nullptr) {
        for (const QModelIndex &index : tree_->selectionModel()->selectedRows()) {
            const QString id = index.data(LayerTreeModel::EntryIdRole).toString();
            if (!id.isEmpty() && !seen.contains(id)) {
                ids.push_back(id);
                seen.insert(id);
            }
        }
    }
    if (!ids.isEmpty()) {
        return ids;
    }
    for (const QString &id : state_->selectedLayerIds_) {
        ids.push_back(id);
    }
    for (const QString &id : state_->selectedGuideLayerIds_) {
        ids.push_back(id);
    }
    return ids;
}

bool MainWindow::copySelectionToClipboard() {
    EditorCommand command;
    command.type = EditorCommandType::Copy;
    command.entries = state_->selectionEntries();
    QString error;
    if (!state_->executeCommand(command, &error)) {
        canvasStatusBar_->showMessage(error, 3000);
        return false;
    }

    return true;
}

bool MainWindow::ensureProjectForInsertion() {
    if (state_->hasProject_) {
        return true;
    }

    const QString folder = QFileDialog::getExistingDirectory(this,
                                                            QStringLiteral("Create Project Folder"),
                                                            importDialogStartDirectory(this, QStringLiteral("newProject")));
    if (folder.isEmpty()) {
        return false;
    }
    rememberImportDirectory(folder, QStringLiteral("newProject"));

    fls::Project project;
    project.name = QFileInfo(folder).fileName();
    if (project.name.isEmpty()) {
        project.name = QStringLiteral("Untitled");
    }
    project.sourceFolder = folder;
    project.headerMetadata = fls::defaultDraftHeader(project.name, creatorName_);
    setProject(std::move(project));
    return true;
}

QStringList MainWindow::idsForIndex(const QModelIndex &index) const {
    return index.data(LayerTreeModel::LeafIdsRole).toStringList();
}

void MainWindow::setTargetCarDialog() {
    if (!state_->hasProject_ || !state_->project_.isLivery) {
        QMessageBox::information(this, QStringLiteral("Set Target Car"),
                                 QStringLiteral("Open a livery project to change its target car."));
        return;
    }
    int carId = state_->project_.carId;
    if (!chooseCarModel(this, carId, &carId, true)) {
        return;
    }
    if (carId == state_->project_.carId) {
        return;
    }
    fls::HeaderMetadata metadata;
    if (state_->project_.headerMetadata) {
        metadata = *state_->project_.headerMetadata;
    } else {
        try {
            metadata = fls::parseHeader(state_->project_.sourceHeader);
        } catch (const std::exception &) {
            metadata = fls::defaultDraftHeader(
                state_->project_.name, creatorName_, static_cast<quint32>(carId));
        }
    }
    const bool hadTargetCar = state_->project_.carId != 0;
    auto &paint = state_->project_.liveryPaint;
    const bool stripeReleased = !paint.manufacturerGame.isEmpty()
        && fls::releaseManufacturerStripePaint(paint, state_->project_.carId, fls::material_hashes::binding::kBodyPaint);
    metadata.carId = static_cast<quint32>(carId);
    state_->project_.carId = carId;
    state_->project_.liveryCarParts.reset();
    state_->project_.sourceHeader.clear();
    state_->project_.headerMetadata = std::move(metadata);
    if (stripeReleased) state_->noteProjectPaintChanged();
    if (!hadTargetCar && fls::detail::normalizeMotorsport2Sections(state_->project_)) {
        state_->noteProjectStructureChanged();
    }
    state_->setModified(true);
    updateStatus();
    refreshHeaderMetadataWidget();
    canvasStatusBar_->showMessage(
        QStringLiteral("Target car set to %1")
            .arg(sharedCarRegistry().displayName(carId, state_->project_.liveryPaint.game)), 5000);
    maybeAutoLoadCarForProject(true, false);
}

} // namespace gui
