#include "project_canvas.h"

#include "bucket_fill.h"
#include "cubic_contour.h"
#include "image_io.h"
#include "project_canvas_internal.h"
#include "svg_vector_objects.h"

#include <atomic>
#include <chrono>
#include <exception>

namespace gui {
using namespace pc_detail;
namespace {

constexpr int kBucketOutwardFitPixels = 2;
constexpr auto kBucketWarningDelay = std::chrono::seconds(30);

struct BucketCancelled {};

QTransform bucketImageToLocal(const QSize &size, const QSizeF &guideSize, bool imageTopDown) {
    const QTransform imageToLocal = guideImageToLocal(size, guideSize);
    if (imageTopDown) return imageToLocal;
    QTransform mirror;
    mirror.translate(0.0, size.height());
    mirror.scale(1.0, -1.0);

    return mirror * imageToLocal;
}

} // namespace

struct ProjectCanvas::BucketRequest {
    QString guideId;
    fls::scene::RasterContainer source;
    QPointF screenPoint;
    QPointF localPoint;
    QSizeF guideSize;
    QTransform guideWorld;
    int tolerance;
    bool imageTopDown;
    bool shiftHeld;
    bool commit;
    double flatness;

    bool sameTarget(const BucketRequest &other) const {
        return guideId == other.guideId && localPoint == other.localPoint
            && tolerance == other.tolerance && shiftHeld == other.shiftHeld;
    }
};

struct ProjectCanvas::BucketWork {
    enum class Status { Running, Paused, Cancelled, Finished };

    explicit BucketWork(std::shared_ptr<const BucketRequest> input)
        : request(std::move(input)) {}

    bool cancelled() const {
        status.wait(Status::Paused);
        return status.load() == Status::Cancelled;
    }

    bool pause() {
        Status running = Status::Running;

        return status.compare_exchange_strong(running, Status::Paused);
    }

    void resume() {
        status.store(Status::Running);
        status.notify_all();
    }

    void cancel() {
        status.store(Status::Cancelled);
        status.notify_all();
    }

    void finish() {
        while (!cancelled()) {
            Status running = Status::Running;
            if (status.compare_exchange_strong(running, Status::Finished)) return;
        }
    }

