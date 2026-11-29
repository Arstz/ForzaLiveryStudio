#pragma once

#include "compact_fit_catalog.h"
#include "car_unwrap_overlay_cache.h"
#include "canvas_camera.h"
#include "geometry_snap.h"
#include "core_types.h"
#include "layer.h"
#include "lining_fill.h"
#include "gui/key_bindings.h"
#include "native_shape_renderer.h"
#include "path_interaction.h"
#include "mesh_edit.h"
#include "theme_manager.h"
#include "pen_fill.h"
#include "region_extract.h"
#include "region_fill.h"
#include "shape_geometry_store.h"

#include <QtCore>
#include <QtGui>
#include <QtOpenGLWidgets>

#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

class QPainter;
class QMouseEvent;
class QMessageBox;
class QWheelEvent;
class QSvgRenderer;

namespace gui {

class CanvasTool;
class EditorState;

class ProjectCanvas final : public QOpenGLWidget {
public:
    explicit ProjectCanvas(QWidget *parent = nullptr);
    ~ProjectCanvas() override;

    void setProject(fls::Project *project);
    void setEditorState(EditorState *state);
    bool loadGeometry(QString *error = nullptr);
    QSizeF shapeSize(int shapeId) const;
    QRectF shapeInkBounds(int shapeId) const;
    void setTool(const QString &tool);
    QString tool() const;
    void invalidateSelectionCache();
    void invalidateSceneCache();
    void invalidateGuideImageCache();
    void resetRelativeSelectionFrame();
    void refitView();
    bool centerViewOnSelection();
    bool fitViewToVisibleArea();
    QPointF viewCenterWorld();
    QRectF selectionWorldBounds() const;
    void setCanvasColor(const QColor &color);
    QColor canvasColor() const;
    void setTransformRelativeMode(bool relative);
    void setBucketTolerance(int tolerance);
    int bucketTolerance() const;
    void setBucketToleranceChangedCallback(std::function<void(int)> callback);
    bool bucketSelectionPending() const;
    bool cancelBucketSelection();
    void setMoveToolAutoSelect(bool enabled);
    bool moveToolAutoSelect() const;
    void setAutomaticSnapping(bool enabled);
    void setPenColorAwareSnapping(bool enabled);
    void setAutoAdjustNewPenHandles(bool enabled);
    void setPipetteAutoReturn(bool enabled);
    void setSelectionFlashEnabled(bool enabled);
    bool selectionFlashEnabled() const;
    void setDisplayAnchorsDuringTransformDrag(bool enabled);
    void setSeparateSelectAndMarqueeTools(bool enabled);
    void setSelectShapesByBoundingBox(bool enabled);
    void setShowSelectedShapeOutlines(bool enabled);
    void setHoverShapeOutline(bool enabled);
    void setSeparateOpacityAndSkewTools(bool enabled);
    void setGuideLayersVisible(bool visible);
    void setGuideLayersOnTop(bool enabled);
    bool guideLayersOnTop() const;
    void setGuidelinesVisible(bool visible);
    void setGuidelinesLocked(bool locked);
    bool guidelinesLocked() const;
    void setGuidelineColor(const QColor &color);
    bool deleteAllGuidelines();
    void setVisibilityBordersEnabled(bool enabled);
    void setVisibilityBorderResolution(const QSize &resolution);
    void setNudgeSteps(double normalStep, double shiftStep);
    std::optional<QColor> guideColorAtScreenPoint(const QPointF &point) const;
    std::optional<QColor> colorAtScreenPoint(const QPointF &point) const;
    void setPipetteColorPickedCallback(std::function<void(const QColor &)> callback);
    void setPenFillRequestedCallback(
        std::function<void(
            const QVector<PenLoop> &,
            const std::optional<QColor> &,
            bool)> callback);
    void setPenFillCancelCallback(std::function<void()> callback);
    void setMeshFillRequestedCallback(std::function<void(const QString &)> callback);
    void setMeshFillCancelCallback(std::function<void()> callback);
    void setMeshFillSourceId(const QString &id);
    QVector<PenPrimitive> penPrimitiveCatalog() const;
    QVector<catalog::Primitive> compactFillPrimitives(QString *error = nullptr) const;
    QVector<catalog::Primitive> thinFillPrimitives(QString *error = nullptr) const;
    bool canAssignContourLeeway() const;
    void setContourLeewayEntryId(const QString &entryId);
    QString contourLeewayEntryId() const;
    QPainterPath contourLeewayPath(QString *error = nullptr) const;
    void invalidateContourLeewayCache();
    void setPenFillRunning(bool running, const QString &message = QString());
    void cancelPenInteraction();
    void setPathProjectRequestedCallback(std::function<bool()> callback);
    bool savePathFigure(bool selectFigure = true);
    void startNewPenContour();
    void setLiningFillRequestedCallback(
        std::function<void(const QVector<PenPoint> &, double, const std::optional<QColor> &)> callback);
    void setLiningFillCancelCallback(std::function<void()> callback);
    void setLiningWidthChangedCallback(std::function<void(double)> callback);
    QVector<PenPrimitive> liningPrimitiveCatalog() const;
    void setLiningFillRunning(bool running, const QString &message = QString());
    void cancelLiningInteraction();
    void setLiningWidth(double width);
    double liningWidth() const;

