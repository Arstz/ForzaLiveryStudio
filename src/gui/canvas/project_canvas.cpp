#include "project_canvas.h"
#include "thin_fit.h"
#include "contour_leeway.h"
#include "contour_transform.h"

#include "project_canvas_internal.h"

#include <cmath>

namespace gui {

using namespace pc_detail;

namespace {

const QRectF kDefaultProjectBounds(-128.0, -128.0, 256.0, 256.0);

PathInteractionState capturePathState(const PathInteraction &path) {
    PathInteractionState state{
        path.points,
        path.cutouts,
        path.fillColor,
        path.closed,
        path.cutoutClosed,
        path.fillMask,
        path.pathKind,
        path.strokeWidth,
    };
    state.cutouts.detach();
    return state;
}

bool pathStatesEqual(const PathInteractionState &left, const PathInteractionState &right) {
    if (left.pathKind != right.pathKind || left.strokeWidth != right.strokeWidth
        || left.closed != right.closed
        || left.fillMask != right.fillMask
        || left.fillColor != right.fillColor
        || left.cutoutClosed != right.cutoutClosed
        || left.cutouts.size() != right.cutouts.size()
        || left.points.size() != right.points.size()) {
        return false;
    }
    for (qsizetype i = 0; i < left.points.size(); ++i) {
        if (!(left.points[i] == right.points[i])) {
            return false;
        }
    }
    for (qsizetype loopIndex = 0; loopIndex < left.cutouts.size(); ++loopIndex) {
        if (left.cutouts[loopIndex].size() != right.cutouts[loopIndex].size()) {
            return false;
        }
        for (qsizetype pointIndex = 0;
             pointIndex < left.cutouts[loopIndex].size(); ++pointIndex) {
            const PenPoint &leftPoint = left.cutouts[loopIndex][pointIndex];
            const PenPoint &rightPoint = right.cutouts[loopIndex][pointIndex];
            if (!(leftPoint == rightPoint)) {
                return false;
            }
        }
    }
    return true;
}

void restorePathState(PathInteraction &path, const PathInteractionState &state) {
    path.points = state.points;
    path.cutouts = state.cutouts;
    path.fillColor = state.fillColor;
    path.closed = state.closed;
    path.cutoutClosed = state.cutoutClosed;
    path.activeCutout = path.cutouts.isEmpty() ? -1 : path.cutouts.size() - 1;
    path.fillMask = state.fillMask;
    path.pathKind = state.pathKind;
    path.strokeWidth = state.strokeWidth;
}

} // namespace

ProjectCanvas::ProjectCanvas(QWidget *parent)
    : QOpenGLWidget(parent) {
    options_.canvasColor = canvasColorForTheme(currentUiTheme(), loadCanvasColorSettings());
    QSurfaceFormat format;
    format.setVersion(3, 3);
    format.setProfile(QSurfaceFormat::CoreProfile);
    format.setDepthBufferSize(0);
    setFormat(format);
    setMinimumSize(320, 240);
    setAutoFillBackground(false);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    flash_.clock.start();
    flash_.timer.setInterval(kSelectionFlashFrameMs);
    connect(&flash_.timer, &QTimer::timeout, this, [this]() {
        update();
        scheduleSelectionFlashTimer();
    });
    bucket_.warningTimer.setSingleShot(true);
    bucket_.warningTimer.setTimerType(Qt::PreciseTimer);
    connect(&bucket_.warningTimer, &QTimer::timeout, this, &ProjectCanvas::warnAboutBucketWork);

    tools_.push_back(std::make_unique<SelectTool>(*this));
    tools_.push_back(std::make_unique<MoveTool>(*this));
    tools_.push_back(std::make_unique<MarqueeTool>(*this));
    tools_.push_back(std::make_unique<TransformTool>(*this));
    tools_.push_back(std::make_unique<RotateTool>(*this));
    tools_.push_back(std::make_unique<SkewTool>(*this));
    tools_.push_back(std::make_unique<OpacityTool>(*this));
    tools_.push_back(std::make_unique<PipetteTool>(*this));
    tools_.push_back(std::make_unique<PenTool>(*this));
    tools_.push_back(std::make_unique<LiningTool>(*this));
    tools_.push_back(std::make_unique<BucketTool>(*this));
    activeTool_ = tools_.front().get();
}

ProjectCanvas::~ProjectCanvas() {
    stopBucketWork();
}

void ProjectCanvas::setProject(fls::Project *project) {
    meshFillSourceId_.clear();
    finishMeshEdit();
    releaseSavedFigure();
    cancelPenInteraction();
    cancelLiningInteraction();
    clearBucketPreview();
    flipCycle_.reset();
    project_ = project;
    carUnwrapOverlay_.setOverlay({});
    invalidateContourLeewayCache();
    guidelines_.draggedOrientation = GuidelineOrientation::None;
    guidelines_.draggedIndex = -1;
    guidelines_.rulerPressActive = false;
    guideImageCache_.clear();
    guideSvgRendererCache_.clear();
    invalidateCanvasImageCaches();
    camera_.reset();
    refitView();
    invalidateSceneCache();
    update();
}

void ProjectCanvas::setEditorState(EditorState *state) {
    finishMeshEdit();
    if (state_ != nullptr) {
        disconnect(state_, nullptr, this, nullptr);
    }
    state_ = state;
    if (state_ != nullptr) {
        connect(state_, &EditorState::selectionChanged, this, &ProjectCanvas::syncPathFigureSelection);
        connect(state_, &EditorState::selectionChanged, this, [this]() {
            updateCursorForPoint(mapFromGlobal(QCursor::pos()));
        });
        connect(state_, &EditorState::projectGeometryChanged, this, &ProjectCanvas::reloadPathFigure);
        connect(state_, &EditorState::canvasRepaintRequested, this, &ProjectCanvas::reloadPathFigure);
        connect(state_, &EditorState::projectStructureChanged, this, &ProjectCanvas::syncPathFigureSelection);
        connect(state_, &EditorState::transformLiveChanged, this, &ProjectCanvas::reloadPathFigure);
        const auto invalidateBucket = [this]() {
            if (tool_ == QStringLiteral("bucket")) clearBucketPreview();
        };
        connect(state_, &EditorState::selectionChanged, this, invalidateBucket);
        connect(state_, &EditorState::activeSectionChanged, this, invalidateBucket);
        connect(state_, &EditorState::projectGeometryChanged, this, invalidateBucket);
        connect(state_, &EditorState::projectStructureChanged, this, invalidateBucket);
        connect(state_, &EditorState::transformLiveChanged, this, invalidateBucket);
    }
    setProject(state_ == nullptr ? nullptr : state_->project());
}

bool ProjectCanvas::loadGeometry(QString *error) {
    geometryLoaded_ = geometry_.loadDefault(error);
    rendererGeometryDirty_ = true;
    vectorSelectionBodies_.clear();
    rasterSelectionBodies_.clear();
    invalidateSceneCache();
    update();
    return geometryLoaded_;
}

QSizeF ProjectCanvas::shapeSize(int shapeId) const {
    return geometry_.shapeSize(shapeId);
}

QRectF ProjectCanvas::shapeInkBounds(int shapeId) const {
    return geometry_.shapeInkBounds(shapeId);
}

void ProjectCanvas::setTool(const QString &requestedTool) {
    const QString tool = requestedTool == QStringLiteral("marquee")
        && !options_.separateSelectAndMarqueeTools ? QStringLiteral("select") : requestedTool;
    CanvasTool *next = nullptr;
    for (const std::unique_ptr<CanvasTool> &candidate : tools_) {
        if (candidate->name() == tool) {
            next = candidate.get();
            break;
        }
    }
    if (next == nullptr) {
        return;
    }
    finishMeshEdit();
    cancelDrag();
    if (tool_ == QStringLiteral("pen") && tool != tool_) {
        commitPathEdit(pen_);
        pen_.resetHover();
        clearCursorHint();
    }
    if (tool_ == QStringLiteral("lining") && tool != tool_) {
        commitPathEdit(lining_);
        lining_.resetHover();
        clearCursorHint();
    }
    if (tool_ == QStringLiteral("bucket") && tool != tool_) {
        clearBucketPreview();
    }
    if (tool == QStringLiteral("pipette")) {
        if (tool_ != QStringLiteral("pipette")) {
            lastNonPipetteTool_ = tool_;
        }
    } else {
        lastNonPipetteTool_ = tool;
    }
    tool_ = tool;
    activeTool_ = next;
    hoverLayerId_.clear();
    hoverBody_ = {};
    if (state_ != nullptr) {
        state_->setToolName(tool_);
    }
    const QPoint cursorPoint = mapFromGlobal(QCursor::pos());
    updateCursorForPoint(cursorPoint);
    if (tool_ == QStringLiteral("pen") && !pen_.fillRunning) {
        refreshPenInteractionHint(cursorPoint, QGuiApplication::keyboardModifiers());
    }
    if (tool_ == QStringLiteral("lining") && !lining_.fillRunning) {
        refreshLiningInteractionHint(cursorPoint, QGuiApplication::keyboardModifiers());
    }
    update();
}

QString ProjectCanvas::tool() const {
    return tool_;
}

void ProjectCanvas::invalidateSelectionCache() {
    hitCacheDirty_ = true;
    selectionWorldBoundsCache_.reset();
    selectionBoxCache_.reset();
    hoverLayerId_.clear();
    hoverBody_ = {};
    updateSelectionFlashState();
}

void ProjectCanvas::invalidateSceneCache() {
    invalidateSelectionCache();
    invalidateCanvasImageCaches();
}

void ProjectCanvas::invalidateGuideImageCache() {
    guideImageCache_.clear();
    guideSvgRendererCache_.clear();
    invalidateCanvasImageCaches();
}

const fls::scene::Group *ProjectCanvas::sceneTree() const {
    if (state_ != nullptr) {
        return state_->sceneRoot();
    }
    if (project_ == nullptr) {
        return nullptr;
    }
    return project_->root.get();
}

bool ProjectCanvas::isSectionActive(const QString &sectionGroupId) const {
    if (state_ == nullptr || project_ == nullptr || !project_->isLivery || state_->activeSectionId_.isEmpty()) {
        return true;
    }
    return sectionGroupId == state_->activeSectionId_;
}

void ProjectCanvas::forEachSceneShape(
    const std::function<bool(const fls::scene::Shape &, const QTransform &, int)> &visit,
    bool reverse) const {
    if (state_ != nullptr) {
        const QVector<SceneRenderEntry> &entries = state_->activeRenderEntries();
        const int n = entries.size();
        for (int i = 0; i < n; ++i) {
            const SceneRenderEntry &entry = entries[reverse ? n - 1 - i : i];
            if (entry.shape == nullptr) {
                continue;
            }
            if (!visit(*entry.shape, entry.worldTransform, entry.drawOrder)) {
                return;
            }
        }
        return;
    }
    const fls::scene::Group *root = sceneTree();
    if (root == nullptr) {
        return;
    }
    const QVector<const fls::scene::Shape *> leaves = sceneShapeLeaves(*root);
    const int n = leaves.size();
    for (int i = 0; i < n; ++i) {
        const int index = reverse ? n - 1 - i : i;
        const fls::scene::Shape &shape = *leaves[index];
        if (!visit(shape, sceneWorldTransform(shape), index)) {
            return;
        }
    }
}

void ProjectCanvas::forEachSceneGuide(
    const std::function<bool(const fls::scene::GuideLayer &, const QTransform &, const QString &)> &visit,
    bool reverse) const {
    if (state_ != nullptr) {
        const QVector<SceneRenderEntry> &entries = state_->activeRenderEntries();
        const int n = entries.size();
        for (int i = 0; i < n; ++i) {
            const SceneRenderEntry &entry = entries[reverse ? n - 1 - i : i];
            if (entry.guide == nullptr) {
                continue;
            }
            if (!visit(*entry.guide, entry.worldTransform, entry.sectionGroupId)) {
                return;
            }
        }
        return;
    }
    const fls::scene::Group *root = sceneTree();
    if (root == nullptr) {
        return;
    }
    const QVector<const fls::scene::GuideLayer *> guides = sceneGuideLeaves(*root);
    const int n = guides.size();
    for (int i = 0; i < n; ++i) {
        const fls::scene::GuideLayer &guide = *guides[reverse ? n - 1 - i : i];
        if (!visit(guide, sceneWorldTransform(guide), QString())) {
            return;
        }
    }
}

void ProjectCanvas::resetRelativeSelectionFrame() {
    frame_.layerSignature.clear();
    frame_.guideSignature.clear();
    frame_.referenceRotation = 0.0;
    invalidateSelectionCache();
}

void ProjectCanvas::setCanvasColor(const QColor &color) {
    options_.canvasColor = color.isValid() ? color : defaultCanvasColor(currentUiTheme());
    update();
}

QColor ProjectCanvas::canvasColor() const {
    return options_.canvasColor;
}

void ProjectCanvas::setTransformRelativeMode(bool relative) {
    if (options_.transformRelativeMode == relative) {
        return;
    }
    options_.transformRelativeMode = relative;
    frame_.layerSignature.clear();
    frame_.guideSignature.clear();
    invalidateSelectionCache();
    update();
}

void ProjectCanvas::setSeparateSelectAndMarqueeTools(bool enabled) {
    if (options_.separateSelectAndMarqueeTools == enabled) {
        return;
    }
    cancelDrag();
    options_.separateSelectAndMarqueeTools = enabled;
    if (!enabled && tool_ == QStringLiteral("marquee")) {
        setTool(QStringLiteral("select"));
    }
    invalidateSelectionCache();
    update();
}

void ProjectCanvas::setSelectShapesByBoundingBox(bool enabled) {
    if (options_.selectShapesByBoundingBox == enabled) {
        return;
    }
    options_.selectShapesByBoundingBox = enabled;
    invalidateSelectionCache();
    update();
}

void ProjectCanvas::setShowSelectedShapeOutlines(bool enabled) {
    if (options_.showSelectedShapeOutlines == enabled) {
        return;
    }
    options_.showSelectedShapeOutlines = enabled;
    update();
}

void ProjectCanvas::setHoverShapeOutline(bool enabled) {
    if (options_.hoverShapeOutline == enabled) {
        return;
    }
    options_.hoverShapeOutline = enabled;
    update();
}

void ProjectCanvas::setSeparateOpacityAndSkewTools(bool enabled) {
    if (options_.separateOpacityAndSkewTools == enabled) {
        return;
    }
    options_.separateOpacityAndSkewTools = enabled;
    updateCursorForPoint(mapFromGlobal(QCursor::pos()));
    update();
}

void ProjectCanvas::setMoveToolAutoSelect(bool enabled) {
    if (options_.moveToolAutoSelect == enabled) {
        return;
    }
    cancelDrag();
    options_.moveToolAutoSelect = enabled;
    invalidateSelectionCache();
    updateCursorForPoint(mapFromGlobal(QCursor::pos()));
    update();
}

bool ProjectCanvas::moveToolAutoSelect() const {
    return options_.moveToolAutoSelect;
}

void ProjectCanvas::setAutomaticSnapping(bool enabled) {
    if (options_.automaticSnapping == enabled) {
        return;
    }
    options_.automaticSnapping = enabled;
    drag_.snapIndicators.clear();
    update();
}

void ProjectCanvas::setPenColorAwareSnapping(bool enabled) {
    if (options_.penColorAwareSnapping == enabled) {
        return;
    }
    options_.penColorAwareSnapping = enabled;
    if (tool_ == QStringLiteral("pen")) {
        refreshPenInteractionHint(mapFromGlobal(QCursor::pos()), QGuiApplication::keyboardModifiers());
    }
    update();
}

void ProjectCanvas::setAutoAdjustNewPenHandles(bool enabled) {
    if (options_.autoAdjustNewPenHandles == enabled) {
        return;
    }
    options_.autoAdjustNewPenHandles = enabled;
    update();
}

void ProjectCanvas::setPipetteAutoReturn(bool enabled) {
    options_.pipetteAutoReturn = enabled;
}

void ProjectCanvas::setSelectionFlashEnabled(bool enabled) {
    if (flash_.enabled == enabled) {
        return;
    }
    flash_.enabled = enabled;
    if (!flash_.enabled) {
        setFlashingLayerIds({});
    } else {
        updateSelectionFlashState();
    }
    update();
}

bool ProjectCanvas::selectionFlashEnabled() const {
    return flash_.enabled;
}

void ProjectCanvas::setDisplayAnchorsDuringTransformDrag(bool enabled) {
    if (options_.displayAnchorsDuringTransformDrag == enabled) {
        return;
    }
    options_.displayAnchorsDuringTransformDrag = enabled;
    update();
}

void ProjectCanvas::setCarUnwrapOverlay(const CarUnwrapOverlay &overlay) {
    carUnwrapOverlay_.setOverlay(overlay);
    update();
}

void ProjectCanvas::setCarUnwrapVisible(bool visible) {
    if (carUnwrapVisible_ == visible) {
        return;
    }
    carUnwrapVisible_ = visible;
    update();
}

bool ProjectCanvas::carUnwrapVisible() const {
    return carUnwrapVisible_;
}

void ProjectCanvas::setSectionWireframeVisible(bool visible) {
    if (sectionWireframeVisible_ == visible) {
        return;
    }
    sectionWireframeVisible_ = visible;
    update();
}

bool ProjectCanvas::hasCarUnwrap() const {
    return !carUnwrapOverlay_.empty();
}

void ProjectCanvas::setGuideLayersOnTop(bool enabled) {
    if (options_.guideLayersOnTop == enabled) {
        return;
    }
    options_.guideLayersOnTop = enabled;
    invalidateCanvasImageCaches();
    update();
}

void ProjectCanvas::setGuideLayersVisible(bool visible) {
    if (options_.guideLayersVisible == visible) {
        return;
    }
    options_.guideLayersVisible = visible;
    if (!visible && tool_ == QStringLiteral("bucket")) clearBucketPreview();
    invalidateCanvasImageCaches();
    update();
}

bool ProjectCanvas::guideLayersOnTop() const {
    return options_.guideLayersOnTop;
}

void ProjectCanvas::commitGuidelineDrag() {
    if (guidelines_.draggedOrientation == GuidelineOrientation::None) {
        return;
    }
    if (state_ != nullptr) {
        state_->commitProjectEdit();
    }
    guidelines_.draggedOrientation = GuidelineOrientation::None;
    guidelines_.draggedIndex = -1;
}

void ProjectCanvas::setGuidelinesVisible(bool visible) {
    if (guidelines_.visible == visible) {
        return;
    }
    guidelines_.visible = visible;
    if (!visible) {
        commitGuidelineDrag();
    }
    updateCursorForPoint(mapFromGlobal(QCursor::pos()));
    update();
}

void ProjectCanvas::setGuidelinesLocked(bool locked) {
    if (guidelines_.locked == locked) {
        return;
    }
    guidelines_.locked = locked;
    if (locked) {
        commitGuidelineDrag();
    }
    updateCursorForPoint(mapFromGlobal(QCursor::pos()));
    update();
}

bool ProjectCanvas::guidelinesLocked() const {
    return guidelines_.locked;
}

void ProjectCanvas::setGuidelineColor(const QColor &color) {
    const QColor validColor = color.isValid() ? color : kDefaultGuidelineColor;
    if (guidelines_.color == validColor) {
        return;
    }
    guidelines_.color = validColor;
    update();
}

bool ProjectCanvas::deleteAllGuidelines() {
    if (project_ == nullptr
        || (project_->horizontalGuidelines.isEmpty() && project_->verticalGuidelines.isEmpty())) {
        return false;
    }
    if (guidelines_.draggedOrientation != GuidelineOrientation::None) {
        commitGuidelineDrag();
    }
    if (state_ != nullptr) {
        state_->beginProjectEdit();
    }
    project_->horizontalGuidelines.clear();
    project_->verticalGuidelines.clear();
    if (state_ != nullptr) {
        state_->commitProjectEdit();
    }
    guidelines_.draggedOrientation = GuidelineOrientation::None;
    guidelines_.draggedIndex = -1;
    update();
    return true;
}

void ProjectCanvas::setVisibilityBordersEnabled(bool enabled) {
    if (options_.visibilityBordersEnabled == enabled) {
        return;
    }
    options_.visibilityBordersEnabled = enabled;
    update();
}

void ProjectCanvas::setVisibilityBorderResolution(const QSize &resolution) {
    const QSize validResolution = resolution.isValid() ? resolution : kDefaultVisibilityBorderResolution;
    if (options_.borderResolution == validResolution) {
        return;
    }
    options_.borderResolution = validResolution;
    update();
}

void ProjectCanvas::setNudgeSteps(double normalStep, double shiftStep) {
    options_.nudgeStep = normalStep > 0.0 ? normalStep : kDefaultNudgeStep;
    options_.nudgeShiftStep = shiftStep > 0.0 ? shiftStep : kDefaultNudgeShiftStep;
}

void ProjectCanvas::setPipetteColorPickedCallback(std::function<void(const QColor &)> callback) {
    pipetteColorPickedCallback_ = std::move(callback);
}

void ProjectCanvas::setPenFillRequestedCallback(
    std::function<void(
        const QVector<PenLoop> &,
        const std::optional<QColor> &,
        bool)> callback) {
    penFillRequestedCallback_ = std::move(callback);
}

void ProjectCanvas::setPenFillCancelCallback(std::function<void()> callback) {
    penFillCancelCallback_ = std::move(callback);
}

QVector<PenPrimitive> ProjectCanvas::penPrimitiveCatalog() const {
    return buildPenPrimitiveCatalog(geometry_);
}

QVector<catalog::Primitive> ProjectCanvas::compactFillPrimitives(QString *error) const {
    return catalog::buildCatalog(geometry_, error);
}

bool ProjectCanvas::canAssignContourLeeway() const {
    return tool_ == QStringLiteral("pen")
        && pen_.closed
        && pen_.cutoutClosed
        && !pen_.fillRunning;
}

void ProjectCanvas::setContourLeewayEntryId(const QString &entryId) {
    if (contourLeewayEntryId_ == entryId) {
        return;
    }
    contourLeewayEntryId_ = entryId;
    invalidateContourLeewayCache();
    update();
}

QString ProjectCanvas::contourLeewayEntryId() const {
    return contourLeewayEntryId_;
}

QPainterPath ProjectCanvas::contourLeewayPath(QString *error) const {
    if (contourLeewayCacheDirty_ || contourLeewayTargetIdCache_ != pathFigureId_) {
        rebuildContourLeewayCache();
    }
    if (error != nullptr) {
        *error = contourLeewayErrorCache_;
    }

    return contourLeewayPathCache_;
}

void ProjectCanvas::invalidateContourLeewayCache() {
    contourLeewayCacheDirty_ = true;
    contourLeewayPathCache_ = {};
    contourLeewayErrorCache_.clear();
}

void ProjectCanvas::rebuildContourLeewayCache() const {
    contourLeewayCacheDirty_ = false;
    contourLeewayTargetIdCache_ = pathFigureId_;
    contourLeewayPathCache_ = {};
    contourLeewayErrorCache_.clear();
    if (contourLeewayEntryId_.isEmpty()) {
        return;
    }
    const auto *node = state_ != nullptr ? state_->sceneNode(contourLeewayEntryId_) : nullptr;
    if (node == nullptr) {
        contourLeewayErrorCache_ = QStringLiteral("The leeway entry is unavailable");
        return;
    }
    contourLeewayPathCache_ = buildContourLeeway(*node, geometry_, pathFigureId_, &contourLeewayErrorCache_);
}

void ProjectCanvas::setPathFillRunning(PathInteraction &path, bool running, const QString &message) {
    path.fillRunning = running;
    path.fillMessage = running ? message : QString();
    if (!running) {
        path.crossings.clear();
        path.error.clear();
    }
    update();
}

void ProjectCanvas::cancelPathInteraction(PathInteraction &path, const std::function<void()> &cancelCallback) {
    const bool wasRunning = path.fillRunning;
    path.reset();
    if (&path == &pen_) {
        invalidatePenGeometryCache();
    }
    clearCursorHint();
    if (wasRunning && cancelCallback != nullptr) {
        cancelCallback();
    }
    update();
}

void ProjectCanvas::discardPathInteraction(PathInteraction &path,
                                           const std::function<void()> &cancelCallback) {
    if (isSavedFigurePath(path)) {
        commitPathEdit(path);
        if (&path == &pen_) {
            cancelPenInteraction();
        } else {
            cancelLiningInteraction();
        }
        if (state_ != nullptr) {
            state_->clearSelection();
        }
        return;
    }
    const bool wasRunning = path.fillRunning;
    beginPathEdit(path);
    path.points.clear();
    path.cutouts.clear();
    path.crossings.clear();
    path.fillColor = path.pathKind == fls::scene::ContourPathKind::Lining
        ? std::optional<QColor>(fls::scene::kDefaultLiningFillColor) : std::nullopt;
    path.fillMask = false;
    path.error.clear();
    path.fillMessage.clear();
    path.resetHover();
    path.closed = false;
    path.cutoutClosed = true;
    path.activeCutout = -1;
    path.fillRunning = false;
    commitPathEdit(path);
    clearCursorHint();
    if (wasRunning && cancelCallback != nullptr) {
        cancelCallback();
    }
    update();
}

void ProjectCanvas::beginPathEdit(PathInteraction &path) {
    if (!path.pendingEdit.has_value()) {
        path.pendingEdit = capturePathState(path);
    }
}

void ProjectCanvas::commitPathEdit(PathInteraction &path) {
    if (!path.pendingEdit.has_value()) {
        return;
    }
    const bool changed = !pathStatesEqual(*path.pendingEdit, capturePathState(path));
    if (changed) {
        if (isSavedFigurePath(path)) {
            storePathFigure();
        } else {
            path.undoStack.push_back(std::move(*path.pendingEdit));
            path.redoStack.clear();
        }
        if (&path == &pen_) {
            invalidatePenGeometryCache();
        }
    }
    path.pendingEdit.reset();
    const auto settings = loadBehaviorSettings();
    const bool save = &path == &pen_ ? settings.autoSavePenPaths : settings.autoSaveLiningPaths;
    const bool active = (&path == &pen_ && tool_ == QStringLiteral("pen"))
        || (&path == &lining_ && tool_ == QStringLiteral("lining"));
    if (changed && save && active && path.closed && path.cutoutClosed && path.error.isEmpty() && !isSavedFigurePath(path)) {
        if (!savePathFigure(false)) path.error = QStringLiteral("Could not save the completed path");
    }
}

void ProjectCanvas::cancelPathEdit(PathInteraction &path) {
    if (!path.pendingEdit.has_value()) {
        path.resetHover();
        return;
    }
    restorePathState(path, *path.pendingEdit);
    path.pendingEdit.reset();
    if (&path == &pen_) {
        invalidatePenGeometryCache();
    }
    refreshPathAfterHistory(path);
}

void ProjectCanvas::refreshPathAfterHistory(PathInteraction &path) {
    path.resetHover();
    path.crossings.clear();
    path.error.clear();
    const QPoint cursorPoint = mapFromGlobal(QCursor::pos());
    if (&path == &pen_) {
        if (!options_.autoAdjustNewPenHandles || (pen_.closed && pen_.cutoutClosed)) {
            normalizePenPointOrder();
        }
        validatePenInteraction();
        if (options_.penColorAwareSnapping) {
            penSnapCanvasImage_ = {};
            penSnapCanvasKey_.clear();
            if (!penSnapRefreshPending_) {
                penSnapRefreshPending_ = true;
                QTimer::singleShot(0, this, [this]() {
                    penSnapRefreshPending_ = false;
                    if (tool_ != QStringLiteral("pen") || pen_.fillRunning) {
                        return;
                    }
                    updateViewTransform();
                    refreshPenInteractionHint(mapFromGlobal(QCursor::pos()), QGuiApplication::keyboardModifiers());
                });
            }
        } else {
            refreshPenInteractionHint(cursorPoint, QGuiApplication::keyboardModifiers());
        }
    } else {
        validateLiningInteraction();
        if (liningWidthChangedCallback_ != nullptr) {
            liningWidthChangedCallback_(lining_.strokeWidth);
        }
        refreshLiningInteractionHint(cursorPoint, QGuiApplication::keyboardModifiers());
    }
    updateCursorForPoint(cursorPoint);
    update();
}

bool ProjectCanvas::applyPathHistory(PathInteraction &path, bool undo) {
    if (path.fillRunning || path.pendingEdit.has_value()) {
        return false;
    }
    QVector<PathInteractionState> &source = undo ? path.undoStack : path.redoStack;
    QVector<PathInteractionState> &destination = undo ? path.redoStack : path.undoStack;
    if (source.isEmpty()) {
        return false;
    }
    destination.push_back(capturePathState(path));
    const PathInteractionState next = source.takeLast();
    restorePathState(path, next);
    if (&path == &pen_) {
        invalidatePenGeometryCache();
    }
    refreshPathAfterHistory(path);
    return true;
}

bool ProjectCanvas::undoContourEdit() {
    if (meshEdit_.before.has_value()) {
        finishMeshEdit(true);

        return true;
    }
    if (tool_ == QStringLiteral("pen")) {
        return applyPathHistory(pen_, true);
    }
    if (tool_ == QStringLiteral("lining")) {
        return applyPathHistory(lining_, true);
    }
    return false;
}

bool ProjectCanvas::redoContourEdit() {
    if (tool_ == QStringLiteral("pen")) {
        return applyPathHistory(pen_, false);
    }
    if (tool_ == QStringLiteral("lining")) {
        return applyPathHistory(lining_, false);
    }
    return false;
}

void ProjectCanvas::setPenFillRunning(bool running, const QString &message) {
    setPathFillRunning(pen_, running, message);
}

void ProjectCanvas::cancelPenInteraction() {
    if (isSavedFigurePath(pen_)) {
        pathFigureId_.clear();
    }
    penDraft_.reset();
    cancelPathInteraction(pen_, penFillCancelCallback_);
}

PathInteraction &ProjectCanvas::savedFigurePath() {

    return pathFigureKind_ == fls::scene::ContourPathKind::Lining ? lining_ : pen_;
}

bool ProjectCanvas::isSavedFigurePath(const PathInteraction &path) const {

    return !pathFigureId_.isEmpty() && selectedMesh() == nullptr && path.pathKind == pathFigureKind_;
}

void ProjectCanvas::setPathProjectRequestedCallback(std::function<bool()> callback) {
    pathProjectRequestedCallback_ = std::move(callback);
}

bool ProjectCanvas::savePathFigure(bool selectFigure) {
    return savePathFigure(selectFigure, PathFigureRefresh::Reload);
}

bool ProjectCanvas::savePathFigure(bool selectFigure, PathFigureRefresh refresh) {
    if (state_ == nullptr
        || (tool_ != QStringLiteral("pen") && tool_ != QStringLiteral("lining"))) {
        return false;
    }
    PathInteraction &path = tool_ == QStringLiteral("lining") ? lining_ : pen_;
    if (path.points.size() < 2 || path.fillRunning || !pathFigureEditable(path)) {
        return false;
    }
    if (!state_->hasProject()) {
        const PathInteractionState draft = capturePathState(path);
        const QString pathTool = tool_;
        if (pathProjectRequestedCallback_ == nullptr || !pathProjectRequestedCallback_() || !state_->hasProject()) {
            return false;
        }
        restorePathState(path, draft);
        setTool(pathTool);
    }
    commitPathEdit(path);
    if (isSavedFigurePath(path)) {
        if (selectFigure) {
            EditorCommand selection;
            selection.type = EditorCommandType::Selection;
            selection.entries = {pathFigureId_};
            state_->executeCommand(selection);
        }
        return true;
    }
    auto figure = std::make_unique<fls::scene::ContourFigure>();
    const QString id = QStringLiteral("contour_%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));

    figure->id = id;
    figure->name = path.pathKind == fls::scene::ContourPathKind::Lining
        ? QStringLiteral("Lining path") : QStringLiteral("Pen contour");
    figure->data = capturePathState(path);
    figure->data.fillColor = fls::scene::contourFillColor(figure->data);
    releaseSavedFigure();
    syncingPathFigure_ = true;
    state_->beginProjectEdit();
    const QVector<QString> previousSelection = state_->selectionEntries();
    EditorCommand insert;
    insert.type = EditorCommandType::Insert;
    if (path.pathKind != fls::scene::ContourPathKind::Pen || !loadBehaviorSettings().penAlwaysOnTop) {
        insert.entries = previousSelection;
    }
    insert.clipboard.emplace();
    insert.clipboard->nodes.push_back(std::move(figure));
    if (!state_->executeCommand(insert)) {
        state_->cancelProjectEdit();
        syncingPathFigure_ = false;
        return false;
    }
    auto *inserted = static_cast<fls::scene::ContourFigure *>(state_->sceneNode(id));
    bool invertible = false;
    const QTransform inverse = sceneWorldTransform(*inserted).inverted(&invertible);

    if (!invertible) {
        state_->cancelProjectEdit();
        syncingPathFigure_ = false;
        return false;
    }
    EditorCommand data;
    data.entries = {id};
    data.property = QStringLiteral("contourData");
    data.contourData = transformedContourData(inserted->data, inverse);
    state_->executeCommand(data);
    pathFigureId_ = id;
    pathFigureKind_ = path.pathKind;
    (path.pathKind == fls::scene::ContourPathKind::Lining ? liningDraft_ : penDraft_).reset();
    path.undoStack.clear();
    path.redoStack.clear();
    EditorCommand selection;
    selection.type = EditorCommandType::Selection;
    selection.entries = selectFigure ? QVector<QString>{id} : previousSelection;
    state_->executeCommand(selection);
    state_->commitProjectEdit();
    state_->noteProjectStructureChanged();
    syncingPathFigure_ = false;
    if (refresh == PathFigureRefresh::Reload) {
        reloadPathFigure();
    } else {
        path.resetHover();
    }

    return true;
}

void ProjectCanvas::startNewPenContour() {
    commitPathEdit(pen_);
    cancelPenInteraction();
    if (state_ != nullptr) {
        EditorCommand selection;
        selection.type = EditorCommandType::Selection;
        state_->executeCommand(selection);
    }
    setTool(QStringLiteral("pen"));
}

void ProjectCanvas::syncPathFigureSelection() {
    if (syncingPathFigure_ || state_ == nullptr) {
        return;
    }
    const QSet<QString> selected = state_->selectedLayerIds();
    const bool selectedFigureEntry = state_->selectedEntryIds_.isEmpty()
        || (state_->selectedEntryIds_.size() == 1 && selected.contains(state_->selectedEntryIds_.front()));
    const auto *figure = selected.size() == 1 && state_->selectedGuideLayerIds().isEmpty() && selectedFigureEntry
        ? state_->sceneNode(*selected.constBegin()) : nullptr;
    if (figure != nullptr && !fls::scene::isContourGeometry(figure->kind())) figure = nullptr;
    const QString nextId = figure != nullptr ? figure->id : QString();

    if (nextId == pathFigureId_) {
        reloadPathFigure();
        return;
    }
    releaseSavedFigure();
    if (figure != nullptr) {
        if (figure->kind() == fls::scene::LayerKind::Mesh) {
            pathFigureKind_ = fls::scene::ContourPathKind::Pen;
            commitPathEdit(pen_);
            penDraft_ = capturePathState(pen_);
            pen_.reset();
            meshEdit_ = {};
            pathFigureId_ = nextId;
            setTool(QStringLiteral("pen"));
            update();

            return;
        }
        const auto data = static_cast<const fls::scene::ContourFigure *>(figure)->data;
        pathFigureKind_ = data.pathKind;
        PathInteraction &path = savedFigurePath();
        commitPathEdit(path);
        (pathFigureKind_ == fls::scene::ContourPathKind::Lining ? liningDraft_ : penDraft_) = capturePathState(path);
        pathFigureId_ = nextId;
        reloadPathFigure();
        setTool(pathFigureKind_ == fls::scene::ContourPathKind::Lining ? QStringLiteral("lining") : QStringLiteral("pen"));
    }
    invalidatePenGeometryCache();
    update();
}

void ProjectCanvas::releaseSavedFigure() {
    if (pathFigureId_.isEmpty()) {
        return;
    }
    finishMeshEdit();
    meshEdit_ = {};
    PathInteraction &previous = savedFigurePath();
    auto &draft = pathFigureKind_ == fls::scene::ContourPathKind::Lining ? liningDraft_ : penDraft_;
    const auto &cancel = pathFigureKind_ == fls::scene::ContourPathKind::Lining
        ? liningFillCancelCallback_ : penFillCancelCallback_;

    commitPathEdit(previous);
    if (previous.fillRunning && cancel != nullptr) {
        cancel();
    }
    previous.reset();
    if (draft.has_value()) {
        restorePathState(previous, *draft);
        draft.reset();
    }
    if (previous.pathKind == fls::scene::ContourPathKind::Lining && liningWidthChangedCallback_ != nullptr) {
        liningWidthChangedCallback_(previous.strokeWidth);
    }
    pathFigureId_.clear();
}

void ProjectCanvas::reloadPathFigure() {
    if (syncingPathFigure_ || pathFigureId_.isEmpty() || state_ == nullptr) {
        return;
    }
    PathInteraction &path = savedFigurePath();
    if (path.pendingEdit.has_value() || path.fillRunning) {
        return;
    }
    const auto *figure = state_->sceneNode(pathFigureId_);
    if (figure == nullptr || !fls::scene::isContourGeometry(figure->kind())) {
        syncPathFigureSelection();
        return;
    }
    if (const auto *mesh = dynamic_cast<const fls::scene::Mesh *>(figure)) {
        for (auto vertex = meshEdit_.vertices.begin(); vertex != meshEdit_.vertices.end();) {
            if (*vertex >= mesh->data.vertices.size()) vertex = meshEdit_.vertices.erase(vertex);
            else ++vertex;
        }
        update();

        return;
    }
    PathInteractionState data = static_cast<const fls::scene::ContourFigure *>(figure)->data;
    const QTransform world = sceneWorldTransform(*figure);

    data.fillColor = fls::scene::contourFillColor(data);
    restorePathState(path, transformedContourData(std::move(data), world));
    path.undoStack.clear();
    path.redoStack.clear();
    invalidatePenGeometryCache();
    refreshPathAfterHistory(path);
}

void ProjectCanvas::storePathFigure() {
    auto *figure = state_->sceneNode(pathFigureId_);
    PathInteractionState data = capturePathState(savedFigurePath());
    bool invertible = false;
    const QTransform inverse = figure != nullptr
        ? sceneWorldTransform(*figure).inverted(&invertible) : QTransform();

    if (figure == nullptr || figure->kind() != fls::scene::LayerKind::Contour || state_->isLayerLocked(pathFigureId_) || !invertible) {
        return;
    }
    data = transformedContourData(std::move(data), inverse);
    syncingPathFigure_ = true;
    EditorCommand command;
    command.entries = {pathFigureId_};
    command.property = QStringLiteral("contourData");
    command.contourData = std::move(data);
    state_->executeCommand(command);
    syncingPathFigure_ = false;
}

bool ProjectCanvas::pathFigureVisible(const PathInteraction &path) const {
    if (!isSavedFigurePath(path) || state_ == nullptr) {
        return true;
    }
    for (const fls::scene::Layer *node = state_->sceneNode(pathFigureId_); node != nullptr; node = node->parent()) {
        if (!node->visible) {
            return false;
        }
    }

    return true;
}

bool ProjectCanvas::pathFigureEditable(const PathInteraction &path) const {
    if (selectedMesh() != nullptr) return false;
    if (!isSavedFigurePath(path)) {
        return true;
    }
    const auto *figure = state_ != nullptr ? state_->sceneNode(pathFigureId_) : nullptr;

    return figure != nullptr && !state_->isLayerLocked(pathFigureId_)
        && sceneWorldTransform(*figure).isInvertible() && pathFigureVisible(path);
}

void ProjectCanvas::setLiningFillRequestedCallback(
    std::function<void(const QVector<PenPoint> &, double, const std::optional<QColor> &)> callback) {
    liningFillRequestedCallback_ = std::move(callback);
}

void ProjectCanvas::setLiningFillCancelCallback(std::function<void()> callback) {
    liningFillCancelCallback_ = std::move(callback);
}

void ProjectCanvas::setLiningWidthChangedCallback(std::function<void(double)> callback) {
    liningWidthChangedCallback_ = std::move(callback);
}

QVector<PenPrimitive> ProjectCanvas::liningPrimitiveCatalog() const {
    return buildLiningPrimitiveCatalog(geometry_);
}

QVector<catalog::Primitive> ProjectCanvas::thinFillPrimitives(QString *error) const {

    return thin::buildCatalog(geometry_, error);
}

void ProjectCanvas::setLiningFillRunning(bool running, const QString &message) {
    setPathFillRunning(lining_, running, message);
}

void ProjectCanvas::cancelLiningInteraction() {
    if (isSavedFigurePath(lining_)) {
        pathFigureId_.clear();
    }
    liningDraft_.reset();
    cancelPathInteraction(lining_, liningFillCancelCallback_);
}

void ProjectCanvas::setLiningWidth(double width) {
    if (!std::isfinite(width) || width <= 0.0 || !pathFigureEditable(lining_)) {
        return;
    }
    const double adjusted = std::clamp(width, kMinimumLiningWidth, kMaximumLiningWidth);
    const bool uniform = std::all_of(lining_.points.cbegin(), lining_.points.cend(), [&](const auto &point) {
        return qFuzzyCompare(liningPointWidth(point, lining_.strokeWidth), adjusted);
    });
    if (qFuzzyCompare(lining_.strokeWidth, adjusted) && uniform) {
        return;
    }
    if (!lining_.points.isEmpty())
        beginPathEdit(lining_);
    lining_.strokeWidth = adjusted;
    QSettings().setValue(QStringLiteral("ui/behavior/liningWidth"), adjusted);
    for (auto &point : lining_.points)
        point.strokeWidth = adjusted;
    if (!lining_.points.isEmpty())
        commitPathEdit(lining_);
    validateLiningInteraction();
    if (liningWidthChangedCallback_ != nullptr) {
        liningWidthChangedCallback_(lining_.strokeWidth);
    }
    update();
}

double ProjectCanvas::liningWidth() const {
    return lining_.strokeWidth;
}

void ProjectCanvas::adjustLiningWidth(double delta, const QPointF &screenPoint) {
    const auto hit = liningWidthHandleAtScreen(screenPoint);
    if (hit.valid()) {
        beginPathEdit(lining_);
        auto &point = lining_.points[hit.pointIndex];
        point.strokeWidth = std::clamp(liningPointWidth(point, lining_.strokeWidth) + delta, kMinimumLiningWidth, kMaximumLiningWidth);
        commitPathEdit(lining_);
        refreshLiningInteractionHint(screenPoint, QGuiApplication::keyboardModifiers());
        return;
    }
    setLiningWidth(lining_.strokeWidth + delta);
    refreshLiningInteractionHint(screenPoint, QGuiApplication::keyboardModifiers());
}

void ProjectCanvas::closePenPath() {
    if (!pathFigureEditable(pen_)) {
        return;
    }
    const double worldPerPixel = camera_.worldPerPixel();
    const PenContour contour = buildPenContour(currentPenLoops(), worldPerPixel * 0.25);
    if (!contour.valid()) {
        pen_.crossings = contour.crossings;
        pen_.error = contour.error.isEmpty() ? QStringLiteral("Invalid Pen path") : contour.error;
        refreshPenInteractionHint(worldToScreen(pen_.hoverWorld),
                                  QGuiApplication::keyboardModifiers());
        update();
        return;
    }
    if (penFillRequestedCallback_ == nullptr) {
        pen_.error = QStringLiteral("Pen fill is unavailable");
        refreshPenInteractionHint(worldToScreen(pen_.hoverWorld),
                                  QGuiApplication::keyboardModifiers());
        update();
        return;
    }
    const QVector<PenLoop> loops = currentPenLoops();
    const std::optional<QColor> fillColor = pen_.fillColor;
    const bool fillMask = pen_.fillMask;
    pen_.resetHover();
    pen_.crossings.clear();
    pen_.error.clear();
    clearCursorHint();
    pen_.fillRunning = true;
    pen_.fillMessage = QStringLiteral("Filling Pen path…");
    update();
    penFillRequestedCallback_(
        loops, fillColor, fillMask);
}

void ProjectCanvas::requestLiningFill() {
    if (!pathFigureEditable(lining_)) {
        return;
    }
    validateLiningInteraction();
    if (!lining_.error.isEmpty()) {
        refreshLiningInteractionHint(worldToScreen(lining_.hoverWorld),
                                     QGuiApplication::keyboardModifiers());
        update();
        return;
    }
    if (liningFillRequestedCallback_ == nullptr) {
        lining_.error = QStringLiteral("Lining fill is unavailable");
        refreshLiningInteractionHint(worldToScreen(lining_.hoverWorld),
                                     QGuiApplication::keyboardModifiers());
        update();
        return;
    }
    const QVector<PenPoint> points = lining_.points;
    const std::optional<QColor> fillColor = lining_.fillColor;
    lining_.resetHover();
    lining_.error.clear();
    clearCursorHint();
    lining_.fillRunning = true;
    lining_.fillMessage = QStringLiteral("Tracing lining path…");
    update();
    liningFillRequestedCallback_(points, lining_.strokeWidth, fillColor);
}

void ProjectCanvas::refitView() {
    camera_.setViewBounds(projectBounds());
    updateViewTransform();
}

bool ProjectCanvas::centerViewOnSelection() {
    if (project_ == nullptr || state_ == nullptr) {
        return false;
    }
    updateViewTransform();
    const QRectF bounds = cachedSelectionWorldBounds();
    if (!bounds.isValid() || bounds.isEmpty()) {
        return false;
    }
    const QPointF selectionScreenCenter = worldToScreen(bounds.center());
    camera_.adjustPan(QPointF(kRulerExtent + (width() - kRulerExtent) * 0.5,
                              kRulerExtent + (height() - kRulerExtent) * 0.5) - selectionScreenCenter);
    invalidateSceneCache();
    update();
    return true;
}

bool ProjectCanvas::fitViewToVisibleArea() {
    if (project_ == nullptr || !options_.borderResolution.isValid()) {
        return false;
    }
    const QRectF visibleArea(
        -options_.borderResolution.width() * 0.5,
        -options_.borderResolution.height() * 0.5,
        options_.borderResolution.width(),
        options_.borderResolution.height());
    camera_.reset();
    camera_.setViewBounds(visibleArea);
    updateViewTransform();
    invalidateSceneCache();
    update();
    return true;
}

QPointF ProjectCanvas::viewCenterWorld() {
    updateViewTransform();
    return screenToWorld(QPointF(kRulerExtent + (width() - kRulerExtent) * 0.5,
                                 kRulerExtent + (height() - kRulerExtent) * 0.5));
}

QRectF ProjectCanvas::selectionWorldBounds() const {
    return cachedSelectionWorldBounds();
}

QRectF ProjectCanvas::projectBounds() const {
    BoundsAccumulator acc;
    forEachSceneShape([&](const fls::scene::Shape &shape, const QTransform &world, int) {
        if (shape.visible) {
            acc.add(world, flatEntryVisualRect(shape, geometry_));
        }
        return true;
    }, /*reverse=*/false);
    forEachSceneGuide([&](const fls::scene::GuideLayer &guide, const QTransform &world, const QString &sectionGroupId) {
        const QSizeF size = sceneNodeSize(guide, geometry_);
        if (guide.visible && size.width() > 0 && size.height() > 0 && isSectionActive(sectionGroupId)) {
            acc.add(world, sceneLocalRect(size));
        }
        return true;
    }, /*reverse=*/false);
    if (state_ != nullptr) {
        for (const SceneRenderEntry &entry : state_->renderEntries()) {
            if (fls::scene::isContourGeometry(entry.kind) && entry.node->visible
                && isSectionActive(entry.sectionGroupId)) {
                acc.add(entry.worldTransform, sceneLocalRect(*entry.node, geometry_));
            }
        }
    }
    if (!acc.hasBounds() || acc.bounds().isEmpty()) {
        return kDefaultProjectBounds;
    }
    return acc.bounds();
}

void ProjectCanvas::updateViewTransform() {
    if (!camera_.hasViewBounds()) {
        camera_.setViewBounds(projectBounds());
    }
    const double viewportWidth = std::max(width() - kRulerExtent, 1.0);
    const double viewportHeight = std::max(height() - kRulerExtent, 1.0);
    camera_.recompute(QPointF(kRulerExtent, kRulerExtent), viewportWidth, viewportHeight);
}

QPointF ProjectCanvas::worldToScreen(const QPointF &point) const {
    return camera_.worldToScreen(point);
}

QPointF ProjectCanvas::screenToWorld(const QPointF &point) const {
    return camera_.screenToWorld(point);
}

QPolygonF ProjectCanvas::screenQuad(const QTransform &entryToWorld, const QRectF &localRect) const {
    QPolygonF polygon;
    polygon << worldToScreen(entryToWorld.map(localRect.topLeft()))
            << worldToScreen(entryToWorld.map(localRect.topRight()))
            << worldToScreen(entryToWorld.map(localRect.bottomRight()))
            << worldToScreen(entryToWorld.map(localRect.bottomLeft()));
    return polygon;
}

} // namespace gui