    std::shared_ptr<const BucketRequest> request;
    std::atomic<Status> status{Status::Running};
};

struct ProjectCanvas::BucketSelection {
    QString guideId;
    QStringList hint;
    std::optional<SvgVectorDocument> vectorDocument;
    SvgVectorObjectHit vectorHit;
    QImage sourceImage;
    QImage previewImage;
    QPoint seedPixel;
    std::shared_ptr<const BucketFillResult> fill;
    QVector<PenLoop> loops;
    QString contourError;
    QVector<QPointF> crossings;
    QColor fillColor;
    int fillTolerance = kDefaultBucketTolerance;
    bool vectorMode = false;
    bool fillMask = false;
};

bool ProjectCanvas::bucketSelectionPending() const {
    return bucket_.pending || (bucket_.work && bucket_.work->status.load() != BucketWork::Status::Cancelled);
}

bool ProjectCanvas::cancelBucketSelection() {
    if (!bucketSelectionPending()) return false;
    clearBucketPreview();

    return true;
}

bool ProjectCanvas::bucketCommitPending() const {
    if (bucket_.pending && bucket_.pending->commit) return true;

    return bucket_.work && bucket_.work->request->commit
        && bucket_.work->status.load() != BucketWork::Status::Cancelled;
}

void ProjectCanvas::updateBucketPreview(const QPointF &screenPoint, bool shiftHeld, bool commit) {
    if (bucketCommitPending()) return;
    updateViewTransform();
    const fls::scene::GuideLayer *guide = nullptr;
    QTransform guideWorld;
    QPointF local;
    QString error;
    if (!bucketGuideGeometryContext(screenPoint, &guide, &guideWorld, &local, &error)) {
        clearBucketPreview();
        setCursorHint(screenPoint, {QStringLiteral("Tolerance: %1").arg(bucket_.tolerance), error});
        update();
        return;
    }
    if (commit && (!pen_.points.isEmpty() || !pen_.cutouts.isEmpty())) {
        setCursorHint(screenPoint, {QStringLiteral("Finish or cancel the existing Pen path first")});
        update();
        return;
    }

    auto request = std::make_shared<BucketRequest>(BucketRequest{
        guide->id, *guide->image, screenPoint, local, sceneNodeSize(*guide, geometry_),
        guideWorld, bucket_.tolerance, guide->imageTopDown, shiftHeld, commit,
        camera_.worldPerPixel() * 0.25,
    });
    if (commit) {
        stopBucketWork();
    } else if (bucketSelectionPending()) {
        const auto &latest = bucket_.pending ? bucket_.pending : bucket_.work->request;
        if (latest->sameTarget(*request)) return;
    }
    bucket_.pending = std::move(request);
    if (commit || !bucket_.selection) {
        setCursorHint(screenPoint, {QStringLiteral("Selecting bucket region…"),
            QStringLiteral("Press %1 to cancel").arg(interactionShortcutText(KeyInteraction::CancelActiveFill))});
        update();
    }
    startBucketWork();
}

void ProjectCanvas::setBucketTolerance(int tolerance) {
    const int value = std::clamp(tolerance, 0, 255);

    if (bucket_.tolerance == value) return;
    bucket_.tolerance = value;
    QSettings().setValue(QStringLiteral("ui/behavior/bucketTolerance"), value);
    if (tool_ == QStringLiteral("bucket") && !bucketCommitPending()) {
        stopBucketWork();
        clearCursorHint();
        update();
    }
    if (bucketToleranceChangedCallback_) bucketToleranceChangedCallback_(value);
}

int ProjectCanvas::bucketTolerance() const {
    return bucket_.tolerance;
}

void ProjectCanvas::setBucketToleranceChangedCallback(std::function<void(int)> callback) {
    bucketToleranceChangedCallback_ = std::move(callback);
}

void ProjectCanvas::adjustBucketTolerance(int delta, const QPointF &screenPoint, bool shiftHeld) {
    if (bucketCommitPending()) return;
    setBucketTolerance(bucket_.tolerance + delta);
    updateBucketPreview(screenPoint, shiftHeld);
}

void ProjectCanvas::clearBucketPreview() {
    stopBucketWork();
    bucket_.selection.reset();
    clearCursorHint();
    update();
}

void ProjectCanvas::stopBucketWork() {
    bucket_.pending.reset();
    bucket_.warningTimer.stop();
    if (bucket_.work) bucket_.work->cancel();
    if (QMessageBox *warning = bucket_.warning.data()) {
        bucket_.warning.clear();
        warning->reject();
    }
}

void ProjectCanvas::startBucketWork() {
    if (bucket_.work || !bucket_.pending) return;
    const auto work = std::make_shared<BucketWork>(std::move(bucket_.pending));
    const auto previous = bucket_.selection;
    const QPointer<ProjectCanvas> guard(this);

    bucket_.work = work;
    bucket_.warningTimer.start(kBucketWarningDelay);
    QThreadPool::globalInstance()->start([guard, work, previous]() {
        BucketSelection selection;
        try {
            selection = selectBucketRegion(*work, previous.get());
            if (work->request->commit && !work->cancelled()) convertBucketSelection(*work, selection);
        } catch (const BucketCancelled &) {
        } catch (const std::exception &error) {
            selection.loops.clear();
            selection.hint.append(QStringLiteral("Bucket selection failed: %1").arg(QString::fromUtf8(error.what())));
        }
        work->finish();
        QMetaObject::invokeMethod(QCoreApplication::instance(), [guard, work, selection = std::move(selection)]() mutable {
            if (guard) guard->finishBucketWork(work, std::move(selection));
        }, Qt::QueuedConnection);
    });
}

ProjectCanvas::BucketSelection ProjectCanvas::selectBucketRegion(const BucketWork &work,
                                                               const BucketSelection *previous) {
    const BucketRequest &request = *work.request;
    BucketSelection selection;
    const auto cancelled = [&work]() { return work.cancelled(); };
    const bool svg = isSvgGuideFormat(request.source.format);

    if (cancelled()) return selection;
    if (previous && previous->guideId == request.guideId) {
        selection.vectorDocument = previous->vectorDocument;
        selection.sourceImage = previous->sourceImage;
        selection.previewImage = previous->previewImage;
        selection.seedPixel = previous->seedPixel;
        selection.fill = previous->fill;
        selection.fillTolerance = previous->fillTolerance;
    }
    selection.guideId = request.guideId;
    if (svg && !request.shiftHeld) {
        const QSize sourceSize(request.source.width, request.source.height);
        if (!selection.vectorDocument) {
            selection.vectorDocument = extractSvgVectorObjects(request.source.encoded, sourceSize, cancelled);
        }
        if (cancelled()) return selection;
        if (useSvgObjectSelection(*selection.vectorDocument, request.shiftHeld)) {
            const QPointF sourcePoint = bucketImageToLocal(sourceSize, request.guideSize, request.imageTopDown)
                .inverted().map(request.localPoint);
            selection.vectorHit = svgVectorObjectAt(*selection.vectorDocument, sourcePoint, cancelled);
            selection.vectorMode = true;
            selection.hint = {
                QStringLiteral("Vector object selection"),
                selection.vectorHit.valid()
                    ? QStringLiteral("Object %1 of %2").arg(selection.vectorHit.objectIndex + 1)
                        .arg(selection.vectorDocument->objects.size())
                    : QStringLiteral("No filled SVG object here"),
                QStringLiteral("Hold Shift for raster fallback"),
            };
            return selection;
        }
    }

    selection.hint = {QStringLiteral("Tolerance: %1").arg(request.tolerance)};
    if (svg && request.shiftHeld) {
        selection.hint.append(QStringLiteral("Raster fallback (Shift)"));
    } else if (selection.vectorDocument && !selection.vectorDocument->fallbackReason.isEmpty()) {
        selection.hint.append(QStringLiteral("Raster fallback: %1").arg(selection.vectorDocument->fallbackReason));
    }
    if (selection.sourceImage.isNull()) {
        selection.sourceImage = decodeGuideImage(request.source, request.imageTopDown)
            .convertToFormat(QImage::Format_ARGB32);
    }
    if (cancelled()) return selection;
    if (selection.sourceImage.isNull()) {
        selection.hint.append(QStringLiteral("The selected guide layer has no image"));
        return selection;
    }
    const QPointF imagePoint = guideLocalToImage(request.localPoint, selection.sourceImage.size(), request.guideSize);
    const QPoint seed(static_cast<int>(std::floor(imagePoint.x())), static_cast<int>(std::floor(imagePoint.y())));
    if (!selection.fill || selection.seedPixel != seed || selection.fillTolerance != request.tolerance) {
        selection.seedPixel = seed;
        selection.fillTolerance = request.tolerance;
        selection.fill = std::make_shared<BucketFillResult>(
            floodGuideRegion(selection.sourceImage, seed, request.tolerance, cancelled));
        selection.previewImage = bucketMaskPreview(*selection.fill, kBucketPreviewColor, cancelled);
    }
    selection.hint.append(selection.fill->valid()
        ? QStringLiteral("%1 pixels").arg(selection.fill->area) : selection.fill->error);

    return selection;
}

void ProjectCanvas::convertBucketSelection(const BucketWork &work, BucketSelection &selection) {
    const BucketRequest &request = *work.request;
    const std::function<void()> checkpoint = [&work]() {
        if (work.cancelled()) throw BucketCancelled{};
    };
    QSize sourceSize;
    QString error;
    QVector<PenLoop> loops;

    if (selection.vectorMode) {
        if (!selection.vectorHit.valid()) return;
        sourceSize = QSize(request.source.width, request.source.height);
        selection.fillColor = selection.vectorHit.color;
        loops = cubicPathLoops(selection.vectorHit.path, &error, checkpoint);
    } else {
        if (!selection.fill || !selection.fill->valid()) return;
        const BucketFillResult &fill = *selection.fill;
        CubicFitOptions options;
        options.outwardFitPixels = fill.transparentTarget ? 0 : kBucketOutwardFitPixels;
        options.checkpoint = checkpoint;
        sourceSize = fill.imageSize;
        selection.fillColor = fill.transparentTarget ? kTransparentBucketColor : fill.averageColor;
        selection.fillMask = fill.transparentTarget;
        loops = fitMaskContours(fill.mask, fill.imageSize, fill.bounds, options, &error);
    }
    if (loops.isEmpty()) {
        selection.hint.append(error.isEmpty() ? QStringLiteral("The selected object is not a valid Pen contour") : error);
        return;
    }
    const bool outlineOnly = request.shiftHeld && !isSvgGuideFormat(request.source.format);
    if (outlineOnly && loops.size() > 1) loops.resize(1);

    const QTransform imageToWorld = bucketImageToLocal(sourceSize, request.guideSize,
        !selection.vectorMode || request.imageTopDown) * request.guideWorld;
    for (PenLoop &loop : loops) {
        checkpoint();
        for (PenPoint &point : loop.points) transformPenPoint(point, imageToWorld);
    }
    const PenContour worldContour = buildPenContour(loops, kDefaultPenContourFlatness, checkpoint);
    if (!worldContour.valid()) {
        selection.hint.append(worldContour.error.isEmpty()
            ? QStringLiteral("The guide transform produced an invalid Pen contour") : worldContour.error);
        return;
    }
    for (PenLoop &loop : loops) {
        normalizePenPointOrder(loop.points);
        materializePenHandles(loop.points);
    }
    const PenContour contour = buildPenContour(loops, request.flatness, checkpoint);
    if (!contour.valid()) {
        selection.crossings = contour.crossings;
        selection.contourError = contour.error.isEmpty() ? QStringLiteral("Invalid Pen path") : contour.error;
    }
    selection.loops = std::move(loops);
}

void ProjectCanvas::finishBucketWork(const std::shared_ptr<BucketWork> &work, BucketSelection selection) {
    bucket_.warningTimer.stop();
    bucket_.work.reset();
    if (work->status.load() == BucketWork::Status::Finished) {
        if (!selection.loops.isEmpty()) {
            applyBucketContour(*work->request, std::move(selection));
        } else {
            setCursorHint(work->request->screenPoint, selection.hint);
            bucket_.selection = std::make_shared<BucketSelection>(std::move(selection));
            update();
        }
    }
    startBucketWork();
}

void ProjectCanvas::warnAboutBucketWork() {
    const auto work = bucket_.work;

    if (!work || !work->pause()) return;
    auto *warning = new QMessageBox(QMessageBox::Question, QStringLiteral("Bucket"),
        QStringLiteral("The bucket is taking longer than expected, continue?"), QMessageBox::Cancel, this);
    auto *continueButton = warning->addButton(QStringLiteral("Continue"), QMessageBox::AcceptRole);
    warning->setDefaultButton(continueButton);
    warning->setEscapeButton(QMessageBox::Cancel);
    warning->setWindowModality(Qt::WindowModal);
    warning->setAttribute(Qt::WA_DeleteOnClose);
    bucket_.warning = warning;
    connect(warning, &QMessageBox::finished, this, [this, warning, continueButton, work]() {
        if (bucket_.warning != warning) return;
        bucket_.warning.clear();
        if (warning->clickedButton() == continueButton) work->resume();
        else clearBucketPreview();
    });
    warning->open();
}

void ProjectCanvas::applyBucketContour(const BucketRequest &request, BucketSelection selection) {
    releaseSavedFigure();
    penDraft_.reset();
    beginPathEdit(pen_);
    pen_.points = std::move(selection.loops.front().points);
    pen_.cutouts.clear();
    for (int loopIndex = 1; loopIndex < selection.loops.size(); ++loopIndex) {
        pen_.cutouts.push_back(std::move(selection.loops[loopIndex].points));
    }
    pen_.activeCutout = pen_.cutouts.isEmpty() ? -1 : pen_.cutouts.size() - 1;
    pen_.cutoutClosed = true;
    pen_.fillColor = selection.fillColor;
    pen_.fillMask = selection.fillMask;
    pen_.closed = true;
    pen_.hoverWorld = pen_.points.front().position;
    pen_.crossings = std::move(selection.crossings);
    pen_.error = std::move(selection.contourError);
    commitPathEdit(pen_);
    setTool(QStringLiteral("pen"));
    if (loadBehaviorSettings().autoSavePenPaths && pen_.error.isEmpty()) {
        savePathFigure(false, PathFigureRefresh::KeepValidatedPath);
    }
    refreshPenInteractionHint(request.screenPoint, QGuiApplication::keyboardModifiers());
}

void ProjectCanvas::drawBucketOverlay(QPainter &painter) {
    const auto &selection = bucket_.selection;

    if (tool_ != QStringLiteral("bucket") || !selection || state_ == nullptr
        || (selection->vectorMode ? !selection->vectorHit.valid()
            : selection->previewImage.isNull() || selection->fillTolerance != bucket_.tolerance)
        || !state_->selectedGuideLayerIds().contains(selection->guideId)) {
        return;
    }

    const fls::scene::GuideLayer *guide = nullptr;
    QTransform guideWorld;
    forEachSceneGuide([&](const fls::scene::GuideLayer &candidate,
                          const QTransform &world,
                          const QString &sectionGroupId) {
        if (candidate.id == selection->guideId && isSectionActive(sectionGroupId)) {
            guide = &candidate;
            guideWorld = world;
            return false;
        }
        return true;
    }, false);
    if (guide == nullptr || !guide->visible || guide->opacity <= 0.0) return;

    const QSizeF guideSize = sceneNodeSize(*guide, geometry_);
    painter.save();
    painter.setOpacity(1.0);
    if (selection->vectorMode && guide->image != nullptr) {
        const QSize sourceSize(guide->image->width, guide->image->height);
        const QTransform sourceToLocal = bucketImageToLocal(sourceSize, guideSize, guide->imageTopDown);
        painter.setTransform(sourceToLocal * guideWorld * camera_.matrix(), false);
        QColor previewColor = selection->vectorHit.color;
        previewColor.setAlpha(112);
        painter.setPen(Qt::NoPen);
        painter.setBrush(previewColor);
        painter.drawPath(selection->vectorHit.path);
    } else {
        painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
        painter.setTransform(guideImageToLocal(selection->previewImage.size(), guideSize) * guideWorld * camera_.matrix(), false);
        painter.drawImage(QPointF(), selection->previewImage);
    }
    painter.restore();
}

bool ProjectCanvas::bucketGuideGeometryContext(const QPointF &screenPoint,
                                               const fls::scene::GuideLayer **guide,
                                               QTransform *guideWorld,
                                               QPointF *guideLocalPoint,
                                               QString *error) const {
    if (state_ == nullptr || sceneTree() == nullptr) {
        *error = QStringLiteral("Open a project and select one guide layer");
        return false;
    }
    const QSet<QString> selected = state_->selectedGuideLayerIds();
    if (selected.size() != 1) {
        *error = selected.isEmpty() ? QStringLiteral("Select a guide layer first")
                                    : QStringLiteral("Select a single guide layer");
        return false;
    }
    if (!options_.guideLayersVisible) {
        *error = QStringLiteral("Guide layers are hidden");
        return false;
    }

    const QString selectedId = *selected.cbegin();
    const fls::scene::GuideLayer *foundGuide = nullptr;
    QTransform foundWorld;
    forEachSceneGuide([&](const fls::scene::GuideLayer &candidate,
                          const QTransform &world,
                          const QString &sectionGroupId) {
        if (candidate.id == selectedId && isSectionActive(sectionGroupId)) {
            foundGuide = &candidate;
            foundWorld = world;
            return false;
        }
        return true;
    }, false);
    if (foundGuide == nullptr) {
        *error = QStringLiteral("The selected guide is not in the active section");
        return false;
    }
    if (!foundGuide->visible || foundGuide->opacity <= 0.0) {
        *error = QStringLiteral("The selected guide layer is hidden");
        return false;
    }
    const QSizeF guideSize = sceneNodeSize(*foundGuide, geometry_);
    if (!foundGuide->image || foundGuide->image->size().isEmpty() || guideSize.isEmpty()) {
        *error = QStringLiteral("The selected guide layer has invalid dimensions");
        return false;
    }

    bool invertible = false;
    const QTransform screenToLocal = (foundWorld * camera_.matrix()).inverted(&invertible);
    if (!invertible) {
        *error = QStringLiteral("The selected guide transform is not invertible");
        return false;
    }
    const QPointF local = screenToLocal.map(screenPoint);
    if (!sceneLocalRect(guideSize).contains(local)) {
        *error = QStringLiteral("Hover inside the selected guide image");
        return false;
    }

    *guide = foundGuide;
    *guideWorld = foundWorld;
    *guideLocalPoint = local;

    return true;
}

} // namespace gui