    void setCarUnwrapOverlay(const CarUnwrapOverlay &overlay);
    void setCarUnwrapVisible(bool visible);
    bool carUnwrapVisible() const;
    void setSectionWireframeVisible(bool visible);
    bool hasCarUnwrap() const;
    void cycleFlipSelection();

    bool createRegionsForSelectedGuide(int smallRegionMergeArea,
                                       QString *message = nullptr);
    void clearRegionOverlay();

    bool prepareRegionFillBatch(RegionFillBatchRequest *request,
                                QString *message = nullptr) const;
    bool applyRegionFillBatch(RegionFillBatchResult result,
                              QString *message = nullptr);
    void clearRegionFills();
    QVector<GeneratedRegionVariant> regionFillWorldVariants();
    void hideRegionOverlay();

    enum class AlignEdge { Left, HCenter, Right, Top, VCenter, Bottom };
    enum class DistributeAxis { Horizontal, Vertical };
    bool alignSelection(AlignEdge edge);
    bool distributeSelection(DistributeAxis axis);
    bool handleKeyBinding(KeyInteraction interaction, KeyEventPhase phase, bool autoRepeat);
    void cancelActiveInput();
    bool undoContourEdit();
    bool redoContourEdit();

    bool currentTransformBox(QPointF *center,
                             double *width,
                             double *height,
                             QTransform *boxFrame) const;

protected:
    void initializeGL() override;
    void paintGL() override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
    void leaveEvent(QEvent *event) override;
    bool focusNextPrevChild(bool next) override;

private:
    friend class CanvasTool;
    friend class SelectTool;
    friend class MoveTool;
    friend class MarqueeTool;
    friend class TransformTool;
    friend class RotateTool;
    friend class SkewTool;
    friend class OpacityTool;
    friend class PipetteTool;
    friend class PenTool;
    friend class LiningTool;
    friend class BucketTool;

    static constexpr double kPenCloseRadius = 8.0;
    static constexpr double kPenEditRadius = 9.0;
    static constexpr double kDefaultNudgeStep = 0.1;
    static constexpr double kDefaultNudgeShiftStep = 1.0;
    static constexpr double kMinimumLiningWidth = 0.1;
    static constexpr double kMaximumLiningWidth = 256.0;
    static constexpr double kLiningWidthHandleOffsetPixels = 12.0;
    static constexpr QSize kDefaultVisibilityBorderResolution{1920, 1080};
    inline static const QColor kDefaultGuidelineColor{0, 170, 255};

    enum class DragMode {
        None,
        Pan,
        PendingMove,
        Move,
        Marquee,
        TransformMove,
        Scale,
        Skew,
        Opacity,
        Rotate,
    };

    enum class GuidelineOrientation {
        None,
        Horizontal,
        Vertical,
    };

    struct HitEntry {
        int layerIndex = -1;
        QString layerId;
        QPolygonF screenPolygon;
        QRectF screenBounds;
        QPainterPath screenBody;
        bool raster = false;
    };

    struct CachedPenSegment {
        PenBoundarySegment segment;
        int insertIndex = -1;
    };

    struct CachedPenLoop {
        QPainterPath path;
        QPainterPath openPath;
        QVector<CachedPenSegment> segments;
        int loopIndex = -1;
    };

    struct PenGeometryCache {
        QPainterPath worldPath;
        QPainterPath completedWorldPath;
        QPainterPath screenPath;
        QPainterPath completedScreenPath;
        QVector<CachedPenLoop> loops;
        QTransform screenCamera;
        quint64 screenRevision = std::numeric_limits<quint64>::max();
        quint64 revision = std::numeric_limits<quint64>::max();
    };

    struct PenHitPointEntry {
        QPointF screenPosition;
        int pointIndex = -1;
        int loopIndex = -1;
        int handle = 0;
    };

    struct PenHitEdgeEntry {
        QPointF screenStart;
        QPointF screenEnd;
        QPointF worldStart;
        QPointF worldEnd;
        int insertIndex = -1;
        int loopIndex = -1;
    };

    struct PenHitCache {
        QVector<PenHitPointEntry> points;
        QVector<PenHitEdgeEntry> edges;
        QHash<quint64, QVector<int>> pointCells;
        QHash<quint64, QVector<int>> edgeCells;
        QTransform camera;
        quint64 revision = std::numeric_limits<quint64>::max();
    };

    struct PenPointHit {
        int pointIndex = -1;
        int loopIndex = -1;
        int handle = 0;
        double screenDistance = std::numeric_limits<double>::max();

        bool valid() const { return pointIndex >= 0; }
    };

    struct MeshEditHit {
        int vertex = -1;
        int edge = -1;
        int handle = -1;
        double parameter = 0.0;
        bool valid() const { return vertex >= 0 || edge >= 0; }
    };

    struct MeshInteraction {
        QSet<int> vertices;
        QVector<MeshEditEdge> edges;
        MeshEditHit hover;
        MeshEditHit drag;
        QPointF startWorld;
        QTransform inverse;
        std::optional<fls::scene::MeshData> before;
    };

    struct EntryStart {
        double x = 0.0;
        double y = 0.0;
        double scaleX = 1.0;
        double scaleY = 1.0;
        double rotation = 0.0;
        double skew = 0.0;
        double opacity = 1.0;
    };

    struct SelectionBox {
        bool valid = false;
        QRectF localRect;
        QTransform localToWorld;
    };

    struct DragTransformFrame {
        QTransform local;
        QTransform parentWorld;
        QTransform parentInverse;
        fls::scene::Layer *node = nullptr;
        bool parentInvertible = false;
        double skew = 0.0;
    };

    struct DragState {
        SelectionBox startBox;
        QRectF startSelectionBounds;
        QRectF marqueeRect;
        QPointF startScreen;
        QPointF lastScreen;
        QPointF startWorld;
        QPointF rotateCenterWorld;
        QPointF scaleHandleLocal;
        QPointF scaleAnchorLocal;
        QPointF scaleCenterLocal;
        QPointF scaleAnchorWorld;
        QPointF scaleHandleStartWorld;
        QPointF scaleCenterWorld;
        QSizeF scaleHintBaseExtents;
        QString activeHandle;
        QString scaleHintSelectionSignature;
        QHash<QString, EntryStart> starts;
        QHash<QString, EntryStart> guideStarts;
        QHash<QString, QTransform> groupStartFrames;
        QVector<DragTransformFrame> transformFrames;
        QVector<QString> transformTargetIds;
        QVector<GeometrySnapOutline> snapOutlines;
        GeometrySnapTargets snapTargets;
        QVector<GeometrySnapIndicator> snapIndicators;
        QVector<fls::scene::Shape *> layers;
        QVector<fls::scene::Layer *> contours;
        QVector<fls::scene::GuideLayer *> guides;
        QVector<QString> groupIds;
        DragMode mode = DragMode::None;
        bool duplicated = false;
        bool usesProjectEdit = false;
        bool scaleHintBaseValid = false;
        double rotateStartAngle = 0.0;
        double scaleHintStartScaleX = 1.0;
        double scaleHintStartScaleY = 1.0;
    };

    struct BucketRequest;
    struct BucketWork;
    struct BucketSelection;

    struct BucketState {
        std::shared_ptr<const BucketRequest> pending;
        std::shared_ptr<BucketWork> work;
        std::shared_ptr<const BucketSelection> selection;
        QPointer<QMessageBox> warning;
        QTimer warningTimer;
        int tolerance = kDefaultBucketTolerance;
    };

    struct RegionOverlayState {
        QString guideId;
        RegionExtractionResult overlay;
        QVector<RegionFillLayer> fills;
        QHash<int, QPainterPath> fillSilhouettes;
        quint64 generation = 0;
        bool showFills = false;
        bool hidden = false;
    };

    struct GuidelineState {
        QColor color = kDefaultGuidelineColor;
        GuidelineOrientation draggedOrientation = GuidelineOrientation::None;
        int draggedIndex = -1;
        bool visible = true;
        bool locked = false;
        bool rulerPressActive = false;
    };

    struct FlashState {
        QSet<QString> layerIds;
        QElapsedTimer clock;
        QTimer timer;
        bool enabled = true;
    };

    struct SelectionFrame {
        QSet<QString> layerSignature;
        QSet<QString> guideSignature;
        double referenceRotation = 0.0;
    };

    struct FlipCycleState {
        QVector<QString> targetIds;
        QHash<QString, fls::scene::Transform2D> baseline;
        QHash<QString, fls::scene::Transform2D> expected;
        QRectF bounds;
        int step = 0;
    };

    struct CanvasOptions {
        QColor canvasColor;
        QSize borderResolution = kDefaultVisibilityBorderResolution;
        bool transformRelativeMode = false;
        bool moveToolAutoSelect = false;
        bool automaticSnapping = kDefaultAutomaticSnapping;
        bool penColorAwareSnapping = kDefaultPenColorAwareSnapping;
        bool autoAdjustNewPenHandles = kDefaultAutoAdjustNewPenHandles;
        bool pipetteAutoReturn = true;
        bool displayAnchorsDuringTransformDrag = true;
        bool separateSelectAndMarqueeTools = false;
        bool selectShapesByBoundingBox = false;
        bool showSelectedShapeOutlines = true;
        bool hoverShapeOutline = kDefaultHoverShapeOutline;
        bool separateOpacityAndSkewTools = false;
        bool guideLayersVisible = true;
        bool guideLayersOnTop = true;
        bool visibilityBordersEnabled = true;
        double nudgeStep = kDefaultNudgeStep;
        double nudgeShiftStep = kDefaultNudgeShiftStep;
    };

    QRectF projectBounds() const;
    void updateViewTransform();
    QPointF worldToScreen(const QPointF &point) const;
    QPointF screenToWorld(const QPointF &point) const;
    QPolygonF screenQuad(const QTransform &entryToWorld, const QRectF &localRect) const;
    const fls::scene::Group *sceneTree() const;
    bool isSectionActive(const QString &sectionGroupId) const;
    void forEachSceneShape(const std::function<bool(const fls::scene::Shape &, const QTransform &, int)> &visit,
                           bool reverse) const;
    void forEachSceneGuide(const std::function<bool(const fls::scene::GuideLayer &, const QTransform &, const QString &)> &visit,
                           bool reverse) const;
    QPainterPath shapeSelectionBody(const fls::scene::Shape &shape);
    QVector<HitEntry> hitEntries();
    QVector<QString> layersAtScreenPoint(const QPointF &point);
    std::optional<QColor> layerColorAtScreenPoint(const QPointF &point) const;
    QString selectTargetAtScreenPoint(const QPointF &point, Qt::KeyboardModifiers modifiers);
    void selectAtScreenPoint(const QPointF &point, Qt::KeyboardModifiers modifiers);
    bool prepareMoveAutoSelection(Qt::KeyboardModifiers modifiers);
    QRectF selectedScreenBounds() const;
    QRectF selectedWorldBounds() const;
    const QRectF &cachedSelectionWorldBounds() const;
    SelectionBox currentSelectionBox() const;
    SelectionBox buildSelectionBox() const;
    QTransform boxToScreen(const SelectionBox &box) const;
    bool boxContainsScreenPoint(const SelectionBox &box, const QPointF &screenPoint) const;
    QVector<fls::scene::Shape *> selectedLayers() const;
    QVector<fls::scene::GuideLayer *> selectedGuideLayers() const;
    void captureDragStarts();
    void captureDragSnapGeometry();
    void collectDragGroups(QVector<QString> &groupIds,
                           QHash<QString, QTransform> &startFrames,
                           QSet<QString> &groupedLayerIds,
                           QSet<QString> &groupedGuideIds) const;
    QVector<QString> dragTransformTargetIds() const;
    void captureScaleReference();
    void beginToolDrag(const QPointF &screenPos, const QPointF &boxCenterWorld);
    bool startToolDrag(const QPointF &screenPoint, Qt::KeyboardModifiers modifiers);
    void beginRotateDrag(const QPointF &boxCenterWorld);
    void applyMoveDrag(const QPointF &screenPoint, Qt::KeyboardModifiers modifiers);
    QPointF snappedMoveDelta(const QPointF &delta, Qt::KeyboardModifiers modifiers);
    bool nudgeSelection(const QPointF &delta);
    bool applyAlignDistribute(const std::function<QVector<QPointF>(const QVector<QRectF> &)> &computeDeltas,
                              bool descendSoleGroup = false);
    void applyScaleDrag(const QPointF &screenPoint, Qt::KeyboardModifiers modifiers);
    QPointF snappedScaleFactors(const QPointF &factors, const QPointF &anchorLocal, bool scaleX, bool scaleY,
                                bool uniform);
    void drawSnapIndicators(QPainter &painter) const;
    void applySkewDrag(const QPointF &screenPoint);
    void applyOpacityDrag(const QPointF &screenPoint);
    void applyDragTransform(const QTransform &transform, bool preMultiply);
    void applyWorldTransformToDragItems(const QTransform &worldTransform);
    QString transformSelectionSignature() const;
    QSizeF transformBoxVisualExtents(const SelectionBox &box) const;
    void captureScaleHintReference();
    void applyRotateDrag(const QPointF &screenPoint, Qt::KeyboardModifiers modifiers);
    void clearCursorHint();
    void setCursorHint(const QPointF &point, const QStringList &lines);
    void drawCursorHint(QPainter &painter);
    bool isTransformDrag() const;
    void requestLiveSceneUpdate();
    void resetDragState();
    void finishDrag();
    void cancelDrag();
    QString transformHandleAt(const QPointF &point, const SelectionBox &box) const;
    bool rotateZoneAt(const QPointF &point, const SelectionBox &box) const;
    void resolveHandleCursor(const QString &handle, const SelectionBox *box,
                             Qt::CursorShape *shape, QString *iconFile) const;
    Qt::CursorShape cursorForScaleHandle(const QString &handle, const SelectionBox *box = nullptr) const;
    QCursor cursorForTransformHandle(const QString &handle, const SelectionBox *box = nullptr) const;
    Qt::CursorShape cursorForPoint(const QPointF &point);
    void updateCursorForPoint(const QPointF &point);
    QCursor pipetteCursor() const;
    QCursor rotateCursor() const;
    QCursor rotateCursorForPoint(const QPointF &point, const SelectionBox &box) const;
    void drawVisibilityBorders(QPainter &painter);
    void drawRulersAndGuidelines(QPainter &painter);
    void commitGuidelineDrag();
    void drawCanvasReferenceOverlay(QPainter &painter);
    void drawOverlay(QPainter &painter);
    GuidelineOrientation rulerAt(const QPointF &point) const;
    int guidelineAtRuler(const QPointF &point, GuidelineOrientation orientation) const;
    double guidelineCoordinateAt(const QPointF &point, GuidelineOrientation orientation) const;
    bool handleRulerPress(QMouseEvent *event);
    bool selectionIsGroupLike() const;
    void updateSelectionFlashState();
    void setFlashingLayerIds(const QSet<QString> &ids);
    void scheduleSelectionFlashTimer();
    std::optional<double> selectionFlashProgress() const;
    double selectionFlashHue() const;
    double selectionFlashStrength() const;
    void refreshHover(const QPointF &point, Qt::KeyboardModifiers modifiers);
    void selectByMarquee(Qt::KeyboardModifiers modifiers);
    bool pointInPolygon(const QPointF &point, const QPolygonF &polygon) const;
    bool movedPastClickThreshold(const QPointF &point) const;
    QString guideAtScreenPoint(const QPointF &point);
    void drawGuideLayers(QPainter &painter);
    void drawRegionOverlay(QPainter &painter);
    std::optional<QTransform> regionImageToWorldTransform() const;
    QImage guideImage(const fls::scene::GuideLayer &guide) const;
    QSharedPointer<QSvgRenderer> guideSvgRenderer(const fls::scene::GuideLayer &guide) const;
    void invalidateCanvasImageCaches();
    QString canvasImageCacheKey() const;
    QString sectionCanvasCacheKey() const;
    void storeSectionCanvasCache(const QString &key, const QImage &image);
    QImage canvasPixels(const QRectF &screenRect, QTransform *imageToScreen);
    void setPathFillRunning(PathInteraction &path, bool running, const QString &message);
    void cancelPathInteraction(PathInteraction &path, const std::function<void()> &cancelCallback);
    void discardPathInteraction(PathInteraction &path, const std::function<void()> &cancelCallback);
    void beginPathEdit(PathInteraction &path);
    void commitPathEdit(PathInteraction &path);
    void cancelPathEdit(PathInteraction &path);
    bool applyPathHistory(PathInteraction &path, bool undo);
    void refreshPathAfterHistory(PathInteraction &path);
    void closePenPath();
    void drawPenOverlay(QPainter &painter);
    void drawContourFigures(QPainter &painter);
    void syncPathFigureSelection();
    const fls::scene::Mesh *selectedMesh() const;
    bool meshEditActive() const;
    bool meshVisible() const;
    bool meshEditable() const;
    MeshEditHit meshPointAtScreen(const QPointF &point, bool includeEdges = true) const;
    void refreshMeshHover(const QPointF &point);
    bool storeMeshData(fls::scene::MeshData data);
    bool handleMeshPress(QMouseEvent *event);
    bool handleMeshMove(QMouseEvent *event);
    bool handleMeshRelease(QMouseEvent *event);
    void finishMeshEdit(bool cancel = false);
    bool handleMeshKey(KeyInteraction interaction);
    void drawMeshOverlay(QPainter &painter);
    void releaseSavedFigure();
    void reloadPathFigure();
    void storePathFigure();
    PathInteraction &savedFigurePath();
    bool isSavedFigurePath(const PathInteraction &path) const;
    bool pathFigureVisible(const PathInteraction &path) const;
    bool pathFigureEditable(const PathInteraction &path) const;
    enum class PathFigureRefresh { Reload, KeepValidatedPath };
    bool savePathFigure(bool selectFigure, PathFigureRefresh refresh);
    QPainterPath penPreviewPath(bool closeToStart) const;
    void rebuildContourLeewayCache() const;
    void invalidatePenGeometryCache();
    const PenGeometryCache &penGeometryCache() const;
    const QPainterPath &penScreenPath() const;
    const QPainterPath &penCompletedScreenPath() const;
    void rebuildPenHitCache() const;
    PenPointHit penPointAtScreen(const QPointF &screenPoint) const;
    int pointAtScreen(const QVector<PenPoint> &points, const QPointF &screenPoint) const;
    void accumulateCurveHit(const PenBoundarySegment &segment, int insertIndex,
                            const QPointF &screenPoint, PenCurveHit &best) const;
    void appendPointEditHints(QStringList &lines, const QVector<PenPoint> &points,
                              int hoverPoint, const PenCurveHit &hoverCurve) const;
    PenCurveHit penCurveAtScreen(const QPointF &screenPoint) const;
    QPointF colorSnappedPenPosition(const QPointF &worldPosition) const;
    QPointF snappedPenPosition(
        const QPointF &worldPosition,
        Qt::KeyboardModifiers modifiers,
        double *angleDegrees = nullptr) const;
    QPointF snappedPenPosition(
        const QPointF &worldPosition,
        const QPointF &origin,
        Qt::KeyboardModifiers modifiers,
        double *angleDegrees = nullptr) const;
    void normalizePenPointOrder();
    static void normalizePenPointOrder(QVector<PenPoint> &points);
    QVector<PenPoint> &penPointsForLoop(int loopIndex);
    const QVector<PenPoint> &penPointsForLoop(int loopIndex) const;
    QVector<PenLoop> currentPenLoops() const;
    void validatePenInteraction();
    void refreshPenInteractionHint(const QPointF &screenPoint,
                                   Qt::KeyboardModifiers modifiers);
    void requestLiningFill();
    void drawLiningOverlay(QPainter &painter);
    QPainterPath liningPreviewPath() const;
    QPointF liningCapHandlePosition(int pointIndex) const;
    PenPointHit liningCapHandleAtScreen(const QPointF &screenPoint) const;
    QPointF liningWidthNormal(int pointIndex) const;
    QPointF liningWidthHandlePosition(int pointIndex, int side) const;
    PenPointHit liningWidthHandleAtScreen(const QPointF &screenPoint) const;
    PenCurveHit liningCurveAtScreen(const QPointF &screenPoint) const;
    void validateLiningInteraction();
    void refreshLiningInteractionHint(const QPointF &screenPoint,
                                      Qt::KeyboardModifiers modifiers);
    void adjustLiningWidth(double delta, const QPointF &screenPoint);
    void updateBucketPreview(const QPointF &screenPoint, bool shiftHeld, bool commit = false);
    void adjustBucketTolerance(int delta, const QPointF &screenPoint,
                               bool shiftHeld);
    bool bucketCommitPending() const;
    void clearBucketPreview();
    void stopBucketWork();
    void startBucketWork();
    static BucketSelection selectBucketRegion(const BucketWork &work,
                                              const BucketSelection *previous);
    static void convertBucketSelection(const BucketWork &work, BucketSelection &selection);
    void finishBucketWork(const std::shared_ptr<BucketWork> &work, BucketSelection selection);
    void warnAboutBucketWork();
    void applyBucketContour(const BucketRequest &request, BucketSelection selection);
    void drawBucketOverlay(QPainter &painter);
    bool bucketGuideGeometryContext(const QPointF &screenPoint,
                                    const fls::scene::GuideLayer **guide,
                                    QTransform *guideWorld,
                                    QPointF *guideLocalPoint,
                                    QString *error) const;


    EditorState *state_ = nullptr;
    fls::Project *project_ = nullptr;
    ShapeGeometryStore geometry_;
    bool geometryLoaded_ = false;
    QString tool_ = QStringLiteral("select");
    QString lastNonPipetteTool_ = QStringLiteral("select");
    std::vector<std::unique_ptr<CanvasTool>> tools_;
    CanvasTool *activeTool_ = nullptr;
    CanvasCamera camera_;
    DragState drag_;
    GuidelineState guidelines_;
    CanvasOptions options_;
    bool spaceDown_ = false;
    std::function<void(const QColor &)> pipetteColorPickedCallback_;
    std::function<void(
        const QVector<PenLoop> &,
        const std::optional<QColor> &,
        bool)> penFillRequestedCallback_;
    std::function<void()> penFillCancelCallback_;
    std::function<void(const QString &)> meshFillRequestedCallback_;
    std::function<void()> meshFillCancelCallback_;
    QString meshFillSourceId_;
    std::function<bool()> pathProjectRequestedCallback_;
    std::function<void(const QVector<PenPoint> &, double, const std::optional<QColor> &)> liningFillRequestedCallback_;
    std::function<void()> liningFillCancelCallback_;
    std::function<void(double)> liningWidthChangedCallback_;
    std::function<void(int)> bucketToleranceChangedCallback_;
    PathInteraction pen_;
    QString pathFigureId_;
    MeshInteraction meshEdit_;
    std::optional<PathInteractionState> penDraft_;
    std::optional<PathInteractionState> liningDraft_;
    fls::scene::ContourPathKind pathFigureKind_ = fls::scene::ContourPathKind::Pen;
    bool syncingPathFigure_ = false;
    QString contourLeewayEntryId_;
    PathInteraction lining_{fls::scene::ContourPathKind::Lining};
    mutable QPainterPath contourLeewayPathCache_;
    mutable QString contourLeewayErrorCache_;
    mutable QString contourLeewayTargetIdCache_;
    mutable PenGeometryCache penGeometryCache_;
    mutable PenHitCache penHitCache_;
    mutable bool contourLeewayCacheDirty_ = true;
    quint64 penGeometryRevision_ = 0;
    BucketState bucket_;
    mutable SelectionFrame frame_;
    QPointF cursorHintPoint_;
    QStringList cursorHintLines_;
    QString hoverLayerId_;
    QPainterPath hoverBody_;
    bool hoverRaster_ = false;
    QHash<int, QPainterPath> vectorSelectionBodies_;
    QHash<quint32, QPainterPath> rasterSelectionBodies_;
    QVector<HitEntry> hitCache_;
    bool hitCacheDirty_ = true;
    NativeShapeRenderer renderer_;
    bool rendererGeometryDirty_ = true;
    FlashState flash_;
    mutable QHash<QString, QImage> guideImageCache_;
    mutable QHash<QString, QSharedPointer<QSvgRenderer>> guideSvgRendererCache_;
    mutable QHash<QString, QImage> sectionCanvasCache_;
    QImage penSnapCanvasImage_;
    QString penSnapCanvasKey_;
    bool penSnapRefreshPending_ = false;
    std::optional<FlipCycleState> flipCycle_;
    CarUnwrapOverlayCache carUnwrapOverlay_;
    bool carUnwrapVisible_ = false;
    bool sectionWireframeVisible_ = false;
    RegionOverlayState region_;
    mutable std::optional<QRectF> selectionWorldBoundsCache_;
    mutable std::optional<SelectionBox> selectionBoxCache_;
};

} // namespace gui
