#include "compact_fit.h"
#include "compact_fit_catalog_internal.h"
#include "compact_fit_quality.h"
#include "compact_fit_budget.h"
#include "compact_fit_reduction.h"
#include "compact_fit_gpu_geometry.h"
#include "fill_gpu_backend.h"
#include "compact_fit_coordinates.h"
#include "compact_fit_whole_shapes.h"
#include "profile_fit_batch.h"

#include <QScopeGuard>
#include <algorithm>
#include <cmath>
#include <exception>
#include <limits>
#include <numbers>
#include <numeric>
#include <optional>
#include <queue>
#include <tuple>

namespace gui::compact {
namespace {

using gpu::gpuAffine;
using gpu::gpuGeometry;

constexpr int kRefinementLevels = 7;
constexpr int kMovesPerLevel = 6;
constexpr int kRefitPasses = 3;
constexpr int kMergeRounds = 64;
constexpr int kMergeNeighbors = 4;
constexpr int kRetainedSeeds = 6;
constexpr int kCpuSeedBatch = 64;
constexpr int kSeedOrientations = 16;
constexpr int kPrimaryOrientations = 8;
constexpr int kPrimaryRetainedSeeds = 3;
constexpr int kDeletionTrials = 2;
constexpr int kMinimumGpuOwnershipPieces = 16;
constexpr int kGpuExactRankingCandidates = 12;
constexpr int kGpuPipelinePasses = 3;
constexpr int kGpuBalancedPasses = 2;
constexpr int kGpuRepairBudgetDivisor = 2;
constexpr double kMinimumGpuSeedCoverage = 0.5;
constexpr int kGpuGroupCandidates = 8;
constexpr int kGpuGroupFragments = 12;
constexpr int kGpuGroupNeighbors = 2;
constexpr int kGpuExactTailTrials = 1536;
constexpr int kContourPolishTrials = 512;
constexpr int kContourPolishPlacements = 8;
constexpr int kContourPolishNeighbors = 2;
constexpr int kContourPolishGrowthTrials = 64;
constexpr int kContourPolishPlacementTrials = 128;
constexpr int kContourPolishLevels = 3;
constexpr int kClusterCompactionTrials = 768;
constexpr int kClusterCompactionAnchors = 4;
constexpr int kClusterCompactionCandidates = 16;
constexpr int kClusterCompactionScreened = 32;
constexpr int kClusterCompactionMembers = 12;
constexpr int kClusterCompactionGrowthTrials = 96;
constexpr int kClusterCompactionFitTrials = 176;
constexpr int kRefitNeighbors = 4;
constexpr double kContourPolishGapArea = 25.0;
constexpr double kContourPolishAngle = 0.02;
constexpr double kClusterCompactionRadius = 96.0;
constexpr double kClusterCompactionSupport = 400.0;
constexpr double kClusterCompactionFootprint = 4000.0;
constexpr double kClusterCompactionCoverage = 0.8;
constexpr double kClusterCompactionGapArea = 256.0;
constexpr double kClusterCompactionPadding = 2.0;
constexpr double kClusterLongitudinalScale = 0.9;
constexpr double kClusterMinimumThickness = 0.25;
constexpr double kNeighborCompactionArea = 150.0;
constexpr double kNeighborCompactionPadding = 2.0;
constexpr double kGpuRepairInnerWeight = 256.0;
constexpr double kGpuMaximumTurnRegression = 0.1;
constexpr double kGpuMinimumFootprint = 100.0;
constexpr double kGpuMaximumCornerRegression = 0.5;
constexpr double kDeepErrorWeight = 16.0;
constexpr double kInitialStepFraction = 0.04;
constexpr double kScoreEpsilon = 1e-7;
constexpr double kMissingWeight = 4.0;
constexpr double kBoundaryWeight = 8.0;
constexpr double kGapRepairWeight = 128.0;
constexpr double kRefinementExtent = 512.0;
constexpr double kBoundaryEnergyPerLength = 0.025;
constexpr double kLengthPerDefect = 80.0;
constexpr int kWorkReportInterval = 256;
constexpr int kSupportCacheLimit = 32;
constexpr int kReductionStateCacheLimit = 16;
constexpr int kMaximumMergeRefinements = 12;
constexpr double kMaximumExcessTurn = kMaximumBoundaryTurn;
constexpr double kConvexitySlack = 0.005;
constexpr double kCornerWorkShare = 0.5;
constexpr double kOwnershipClearance = 1e-5;
constexpr int kResidualTrialsPerComponent = 384;
constexpr int kResidualCenterTrials = 256;
constexpr int kRepairNeighbors = 4;
constexpr int kInteriorRepairNeighbors = 4;
constexpr int kInteriorAxisNeighbors = 2;
constexpr int kInteriorGrowthBisections = 8;
constexpr int kSmallSupportTrials = 24;
constexpr double kSmallSupportArea = 25.0;
constexpr double kSmallSupportDefectScale = 8.0;
constexpr int kInteriorRepairRounds = 64;
constexpr double kInteriorRepairEnergySlack = 0.01;
constexpr double kCoverageRepairEnergySlack = 0.1;
constexpr double kCoverageRepairCornerSlack = 0.5;
constexpr double kCoverageRepairTurnSlack = 0.25;
constexpr double kInteriorPatchPadding = 0.0009765625;
constexpr double kRoundedPatchScale = 1.42;
constexpr double kRepairRecoveryBins = 1024.0;
constexpr double kGpuCornerWindowScale = 16.0;
constexpr double kGpuCornerWeight = 32.0;
constexpr std::array<double, 5> kInteriorRepairPadding = {0.015625, 0.0625, 0.25, 0.5, 1.0};
constexpr int kReuseCandidates = 48;
constexpr int kReuseFirstChoices = 4;
constexpr int kReuseSecondChoices = 8;
constexpr int kJointTrialsPerPair = 192;
constexpr double kRepairConnectionBonus = 1.25;
constexpr double kLocalWindowExtent = 1.5;
constexpr double kLocalWindowFraction = 0.75;
constexpr double kJointRepairMinimumFraction = 0.5;
constexpr double kRepairPlacementCost = 4.0;
constexpr int kRepairRetainedMoves = 4;
constexpr int kBroadRepairWork = 512;
constexpr int kBroadRepairMinimumWork = kResidualTrialsPerComponent * 4;
constexpr int kBroadRepairClusters = 8;
constexpr int kBroadRepairMembers = 12;
constexpr double kBroadRepairRadius = 64.0;
constexpr double kBroadRepairFootprint = 64.0;

using catalog::Polygons;

struct Piece {
    PenPlacement placement;
    Polygons polygons;
    QRectF bounds;
};

struct Objective {
    Polygons target;
    Polygons visibleTarget;
    Polygons preferred;
    Polygons inner;
    Polygons outer;
    Polygons spillFree;
    Polygons leeway;
    std::shared_ptr<BoundaryModel> boundary;
    BoundaryMetrics targetMetrics;
    std::optional<ReductionState> reductionBaseline;
    mutable CoverageOwnership ownership;
    mutable QVector<ReductionState> reductionStates;
#ifdef FLS_HAS_FILL_GPU
    mutable std::shared_ptr<gpu::RasterRanker> gpuRanker;
#endif
    std::shared_ptr<const QVector<ReusableCandidate>> replacementCandidates;
    QVector<int> convexShapeIds;
    mutable QJsonObject coverageRejections;
    mutable QJsonObject connectorDiagnostics;
    mutable QJsonObject interiorRepairDiagnostics;
    mutable QJsonArray boundaryRepairTimings;
    mutable QJsonObject gpuPipelineCandidate;
    mutable QJsonObject gpuPipelineTimings;
    mutable QJsonObject contourPolishDiagnostics;
    mutable QJsonObject clusterCompactionDiagnostics;
    std::function<void(int)> workProgress;
    mutable qint64 gpuCornerContextNanoseconds = 0;
    mutable qint64 gpuCornerPenaltyNanoseconds = 0;
    mutable qint64 gpuCandidateGeometryNanoseconds = 0;
    mutable qint64 gpuEnvelopeNanoseconds = 0;
    mutable int evaluations = 0;
    mutable int qualityEvaluations = 0;
    mutable int qualityBoundsRejected = 0;
    mutable int mergeRefinements = 0;
    mutable int approximateReductions = 0;
    mutable int refitPlacements = 0;
    mutable int coverageRejected = 0;
    mutable int residualInsertions = 0;
    mutable int residualConnectors = 0;
    mutable int neighborhoodRepairs = 0;
    mutable int smallSupportRemovals = 0;
    mutable int topologyRepairs = 0;
    mutable int feasibleCheckpoints = 0;
    mutable int feasibleRestores = 0;
    mutable int jointMoves = 0;
    mutable int exactReductions = 0;
    mutable int ownershipMergeTrials = 0;
    mutable int ownershipMerges = 0;
    mutable int reusedCandidates = 0;
    mutable int reuseChecks = 0;
    mutable int reusedMerges = 0;
    mutable int reusedPairs = 0;
    mutable int localContexts = 0;
    mutable int localEvaluations = 0;
    mutable int globalMoveChecks = 0;
    mutable int jointRepairTrials = 0;
    mutable int jointRepairs = 0;
    mutable int jointCornerCorrections = 0;
    mutable int repairClusters = 0;
    mutable int repairGroupReplacements = 0;
    mutable int repairBenefitRejected = 0;
    mutable int broadRepairTrials = 0;
    mutable int broadRepairReplacements = 0;
    mutable int gpuRankerFallbacks = 0;
    mutable int gpuRefinementBatches = 0;
    mutable int gpuRefinementCandidates = 0;
    mutable int gpuRefinementCommits = 0;
    mutable int gpuRefinementCheckpoints = 0;
    mutable int gpuPipelinePasses = 0;
    mutable int gpuPipelinePruned = 0;
    mutable int gpuPipelineRestores = 0;
    mutable int gpuPipelineExpanded = 0;
    mutable int gpuGroupTrials = 0;
    mutable int gpuGroupReplacements = 0;
    mutable int gpuEnvelopeRejected = 0;
    int evaluationLimit = 0;
    int defectLimit = 0;
    bool gpuRankingEnabled = false;
    mutable bool gpuRankingDisabled = false;
    double allowance = 0.0;
    double areaBudget = 0.0;
    double inwardAllowance = 0.0;
    double fittingInwardAllowance = 0.0;
    double qualityLimit = 0.0;
    double cornerAllowance = 0.0;
    double boundaryWeight = kBoundaryWeight;
};

struct Context {
    Polygons residual;
    Polygons others;
    Polygons innerResidual;
    Polygons target;
    Polygons globalParts;
    QRectF window;
    QRectF measuredWindow;
    mutable std::optional<Polygons> globalOthers;
    mutable std::optional<Polygons> inwardResidual;
    mutable std::optional<Polygons> observedOthers;
    mutable std::optional<BoundaryModel::ObservationWindow> observationWindow;
    mutable std::optional<Polygons> spillExclusion;
    const Objective *objective = nullptr;
};

bool stopped(const std::function<bool()> &cancelled) {
    return cancelled && cancelled();
}

Piece makePiece(const PenPrimitive &shape, const QTransform &transform) {
    Piece result;
    result.placement.shapeId = shape.shapeId;
    result.placement.transform = catalog::emittedTransform(transform);
    result.polygons = catalog::mapped(shape, result.placement.transform);
    result.bounds = catalog::painterPath(result.polygons).boundingRect();
    result.placement.area = catalog::area(result.polygons);

    return result;
}

#ifdef FLS_HAS_FILL_GPU
bool prepareGpuRanker(const Objective &objective) {
    if (!objective.gpuRankingEnabled || objective.gpuRankingDisabled) {
        return false;
    }
    if (!objective.gpuRanker) {
        objective.gpuRanker = gpu::createRasterRanker(
            gpuGeometry(objective.preferred), gpuGeometry(objective.target),
            gpuGeometry(objective.inner), gpuGeometry(objective.outer),
            gpuGeometry(objective.spillFree), objective.cornerAllowance * 0.5);
    }
    if (!objective.gpuRanker
        || !objective.gpuRanker->stats().error.empty()) {
        objective.gpuRankingDisabled = true;
        ++objective.gpuRankerFallbacks;
        return false;
    }

    return true;
}
#endif

Polygons support(const QVector<Piece> &pieces, const QVector<int> &excluded = {}) {
    struct CachedSupport {
        Polygons parts;
        Polygons coverage;
    };
    thread_local QVector<CachedSupport> cache;
    Polygons result;

    for (int index = 0; index < pieces.size(); ++index) {
        if (!excluded.contains(index)) {
            result += pieces[index].polygons;
        }
    }

    for (int index = 0; index < cache.size(); ++index) {
        const auto &entry = cache[index];
        if (entry.parts.size() == result.size()
            && std::equal(entry.parts.cbegin(), entry.parts.cend(), result.cbegin(),
                [](const auto &left, const auto &right) {
                    return left.constData() == right.constData() && left.size() == right.size();
                })) {
            auto reused = cache.takeAt(index);
            cache.push_front(reused);

            return reused.coverage;
        }
    }
    const auto coverage = catalog::unite(result);
    if (cache.size() >= kSupportCacheLimit)
        cache.pop_back();
    cache.push_front({std::move(result), coverage});

    return coverage;
}

Polygons visibleSupport(const Polygons &coverage, const Objective &objective) {
    return objective.leeway.isEmpty()
        ? coverage : catalog::subtract(coverage, objective.leeway);
}

bool preservesInterior(const Polygons &after, const Polygons &before, const Objective &objective) {
    const auto missing = catalog::subtract(objective.inner, after);

    return missing.isEmpty()
        || catalog::subtract(missing, catalog::subtract(objective.inner, before)).isEmpty();
}

ReductionState reductionStateFor(const Polygons &coverage, const Objective &objective) {
    auto &cache = objective.reductionStates;

    for (int index = 0; index < cache.size(); ++index) {
        if (cache[index].coverage.constData() == coverage.constData()
            && cache[index].coverage.size() == coverage.size()) {
            auto result = cache.takeAt(index);
            cache.push_front(result);

            return result;
        }
    }
    const auto result = reductionState(coverage, objective.target, objective.visibleTarget,
        objective.leeway, *objective.boundary, objective.inwardAllowance);
    if (cache.size() >= kReductionStateCacheLimit)
        cache.pop_back();
    cache.push_front(result);

    return result;
}

Context contextFor(const QVector<Piece> &pieces, const QVector<int> &excluded,
                   const Objective &objective) {
    Context result;
    result.objective = &objective;
    result.target = objective.target;
    result.others = support(pieces, excluded);
    result.residual = catalog::subtract(objective.preferred, result.others);
    result.innerResidual = catalog::subtract(objective.inner, result.others);

    return result;
}

Context localContextFor(const QVector<Piece> &pieces, const QVector<int> &excluded,
                        const Objective &objective, double extentScale = kLocalWindowExtent) {
    QRectF bounds;
    for (int index : excluded) {
        bounds = bounds.isNull() ? pieces[index].bounds : bounds.united(pieces[index].bounds);
    }
    const auto targetBounds = catalog::painterPath(objective.target).boundingRect();
    const double extent = std::max(bounds.width(), bounds.height());
    const double inset = objective.cornerAllowance * 4.0 + catalog::kVerificationClearance * 4.0;
    const double margin = extent * extentScale + objective.allowance * 4.0
        + objective.cornerAllowance * 16.0 + objective.inwardAllowance * 4.0;
    const auto window = bounds.adjusted(-margin, -margin, margin, margin);
    const auto overlap = window.intersected(targetBounds);
    if (excluded.isEmpty() || overlap.width() * overlap.height()
            >= targetBounds.width() * targetBounds.height() * kLocalWindowFraction) {
        return contextFor(pieces, excluded, objective);
    }
    Context result;
    Polygons nearby;
    const Polygons clip{QPolygonF(window)};
    result.objective = &objective;
    result.window = window;
    result.measuredWindow = window.adjusted(inset, inset, -inset, -inset);
    result.target = catalog::intersect(objective.target, clip);
    for (int index = 0; index < pieces.size(); ++index) {
        if (!excluded.contains(index)) {
            result.globalParts += pieces[index].polygons;
            if (pieces[index].bounds.intersects(window)) {
                nearby += pieces[index].polygons;
            }
        }
    }
    result.others = catalog::intersect(catalog::unite(nearby), clip);
    result.residual = catalog::subtract(catalog::intersect(objective.preferred, clip), result.others);
    result.innerResidual = catalog::subtract(catalog::intersect(objective.inner, clip), result.others);
    ++objective.localContexts;

    return result;
}

Polygons completeCoverage(const Context &context, const Polygons &addition) {
    if (context.window.isNull()) {
        return catalog::unite(context.others + addition);
    }
    if (!context.globalOthers) {
        context.globalOthers = catalog::unite(context.globalParts);
    }

    return catalog::unite(*context.globalOthers + addition);
}

void synchronizeOwnership(const QVector<Piece> &pieces, const Objective &objective) {
    QVector<Polygons> polygons;
    polygons.reserve(pieces.size());
    for (const auto &piece : pieces) {
        polygons.push_back(piece.polygons);
    }
    objective.ownership.synchronize(polygons);
}

double areaGain(const Piece &piece, const Context &context) {
    const auto exclusive = catalog::subtract(piece.polygons, context.others);
    const double covered = catalog::area(catalog::intersect(piece.polygons, context.residual));
    const double deepCovered = catalog::area(catalog::intersect(piece.polygons, context.innerResidual));
    const double spill = catalog::area(catalog::subtract(exclusive, context.objective->spillFree));
    const double deepSpill = catalog::area(catalog::subtract(exclusive, context.objective->outer));

    return kMissingWeight * covered - spill + kDeepErrorWeight * (deepCovered - deepSpill);
}

double gain(const Piece &piece, const Context &context) {
    if (context.objective->evaluations >= context.objective->evaluationLimit) {
        return -std::numeric_limits<double>::infinity();
    }
    ++context.objective->evaluations;
    if (context.objective->workProgress && context.objective->evaluations % kWorkReportInterval == 0) {
        context.objective->workProgress(context.objective->evaluations);
    }

    return areaGain(piece, context);
}

double boundaryCost(const Polygons &coverage, const Objective &objective) {
    const double missingBeyondAllowance = catalog::area(catalog::subtract(objective.target,
        catalog::expanded(coverage, objective.fittingInwardAllowance)));

    return objective.boundaryWeight * objective.boundary->energy(
        objective.boundary->measure(visibleSupport(coverage, objective)))
        + kGapRepairWeight * missingBeyondAllowance;
}

BoundaryMetrics additionMetrics(const Piece &piece, const Context &context) {
    const auto coverage = catalog::unite(context.others + piece.polygons);

    if (!context.observedOthers && !context.others.isEmpty()) {
        context.observedOthers = context.objective->boundary->observationSupport(
            visibleSupport(context.others, *context.objective));
    }
    if (context.observedOthers && (!context.observationWindow || !context.observationWindow->additionBounds.contains(piece.bounds))) {
        context.observationWindow = context.objective->boundary->observationWindow(
            visibleSupport(context.others, *context.objective), *context.observedOthers, piece.bounds);
    }
    const auto observed = context.observedOthers
        ? context.objective->boundary->observationSupport(
            visibleSupport(piece.polygons, *context.objective), *context.observationWindow)
        : context.objective->boundary->observationSupport(
            visibleSupport(coverage, *context.objective));

    return context.objective->boundary->measure(
        visibleSupport(coverage, *context.objective), observed, context.measuredWindow);
}

double qualityGain(const Piece &piece, const Context &context,
                   double minimumScore = -std::numeric_limits<double>::infinity()) {
    if (context.objective->evaluations >= context.objective->evaluationLimit) {
        return -std::numeric_limits<double>::infinity();
    }
    ++context.objective->evaluations;
    context.objective->localEvaluations += !context.window.isNull();
    if (context.objective->workProgress && context.objective->evaluations % kWorkReportInterval == 0) {
        context.objective->workProgress(context.objective->evaluations);
    }
    if ((!context.window.isNull() && !context.measuredWindow.contains(piece.bounds))
        || !catalog::subtract(piece.polygons, context.objective->outer).isEmpty()) {
        return -std::numeric_limits<double>::infinity();
    }
    if (!context.spillExclusion) {
        context.spillExclusion = catalog::unite(context.others + context.objective->spillFree);
    }
    const double covered = catalog::area(catalog::intersect(piece.polygons, context.residual));
    const double deepCovered = catalog::area(catalog::intersect(piece.polygons, context.innerResidual));
    const double spill = catalog::area(catalog::subtract(piece.polygons, *context.spillExclusion));
    const double areaGain = kMissingWeight * covered + kDeepErrorWeight * deepCovered - spill;
    if (!context.inwardResidual) {
        context.inwardResidual = catalog::subtract(context.target,
            catalog::expanded(context.others, context.objective->fittingInwardAllowance));
    }
    const double missingBeyondAllowance = catalog::area(catalog::subtract(*context.inwardResidual,
        catalog::expanded(piece.polygons, context.objective->fittingInwardAllowance)));
    if (areaGain - kGapRepairWeight * missingBeyondAllowance <= minimumScore) {
        ++context.objective->qualityBoundsRejected;
        return -std::numeric_limits<double>::infinity();
    }
    ++context.objective->qualityEvaluations;

    return areaGain - context.objective->boundaryWeight * context.objective->boundary->energy(
        additionMetrics(piece, context))
        - kGapRepairWeight * missingBeyondAllowance;
}

double error(const Polygons &coverage, const Objective &objective) {
    const Polygons visibleCoverage = visibleSupport(coverage, objective);

    return catalog::area(catalog::subtract(objective.visibleTarget, visibleCoverage))
        + catalog::area(catalog::subtract(visibleCoverage, objective.visibleTarget));
}

bool acceptableBoundary(const BoundaryMetrics &metrics, const Objective &objective) {
    return objective.boundary->energy(metrics) <= objective.qualityLimit
        && metrics.maximumExcessTurn <= kMaximumExcessTurn
        && metrics.maximumCornerAngleError <= kMaximumExcessTurn
        && metrics.unmatchedCorners == 0
        && metrics.maximumCornerDistance <= objective.cornerAllowance
        && metrics.cornerDefects <= objective.defectLimit
        && metrics.components == objective.targetMetrics.components
        && metrics.holes == objective.targetMetrics.holes;
}

bool acceptableGeometry(const Polygons &coverage, const Objective &objective) {
    if (coverage.isEmpty() || error(coverage, objective) > objective.areaBudget) {
        return false;
    }
    if (!catalog::subtract(coverage, objective.outer).isEmpty()) {
        return false;
    }

    if (!catalog::subtract(objective.inner, coverage).isEmpty()
        || !catalog::subtract(objective.target, catalog::expanded(coverage, objective.inwardAllowance)).isEmpty()) {
        return false;
    }
    return true;
}

bool acceptable(const Polygons &coverage, const Objective &objective) {
    return acceptableGeometry(coverage, objective) && acceptableBoundary(
        objective.boundary->measure(visibleSupport(coverage, objective)), objective);
}

bool acceptable(const ReductionState &state, const Objective &objective) {
    return !state.coverage.isEmpty() && state.missingArea + state.spillArea <= objective.areaBudget
        && state.deepMissing.isEmpty() && catalog::subtract(state.coverage, objective.outer).isEmpty()
        && catalog::subtract(objective.inner, state.coverage).isEmpty()
        && acceptableBoundary(state.metrics, objective);
}

struct ReductionContext {
    ReductionState state;
    bool verified = false;
};

bool coverageMoveAllowed(const ReductionState &after, const ReductionState &before, const Objective &objective, bool growing = false) {
    QString reason;
    if (!catalog::subtract(after.coverage, objective.outer).isEmpty()) {
        reason = QStringLiteral("outer envelope");
    } else if (!preservesInterior(after.coverage, before.coverage, objective)) {
        reason = QStringLiteral("interior coverage");
    } else if (!preservesCoverage(after, before, objective.targetMetrics, objective.cornerAllowance, growing)) {
        reason = QStringLiteral("coverage or corner");
    }
    if (!reason.isEmpty()) {
        objective.coverageRejections[reason] = objective.coverageRejections.value(reason).toInt() + 1;
    }

    return reason.isEmpty();
}

ReductionContext reductionContext(const QVector<Piece> &pieces, const Objective &objective) {
    const auto coverage = support(pieces);
    ReductionContext result{reductionStateFor(coverage, objective), false};
    result.verified = acceptable(result.state, objective);

    return result;
}

bool reductionAllowed(const Polygons &coverage, const ReductionContext &before, const Objective &objective) {
    if (before.verified || !objective.reductionBaseline)
        return acceptable(coverage, objective);
    if (!catalog::subtract(coverage, objective.outer).isEmpty()) {
        return false;
    }
    const auto after = reductionStateFor(coverage, objective);
    if (acceptable(after, objective))
        return true;
    if (preservesInterior(after.coverage, before.state.coverage, objective)
        && nonWorseningReduction(after, before.state, objective.targetMetrics)
        && nonWorseningReduction(after, *objective.reductionBaseline, objective.targetMetrics)) {
        ++objective.approximateReductions;
        return true;
    }

    return false;
}

QTransform placementMovement(const QPointF &center, int parameter,
                             double amount, double translationScale) {
    QTransform movement;
    movement.translate(center.x(), center.y());
    if (parameter == 0) {
        movement.translate(amount * translationScale, 0.0);
    } else if (parameter == 1) {
        movement.translate(0.0, amount * translationScale);
    } else if (parameter == 2) {
        movement.scale(std::exp(amount), 1.0);
    } else if (parameter == 3) {
        movement.scale(1.0, std::exp(amount));
    } else if (parameter == 4) {
        movement.rotateRadians(amount);
    } else {
        movement.shear(amount, 0.0);
    }
    movement.translate(-center.x(), -center.y());

    return movement;
}

QTransform movedTransform(const Piece &piece, int parameter, double amount) {
    return piece.placement.transform
        * placementMovement(piece.bounds.center(), parameter, amount, 1.0);
}

double boundaryDistanceSquared(const Polygons &polygons, const QPointF &point) {
    double result = std::numeric_limits<double>::infinity();
    for (const auto &polygon : polygons) {
        for (int index = 0; index < polygon.size(); ++index) {
            const auto delta = polygon[(index + 1) % polygon.size()] - polygon[index];
            const double length = QPointF::dotProduct(delta, delta);
            const double parameter = length > catalog::kMinimumDeterminant
                ? std::clamp(QPointF::dotProduct(point - polygon[index], delta) / length, 0.0, 1.0) : 0.0;
            const auto displacement = polygon[index] + delta * parameter - point;
            result = std::min(result, QPointF::dotProduct(displacement, displacement));
        }
    }

    return result;
}

#ifdef FLS_HAS_FILL_GPU
void repairInteriorCoverage(QVector<Piece> *pieces, const Objective &objective,
                            const QVector<catalog::Primitive> &primitives, int shapeBudget,
                            int evaluationLimit, const std::function<bool()> &cancelled);

struct GpuCornerContext {
    Polygons others;
    QPointF point;
    QRectF window;
};

QVector<GpuCornerContext> gpuCornerContexts(const QVector<Piece> &pieces,
                                           int excluded, const Objective &objective) {
    QElapsedTimer timer;
    timer.start();
    QVector<GpuCornerContext> result;
    const double radius = objective.cornerAllowance * kGpuCornerWindowScale;
    for (const auto &corner : objective.boundary->protectedCorners()) {
        const QRectF window(corner.x() - radius, corner.y() - radius,
            radius * 2.0, radius * 2.0);
        if (!pieces[excluded].bounds.intersects(window)) {
            continue;
        }
        Polygons nearby;
        for (int index = 0; index < pieces.size(); ++index) {
            if (index != excluded && pieces[index].bounds.intersects(window)) {
                nearby += catalog::intersect(pieces[index].polygons, {QPolygonF(window)});
            }
        }
        result.push_back({catalog::unite(nearby),
            corner, window});
    }

    objective.gpuCornerContextNanoseconds += timer.nsecsElapsed();

    return result;
}

double gpuCornerPenalty(const Piece &piece, const QVector<GpuCornerContext> &corners,
                        const Objective &objective) {
    QElapsedTimer timer;
    timer.start();
    double result = 0.0;
    for (const auto &corner : corners) {
        const auto coverage = catalog::unite(corner.others
            + catalog::intersect(piece.polygons, {QPolygonF(corner.window)}));
        result += boundaryDistanceSquared(coverage, corner.point);
    }

    objective.gpuCornerPenaltyNanoseconds += timer.nsecsElapsed();

    return result * objective.boundaryWeight * kGpuCornerWeight / (objective.cornerAllowance * 2.0);
}

std::optional<Piece> refineGpu(Piece piece, const PenPrimitive &shape,
                              const Context &context,
                              const std::function<bool()> &cancelled,
                              int evaluationLimit,
                              const std::function<void(const Piece &,
                                  const ReductionState &)> &accepted,
                              const gpu::Geometry *coverageOverride = nullptr,
                              const gpu::AdditionWeights &weights = {},
                              bool persistentCoverage = false,
                              const QVector<GpuCornerContext> &corners = {},
                              double minimumFootprint = kGpuMinimumFootprint) {
    const Piece originalPiece = piece;
    const int limit = std::min(evaluationLimit, context.objective->evaluationLimit);
    const auto stopRefinement = [&] {
        return stopped(cancelled) || context.objective->evaluations >= limit;
    };
    if (stopRefinement() || !prepareGpuRanker(*context.objective)) {
        return {};
    }
    gpu::Geometry localCoverage;
    bool prepared = false;
    if (persistentCoverage) {
        prepared = context.objective->gpuRanker->prepareReplacementCoverage(
            gpuGeometry(QVector<Piece>{piece}));
    } else {
        if (!coverageOverride) {
            localCoverage = gpuGeometry(context.others);
        }
        const gpu::Geometry &coverage = coverageOverride ? *coverageOverride : localCoverage;
        prepared = context.objective->gpuRanker->prepareAdditionCoverage(coverage);
    }
    if (!prepared) {
        context.objective->gpuRankingDisabled = true;
        ++context.objective->gpuRankerFallbacks;
        return {};
    }
    const gpu::Geometry primitive = gpuGeometry(shape.contours);
    std::vector<double> currentScore;
    if (!context.objective->gpuRanker->evaluateTransforms(
            primitive, {gpuAffine(piece.placement.transform)}, &currentScore, weights)
        || currentScore.size() != 1) {
        context.objective->gpuRankingDisabled = true;
        ++context.objective->gpuRankerFallbacks;
        return {};
    }
    ++context.objective->evaluations;
    double best = currentScore.front() - gpuCornerPenalty(piece, corners, *context.objective);
    bool changed = false;
    const double extent = std::max(piece.bounds.width(), piece.bounds.height());
    const double initialFraction = kInitialStepFraction
        * std::min(1.0, kRefinementExtent / extent);
    const int levels = extent > kRefinementExtent
        ? std::max(kRefinementLevels, 1 + static_cast<int>(std::ceil(std::log2(
            initialFraction * extent
            / (context.objective->fittingInwardAllowance * 0.25)))))
        : kRefinementLevels;
    for (int level = 0; level < levels && !stopRefinement(); ++level) {
        const int levelLimit = context.objective->evaluations
            + (limit - context.objective->evaluations) / (levels - level);
        const double fraction = std::ldexp(initialFraction, -level);
        for (int iteration = 0; iteration < kMovesPerLevel
                && !stopRefinement() && context.objective->evaluations < levelLimit;
             ++iteration) {
            QVector<QTransform> trials;
            std::vector<gpu::Affine> numericTrials;
            const int available = levelLimit - context.objective->evaluations;
            const double minimumArea = minimumFootprint
                * std::pow(context.objective->cornerAllowance * 2.0, 2.0);
            for (int parameter = 0; parameter < 6 && trials.size() < available; ++parameter) {
                for (double sign : {-1.0, 1.0}) {
                    const double step = sign * fraction * (parameter < 2 ? extent : 1.0);
                    const auto transform = movedTransform(piece, parameter, step);
                    const double area = shape.area * std::abs(transform.determinant());
                    if (std::abs(transform.determinant()) >= catalog::kMinimumDeterminant
                        && area >= minimumArea) {
                        trials.push_back(transform);
                        numericTrials.push_back(gpuAffine(transform));
                    }
                    if (trials.size() >= available) {
                        break;
                    }
                }
            }
            if (trials.isEmpty()) {
                break;
            }
            std::vector<double> approximate;
            if (!context.objective->gpuRanker->evaluateTransforms(
                    primitive, numericTrials, &approximate, weights)
                || approximate.size() != static_cast<size_t>(trials.size())) {
                context.objective->gpuRankingDisabled = true;
                ++context.objective->gpuRankerFallbacks;
                return piece;
            }
            ++context.objective->gpuRefinementBatches;
            context.objective->gpuRefinementCandidates += trials.size();
            QVector<int> ranked(trials.size());
            std::iota(ranked.begin(), ranked.end(), 0);
            std::stable_sort(ranked.begin(), ranked.end(), [&](int first, int second) {
                return approximate[first] > approximate[second];
            });
            std::optional<Piece> selected;
            int selectedIndex = trials.size();
            double selectedScore = best;
            for (int index : ranked) {
                if ((selected && approximate[index] < selectedScore)
                    || (!selected && approximate[index] <= best + kScoreEpsilon)) {
                    break;
                }
                QElapsedTimer timer;
                timer.start();
                auto trial = makePiece(shape, trials[index]);
                context.objective->gpuCandidateGeometryNanoseconds += timer.nsecsElapsed();
                const double score = approximate[index]
                    - gpuCornerPenalty(trial, corners, *context.objective);
                if (score <= best + kScoreEpsilon
                    || (selected && (score < selectedScore
                        || (score == selectedScore && index >= selectedIndex)))) {
                    continue;
                }
                timer.restart();
                const bool inside = catalog::subtract(trial.polygons, context.objective->outer).isEmpty();
                context.objective->gpuEnvelopeNanoseconds += timer.nsecsElapsed();
                if (inside) {
                    selected = std::move(trial);
                    selectedScore = score;
                    selectedIndex = index;
                    if (corners.isEmpty())
                        break;
                    continue;
                }
                ++context.objective->gpuEnvelopeRejected;
            }
            for (int index = 0; index < trials.size()
                    && context.objective->evaluations < levelLimit
                    && !stopped(cancelled); ++index) {
                ++context.objective->evaluations;
                if (context.objective->workProgress
                    && context.objective->evaluations % kWorkReportInterval == 0) {
                    context.objective->workProgress(context.objective->evaluations);
                }
            }
            if (!selected) {
                break;
            }
            piece = std::move(*selected);
            best = selectedScore;
            changed = true;
            ++context.objective->gpuRefinementCommits;
        }
    }
    if (persistentCoverage && changed
        && !context.objective->gpuRanker->commitReplacement(
            gpuGeometry(QVector<Piece>{originalPiece}),
            gpuGeometry(QVector<Piece>{piece}))) {
        context.objective->gpuRankingDisabled = true;
        ++context.objective->gpuRankerFallbacks;
        return {};
    }
    if (changed && accepted && !stopped(cancelled)) {
        ++context.objective->gpuRefinementCheckpoints;
        accepted(piece, reductionStateFor(completeCoverage(context, piece.polygons),
            *context.objective));
    }

    return piece;
}
#endif

Piece refine(Piece piece, const PenPrimitive &shape, const Context &context,
              const std::function<bool()> &cancelled, bool boundaryAware = false,
              int evaluationLimit = std::numeric_limits<int>::max(),
              const std::function<void(const Piece &, const ReductionState &)> &accepted = {}) {
#ifdef FLS_HAS_FILL_GPU
    if (boundaryAware || !context.others.isEmpty()) {
        const auto batched = refineGpu(piece, shape, context, cancelled,
            evaluationLimit, accepted, nullptr,
            boundaryAware ? gpu::AdditionWeights{} : gpu::AdditionWeights{4.0, 16.0, 1.0, 0.0, 0.0},
            false, {}, boundaryAware ? kGpuMinimumFootprint : 0.0);
        if (batched) {
            return *batched;
        }
    }
#endif
    const int limit = std::min(evaluationLimit, context.objective->evaluationLimit);
    const auto stopRefinement = [&] {
        return stopped(cancelled) || context.objective->evaluations >= limit;
    };
    if (stopRefinement()) {
        return piece;
    }
    const auto evaluate = [&](const Piece &candidate, double threshold) {
        return boundaryAware ? qualityGain(candidate, context, threshold) : gain(candidate, context);
    };
    double best = evaluate(piece, -std::numeric_limits<double>::infinity());
    std::optional<ReductionState> safeState;
    const double extent = std::max(piece.bounds.width(), piece.bounds.height());
    const double initialFraction = boundaryAware ? kInitialStepFraction * std::min(1.0, kRefinementExtent / extent) : kInitialStepFraction;
    const int levels = boundaryAware && extent > kRefinementExtent
        ? std::max(kRefinementLevels, 1 + static_cast<int>(std::ceil(std::log2(initialFraction * extent
            / (context.objective->fittingInwardAllowance * 0.25))))) : kRefinementLevels;
    for (int level = 0; level < levels && !stopRefinement(); ++level) {
        const int levelLimit = boundaryAware ? context.objective->evaluations
            + (limit - context.objective->evaluations) / (levels - level) : limit;
        const auto stopLevel = [&] {
            return stopRefinement() || context.objective->evaluations >= levelLimit;
        };
        const double fraction = std::ldexp(initialFraction, -level);
        for (int iteration = 0; iteration < kMovesPerLevel && !stopLevel(); ++iteration) {
            bool changed = false;
            for (int parameter = 0; parameter < 6 && !stopLevel(); ++parameter) {
                for (double sign : {-1.0, 1.0}) {
                    if (stopLevel()) {
                        break;
                    }
                    const double step = sign * fraction * (parameter < 2 ? extent : 1.0);
                    const auto transform = movedTransform(piece, parameter, step);
                    if (std::abs(transform.determinant()) < catalog::kMinimumDeterminant) {
                        continue;
                    }
                    Piece trial = makePiece(shape, transform);
                    const double score = evaluate(trial, best + kScoreEpsilon);
                    if (score > best + kScoreEpsilon) {
                        if (boundaryAware) {
                            if (!safeState) {
                                safeState = reductionStateFor(completeCoverage(context, piece.polygons),
                                    *context.objective);
                            }
                            ++context.objective->globalMoveChecks;
                            auto after = reductionStateFor(completeCoverage(context, trial.polygons),
                                *context.objective);
                            if (!coverageMoveAllowed(after, *safeState, *context.objective)) {
                                ++context.objective->coverageRejected;
                                continue;
                            }
                            safeState = std::move(after);
                        }
                        piece = std::move(trial);
                        best = score;
                        if (accepted && safeState) {
                            accepted(piece, *safeState);
                        }
                        changed = true;
                    }
                }
            }
            if (!changed) {
                break;
            }
        }
    }

    return piece;
}

const PenPrimitive &primitiveFor(int id, const QVector<catalog::Primitive> &primitives) {
    const auto found = std::find_if(primitives.begin(), primitives.end(), [id](const auto &entry) {
        return entry.shape.shapeId == id;
    });
    if (found == primitives.end()) {
        throw std::runtime_error(QStringLiteral("Compact fit shape %1 is outside the opaque dictionary")
            .arg(id).toStdString());
    }

    return found->shape;
}

QVector<double> refitWeights(const QVector<Piece> &pieces, const Objective &objective) {
    QVector<double> weights(pieces.size(), 0.0);
    if (pieces.isEmpty()) {
        return weights;
    }
    const BoundaryModel output(visibleSupport(support(pieces), objective),
        objective.cornerAllowance * 2.0);
    for (const auto &corner : objective.boundary->protectedCorners()) {
        const auto reference = output.reference(corner);
        if (reference.distance <= objective.cornerAllowance) {
            continue;
        }
        QVector<int> owners;
        for (int index = 0; index < pieces.size(); ++index) {
            if (pieces[index].bounds.adjusted(-kOwnershipClearance, -kOwnershipClearance,
                kOwnershipClearance, kOwnershipClearance).contains(reference.point)
                && boundaryDistanceSquared(pieces[index].polygons, reference.point) <= kOwnershipClearance * kOwnershipClearance) {
                owners.push_back(index);
            }
        }
        for (int owner : owners) {
            weights[owner] += reference.distance * reference.distance / owners.size();
        }
    }
    const double sum = std::accumulate(weights.cbegin(), weights.cend(), 0.0);
    for (auto &weight : weights) {
        weight = sum > 0 ? (1.0 - kCornerWorkShare) / pieces.size() + kCornerWorkShare * weight / sum
            : 1.0 / pieces.size();
    }

    return weights;
}

void refit(QVector<Piece> *pieces, const Objective &objective,
            const QVector<catalog::Primitive> &primitives,
            const std::function<bool()> &cancelled, int passes = kRefitPasses,
            const std::function<void(int, const Piece &, const ReductionState &)> &accepted = {}) {
    for (int pass = 0; pass < passes && !stopped(cancelled); ++pass) {
        const int passLimit = objective.evaluations
            + (objective.evaluationLimit - objective.evaluations) / (passes - pass);
        const auto weights = refitWeights(*pieces, objective);
        QVector<int> order(pieces->size());
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(), [&](int first, int second) { return weights[first] > weights[second]; });
        double remainingWeight = std::accumulate(weights.cbegin(), weights.cend(), 0.0);
        for (int position = 0; position < order.size() && !stopped(cancelled); ++position) {
            const int index = order[position];
            const int pieceLimit = objective.evaluations
                + (position + 1 == order.size() ? passLimit - objective.evaluations
                    : static_cast<int>((passLimit - objective.evaluations) * weights[index] / remainingWeight));
            remainingWeight -= weights[index];
            if (pieceLimit <= objective.evaluations) {
                continue;
            }
            ++objective.refitPlacements;
            const auto context = localContextFor(*pieces, {index}, objective);
            (*pieces)[index] = refine((*pieces)[index],
                primitiveFor((*pieces)[index].placement.shapeId, primitives), context, cancelled, true, pieceLimit,
                [&](const Piece &piece, const ReductionState &state) {
                    if (accepted) {
                        accepted(index, piece, state);
                    }
                });
        }
    }
}

void refitFeasible(QVector<Piece> *pieces, const Objective &objective,
                    const QVector<catalog::Primitive> &primitives, const std::function<bool()> &cancelled) {
    const auto baseline = reductionStateFor(support(*pieces), objective);
    const double areaLimit = std::max(objective.areaBudget, baseline.missingArea + baseline.spillArea);
    const auto cost = [&](const ReductionState &state) {
        return kMissingWeight * state.missingArea + state.spillArea
            + kGapRepairWeight * catalog::area(state.deepMissing)
            + objective.boundaryWeight * objective.boundary->energy(state.metrics);
    };
    auto retained = *pieces;
    double bestCost = cost(baseline);
    bool endpointRetained = true;
    refit(pieces, objective, primitives, cancelled, 1,
        [&](int index, const Piece &piece, const ReductionState &state) {
            endpointRetained = false;
            if (state.missingArea + state.spillArea > areaLimit + kScoreEpsilon) {
                return;
            }
            const double candidateCost = cost(state);
            if (candidateCost < bestCost - kScoreEpsilon && coverageMoveAllowed(state, baseline, objective)) {
                retained = *pieces;
                retained[index] = piece;
                bestCost = candidateCost;
                endpointRetained = true;
                ++objective.feasibleCheckpoints;
            }
        });
    if (!endpointRetained) {
        ++objective.feasibleRestores;
    }
    *pieces = std::move(retained);
}

void refitNeighborhood(QVector<Piece> *pieces, const QRectF &changed,
                        const Objective &objective, const QVector<catalog::Primitive> &primitives,
                        const std::function<bool()> &cancelled) {
    QVector<std::pair<double, int>> neighbors;
    for (int index = 0; index < pieces->size(); ++index) {
        const QPointF delta = (*pieces)[index].bounds.center() - changed.center();
        neighbors.push_back({QPointF::dotProduct(delta, delta), index});
    }
    std::sort(neighbors.begin(), neighbors.end());
    for (int neighbor = 0; neighbor < std::min(kRefitNeighbors, static_cast<int>(neighbors.size())) && !stopped(cancelled); ++neighbor) {
        const int index = neighbors[neighbor].second;
        const auto context = localContextFor(*pieces, {index}, objective);
        (*pieces)[index] = refine((*pieces)[index], primitiveFor((*pieces)[index].placement.shapeId, primitives),
            context, cancelled, true);
    }
}

double removalScore(const Polygons &exclusive, const Objective &objective) {
    return kMissingWeight * catalog::area(catalog::intersect(exclusive, objective.preferred))
        - catalog::area(catalog::subtract(exclusive, objective.target))
        + kDeepErrorWeight * (catalog::area(catalog::intersect(exclusive, objective.inner))
            - catalog::area(catalog::subtract(exclusive, objective.outer)));
}

QVector<int> removalOrder(const QVector<Piece> &pieces, const Objective &objective,
                          const std::function<bool()> &cancelled) {
    QVector<std::pair<double, int>> scores;
    QVector<int> result;
    synchronizeOwnership(pieces, objective);
#ifdef FLS_HAS_FILL_GPU
    if (objective.gpuRankingEnabled && !objective.gpuRankingDisabled
        && pieces.size() >= kMinimumGpuOwnershipPieces && !stopped(cancelled)) {
        std::vector<double> approximate;
        if (prepareGpuRanker(objective)
            && objective.gpuRanker->evaluate(gpuGeometry(pieces), &approximate)
            && approximate.size() == static_cast<size_t>(pieces.size())) {
            const int candidates = std::min(static_cast<int>(pieces.size()), std::max(0,
                objective.evaluationLimit - objective.evaluations));
            for (int index = 0; index < pieces.size(); ++index) {
                scores.push_back({approximate[index], index});
            }
            std::sort(scores.begin(), scores.end());
            scores.resize(candidates);
            for (int index = 0; index < candidates; ++index) {
                ++objective.evaluations;
                if (objective.workProgress
                    && objective.evaluations % kWorkReportInterval == 0) {
                    objective.workProgress(objective.evaluations);
                }
            }
            QVector<std::pair<double, int>> exact;
            const int reranked = std::min(kGpuExactRankingCandidates,
                static_cast<int>(scores.size()));
            for (int position = 0; position < reranked; ++position) {
                exact.push_back({removalScore(
                    objective.ownership.exclusive({scores[position].second}), objective),
                    scores[position].second});
            }
            std::sort(exact.begin(), exact.end());
            for (const auto &entry : exact) {
                result.push_back(entry.second);
            }
            for (int position = reranked; position < scores.size(); ++position) {
                result.push_back(scores[position].second);
            }

            return result;
        }
        if (!objective.gpuRankingDisabled) {
            objective.gpuRankingDisabled = true;
            ++objective.gpuRankerFallbacks;
        }
    }
#endif
    for (int index = 0; index < pieces.size() && !stopped(cancelled); ++index) {
        if (objective.evaluations >= objective.evaluationLimit) {
            break;
        }
        const auto exclusive = objective.ownership.exclusive({index});
        const double score = removalScore(exclusive, objective);
        ++objective.evaluations;
        if (objective.workProgress && objective.evaluations % kWorkReportInterval == 0) {
            objective.workProgress(objective.evaluations);
        }
        scores.push_back({score, index});
    }
    std::sort(scores.begin(), scores.end());
    for (const auto &entry : scores) {
        result.push_back(entry.second);
    }

    return result;
}

void prune(QVector<Piece> *pieces, const Objective &objective,
           const std::function<bool()> &cancelled) {
    bool changed = true;
    while (changed && pieces->size() > 1 && !stopped(cancelled)) {
        const auto before = reductionContext(*pieces, objective);
        changed = false;
        for (int index : removalOrder(*pieces, objective, cancelled)) {
            if (stopped(cancelled)) {
                break;
            }
            const auto remaining = support(*pieces, {index});
            const bool identical = objective.ownership.exclusive({index}).isEmpty()
                && catalog::subtract(before.state.coverage, remaining).isEmpty()
                && catalog::subtract(remaining, before.state.coverage).isEmpty();
            if (identical || reductionAllowed(remaining, before, objective)) {
                objective.exactReductions += identical;
                objective.ownership.erase(index);
                pieces->removeAt(index);
                changed = true;
                break;
            }
        }
    }
}

#ifdef FLS_HAS_FILL_GPU
bool pruneGpu(QVector<Piece> *pieces, const Objective &objective,
              const std::function<bool()> &cancelled) {
    const auto baseline = reductionStateFor(support(*pieces), objective);
    auto current = baseline;
    const double baselineEnergy = objective.boundary->energy(baseline.metrics);
    const double energyLimit = baselineEnergy > objective.qualityLimit
        ? baselineEnergy + objective.qualityLimit * kInteriorRepairEnergySlack : objective.qualityLimit;
    while (pieces->size() > 1 && !stopped(cancelled)) {
        const int available = objective.evaluationLimit - objective.evaluations;
        if (available < pieces->size() || !prepareGpuRanker(objective)) {
            break;
        }
        std::vector<double> scores;
        if (!objective.gpuRanker->evaluate(gpuGeometry(*pieces), &scores)
            || scores.size() != static_cast<size_t>(pieces->size())) {
            objective.gpuRankingDisabled = true;
            ++objective.gpuRankerFallbacks;
            return false;
        }
        QVector<int> order(pieces->size());
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(), [&](int first, int second) {
            return scores[first] < scores[second];
        });
        objective.evaluations += pieces->size();
        if (objective.workProgress) {
            objective.workProgress(objective.evaluations);
        }
        QVector<Polygons> supports;
        for (const auto &piece : *pieces) {
            supports.push_back(piece.polygons);
        }
        objective.ownership.synchronize(supports);
        bool removed = false;
        for (int selected : order) {
            if (stopped(cancelled)) {
                break;
            }
            const auto exclusive = objective.ownership.exclusive({selected});
            if (!catalog::intersect(exclusive, objective.inner).isEmpty()
                || (scores[selected] > kScoreEpsilon && catalog::area(exclusive) >= kGpuMinimumFootprint)) {
                continue;
            }
            const auto remaining = support(*pieces, {selected});
            if (!catalog::subtract((*pieces)[selected].polygons, remaining).isEmpty()) {
                auto after = reductionStateFor(remaining, objective);
                if (!catalog::subtract(after.deepMissing, current.deepMissing).isEmpty()
                    || !preservesInterior(after.coverage, current.coverage, objective)
                    || after.missingArea + after.spillArea > std::max(objective.areaBudget,
                        current.missingArea + current.spillArea) + kScoreEpsilon
                    || after.metrics.maximumCornerDistance > std::max(objective.cornerAllowance,
                        current.metrics.maximumCornerDistance) + kScoreEpsilon
                    || after.metrics.maximumExcessTurn > std::max(kMaximumExcessTurn,
                        current.metrics.maximumExcessTurn) + kScoreEpsilon
                    || objective.boundary->energy(after.metrics) > energyLimit + kScoreEpsilon
                    || std::abs(after.metrics.holes - objective.targetMetrics.holes)
                        > std::abs(current.metrics.holes - objective.targetMetrics.holes)
                    || std::abs(after.metrics.components - objective.targetMetrics.components)
                        > std::abs(current.metrics.components - objective.targetMetrics.components)) {
                    continue;
                }
                current = std::move(after);
            }
            pieces->removeAt(selected);
            objective.ownership.erase(selected);
            ++objective.gpuPipelinePruned;
            removed = true;
            break;
        }
        if (!removed) {
            break;
        }
    }

    return true;
}

QTransform boundsTransform(const PenPrimitive &shape, const QPolygonF &points,
                           double angle, bool reflected);

bool gpuReplacementAllowed(const ReductionState &before,
                           const ReductionState &after,
                           const Objective &objective) {
    const double beforeError = before.missingArea + before.spillArea;
    const double afterError = after.missingArea + after.spillArea;

    return !after.coverage.isEmpty()
        && catalog::subtract(after.coverage, objective.outer).isEmpty()
        && preservesInterior(after.coverage, before.coverage, objective)
        && afterError <= std::max(objective.areaBudget, beforeError) + kScoreEpsilon
        && catalog::area(after.deepMissing)
            <= catalog::area(before.deepMissing) + kScoreEpsilon
        && objective.boundary->energy(after.metrics)
            <= objective.boundary->energy(before.metrics) + kScoreEpsilon
        && after.metrics.maximumCornerDistance
            <= before.metrics.maximumCornerDistance + kGpuMaximumCornerRegression
        && after.metrics.maximumExcessTurn
            <= before.metrics.maximumExcessTurn + kGpuMaximumTurnRegression
        && after.metrics.cornerDefects <= before.metrics.cornerDefects
        && std::abs(after.metrics.components - objective.targetMetrics.components)
            <= std::abs(before.metrics.components - objective.targetMetrics.components)
        && std::abs(after.metrics.holes - objective.targetMetrics.holes)
            <= std::abs(before.metrics.holes - objective.targetMetrics.holes);
}

bool replaceSmallGroupsGpu(QVector<Piece> *pieces, const Objective &objective,
                           const QVector<catalog::Primitive> &primitives,
                           int groupLimit,
                           const std::function<bool()> &cancelled) {
    struct RankedReplacement {
        Piece piece;
        double score = 0.0;
    };
    QVector<int> fragments;
    QVector<Polygons> supports;
    const double minimumArea = kGpuMinimumFootprint
        * std::pow(objective.cornerAllowance * 2.0, 2.0);

    if (primitives.isEmpty())
        return true;
    for (const auto &piece : *pieces) {
        supports.push_back(piece.polygons);
    }
    objective.ownership.synchronize(supports);
    for (int index = 0; index < pieces->size(); ++index) {
        if (catalog::area(objective.ownership.exclusive({index})) < minimumArea) {
            fragments.push_back(index);
        }
    }
    std::stable_sort(fragments.begin(), fragments.end(), [&](int first, int second) {
        return (*pieces)[first].placement.area < (*pieces)[second].placement.area;
    });
    fragments.resize(std::min(kGpuGroupFragments, static_cast<int>(fragments.size())));
    for (int fragmentPosition = 0;
         fragmentPosition < fragments.size() && objective.evaluations < groupLimit
             && !stopped(cancelled); ++fragmentPosition) {
        const int fragment = fragments[fragmentPosition];
        if (fragment >= pieces->size()) {
            continue;
        }
        QVector<std::pair<double, int>> neighbors;
        for (int index = 0; index < pieces->size(); ++index) {
            if (index == fragment) {
                continue;
            }
            const QPointF delta = (*pieces)[index].bounds.center()
                - (*pieces)[fragment].bounds.center();
            const double distance = QPointF::dotProduct(delta, delta);
            neighbors.push_back({distance, index});
        }
        if (neighbors.isEmpty()) {
            continue;
        }
        std::sort(neighbors.begin(), neighbors.end());
        neighbors.resize(std::min(kGpuGroupNeighbors, static_cast<int>(neighbors.size())));
        const ReductionState before = reductionStateFor(support(*pieces), objective);
        bool replaced = false;
        for (const auto &entry : neighbors) {
            if (objective.evaluations >= groupLimit) {
                break;
            }
            const int neighbor = entry.second;
            const QVector<Piece> group{(*pieces)[fragment], (*pieces)[neighbor]};
            supports.clear();
            for (const auto &piece : *pieces) {
                supports.push_back(piece.polygons);
            }
            objective.ownership.synchronize(supports);
            QPolygonF groupPoints;
            for (const QPolygonF &polygon : objective.ownership.exclusive({fragment, neighbor})) {
                groupPoints += polygon;
            }
            if (groupPoints.isEmpty()) {
                continue;
            }
            if (!objective.gpuRanker->prepareReplacementCoverage(gpuGeometry(group))) {
                return false;
            }
            const QTransform neighborTransform = (*pieces)[neighbor].placement.transform;
            const double angle = std::atan2(neighborTransform.m12(),
                neighborTransform.m11());
            const bool reflected = neighborTransform.determinant() < 0;
            QVector<RankedReplacement> ranked;
            for (const auto &primitive : primitives) {
                if (objective.evaluations >= groupLimit) {
                    break;
                }
                std::vector<gpu::Affine> numericTransforms;
                QVector<QTransform> transforms;
                for (double offset : {0.0, -0.12, 0.12}) {
                    const QTransform transform = boundsTransform(primitive.shape,
                        groupPoints, angle + offset, reflected);
                    const double area = primitive.shape.area
                        * std::abs(transform.determinant());
                    if (std::isfinite(area) && area >= minimumArea) {
                        transforms.push_back(transform);
                        numericTransforms.push_back(gpuAffine(transform));
                    }
                }
                if (transforms.empty()) {
                    continue;
                }
                const int available = groupLimit - objective.evaluations;
                if (available <= 0) {
                    break;
                }
                if (transforms.size() > available) {
                    transforms.resize(available);
                    numericTransforms.resize(static_cast<size_t>(available));
                }
                std::vector<double> scores;
                if (!objective.gpuRanker->evaluateTransforms(
                        gpuGeometry(primitive.shape.contours), numericTransforms, &scores,
                        {4.0, 64.0, 4.0, 32.0, 4.0})) {
                    return false;
                }
                objective.evaluations += static_cast<int>(scores.size());
                objective.gpuGroupTrials += static_cast<int>(scores.size());
                for (int index = 0; index < transforms.size(); ++index) {
                    if (!std::isfinite(scores[index])) {
                        continue;
                    }
                    RankedReplacement replacement{
                        makePiece(primitive.shape, transforms[index]), scores[index]};
                    const auto position = std::lower_bound(ranked.begin(), ranked.end(),
                        replacement.score, [](const RankedReplacement &entry, double score) {
                            return entry.score > score;
                        });
                    ranked.insert(position, std::move(replacement));
                    if (ranked.size() > kGpuGroupCandidates) {
                        ranked.removeLast();
                    }
                }
            }
            for (const RankedReplacement &replacement : ranked) {
                QVector<Piece> trial = *pieces;
                trial[neighbor] = replacement.piece;
                trial.removeAt(fragment);
                const auto coverage = support(trial);
                if (!catalog::subtract(coverage, objective.outer).isEmpty()
                    || !preservesInterior(coverage, before.coverage, objective)) {
                    continue;
                }
                const ReductionState after = reductionStateFor(coverage, objective);
                if (gpuReplacementAllowed(before, after, objective)) {
                    *pieces = std::move(trial);
                    ++objective.gpuGroupReplacements;
                    replaced = true;
                    break;
                }
            }
            if (replaced) {
                if (!objective.gpuRanker->preparePlacementCoverage(gpuGeometry(*pieces))) {
                    return false;
                }
                for (int &index : fragments) {
                    if (index > fragment) {
                        --index;
                    }
                }
                break;
            }
        }
    }

    return true;
}

bool optimizeGpu(QVector<Piece> *pieces, const Objective &objective,
                 const QVector<catalog::Primitive> &primitives,
                 int shapeBudget,
                 const std::function<bool()> &cancelled) {
    const QVector<Piece> original = *pieces;
    Context context;
    QElapsedTimer timer;
    timer.start();
    const auto recordTime = [&](const QString &name) {
        objective.gpuPipelineTimings.insert(name,
            objective.gpuPipelineTimings.value(name).toDouble() + timer.nsecsElapsed() / 1e6);
        timer.restart();
    };
    context.objective = &objective;
    const double minimumArea = kGpuMinimumFootprint
        * std::pow(objective.cornerAllowance * 2.0, 2.0);
    for (Piece &piece : *pieces) {
        if (piece.placement.area >= minimumArea
            || piece.placement.area <= catalog::kMinimumDeterminant) {
            continue;
        }
        Piece expanded;
        QTransform expansion;
        const double scale = std::sqrt(minimumArea / piece.placement.area);

        expansion.translate(piece.bounds.center().x(), piece.bounds.center().y());
        expansion.scale(scale, scale);
        expansion.translate(-piece.bounds.center().x(), -piece.bounds.center().y());
        expanded = makePiece(primitiveFor(piece.placement.shapeId, primitives),
            piece.placement.transform * expansion);
        if (catalog::subtract(expanded.polygons, objective.outer).isEmpty()) {
            piece = std::move(expanded);
            ++objective.gpuPipelineExpanded;
        }
    }
    if (!prepareGpuRanker(objective)) {
        *pieces = original;
        return false;
    }
    const int groupReserve = pieces->size() > kMinimumGpuOwnershipPieces
        ? std::min(3000, objective.evaluationLimit / 10) : 0;
    const int refinementLimit = objective.evaluationLimit - groupReserve;
    recordTime(QStringLiteral("setup"));
    for (int pass = 0; pass < kGpuPipelinePasses && !stopped(cancelled); ++pass) {
        const gpu::AdditionWeights weights{4.0,
            pass < kGpuBalancedPasses ? 16.0 : kGpuRepairInnerWeight,
            4.0, 32.0};
        const bool repairPass = pass >= kGpuBalancedPasses;
        if (!objective.gpuRanker->preparePlacementCoverage(gpuGeometry(*pieces))) {
            objective.gpuRankingDisabled = true;
            ++objective.gpuRankerFallbacks;
            *pieces = original;
            return false;
        }
        recordTime(QStringLiteral("coverage"));
        for (int index = 0; index < pieces->size() && !stopped(cancelled); ++index) {
            const int remainingPieces = pieces->size() - index
                + (kGpuPipelinePasses - pass - 1) * pieces->size();
            const int pieceLimit = objective.evaluations
                + (refinementLimit - objective.evaluations)
                    / std::max(1, remainingPieces);
            if (pieceLimit <= objective.evaluations) {
                break;
            }
            const auto refined = refineGpu((*pieces)[index],
                primitiveFor((*pieces)[index].placement.shapeId, primitives),
                context, cancelled, pieceLimit, {}, nullptr, weights, true,
                gpuCornerContexts(*pieces, index, objective));
            if (!refined) {
                *pieces = original;
                return false;
            }
            (*pieces)[index] = *refined;
        }
        ++objective.gpuPipelinePasses;
        recordTime(QStringLiteral("refinement"));
        if (!repairPass && !pruneGpu(pieces, objective, cancelled)) {
            *pieces = original;
            return false;
        }
        recordTime(QStringLiteral("pruning"));
    }
    const int groupLimit = std::max(objective.evaluations,
        objective.evaluationLimit - std::min(kGpuExactTailTrials, objective.evaluationLimit / 20));
    if (!replaceSmallGroupsGpu(pieces, objective,
            catalog::primitivesForTask(primitives, catalog::ShapeTask::GroupReplacements), groupLimit, cancelled)) {
        *pieces = original;
        return false;
    }
    recordTime(QStringLiteral("groupReplacements"));
    const auto before = reductionStateFor(support(original), objective);
    if (before.deepMissing.isEmpty() && !preservesInterior(support(*pieces), before.coverage, objective)) {
        const int limit = std::min(objective.evaluationLimit, objective.evaluations + kGpuExactTailTrials);
        repairInteriorCoverage(pieces, objective, primitives, shapeBudget, limit, cancelled);
    }
    recordTime(QStringLiteral("interiorRepair"));
    const auto afterCoverage = support(*pieces);
    const auto after = reductionStateFor(afterCoverage, objective);
    const double outsideEnvelope = catalog::area(
        catalog::subtract(afterCoverage, objective.outer));
    objective.gpuPipelineCandidate = {
        {QStringLiteral("count"), pieces->size()},
        {QStringLiteral("missingArea"), after.missingArea},
        {QStringLiteral("spillArea"), after.spillArea},
        {QStringLiteral("deepMissingArea"), catalog::area(after.deepMissing)},
        {QStringLiteral("outsideEnvelope"), outsideEnvelope},
        {QStringLiteral("boundary"), objective.boundary->diagnostics(after.metrics)}};
    const double beforeError = before.missingArea + before.spillArea;
    const double afterError = after.missingArea + after.spillArea;
    const double beforeDeep = catalog::area(before.deepMissing);
    const double afterDeep = catalog::area(after.deepMissing);
    const double beforeEnergy = objective.boundary->energy(before.metrics);
    const double afterEnergy = objective.boundary->energy(after.metrics);
    const bool aggregateImprovement = !after.coverage.isEmpty()
        && catalog::subtract(afterCoverage, objective.outer).isEmpty()
        && afterError <= std::max(objective.areaBudget, beforeError) + kScoreEpsilon
        && afterDeep <= beforeDeep + kScoreEpsilon
        && afterEnergy <= beforeEnergy + kScoreEpsilon
        && after.metrics.maximumCornerDistance
            <= std::max(objective.cornerAllowance,
                before.metrics.maximumCornerDistance)
                    + kGpuMaximumCornerRegression
        && after.metrics.maximumExcessTurn
            <= before.metrics.maximumExcessTurn + kGpuMaximumTurnRegression
        && after.metrics.cornerDefects <= before.metrics.cornerDefects
        && std::abs(after.metrics.components - objective.targetMetrics.components)
            <= std::abs(before.metrics.components - objective.targetMetrics.components)
        && std::abs(after.metrics.holes - objective.targetMetrics.holes)
            <= std::abs(before.metrics.holes - objective.targetMetrics.holes);
    if (!acceptable(afterCoverage, objective) && !aggregateImprovement) {
        *pieces = original;
        ++objective.gpuPipelineRestores;
    }

    recordTime(QStringLiteral("verification"));

    return true;
}
#endif

QTransform boundsTransform(const PenPrimitive &shape, const QPolygonF &points,
                            double angle, bool reflected) {
        QTransform frame;
        frame.rotateRadians(angle);
        const QRectF bounds = frame.inverted().map(points).boundingRect();
        QTransform transform;
        transform.translate(bounds.center().x(), bounds.center().y());
        transform.scale((reflected ? -1.0 : 1.0) * bounds.width() / shape.bounds.width(),
                        bounds.height() / shape.bounds.height());
        transform.translate(-shape.bounds.center().x(), -shape.bounds.center().y());

        return transform * frame;
    }

    QTransform momentFrame(const Polygons &polygons) {
        double twiceArea = 0.0;
        double firstX = 0.0;
        double firstY = 0.0;
        double secondX = 0.0;
        double secondY = 0.0;
        double mixed = 0.0;
        const QPointF origin = catalog::painterPath(polygons).boundingRect().center();
        for (const auto &polygon : polygons) {
            for (int index = 0; index < polygon.size(); ++index) {
                const QPointF a = polygon[index] - origin;
                const QPointF b = polygon[(index + 1) % polygon.size()] - origin;
                const double cross = a.x() * b.y() - b.x() * a.y();
                twiceArea += cross;
                firstX += (a.x() + b.x()) * cross;
                firstY += (a.y() + b.y()) * cross;
                secondX += (a.x() * a.x() + a.x() * b.x() + b.x() * b.x()) * cross;
                secondY += (a.y() * a.y() + a.y() * b.y() + b.y() * b.y()) * cross;
                mixed += (2 * a.x() * a.y() + a.x() * b.y() + b.x() * a.y() + 2 * b.x() * b.y()) * cross;
            }
        }
        if (std::abs(twiceArea) < catalog::kMinimumDeterminant) {
            return {};
        }
        const double x = firstX / (3 * twiceArea);
        const double y = firstY / (3 * twiceArea);
        const double horizontal = std::sqrt(std::max(catalog::kMinimumDeterminant,
            secondX / (6 * twiceArea) - x * x));
        const double shear = (mixed / (12 * twiceArea) - x * y) / horizontal;
        const double vertical = std::sqrt(std::max(catalog::kMinimumDeterminant,
            secondY / (6 * twiceArea) - y * y - shear * shear));

        return QTransform(horizontal, shear, 0, vertical, x + origin.x(), y + origin.y());
    }

    QPointF radialAnchor(const Polygons &polygons, const QTransform &normalization) {
        QPointF result;
        double maximum = -1.0;
        for (const auto &polygon : polygons) {
            for (const auto &point : polygon) {
                const auto normalized = normalization.map(point);
                const double radius = QPointF::dotProduct(normalized, normalized);
                if (radius > maximum) {
                    maximum = radius;
                    result = normalized;
                }
        }
    }

    return result;
}

QVector<int> convexShapeIds(const QVector<catalog::Primitive> &primitives) {
    QVector<int> result;

    for (const auto &primitive : primitives) {
        if (primitive.shape.contours.size() != 1)
            continue;
        const auto &polygon = primitive.shape.contours.front();
        const double direction = catalog::signedArea(polygon) > 0.0 ? 1.0 : -1.0;
        bool convex = true;
        for (int index = 0; index < polygon.size(); ++index) {
            const QPointF first = polygon[(index + 1) % polygon.size()] - polygon[index];
            const QPointF second = polygon[(index + 2) % polygon.size()] - polygon[(index + 1) % polygon.size()];
            if (direction * (first.x() * second.y() - first.y() * second.x()) < 0.0) {
                convex = false;
                break;
            }
        }
        if (convex)
            result.push_back(primitive.shape.shapeId);
    }

    return result;
}

QVector<catalog::Primitive> replacementCatalog(const Polygons &target, const Objective &objective,
                                               const QVector<catalog::Primitive> &primitives) {
    const auto required = catalog::intersect(target, objective.inner);
    QPolygonF points;
    QVector<catalog::Primitive> result;
    double perimeter = 0.0;

    for (const auto &polygon : required)
        points += polygon;
    const auto hull = catalog::convexHull(points);
    if (hull.size() < 3)
        return primitives;
    for (int index = 0; index < hull.size(); ++index)
        perimeter += QLineF(hull[index], hull[(index + 1) % hull.size()]).length();
    if (catalog::area(catalog::subtract({hull}, objective.outer)) <= perimeter * catalog::kVerificationClearance)
        return primitives;
    for (const auto &primitive : primitives)
        if (!objective.convexShapeIds.contains(primitive.shape.shapeId))
            result.push_back(primitive);

    return result;
}

QVector<Piece> replacementSeeds(const Polygons &target, const Context &context,
                                 const QVector<catalog::Primitive> &dictionary,
                                 const std::function<bool()> &cancelled, bool broad, bool *complete = nullptr) {
    struct SeedProposal {
        QTransform transform;
        int index = 0;
    };
    struct SeedEvaluation {
        Piece piece;
        std::exception_ptr failure;
        bool charged = false;
        bool geometryAllowed = false;
        double score = 0.0;
    };
    const auto primitives = replacementCatalog(target, *context.objective, dictionary);
    QVector<std::pair<double, Piece>> ranked(primitives.size(), {-std::numeric_limits<double>::infinity(), {}});
    QVector<QTransform> sourceFrames;
    QVector<QVector<QTransform>> proposals(primitives.size());
    QVector<SeedProposal> cpuProposals;
    std::optional<profile::ProfileWorkers> cpuWorkers;
    QVector<Piece> result;
    std::optional<Piece> recognized;
    QPolygonF points;
    if (complete) {
        *complete = false;
    }
    if (primitives.isEmpty()) {
        if (complete)
            *complete = true;
        return result;
    }
    for (const auto &polygon : target) {
        points += polygon;
    }
    if (points.size() < 3 || stopped(cancelled)) {
        return result;
    }
    const auto targetFrame = momentFrame(target);
    const auto targetAnchor = radialAnchor(target, targetFrame.inverted());
    const int proposalLimit = context.objective->evaluations
        + static_cast<int>(static_cast<qint64>(context.objective->evaluationLimit - context.objective->evaluations) * 2 / 3);
    int queued = 0;
    bool batched = false;
    bool cpuBatched = false;
#ifdef FLS_HAS_FILL_GPU
    batched = !context.others.isEmpty() && prepareGpuRanker(*context.objective)
        && context.objective->gpuRanker->prepareAdditionCoverage(gpuGeometry(context.others));
#endif
    const auto stopProposals = [&] {
        return recognized.has_value() || stopped(cancelled)
            || context.objective->evaluations + queued >= proposalLimit;
    };
    const auto flushCpu = [&] {
        if (cpuProposals.isEmpty())
            return;
        if (!cpuWorkers)
            cpuWorkers.emplace();
        QVector<SeedEvaluation> evaluations(cpuProposals.size());
        auto *values = evaluations.data();
        const auto *jobs = cpuProposals.constData();

        if (cpuWorkers->run(cpuProposals.size(), [&](int index) {
                auto &evaluation = values[index];
                try {
                    evaluation.piece = makePiece(primitives[jobs[index].index].shape, jobs[index].transform);
                    evaluation.charged = true;
                    evaluation.score = areaGain(evaluation.piece, context);
                    evaluation.geometryAllowed = acceptableGeometry(evaluation.piece.polygons, *context.objective);
                } catch (...) {
                    evaluation.failure = std::current_exception();
                }
            }, cancelled)) {
            for (int index = 0; index < evaluations.size(); ++index) {
                if (recognized || stopped(cancelled)
                    || context.objective->evaluations >= proposalLimit)
                    break;
                auto &evaluation = evaluations[index];
                const int primitive = cpuProposals[index].index;
                if (evaluation.failure && !evaluation.charged)
                    std::rethrow_exception(evaluation.failure);
                ++context.objective->evaluations;
                if (context.objective->workProgress && context.objective->evaluations % kWorkReportInterval == 0)
                    context.objective->workProgress(context.objective->evaluations);
                if (evaluation.failure)
                    std::rethrow_exception(evaluation.failure);
                if (evaluation.geometryAllowed && acceptableBoundary(context.objective->boundary->measure(
                        visibleSupport(evaluation.piece.polygons, *context.objective)), *context.objective))
                    recognized = evaluation.piece;
                if (evaluation.score > ranked[primitive].first + kScoreEpsilon)
                    ranked[primitive] = {evaluation.score, std::move(evaluation.piece)};
            }
        }
        cpuProposals.clear();
        queued = 0;
    };
    const auto consider = [&](int index, const QTransform &transform) {
        if (stopProposals()) {
            return;
        }
        if (batched) {
            proposals[index].push_back(transform);
            ++queued;
            return;
        }
        if (cpuBatched) {
            cpuProposals.push_back({transform, index});
            ++queued;
            if (cpuProposals.size() >= kCpuSeedBatch)
                flushCpu();
            return;
        }
        auto piece = makePiece(primitives[index].shape, transform);
        const double score = gain(piece, context);
        if (broad && context.others.isEmpty() && acceptable(piece.polygons, *context.objective)) {
            recognized = piece;
        }
        if (score > ranked[index].first + kScoreEpsilon) {
            ranked[index] = {score, std::move(piece)};
        }
    };
    if (broad) {
        for (int index = 0; index < primitives.size() && !stopProposals(); ++index) {
            const auto &primitive = primitives[index];
            const auto sourceFrame = momentFrame(primitive.shape.contours).inverted();
            const auto sourceAnchor = radialAnchor(primitive.shape.contours, sourceFrame);
            sourceFrames.push_back(sourceFrame);
            for (bool reflected : {false, true}) {
                const double angle = std::atan2(targetAnchor.y(), targetAnchor.x())
                    - std::atan2(sourceAnchor.y(), reflected ? -sourceAnchor.x() : sourceAnchor.x());
                QTransform orientation;
                orientation.rotateRadians(angle);
                orientation.scale(reflected ? -1.0 : 1.0, 1.0);
                consider(index, sourceFrame * orientation * targetFrame);
            }
        }
    }
    cpuBatched = broad && context.others.isEmpty();
    const int orientations = broad ? kSeedOrientations : kPrimaryOrientations;
    for (int orientation = 0; orientation < orientations && !stopProposals(); ++orientation) {
        const double angle = orientation * std::numbers::pi * (broad ? 2.0 : 1.0) / orientations;
        for (int index = 0; index < primitives.size() && !stopProposals(); ++index) {
            for (bool reflected : {false, true}) {
                consider(index, boundsTransform(primitives[index].shape, points, angle, reflected));
                if (broad && index < sourceFrames.size()) {
                    QTransform frame;
                    frame.rotateRadians(angle);
                    frame.scale(reflected ? -1.0 : 1.0, 1.0);
                    consider(index, sourceFrames[index] * frame * targetFrame);
                }
            }
        }
    }
    flushCpu();
#ifdef FLS_HAS_FILL_GPU
    if (batched) {
        for (int index = 0; index < primitives.size() && !stopped(cancelled); ++index) {
            const auto &transforms = proposals[index];
            const int available = context.objective->evaluationLimit - context.objective->evaluations;
            if (available <= 0)
                break;
            if (transforms.isEmpty())
                continue;
            std::vector<gpu::Affine> numeric;
            std::vector<double> scores;
            QVector<int> order(transforms.size());
            for (const auto &transform : transforms)
                numeric.push_back(gpuAffine(transform));
            numeric.resize(std::min(int(numeric.size()), available));
            const bool scored = context.objective->gpuRanker->evaluateTransforms(
                gpuGeometry(primitives[index].shape.contours), numeric, &scores,
                {4.0, 16.0, 1.0, 0.0, 0.0}) && scores.size() == numeric.size();
            order.resize(numeric.size());
            std::iota(order.begin(), order.end(), 0);
            if (scored) {
                std::stable_sort(order.begin(), order.end(), [&](int first, int second) {
                    return scores[first] > scores[second];
                });
                context.objective->evaluations += numeric.size();
                order.resize(std::min(kGpuGroupCandidates, int(order.size())));
            }
            for (int candidate : order) {
                if (context.objective->evaluations >= context.objective->evaluationLimit)
                    break;
                auto piece = makePiece(primitives[index].shape, transforms[candidate]);
                const double score = gain(piece, context);
                if (score > ranked[index].first + kScoreEpsilon)
                    ranked[index] = {score, std::move(piece)};
            }
        }
    }
#endif
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto &first, const auto &second) {
        return first.first > second.first;
    });
    if (recognized) {
        return {*recognized};
    }
    bool completed = !stopped(cancelled) && context.objective->evaluations < proposalLimit;
    const int retained = std::min(broad ? kRetainedSeeds : kPrimaryRetainedSeeds, static_cast<int>(ranked.size()));
    for (int index = 0; index < retained; ++index) {
        auto &entry = ranked[index];
        if (!std::isfinite(entry.first)) {
            continue;
        }
        const auto &primitive = primitiveFor(entry.second.placement.shapeId, primitives);
        const int localLimit = context.objective->evaluations
            + (context.objective->evaluationLimit - context.objective->evaluations) / (retained - index);
        const auto stopRefinement = [&] {
            return stopped(cancelled) || context.objective->evaluations >= localLimit;
        };
        result.push_back(refine(std::move(entry.second), primitive, context, stopRefinement));
        completed = completed && !stopRefinement();
    }
    if (complete) {
        *complete = completed;
    }

    return result;
}

std::optional<QPointF> residualCenter(const Polygons &component, const std::function<bool()> &cancelled) {
    struct Cell {
        QRectF bounds;
        double distance = 0.0;
        double upper = 0.0;
        int order = 0;
    };
    const auto path = catalog::painterPath(component);
    const auto compare = [](const Cell &first, const Cell &second) {
        return first.upper == second.upper ? first.order > second.order : first.upper < second.upper;
    };
    std::priority_queue<Cell, std::vector<Cell>, decltype(compare)> pending(compare);
    std::optional<QPointF> result;
    double best = 0.0;
    int order = 0;
    const auto append = [&](const QRectF &bounds) {
        const double distance = std::sqrt(boundaryDistanceSquared(component, bounds.center()))
            * (path.contains(bounds.center()) ? 1.0 : -1.0);
        pending.push({bounds, distance, distance + std::hypot(bounds.width(), bounds.height()) * 0.5, order++});
    };
    append(path.boundingRect());
    for (int trial = 0; trial < kResidualCenterTrials && !pending.empty() && !stopped(cancelled); ++trial) {
        const auto cell = pending.top();
        pending.pop();
        if (cell.distance > best) {
            best = cell.distance;
            result = cell.bounds.center();
        }
        if (cell.upper <= best + catalog::kVerificationClearance) {
            continue;
        }
        const auto &bounds = cell.bounds;
        if (bounds.width() >= bounds.height()) {
            append(QRectF(bounds.topLeft(), QSizeF(bounds.width() * 0.5, bounds.height())));
            append(QRectF(QPointF(bounds.center().x(), bounds.top()), QSizeF(bounds.width() * 0.5, bounds.height())));
        } else {
            append(QRectF(bounds.topLeft(), QSizeF(bounds.width(), bounds.height() * 0.5)));
            append(QRectF(QPointF(bounds.left(), bounds.center().y()), QSizeF(bounds.width(), bounds.height() * 0.5)));
        }
    }

    return result;
}

Piece stretchedToward(const Piece &piece, const PenPrimitive &shape, const QPointF &point,
                       int axis, double fraction, double padding) {
    bool invertible = false;
    const auto inverse = piece.placement.transform.inverted(&invertible);
    if (!invertible) {
        return piece;
    }
    const auto target = inverse.map(point);
    const auto bounds = shape.bounds;
    const double coordinate = axis == 0 ? target.x() : target.y();
    const double center = axis == 0 ? bounds.center().x() : bounds.center().y();
    const double extent = axis == 0 ? bounds.width() : bounds.height();
    const double direction = coordinate >= center ? 1.0 : -1.0;
    const double worldScale = axis == 0 ? std::hypot(piece.placement.transform.m11(), piece.placement.transform.m12())
        : std::hypot(piece.placement.transform.m21(), piece.placement.transform.m22());
    if (extent <= 0.0 || worldScale <= catalog::kMinimumDeterminant) {
        return piece;
    }
    const double growth = std::max(0.0, std::abs(coordinate - center) - extent * 0.5)
        + padding / worldScale;
    const double factor = 1.0 + fraction * growth / extent;
    const auto anchor = axis == 0 ? QPointF(center - direction * extent * 0.5, bounds.center().y())
        : QPointF(bounds.center().x(), center - direction * extent * 0.5);
    QTransform stretch;
    stretch.translate(anchor.x(), anchor.y());
    stretch.scale(axis == 0 ? factor : 1.0, axis == 1 ? factor : 1.0);
    stretch.translate(-anchor.x(), -anchor.y());

    return makePiece(shape, stretch * piece.placement.transform);
}

bool repairQualityAllowed(const ReductionState &after, const ReductionState &before,
                          const Objective &objective) {
    return coverageMoveAllowed(after, before, objective)
        && after.missingArea <= before.missingArea + kScoreEpsilon
        && after.missingArea + after.spillArea
            <= std::max(objective.areaBudget, before.missingArea + before.spillArea) + kScoreEpsilon
        && std::abs(after.metrics.holes - objective.targetMetrics.holes)
            <= std::abs(before.metrics.holes - objective.targetMetrics.holes)
        && objective.boundary->energy(after.metrics)
            <= std::max(objective.qualityLimit, objective.boundary->energy(before.metrics)) + kScoreEpsilon;
}

QPointF repairAnchor(const Piece &piece, const QPointF &gap, const Objective &objective) {
    QPointF result = piece.bounds.center();
    double best = -1.0;
    for (const auto &polygon : piece.polygons) {
        const int stride = std::max(1, static_cast<int>(polygon.size()) / 16);
        for (int index = 0; index < polygon.size(); index += stride) {
            const auto &point = polygon[index];
            const auto distance = QLineF(point, gap).length();
            if (distance > best && objective.boundary->reference(point).distance <= objective.allowance) {
                best = distance;
                result = point;
            }
        }
    }

    return result;
}

bool repairJointNeighborhood(QVector<Piece> *pieces, const QVector<std::pair<double, int>> &neighbors,
    const Polygons &component, const QPointF &center, const ReductionState &before,
    const Objective &objective, const QVector<catalog::Primitive> &primitives,
    int evaluationLimit, const std::function<bool()> &cancelled) {
    struct Move {
        Piece piece;
        double gain = 0.0;
    };
    const double componentArea = catalog::area(component);
    const int count = std::min(kRepairNeighbors, static_cast<int>(neighbors.size()));
    QVector<QVector<Move>> moves(count);
    QVector<Piece> best;
    double bestGain = kScoreEpsilon;
    const auto stop = [&] {
        return stopped(cancelled) || objective.evaluations >= evaluationLimit;
    };
    const auto charge = [&] {
        ++objective.evaluations;
        ++objective.jointRepairTrials;
        if (objective.workProgress && objective.evaluations % kWorkReportInterval == 0) {
            objective.workProgress(objective.evaluations);
        }
    };
    const auto consider = [&](const QVector<int> &members, const QVector<Piece> &proposed, const Context &context) {
        Polygons polygons;
        for (const auto &piece : proposed) {
            polygons += piece.polygons;
        }
        const auto addition = catalog::unite(polygons);
        const double gained = catalog::area(catalog::intersect(addition, component));
        if (gained <= bestGain || gained < componentArea * kJointRepairMinimumFraction) {
            return;
        }
        ++objective.globalMoveChecks;
        const auto after = reductionStateFor(completeCoverage(context, addition), objective);
        if (after.missingArea >= before.missingArea - kScoreEpsilon
            || !repairQualityAllowed(after, before, objective)) {
            return;
        }
        best = *pieces;
        for (int index = 0; index < members.size(); ++index) {
            best[members[index]] = proposed[index];
        }
        bestGain = gained;
    };
    const int singleLimit = objective.evaluations + (evaluationLimit - objective.evaluations) / 2;
    for (int neighbor = 0; neighbor < count && !stop(); ++neighbor) {
        const int member = neighbors[neighbor].second;
        const auto &original = (*pieces)[member];
        const auto &shape = primitiveFor(original.placement.shapeId, primitives);
        const auto anchor = repairAnchor(original, center, objective);
        const auto context = localContextFor(*pieces, {member}, objective);
        const double extent = std::max(original.bounds.width(), original.bounds.height());
        const double distance = std::sqrt(neighbors[neighbor].first) + objective.inwardAllowance;
        const double step = std::clamp(distance / std::max(extent, objective.inwardAllowance), 0.002, 0.08);
        const int limit = objective.evaluations + std::max(0, singleLimit - objective.evaluations) / (count - neighbor);
        for (int variant = 0; variant < 16 && objective.evaluations < limit && !stop(); ++variant) {
            charge();
            Piece candidate;
            if (variant < 4) {
                candidate = stretchedToward(original, shape, center, variant % 2,
                    variant < 2 ? 1.0 : 0.5, objective.inwardAllowance);
            } else {
                const int parameter = (variant - 4) / 2;
                const double amount = ((variant - 4) % 2 ? 1.0 : -1.0) * step;
                const auto movement = placementMovement(anchor, parameter, amount, extent);
                candidate = makePiece(shape, original.placement.transform * movement);
            }
            if (!catalog::subtract(candidate.polygons, objective.outer).isEmpty()) {
                continue;
            }
            const double gained = catalog::area(catalog::intersect(candidate.polygons, component));
            if (gained <= kScoreEpsilon) {
                continue;
            }
            moves[neighbor].push_back({candidate, gained});
            consider({member}, {candidate}, context);
        }
        std::stable_sort(moves[neighbor].begin(), moves[neighbor].end(), [](const auto &first, const auto &second) {
            return first.gain > second.gain;
        });
        if (moves[neighbor].size() > kRepairRetainedMoves) {
            moves[neighbor].resize(kRepairRetainedMoves);
        }
    }
    for (int left = 0; left < count && !stop(); ++left) {
        for (int right = left + 1; right < count && !stop(); ++right) {
            const QVector<int> members{neighbors[left].second, neighbors[right].second};
            const auto context = localContextFor(*pieces, members, objective);
            for (const auto &first : moves[left]) {
                for (const auto &second : moves[right]) {
                    if (stop()) {
                        break;
                    }
                    charge();
                    consider(members, {first.piece, second.piece}, context);
                }
            }
        }
    }
    if (best.isEmpty() || stopped(cancelled)) {
        return false;
    }
    *pieces = std::move(best);
    ++objective.jointRepairs;

    return true;
}

QRectF rotatedPieceBounds(const Piece &piece, double angle) {
    QTransform frame;
    QPolygonF points;

    frame.rotateRadians(angle);
    for (const auto &polygon : piece.polygons)
        points += frame.inverted().map(polygon);

    return points.boundingRect();
}

std::optional<Piece> tightInteriorGrowth(const Piece &original, const PenPrimitive &shape,
                                        const QPolygonF &gap, QPointF pivot, double angle, int axis,
                                        const Objective &objective, int evaluationLimit,
                                        const std::function<bool()> &cancelled,
                                        double maximumPadding = kInteriorRepairPadding.back()) {
    std::optional<Piece> best;
    const auto bounds = rotatedPieceBounds(original, angle);
    const double width = axis == 2 ? std::min(bounds.width(), bounds.height()) : bounds.width();
    const double height = axis == 2 ? width : bounds.height();
    double minimum = 0.0;
    double maximum = maximumPadding;

    for (int step = 0; step <= kInteriorGrowthBisections && !stopped(cancelled)
        && objective.evaluations < evaluationLimit; ++step) {
        QTransform growth;
        const double padding = step == 0 ? maximum : (minimum + maximum) * 0.5;
        growth.translate(pivot.x(), pivot.y());
        growth.rotateRadians(angle);
        growth.scale(axis != 1 ? 1.0 + 2.0 * padding / width : 1.0,
            axis != 0 ? 1.0 + 2.0 * padding / height : 1.0);
        growth.rotateRadians(-angle);
        growth.translate(-pivot.x(), -pivot.y());
        auto candidate = makePiece(shape, original.placement.transform * growth);
        ++objective.evaluations;
        if (catalog::subtract({gap}, candidate.polygons).isEmpty()) {
            best = std::move(candidate);
            maximum = padding;
        } else {
            if (step == 0)
                return std::nullopt;
            minimum = padding;
        }
    }

    return best;
}

QVector<Piece> interiorGrowthTrials(const Piece &original, const PenPrimitive &shape,
                                    const QPolygonF &gap, const Objective &objective,
                                    int evaluationLimit, const std::function<bool()> &cancelled,
                                    double maximumPadding = kInteriorRepairPadding.back()) {
    QVector<Piece> trials;
    const QPointF direction = gap.boundingRect().center() - original.bounds.center();
    QPointF pivot = original.bounds.center();
    const double angle = std::atan2(original.placement.transform.m12(), original.placement.transform.m11());
    double projection = 0.0;

    for (const auto &polygon : original.polygons) {
        for (const auto &point : polygon) {
            const double distance = QPointF::dotProduct(point - original.bounds.center(), direction);
            if (distance < projection) {
                projection = distance;
                pivot = point;
            }
        }
    }
    for (int variant = 0; variant < 8; ++variant) {
        QTransform frame;
        QPointF anchor = variant == 1 ? pivot : original.bounds.center();
        const int axis = variant < 2 ? 2 : (variant - 2) % 2;
        const double orientation = variant < 2 || variant >= 6 ? 0.0 : angle;
        frame.rotateRadians(orientation);
        if (variant >= 4) {
            const auto bounds = rotatedPieceBounds(original, orientation);
            const QPointF center = frame.inverted().map(gap.boundingRect().center());
            anchor = bounds.center();
            if (axis == 0)
                anchor.setX(center.x() >= bounds.center().x() ? bounds.left() : bounds.right());
            else
                anchor.setY(center.y() >= bounds.center().y() ? bounds.top() : bounds.bottom());
            anchor = frame.map(anchor);
        }
        auto candidate = tightInteriorGrowth(original, shape, gap,
            anchor, orientation, axis, objective, evaluationLimit, cancelled, maximumPadding);
        if (candidate)
            trials.push_back(std::move(*candidate));
    }

    return trials;
}

void repairInteriorCoverage(QVector<Piece> *pieces, const Objective &objective,
                        const QVector<catalog::Primitive> &primitives, int shapeBudget,
                        int evaluationLimit, const std::function<bool()> &cancelled) {
    struct Trial {
        Piece piece;
        int owner = -1;
        double recovered = 0.0;
    };
    QVector<const PenPrimitive *> patchShapes;
    for (int id : catalog::shapeIdsForTask(primitives, catalog::ShapeTask::GapPatches)) {
        const auto primitive = std::find_if(primitives.cbegin(), primitives.cend(), [id](const auto &entry) {
            return entry.shape.shapeId == id;
        });
        if (primitive != primitives.cend()) {
            patchShapes.push_back(&primitive->shape);
        }
    }
    const auto baseline = reductionStateFor(support(*pieces), objective);
    const auto completedMetrics = objective.boundary->measure(visibleSupport(
        catalog::unite(baseline.coverage + objective.inner), objective));
    auto repairReference = completedMetrics;
    QVector<double> cornerLimits;
    Polygons blocked;
    QJsonArray blockedDiagnostics;
    repairReference.tangentEnergy = std::max(baseline.metrics.tangentEnergy, completedMetrics.tangentEnergy);
    repairReference.turnEnergy = std::max(baseline.metrics.turnEnergy, completedMetrics.turnEnergy);
    repairReference.cornerEnergy = 0.0;
    for (int corner = 0; corner < baseline.cornerDistances.size(); ++corner) {
        const double completedLimit = completedMetrics.cornerDistances[corner] > objective.cornerAllowance
            ? completedMetrics.cornerDistances[corner] + objective.cornerAllowance * kCoverageRepairCornerSlack
            : completedMetrics.cornerDistances[corner];
        const double limit = std::max({objective.cornerAllowance, baseline.cornerDistances[corner], completedLimit});
        cornerLimits.push_back(limit);
        repairReference.cornerEnergy += limit * limit;
    }
    const double baselineTurn = std::max(baseline.metrics.maximumExcessTurn, completedMetrics.maximumExcessTurn);
    const double turnLimit = baselineTurn > kMaximumExcessTurn
        ? baselineTurn + kCoverageRepairTurnSlack : kMaximumExcessTurn;
    repairReference.maximumExcessTurn = turnLimit;
    const double baselineEnergy = std::max(objective.boundary->energy(baseline.metrics),
        objective.boundary->energy(completedMetrics));
    const double energyLimit = baselineEnergy > objective.qualityLimit
        ? std::max(baselineEnergy, objective.boundary->energy(repairReference))
            + objective.qualityLimit * kCoverageRepairEnergySlack : objective.qualityLimit;
    for (int round = 0; round < kInteriorRepairRounds && !stopped(cancelled)
        && objective.evaluations < evaluationLimit; ++round) {
        const auto before = reductionStateFor(support(*pieces), objective);
        auto coverageBaseline = before;
        coverageBaseline.cornerDistances = cornerLimits;
        const auto missingInterior = catalog::subtract(objective.inner, before.coverage);
        const auto gaps = catalog::subtract(catalog::unite(before.deepMissing + missingInterior), blocked);
        if (gaps.isEmpty()) {
            break;
        }
        const auto gap = *std::max_element(gaps.cbegin(), gaps.cend(),
            [](const auto &first, const auto &second) {
                return catalog::signedArea(first) < catalog::signedArea(second);
            });
        const auto gapBounds = gap.boundingRect();
        const QPointF center = gapBounds.center();
        QVector<std::pair<double, int>> neighbors;
        QVector<Trial> trials;
        for (int index = 0; index < pieces->size(); ++index) {
            neighbors.push_back({boundaryDistanceSquared((*pieces)[index].polygons, center), index});
        }
        const int count = std::min(kInteriorRepairNeighbors, static_cast<int>(neighbors.size()));
        std::partial_sort(neighbors.begin(), neighbors.begin() + count, neighbors.end());
        const double gapArea = catalog::area({gap});
        const auto consider = [&](Piece candidate, int owner) {
            if (objective.evaluations >= evaluationLimit || stopped(cancelled)) {
                return false;
            }
            ++objective.evaluations;
            if (!catalog::subtract(candidate.polygons, objective.outer).isEmpty()) {
                return false;
            }
            const double recovered = catalog::area(catalog::intersect(before.deepMissing,
                catalog::expanded(candidate.polygons, objective.inwardAllowance)))
                + catalog::area(catalog::intersect(missingInterior, candidate.polygons));
            const bool complete = catalog::subtract({gap}, candidate.polygons).isEmpty();
            if (complete && recovered > 0.0) {
                trials.push_back({std::move(candidate), owner, recovered});
            }

            return complete;
        };
        bool repaired = false;
        for (int phase = 0; phase < 3 && !repaired && !stopped(cancelled)
            && objective.evaluations < evaluationLimit; ++phase) {
            trials.clear();
            const int growthNeighbors = phase == 0 ? count : phase == 1
                ? std::min(count, kInteriorAxisNeighbors) : 0;
            for (int neighbor = 0; neighbor < growthNeighbors && !stopped(cancelled); ++neighbor) {
                const int owner = neighbors[neighbor].second;
                const auto &original = (*pieces)[owner];
                const auto &shape = primitiveFor(original.placement.shapeId, primitives);
                for (int axis = phase == 0 ? 2 : 0; axis < (phase == 0 ? 3 : 2); ++axis) {
                    for (double padding : kInteriorRepairPadding) {
                        QTransform growth;
                        const double width = axis == 2 ? std::min(original.bounds.width(), original.bounds.height())
                            : original.bounds.width();
                        const double height = axis == 2 ? width : original.bounds.height();
                        growth.translate(original.bounds.center().x(), original.bounds.center().y());
                        growth.scale(axis != 1 ? 1.0 + 2.0 * padding / width : 1.0,
                            axis != 0 ? 1.0 + 2.0 * padding / height : 1.0);
                        growth.translate(-original.bounds.center().x(), -original.bounds.center().y());
                        if (consider(makePiece(shape, original.placement.transform * growth), owner)) {
                            break;
                        }
                    }
                }
            }
            if (phase == 2 && !patchShapes.isEmpty() && pieces->size() < shapeBudget) {
                const auto reference = objective.boundary->reference(center);
                QPointF longestEdge;
                for (int index = 0; index < gap.size(); ++index) {
                    const QPointF edge = gap[(index + 1) % gap.size()] - gap[index];
                    if (QPointF::dotProduct(edge, edge) > QPointF::dotProduct(longestEdge, longestEdge)) {
                        longestEdge = edge;
                    }
                }
                const double angle = std::atan2(reference.tangent.y(), reference.tangent.x());
                const double gapAngle = std::atan2(longestEdge.y(), longestEdge.x());
                for (double orientation : {gapAngle, angle, 0.0}) {
                    QTransform frame;
                    frame.rotateRadians(orientation);
                    for (double padding : {kInteriorPatchPadding, objective.inwardAllowance}) {
                        padding += catalog::kVerificationClearance;
                        const auto bounds = frame.inverted().map(gap).boundingRect()
                            .adjusted(-padding, -padding, padding, padding);
                        for (const auto *shape : patchShapes) {
                            const double scale = shape->shapeId == 101 ? 1.0 : kRoundedPatchScale;
                            const QPointF halfSize(bounds.width() * scale * 0.5, bounds.height() * scale * 0.5);
                            const QRectF envelope(bounds.center() - halfSize, bounds.center() + halfSize);
                            consider(makePiece(*shape, boundsTransform(*shape,
                                frame.map(QPolygonF(envelope)), orientation, false)), -1);
                        }
                    }
                }
            }
            const double missingArea = catalog::area(before.deepMissing) + catalog::area(missingInterior);
            std::stable_sort(trials.begin(), trials.end(), [&](const auto &first, const auto &second) {
                const auto firstRecovery = std::lround(first.recovered / missingArea * kRepairRecoveryBins);
                const auto secondRecovery = std::lround(second.recovered / missingArea * kRepairRecoveryBins);
                if (firstRecovery != secondRecovery) {
                    return firstRecovery > secondRecovery;
                }
                if ((first.owner < 0) != (second.owner < 0)) {
                    return first.owner >= 0;
                }
                const double firstChange = std::abs(first.piece.placement.area
                    - (first.owner >= 0 ? (*pieces)[first.owner].placement.area : 0.0));
                const double secondChange = std::abs(second.piece.placement.area
                    - (second.owner >= 0 ? (*pieces)[second.owner].placement.area : 0.0));

                return firstChange < secondChange;
            });
            for (int index = 0; index < trials.size()
                && !stopped(cancelled); ++index) {
                const auto &trial = trials[index];
                if (index >= kRepairRetainedMoves && trial.owner >= 0) {
                    continue;
                }
                auto proposed = *pieces;
                if (trial.owner < 0) {
                    proposed.push_back(trial.piece);
                } else {
                    proposed[trial.owner] = trial.piece;
                }
                const auto afterCoverage = support(proposed);
                const auto afterInterior = catalog::subtract(objective.inner, afterCoverage);
                if (!catalog::subtract(afterInterior, missingInterior).isEmpty()) {
                    objective.coverageRejections[QStringLiteral("interior coverage")]
                        = objective.coverageRejections.value(QStringLiteral("interior coverage")).toInt() + 1;
                    continue;
                }
                const auto after = reductionStateFor(afterCoverage, objective);
                if (trial.owner < 0) {
                    QJsonArray corners;
                    double cornerRegression = 0.0;
                    for (int corner = 0; corner < after.cornerDistances.size(); ++corner) {
                        cornerRegression = std::max(cornerRegression, after.cornerDistances[corner]
                            - std::max(objective.cornerAllowance, before.cornerDistances[corner]));
                        if (after.cornerDistances[corner] > std::max(objective.cornerAllowance,
                            coverageBaseline.cornerDistances[corner]) + kScoreEpsilon) {
                            corners.push_back(QJsonArray{corner, after.cornerDistances[corner],
                                before.cornerDistances[corner], completedMetrics.cornerDistances[corner]});
                        }
                    }
                    objective.interiorRepairDiagnostics = {
                        {QStringLiteral("gapArea"), gapArea},
                        {QStringLiteral("newInteriorArea"), catalog::area(catalog::subtract(afterInterior, missingInterior))},
                        {QStringLiteral("newDeepArea"), catalog::area(catalog::subtract(after.deepMissing, before.deepMissing))},
                        {QStringLiteral("newObservedHoleArea"), catalog::area(catalog::subtract(after.observedHoles, before.observedHoles))},
                        {QStringLiteral("cornerRegression"), cornerRegression},
                        {QStringLiteral("corners"), corners},
                        {QStringLiteral("energy"), objective.boundary->energy(after.metrics)},
                        {QStringLiteral("energyLimit"), energyLimit},
                        {QStringLiteral("turn"), after.metrics.maximumExcessTurn},
                        {QStringLiteral("completedTurn"), completedMetrics.maximumExcessTurn},
                        {QStringLiteral("turnLimit"), turnLimit}};
                }
                if (catalog::area(after.deepMissing) + catalog::area(afterInterior) >= missingArea
                    || !coverageMoveAllowed(after, coverageBaseline, objective)
                    || after.missingArea + after.spillArea > std::max(objective.areaBudget,
                        before.missingArea + before.spillArea) + kScoreEpsilon
                    || std::abs(after.metrics.holes - objective.targetMetrics.holes)
                        > std::abs(before.metrics.holes - objective.targetMetrics.holes)
                    || objective.boundary->energy(after.metrics) > energyLimit
                    || after.metrics.maximumExcessTurn > turnLimit + kScoreEpsilon) {
                    continue;
                }
                *pieces = std::move(proposed);
                repaired = true;
                if (trial.owner < 0) {
                    ++objective.residualInsertions;
                } else {
                    ++objective.neighborhoodRepairs;
                }
                break;
            }
        }
        if (!repaired) {
            blocked.push_back(gap);
            auto diagnostic = objective.interiorRepairDiagnostics;
            diagnostic.insert(QStringLiteral("center"), QJsonArray{center.x(), center.y()});
            diagnostic.insert(QStringLiteral("gapArea"), gapArea);
            blockedDiagnostics.push_back(diagnostic);
        }
    }
    objective.interiorRepairDiagnostics.insert(QStringLiteral("blocked"), blockedDiagnostics);
}

double contourContinuityCost(const BoundaryMetrics &metrics, const Objective &objective) {
    return metrics.tangentEnergy + 2.0 * metrics.turnEnergy
        + metrics.cornerDefects * objective.cornerAllowance * kSmallSupportDefectScale;
}

double contourPolishCost(const BoundaryMetrics &metrics, const Objective &objective) {
    return contourContinuityCost(metrics, objective) + metrics.tangentEnergy;
}

void compactSmallSupport(QVector<Piece> *pieces, const Objective &objective,
                         const QVector<catalog::Primitive> &primitives, int evaluationLimit,
                         const std::function<bool()> &cancelled, double maximumSupportArea = kSmallSupportArea,
                         double maximumPadding = kInteriorRepairPadding.back(), bool strictQuality = false) {
    const auto baseline = reductionStateFor(support(*pieces), objective);
    auto current = baseline;
    QVector<std::pair<double, int>> order;
    QVector<Polygons> supports;
    const bool insideEnvelope = catalog::subtract(baseline.coverage, objective.outer).isEmpty();
    const double baselineEnergy = objective.boundary->energy(baseline.metrics);
    const double energyLimit = baselineEnergy > objective.qualityLimit
        ? baselineEnergy + objective.qualityLimit * kInteriorRepairEnergySlack : objective.qualityLimit;
    const double maximumArea = maximumSupportArea * std::pow(objective.cornerAllowance * 2.0, 2.0);

    for (const auto &piece : *pieces)
        supports.push_back(piece.polygons);
    objective.ownership.synchronize(supports);
    for (int index = 0; index < pieces->size(); ++index) {
        const double area = catalog::area(objective.ownership.exclusive({index}));
        if (area < maximumArea)
            order.push_back({area, index});
    }
    std::sort(order.begin(), order.end());
    for (int attempt = 0; attempt < std::min(kSmallSupportTrials, int(order.size())) && pieces->size() > 1
        && objective.evaluations < evaluationLimit && !stopped(cancelled); ++attempt) {
        const int selected = order[attempt].second;
        const auto &before = current;
        const auto others = support(*pieces, {selected});
        const auto required = catalog::subtract(catalog::intersect(before.coverage, objective.inner), others);
        const auto privateSupport = required.isEmpty()
            ? catalog::subtract((*pieces)[selected].polygons, others) : required;
        QVector<std::pair<double, int>> neighbors;
        QPolygonF anchors;
        std::optional<ReductionState> acceptedState;
        QVector<Piece> acceptedPieces;
        for (const auto &polygon : privateSupport)
            anchors += polygon;
        const auto gap = catalog::convexHull(anchors);
        const QPointF center = gap.isEmpty() ? (*pieces)[selected].bounds.center() : gap.boundingRect().center();
        for (int index = 0; index < pieces->size(); ++index)
            if (index != selected)
                neighbors.push_back({boundaryDistanceSquared((*pieces)[index].polygons, center), index});
        const int count = std::min(kInteriorAxisNeighbors, int(neighbors.size()));
        std::partial_sort(neighbors.begin(), neighbors.begin() + count, neighbors.end());
        const auto accept = [&](const QVector<Piece> &trial, const Piece *addition = nullptr) {
            if (stopped(cancelled) || objective.evaluations >= evaluationLimit)
                return false;
            ++objective.evaluations;
            if (insideEnvelope && addition && !catalog::subtract(addition->polygons, objective.outer).isEmpty())
                return false;
            const auto coverage = support(trial);
            const bool outsideEnvelope = !insideEnvelope && !catalog::subtract(coverage, objective.outer).isEmpty();
            if (outsideEnvelope
                || !preservesInterior(coverage, before.coverage, objective))
                return false;
            auto after = reductionStateFor(coverage, objective);

            const bool allowed = catalog::subtract(after.deepMissing, before.deepMissing).isEmpty()
                && after.missingArea + after.spillArea <= std::max(objective.areaBudget,
                    before.missingArea + before.spillArea) + kScoreEpsilon
                && objective.boundary->energy(after.metrics) <= (strictQuality ? baselineEnergy : energyLimit) + kScoreEpsilon
                && (!strictQuality || after.metrics.tangentEnergy + 2.0 * after.metrics.turnEnergy
                    <= before.metrics.tangentEnergy + 2.0 * before.metrics.turnEnergy + kScoreEpsilon)
                && after.metrics.maximumCornerDistance <= std::max(objective.cornerAllowance,
                    baseline.metrics.maximumCornerDistance) + kScoreEpsilon
                && after.metrics.maximumExcessTurn <= std::max(kMaximumExcessTurn,
                    baseline.metrics.maximumExcessTurn) + kScoreEpsilon
                && std::abs(after.metrics.components - objective.targetMetrics.components)
                    <= std::abs(before.metrics.components - objective.targetMetrics.components)
                && std::abs(after.metrics.holes - objective.targetMetrics.holes)
                    <= std::abs(before.metrics.holes - objective.targetMetrics.holes);
            if (allowed && (!acceptedState
                || contourContinuityCost(after.metrics, objective) < contourContinuityCost(acceptedState->metrics, objective))) {
                acceptedPieces = trial;
                acceptedState = std::move(after);
            }

            return allowed;
        };
        auto proposed = *pieces;
        proposed.removeAt(selected);
        if (required.isEmpty())
            accept(proposed);
        const auto improved = [&] {
            return acceptedState && acceptedState->metrics.cornerDefects <= before.metrics.cornerDefects
                && acceptedState->metrics.tangentEnergy <= before.metrics.tangentEnergy + kScoreEpsilon
                && acceptedState->metrics.turnEnergy <= before.metrics.turnEnergy + kScoreEpsilon;
        };
        for (int neighbor = 0; neighbor < count && !improved() && !gap.isEmpty()
            && objective.evaluations < evaluationLimit; ++neighbor) {
            const int owner = neighbors[neighbor].second;
            const auto &original = (*pieces)[owner];
            for (const auto &candidate : interiorGrowthTrials(original,
                primitiveFor(original.placement.shapeId, primitives), gap, objective,
                evaluationLimit, cancelled, maximumPadding)) {
                proposed = *pieces;
                proposed[owner] = candidate;
                proposed.removeAt(selected);
                accept(proposed, &candidate);
                if (improved()) {
                    break;
                }
            }
        }
        if (acceptedState) {
            *pieces = std::move(acceptedPieces);
            current = std::move(*acceptedState);
            ++objective.smallSupportRemovals;
            for (auto &entry : order)
                if (entry.second > selected)
                    --entry.second;
        }
    }
    supports.clear();
    for (const auto &piece : *pieces)
        supports.push_back(piece.polygons);
    objective.ownership.synchronize(supports);
}

QVector<int> contourPolishOrder(const QVector<Piece> &pieces, const Objective &objective,
                               const ReductionState &state) {
    QVector<BoundaryDefect> defects;
    QVector<double> weights(pieces.size(), 0.0);
    QVector<int> order(pieces.size());
    const double scale = objective.cornerAllowance * 2.0;
    const double radius = scale * 2.0;

    objective.boundary->measure(visibleSupport(state.coverage, objective), state.observed, QRectF(), &defects);
    for (const auto &defect : defects) {
        for (int index = 0; index < pieces.size(); ++index) {
            if (pieces[index].bounds.adjusted(-radius, -radius, radius, radius).contains(defect.point)
                && boundaryDistanceSquared(pieces[index].polygons, defect.point) <= radius * radius)
                weights[index] += defect.energy;
        }
    }
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](int left, int right) {
        return weights[left] > weights[right];
    });
    order.resize(std::min(kContourPolishPlacements, static_cast<int>(order.size())));

    return order;
}

bool restorePolishInterior(QVector<Piece> *pieces, const Objective &objective,
                           const QVector<catalog::Primitive> &primitives,
                           const Polygons &required, int evaluationLimit,
                           const std::function<bool()> &cancelled,
                           double maximumGapArea = kContourPolishGapArea,
                           double maximumPadding = kInteriorRepairPadding.back()) {
    const auto missing = catalog::subtract(required, support(*pieces));
    const double scale = objective.cornerAllowance * 2.0;

    if (catalog::area(missing) > maximumGapArea * scale * scale)
        return false;
    for (const auto &gap : missing) {
        QVector<std::pair<double, int>> neighbors;
        std::optional<Piece> best;
        int bestOwner = -1;
        double bestEnergy = std::numeric_limits<double>::infinity();
        if (catalog::signedArea(gap) <= kScoreEpsilon)
            continue;
        if (stopped(cancelled) || objective.evaluations >= evaluationLimit)
            return false;
        for (int index = 0; index < pieces->size(); ++index)
            neighbors.push_back({boundaryDistanceSquared((*pieces)[index].polygons,
                gap.boundingRect().center()), index});
        std::sort(neighbors.begin(), neighbors.end());
        for (int neighbor = 0; neighbor < std::min(kContourPolishNeighbors, static_cast<int>(neighbors.size())); ++neighbor) {
            const int index = neighbors[neighbor].second;
            const auto &original = (*pieces)[index];
            const auto shape = std::find_if(primitives.cbegin(), primitives.cend(), [&](const auto &primitive) {
                return primitive.shape.shapeId == original.placement.shapeId;
            });
            if (shape == primitives.cend())
                continue;
            const auto others = support(*pieces, {index});
            Context context;
            context.objective = &objective;
            context.others = others;
            for (auto candidate : interiorGrowthTrials(original, shape->shape, gap,
                objective, std::min(evaluationLimit, objective.evaluations + kContourPolishGrowthTrials), cancelled,
                maximumPadding)) {
                if (!catalog::subtract(candidate.polygons, objective.outer).isEmpty())
                    continue;
                const double energy = objective.boundary->energy(additionMetrics(candidate, context));
                if (energy < bestEnergy) {
                    bestEnergy = energy;
                    bestOwner = index;
                    best = std::move(candidate);
                }
            }
        }
        if (!best)
            return false;
        (*pieces)[bestOwner] = std::move(*best);
    }

    return catalog::subtract(required, support(*pieces)).isEmpty();
}

QTransform contourPolishTransform(const Piece &piece, int parameter, double amount) {
    const auto pivot = piece.placement.transform.map(QPointF());
    QTransform rotation;

    if (parameter != 4)
        return movedTransform(piece, parameter, amount);
    rotation.translate(pivot.x(), pivot.y());
    rotation.rotateRadians(amount);
    rotation.translate(-pivot.x(), -pivot.y());

    return piece.placement.transform * rotation;
}

bool contourPolishAllowed(const ReductionState &after, const ReductionState &before,
                         const Objective &objective) {
    return coverageMoveAllowed(after, before, objective)
        && after.missingArea + after.spillArea <= std::max(objective.areaBudget,
            before.missingArea + before.spillArea) + kScoreEpsilon
        && contourContinuityCost(after.metrics, objective)
            <= contourContinuityCost(before.metrics, objective) + kScoreEpsilon
        && after.metrics.maximumExcessTurn <= before.metrics.maximumExcessTurn + kScoreEpsilon
        && std::abs(after.metrics.components - objective.targetMetrics.components)
            <= std::abs(before.metrics.components - objective.targetMetrics.components)
        && std::abs(after.metrics.holes - objective.targetMetrics.holes)
            <= std::abs(before.metrics.holes - objective.targetMetrics.holes)
        && objective.boundary->energy(after.metrics) < objective.boundary->energy(before.metrics) - kScoreEpsilon;
}

struct ClusterFragment {
    Polygons support;
    QRectF bounds;
    int index = 0;
    double area = 0.0;
};

double pointDistanceSquared(const QPointF &first, const QPointF &second) {
    const auto offset = first - second;

    return QPointF::dotProduct(offset, offset);
}

QVector<ClusterFragment> clusterFragments(const QVector<Piece> &pieces, const Objective &objective) {
    QVector<ClusterFragment> fragments;
    const double scaleSquared = std::pow(objective.cornerAllowance * 2.0, 2.0);

    synchronizeOwnership(pieces, objective);
    for (int index = 0; index < pieces.size(); ++index) {
        if (catalog::area(pieces[index].polygons) > kClusterCompactionFootprint * scaleSquared)
            continue;
        auto required = objective.ownership.exclusive({index});
        const double area = catalog::area(required);
        if (area > kScoreEpsilon && area <= kClusterCompactionSupport * scaleSquared) {
            const auto bounds = catalog::painterPath(required).boundingRect();
            fragments.push_back({std::move(required), bounds, index, area});
        }
    }

    return fragments;
}

QVector<QPointF> clusterAnchors(const QVector<ClusterFragment> &fragments, double radius) {
    QVector<QPointF> anchors;
    QVector<std::pair<int, int>> ranked;
    const double radiusSquared = radius * radius;

    for (int index = 0; index < fragments.size(); ++index) {
        int neighbors = 0;
        for (const auto &fragment : fragments)
            neighbors += pointDistanceSquared(fragment.bounds.center(), fragments[index].bounds.center()) <= radiusSquared;
        ranked.push_back({-neighbors, index});
    }
    std::sort(ranked.begin(), ranked.end());
    for (const auto &[neighbors, index] : ranked) {
        const auto center = fragments[index].bounds.center();
        if (neighbors > -2)
            break;
        if (std::any_of(anchors.cbegin(), anchors.cend(), [&](const auto &anchor) {
            return pointDistanceSquared(anchor, center) <= radiusSquared;
        }))
            continue;
        anchors.push_back(center);
        if (anchors.size() == kClusterCompactionAnchors)
            break;
    }

    return anchors;
}

QVector<int> clusterCandidates(const QVector<ReusableCandidate> &pool,
                              const QVector<ClusterFragment> &fragments, const QPointF &anchor,
                              const QVector<catalog::Primitive> &primitives, double radius,
                              const Objective &objective, int evaluationLimit,
                              const std::function<bool()> &cancelled) {
    QSet<int> eligible;
    QHash<int, int> retainedPerShape;
    QVector<std::tuple<int, double, int>> ranked;
    QVector<std::tuple<int, double, int>> screened;
    QVector<int> retained;

    for (const auto &primitive : primitives)
        if (catalog::usesTask(primitive, catalog::ShapeTask::GroupReplacements))
            eligible.insert(primitive.shape.shapeId);
    for (int index = 0; index < pool.size(); ++index) {
        const auto &candidate = pool[index];
        int members = 0;
        if (!eligible.contains(candidate.placement.shapeId) || !candidate.bounds.contains(anchor)
            || std::max(candidate.bounds.width(), candidate.bounds.height()) > radius * 4.0)
            continue;
        for (const auto &fragment : fragments) {
            const auto overlap = fragment.bounds.intersected(candidate.bounds);
            members += overlap.width() * overlap.height()
                >= kClusterCompactionCoverage * fragment.bounds.width() * fragment.bounds.height();
        }
        if (members >= 2)
            ranked.push_back({-members, candidate.bounds.width() * candidate.bounds.height(), index});
    }
    std::sort(ranked.begin(), ranked.end());
    for (int position = 0; position < std::min(kClusterCompactionScreened, static_cast<int>(ranked.size())); ++position) {
        const int index = std::get<2>(ranked[position]);
        int members = 0;
        double covered = 0.0;
        if (stopped(cancelled) || objective.evaluations >= evaluationLimit)
            break;
        ++objective.evaluations;
        for (const auto &fragment : fragments) {
            if (!pool[index].bounds.intersects(fragment.bounds))
                continue;
            const double area = catalog::area(catalog::intersect(fragment.support, pool[index].polygons));
            covered += area;
            members += area >= kClusterCompactionCoverage * fragment.area;
        }
        if (members >= 2)
            screened.push_back({-members, -covered, index});
    }
    std::sort(screened.begin(), screened.end());
    for (const auto &[members, area, index] : screened) {
        const int shapeId = pool[index].placement.shapeId;
        if (retainedPerShape.value(shapeId) >= 2)
            continue;
        ++retainedPerShape[shapeId];
        retained.push_back(index);
        if (retained.size() == kClusterCompactionCandidates)
            break;
    }

    return retained;
}

QVector<ClusterFragment> alignedClusterFragments(const QVector<ClusterFragment> &fragments, double radius) {
    QVector<ClusterFragment> best;
    double bestDistance = std::numeric_limits<double>::infinity();

    for (int first = 0; first < fragments.size(); ++first) {
        for (int second = first + 1; second < fragments.size(); ++second) {
            const auto origin = fragments[first].bounds.center();
            const auto direction = fragments[second].bounds.center() - origin;
            QVector<ClusterFragment> aligned;
            const double length = std::hypot(direction.x(), direction.y());
            double totalDistance = 0.0;
            if (length < radius * 0.5)
                continue;
            for (const auto &fragment : fragments) {
                const auto offset = fragment.bounds.center() - origin;
                const double distance = std::abs(offset.x() * direction.y() - offset.y() * direction.x()) / length;
                if (distance <= radius * 0.25) {
                    aligned.push_back(fragment);
                    totalDistance += distance;
                }
            }
            if (aligned.size() > best.size() || (aligned.size() == best.size() && totalDistance < bestDistance)) {
                best = std::move(aligned);
                bestDistance = totalDistance;
            }
        }
    }

    return best.size() >= 3 ? best : fragments;
}

std::optional<Piece> fittedClusterCandidate(const PenPrimitive &shape, const QTransform &frame,
                                            const catalog::PointContainment &envelope,
                                            const Objective &objective, int evaluationLimit,
                                            const std::function<bool()> &cancelled) {
    const auto source = momentFrame(shape.contours).inverted();
    std::optional<Piece> best;
    double minimum = 0.0;
    double maximum = 1.0;

    for (int step = 0; step < kInteriorGrowthBisections && !stopped(cancelled)
        && objective.evaluations < evaluationLimit; ++step) {
        QTransform contraction;
        bool inside = true;
        const double factor = step == 0 ? kClusterMinimumThickness : (minimum + maximum) * 0.5;
        contraction.scale(kClusterLongitudinalScale, factor);
        const auto transform = source * contraction * frame;
        ++objective.evaluations;
        for (const auto &polygon : shape.contours) {
            for (const auto &point : polygon) {
                if (!envelope.contains(transform.map(point))) {
                    inside = false;
                    break;
                }
            }
            if (!inside)
                break;
        }
        if (inside) {
            auto piece = makePiece(shape, transform);
            if (catalog::subtract(piece.polygons, objective.outer).isEmpty()) {
                best = std::move(piece);
                minimum = factor;
                continue;
            }
        }
        if (step == 0)
            break;
        maximum = factor;
    }

    return best;
}

QVector<ReusableCandidate> fittedClusterCandidates(const QVector<ClusterFragment> &fragments,
                                                  const QVector<catalog::Primitive> &primitives,
                                                  const Objective &objective, int evaluationLimit,
                                                  const std::function<bool()> &cancelled) {
    const auto footprint = [&] {
        Polygons support;
        for (const auto &fragment : fragments)
            support += fragment.support;

        return catalog::unite(support);
    }();
    const auto moments = momentFrame(footprint);
    const catalog::PointContainment envelope(objective.outer);
    const auto points = [&] {
        QPolygonF points;
        for (const auto &polygon : footprint)
            points += polygon;

        return points;
    }();
    QTransform frame;
    QTransform rotation;
    QPointF center;
    QVector<ReusableCandidate> candidates;
    const double horizontal = moments.m11();
    const double shear = moments.m12();
    const double vertical = moments.m22();
    const double variance = horizontal * horizontal + shear * shear + vertical * vertical;
    const double difference = horizontal * horizontal - shear * shear - vertical * vertical;
    const double discriminant = std::hypot(difference, 2.0 * horizontal * shear);
    const double angle = 0.5 * std::atan2(2.0 * horizontal * shear, difference);

    rotation.rotateRadians(angle);
    center = rotation.map(rotation.inverted().map(points).boundingRect().center());
    frame.translate(center.x(), center.y());
    frame.rotateRadians(angle);
    frame.scale(std::sqrt(std::max(catalog::kMinimumDeterminant, (variance + discriminant) * 0.5)),
        std::sqrt(std::max(catalog::kMinimumDeterminant, (variance - discriminant) * 0.5)));
    for (const auto &primitive : primitives) {
        if (stopped(cancelled) || objective.evaluations >= evaluationLimit)
            break;
        if (!catalog::usesTask(primitive, catalog::ShapeTask::GroupReplacements)
            || !catalog::usesTask(primitive, catalog::ShapeTask::Curves))
            continue;
        const auto piece = fittedClusterCandidate(primitive.shape, frame, envelope, objective, evaluationLimit, cancelled);
        if (piece)
            candidates.push_back({piece->placement, piece->polygons, piece->bounds});
    }

    return candidates;
}

void compactClusters(QVector<Piece> *pieces, const Objective &objective,
                     const QVector<catalog::Primitive> &primitives, int evaluationLimit,
                     const std::function<bool()> &cancelled) {
    QJsonArray selected;
    QJsonArray attempts;
    QJsonArray clusters;
    auto current = reductionStateFor(support(*pieces), objective);
    const auto required = catalog::intersect(objective.inner, current.coverage);
    const auto anchors = clusterAnchors(clusterFragments(*pieces, objective),
        kClusterCompactionRadius * objective.cornerAllowance * 2.0);
    const int initialEvaluations = objective.evaluations;
    const int initialCount = pieces->size();
    const double radius = kClusterCompactionRadius * objective.cornerAllowance * 2.0;

    if (!objective.replacementCandidates)
        return;
    for (const auto &anchor : anchors) {
        QVector<ClusterFragment> nearby;
        QVector<Piece> best;
        auto bestState = current;
        int bestShapeId = 0;
        if (stopped(cancelled) || objective.evaluations >= evaluationLimit)
            break;
        for (auto fragment : clusterFragments(*pieces, objective))
            if (pointDistanceSquared(fragment.bounds.center(), anchor) <= radius * radius)
                nearby.push_back(std::move(fragment));
        if (nearby.size() > kClusterCompactionScreened) {
            std::stable_sort(nearby.begin(), nearby.end(), [&](const auto &first, const auto &second) {
                return pointDistanceSquared(first.bounds.center(), anchor) < pointDistanceSquared(second.bounds.center(), anchor);
            });
            nearby.resize(kClusterCompactionScreened);
        }
        nearby = alignedClusterFragments(nearby, radius);
        auto pool = *objective.replacementCandidates;
        const auto fitted = fittedClusterCandidates(nearby, primitives, objective,
            std::min(evaluationLimit, objective.evaluations + kClusterCompactionFitTrials), cancelled);
        QJsonArray fragments;
        for (const auto &fragment : nearby)
            fragments.push_back(QJsonObject{{QStringLiteral("index"), fragment.index},
                {QStringLiteral("area"), fragment.area},
                {QStringLiteral("center"), QJsonArray{fragment.bounds.center().x(), fragment.bounds.center().y()}}});
        clusters.push_back(QJsonObject{{QStringLiteral("fitted"), fitted.size()},
            {QStringLiteral("fragments"), fragments}});
        pool += fitted;
        for (int index : clusterCandidates(pool, nearby, anchor, primitives, radius,
            objective, evaluationLimit, cancelled)) {
            QVector<int> members;
            QVector<Piece> trial;
            const auto &candidate = pool[index];
            if (stopped(cancelled) || objective.evaluations >= evaluationLimit)
                break;
            ++objective.evaluations;
            for (const auto &fragment : nearby)
                if (catalog::area(catalog::intersect(fragment.support, candidate.polygons))
                    >= fragment.area * kClusterCompactionCoverage)
                    members.push_back(fragment.index);
            QJsonObject attempt{{QStringLiteral("shapeId"), candidate.placement.shapeId},
                {QStringLiteral("members"), members.size()},
                {QStringLiteral("anchor"), QJsonArray{anchor.x(), anchor.y()}}};
            if (members.size() < 2 || members.size() > kClusterCompactionMembers) {
                attempt.insert(QStringLiteral("rejection"), QStringLiteral("members"));
                attempts.push_back(attempt);
                continue;
            }
            for (int owner = 0; owner < pieces->size(); ++owner)
                if (!members.contains(owner))
                    trial.push_back((*pieces)[owner]);
            trial.push_back(makePiece(primitiveFor(candidate.placement.shapeId, primitives), candidate.placement.transform));
            if (!catalog::subtract(trial.back().polygons, objective.outer).isEmpty()) {
                attempt.insert(QStringLiteral("rejection"), QStringLiteral("envelope"));
                attempts.push_back(attempt);
                continue;
            }
            attempt.insert(QStringLiteral("gapArea"), catalog::area(catalog::subtract(required, support(trial))));
            if (!restorePolishInterior(&trial, objective, primitives, required,
                std::min(evaluationLimit, objective.evaluations + kClusterCompactionGrowthTrials), cancelled,
                kClusterCompactionGapArea, kClusterCompactionPadding)) {
                attempt.insert(QStringLiteral("rejection"), QStringLiteral("interior growth"));
                attempts.push_back(attempt);
                continue;
            }
            const auto after = reductionStateFor(support(trial), objective);
            const bool allowed = coverageMoveAllowed(after, current, objective)
                && after.missingArea + after.spillArea <= std::max(objective.areaBudget,
                    current.missingArea + current.spillArea) + kScoreEpsilon
                && after.metrics.tangentEnergy + 2.0 * after.metrics.turnEnergy
                    <= current.metrics.tangentEnergy + 2.0 * current.metrics.turnEnergy + kScoreEpsilon
                && after.metrics.maximumExcessTurn <= current.metrics.maximumExcessTurn + kScoreEpsilon
                && after.metrics.holes == current.metrics.holes
                && objective.boundary->energy(after.metrics) <= objective.boundary->energy(current.metrics) + kScoreEpsilon;
            attempt.insert(QStringLiteral("allowed"), allowed);
            attempt.insert(QStringLiteral("energy"), objective.boundary->energy(after.metrics));
            attempts.push_back(attempt);
            if (allowed && (best.isEmpty() || trial.size() < best.size()
                || (trial.size() == best.size() && contourPolishCost(after.metrics, objective)
                    < contourPolishCost(bestState.metrics, objective)))) {
                best = std::move(trial);
                bestState = after;
                bestShapeId = candidate.placement.shapeId;
            }
        }
        if (!best.isEmpty()) {
            selected.push_back(QJsonObject{{QStringLiteral("shapeId"), bestShapeId},
                {QStringLiteral("removed"), pieces->size() - best.size()}});
            *pieces = std::move(best);
            current = std::move(bestState);
        }
    }
    objective.clusterCompactionDiagnostics = QJsonObject{
        {QStringLiteral("anchors"), anchors.size()},
        {QStringLiteral("evaluations"), objective.evaluations - initialEvaluations},
        {QStringLiteral("removals"), initialCount - pieces->size()},
        {QStringLiteral("selected"), selected}, {QStringLiteral("attempts"), attempts},
        {QStringLiteral("clusters"), clusters}};
}

constexpr double kFeasibilityWeight = 32.0;
constexpr double kBoundaryRepairEnergyWeight = 0.1;
constexpr int kBoundaryRepairLevels = 4;
constexpr int kBoundaryRepairMoves = 2;
constexpr int kBoundaryRepairChunk = 1000;
constexpr int kBoundaryRepairTimingBatch = 16;
constexpr int kEarlyBoundaryRepairPieces = 8;
constexpr double kNearBoundaryAreaRatio = 2;

bool boundaryNeedsRepair(const ReductionState &state, const Objective &objective) {
    return !acceptableBoundary(state.metrics, objective);
}

double feasibilityCost(const ReductionState &state, const Objective &objective) {
    const auto excess = [](double value, double limit) {
        const double ratio = std::max(0.0, value / limit - 1.0);

        return ratio * ratio;
    };
    const auto &metrics = state.metrics;
    const double scaleArea = objective.cornerAllowance * objective.cornerAllowance;
    const double violations = excess(state.missingArea + state.spillArea, objective.areaBudget)
        + excess(objective.boundary->energy(metrics), objective.qualityLimit)
        + excess(metrics.maximumExcessTurn, kMaximumExcessTurn)
        + excess(metrics.maximumCornerAngleError, kMaximumExcessTurn)
        + metrics.unmatchedCorners
        + excess(metrics.maximumCornerDistance, objective.cornerAllowance)
        + excess(metrics.cornerDefects, objective.defectLimit)
        + std::abs(metrics.components - objective.targetMetrics.components)
        + std::abs(metrics.holes - objective.targetMetrics.holes)
        + catalog::area(state.deepMissing) / scaleArea
        + catalog::area(catalog::subtract(state.coverage, objective.outer)) / scaleArea;

    return kFeasibilityWeight * violations
        + kBoundaryRepairEnergyWeight * objective.boundary->energy(metrics) / objective.qualityLimit
        + (state.missingArea + state.spillArea) / objective.areaBudget;
}

QTransform cornerCorrectionTransform(const Piece &piece, const QVector<double> &parameters, double factor) {
    const auto center = piece.bounds.center();
    const double extent = std::max(piece.bounds.width(), piece.bounds.height());
    const double horizontal = parameters[2] * factor / extent;
    const double horizontalShear = parameters[3] * factor / extent;
    const double verticalShear = parameters[4] * factor / extent;
    const double vertical = parameters[5] * factor / extent;
    const QTransform correction(1 + horizontal, verticalShear, horizontalShear, 1 + vertical,
        parameters[0] * factor - horizontal * center.x() - horizontalShear * center.y(),
        parameters[1] * factor - verticalShear * center.x() - vertical * center.y());

    return piece.placement.transform * correction;
}

QVector<double> solveCornerSystem(QVector<QVector<double>> matrix) {
    constexpr double kPivotTolerance = 1e-12;
    const int size = matrix.size();
    for (int column = 0; column < size; ++column) {
        int pivot = column;
        for (int row = column + 1; row < size; ++row)
            if (std::abs(matrix[row][column]) > std::abs(matrix[pivot][column]))
                pivot = row;
        if (std::abs(matrix[pivot][column]) < kPivotTolerance)
            return {};
        std::swap(matrix[pivot], matrix[column]);
        const double divisor = matrix[column][column];
        for (int index = column; index <= size; ++index)
            matrix[column][index] /= divisor;
        for (int row = 0; row < size; ++row) {
            if (row == column)
                continue;
            const double factor = matrix[row][column];
            for (int index = column; index <= size; ++index)
                matrix[row][index] -= matrix[column][index] * factor;
        }
    }
    QVector<double> result;
    for (const auto &row : matrix)
        result.push_back(row[size]);

    return result;
}

void correctJointCorners(QVector<Piece> *pieces, const Objective &objective,
    const QVector<catalog::Primitive> &primitives, const std::function<bool()> &cancelled) {
    constexpr int kMaximumPieces = 8;
    constexpr int kMaximumCorners = 16;
    constexpr int kMaximumTrials = 256;
    constexpr int kIterations = 4;
    constexpr int kParameters = 6;
    constexpr double kDifferenceFraction = 0.125;
    constexpr double kDamping = 0.001;
    constexpr double kTrustFraction = 4;
    if (pieces->size() < 2 || pieces->size() > kMaximumPieces)
        return;
    auto current = reductionStateFor(support(*pieces), objective);
    const int corners = current.metrics.cornerOffsets.size();
    const auto needsCorrection = [&](const BoundaryMetrics &metrics) {
        return metrics.maximumCornerDistance > objective.cornerAllowance
            || (metrics.cornerEnergy > kScoreEpsilon && objective.boundary->energy(metrics) > objective.qualityLimit);
    };
    if (corners == 0 || corners > kMaximumCorners || current.metrics.unmatchedCorners
        || !needsCorrection(current.metrics))
        return;
    const int limit = std::min(objective.evaluationLimit, objective.evaluations + kMaximumTrials);
    const double step = objective.cornerAllowance * kDifferenceFraction;
    const auto finished = [&] { return stopped(cancelled) || objective.evaluations >= limit; };
    const auto evaluate = [&](const QVector<Piece> &trial) {
        ++objective.evaluations;
        if (objective.workProgress && objective.evaluations % kWorkReportInterval == 0)
            objective.workProgress(objective.evaluations);

        return reductionStateFor(support(trial), objective);
    };
    const auto residuals = [&](const BoundaryMetrics &metrics) {
        QVector<double> result;
        for (const auto &offset : metrics.cornerOffsets) {
            result.push_back(offset.x());
            result.push_back(offset.y());
        }

        return result;
    };
    for (int iteration = 0; iteration < kIterations && !finished(); ++iteration) {
        const auto residual = residuals(current.metrics);
        const int dimensions = residual.size();
        QVector<QVector<double>> columns;
        for (int piece = 0; piece < pieces->size() && !finished(); ++piece) {
            for (int parameter = 0; parameter < kParameters && !finished(); ++parameter) {
                auto trial = *pieces;
                QVector<double> displacement(kParameters, 0);
                displacement[parameter] = step;
                trial[piece] = makePiece(primitiveFor(trial[piece].placement.shapeId, primitives),
                    cornerCorrectionTransform(trial[piece], displacement, 1));
                const auto after = evaluate(trial);
                QVector<double> column(dimensions, 0);
                if (!after.metrics.unmatchedCorners && after.metrics.cornerOffsets.size() == corners) {
                    const auto changed = residuals(after.metrics);
                    for (int index = 0; index < dimensions; ++index)
                        column[index] = (changed[index] - residual[index]) / step;
                }
                columns.push_back(column);
            }
        }
        if (finished() || columns.size() != pieces->size() * kParameters)
            break;
        QVector<QVector<double>> system(dimensions, QVector<double>(dimensions + 1, 0));
        for (int row = 0; row < dimensions; ++row) {
            for (int column = 0; column < dimensions; ++column)
                for (const auto &derivative : columns)
                    system[row][column] += derivative[row] * derivative[column];
            system[row][row] += kDamping;
            system[row][dimensions] = -residual[row];
        }
        const auto solution = solveCornerSystem(system);
        if (solution.isEmpty())
            break;
        QVector<QVector<double>> parameters(pieces->size(), QVector<double>(kParameters, 0));
        double maximum = 0;
        for (int index = 0; index < columns.size(); ++index) {
            const double value = std::inner_product(columns[index].begin(), columns[index].end(), solution.begin(), 0.0);
            parameters[index / kParameters][index % kParameters] = value;
            maximum = std::max(maximum, std::abs(value));
        }
        const double trust = std::max(objective.cornerAllowance * kTrustFraction, current.metrics.maximumCornerDistance);
        const double scale = maximum > trust ? trust / maximum : 1;
        const double baseline = feasibilityCost(current, objective);
        bool accepted = false;
        for (double fraction : {1.0, 0.5, 0.25, 0.125}) {
            if (finished())
                break;
            auto trial = *pieces;
            for (int index = 0; index < pieces->size(); ++index)
                trial[index] = makePiece(primitiveFor(trial[index].placement.shapeId, primitives),
                    cornerCorrectionTransform((*pieces)[index], parameters[index], fraction * scale));
            auto after = evaluate(trial);
            if (after.metrics.unmatchedCorners || feasibilityCost(after, objective) >= baseline - kScoreEpsilon
                || !preservesCoverage(after, current, objective.targetMetrics, objective.cornerAllowance)
                || after.missingArea + after.spillArea > std::max(objective.areaBudget,
                    current.missingArea + current.spillArea) + kScoreEpsilon
                || !preservesInterior(after.coverage, current.coverage, objective)
                || catalog::area(catalog::subtract(after.coverage, objective.outer))
                    > catalog::area(catalog::subtract(current.coverage, objective.outer)) + kScoreEpsilon)
                continue;
            *pieces = std::move(trial);
            current = std::move(after);
            ++objective.jointCornerCorrections;
            accepted = true;
            break;
        }
        if (!accepted || !needsCorrection(current.metrics))
            break;
    }
}

void repairBoundaryDefects(QVector<Piece> *pieces, const Objective &objective,
    const QVector<catalog::Primitive> &primitives, const std::function<bool()> &cancelled,
    bool automaticTiming, int round) {
    correctJointCorners(pieces, objective, primitives, cancelled);
    WorkTiming timing(automaticTiming, kBoundaryRepairTimingBatch);
    const int start = objective.evaluations;
    const int ceiling = objective.evaluationLimit - start;
    bool deadlineReached = false;
    const auto recordTiming = qScopeGuard([&] {
        objective.boundaryRepairTimings.push_back(QJsonObject{
            {QStringLiteral("evaluations"), objective.evaluations - start},
            {QStringLiteral("elapsedMilliseconds"), timing.elapsedMilliseconds()},
            {QStringLiteral("timeBudgetMilliseconds"), timing.budgetMilliseconds()},
            {QStringLiteral("deadlineReached"), deadlineReached}});
    });
    const auto finished = [&] {
        timing.observe(objective.evaluations - start, ceiling);
        deadlineReached = timing.deadlineReached();

        return stopped(cancelled) || objective.evaluations >= objective.evaluationLimit
            || deadlineReached;
    };
    auto current = reductionStateFor(support(*pieces), objective);
    auto order = contourPolishOrder(*pieces, objective, current);
    const auto cornerWeights = refitWeights(*pieces, objective);
    std::stable_sort(order.begin(), order.end(), [&](int left, int right) {
        return cornerWeights[left] > cornerWeights[right];
    });
    if (!order.isEmpty())
        std::rotate(order.begin(), order.begin() + round % order.size(), order.end());
    double best = feasibilityCost(current, objective);
    for (int index : order) {
        if (finished() || acceptable(current, objective))
            break;
        const auto context = contextFor(*pieces, {index}, objective);
        const auto &shape = primitiveFor((*pieces)[index].placement.shapeId, primitives);
        for (int level = 0; level < kBoundaryRepairLevels; ++level) {
            for (int move = 0; move < kBoundaryRepairMoves; ++move) {
                bool changed = false;
                for (int parameter = 0; parameter < 6; ++parameter) {
                    for (double sign : {-1.0, 1.0}) {
                        if (finished())
                            return;
                        const auto original = (*pieces)[index];
                        const double extent = std::max(original.bounds.width(), original.bounds.height());
                        const double step = std::ldexp(std::min(objective.inwardAllowance * 2.0,
                            extent * kInitialStepFraction), -level);
                        const double amount = sign * (parameter < 2 ? step
                            : parameter == 4 ? std::ldexp(kContourPolishAngle, -level) : step / extent);
                        const auto candidate = makePiece(shape, contourPolishTransform(original, parameter, amount));
                        ++objective.evaluations;
                        if (objective.workProgress && objective.evaluations % kWorkReportInterval == 0)
                            objective.workProgress(objective.evaluations);
                        const auto after = reductionStateFor(completeCoverage(context, candidate.polygons), objective);
                        const double cost = feasibilityCost(after, objective);
                        if (cost >= best - kScoreEpsilon
                            || !preservesInterior(after.coverage, current.coverage, objective)
                            || !preservesCoverage(after, current, objective.targetMetrics, objective.cornerAllowance)
                            || after.missingArea + after.spillArea > std::max(objective.areaBudget,
                                current.missingArea + current.spillArea) + kScoreEpsilon
                            || catalog::area(catalog::subtract(after.coverage, objective.outer))
                                > catalog::area(catalog::subtract(current.coverage, objective.outer)) + kScoreEpsilon)
                            continue;
                        (*pieces)[index] = candidate;
                        current = after;
                        best = cost;
                        changed = true;
                        if (acceptable(current, objective))
                            return;
                    }
                }
                if (!changed)
                    break;
            }
        }
    }
}

void polishContour(QVector<Piece> *pieces, const Objective &objective,
                   const QVector<catalog::Primitive> &primitives, int evaluationLimit,
                   const std::function<bool()> &cancelled) {
    QJsonArray selected;
    auto current = reductionStateFor(support(*pieces), objective);
    const auto required = catalog::intersect(objective.inner, current.coverage);
    const auto order = contourPolishOrder(*pieces, objective, current);
    const int initialEvaluations = objective.evaluations;
    int commits = 0;
    const double initialEnergy = objective.boundary->energy(current.metrics);
    const double scale = objective.cornerAllowance * 2.0;

    for (int index : order) {
        selected.push_back(index);
        const auto shape = std::find_if(primitives.cbegin(), primitives.cend(), [&](const auto &primitive) {
            return primitive.shape.shapeId == (*pieces)[index].placement.shapeId;
        });
        if (shape == primitives.cend())
            continue;
        const int placementLimit = std::min(evaluationLimit, objective.evaluations + kContourPolishPlacementTrials);
        for (int level = 0; level < kContourPolishLevels && !stopped(cancelled)
            && objective.evaluations < placementLimit; ++level) {
            const auto original = (*pieces)[index];
            const auto context = localContextFor(*pieces, {index}, objective, kContourPolishAngle * 2.0);
            QVector<Piece> best;
            auto bestState = current;
            const double localEnergy = objective.boundary->energy(additionMetrics(original, context));
            for (int parameter : {4, 0, 1}) {
                for (double sign : {-1.0, 1.0}) {
                    if (stopped(cancelled) || objective.evaluations >= placementLimit)
                        break;
                    Piece candidate;
                    const double amount = std::ldexp(parameter == 4 ? kContourPolishAngle : scale, -level) * sign;

                    candidate = makePiece(shape->shape, contourPolishTransform(original, parameter, amount));
                    ++objective.evaluations;
                    if (!catalog::subtract(candidate.polygons, objective.outer).isEmpty()
                        || objective.boundary->energy(additionMetrics(candidate, context)) >= localEnergy - kScoreEpsilon)
                        continue;
                    auto trial = *pieces;
                    trial[index] = std::move(candidate);
                    if (!restorePolishInterior(&trial, objective, primitives, required, placementLimit, cancelled))
                        continue;
                    const auto after = reductionStateFor(support(trial), objective);
                    if (contourPolishAllowed(after, current, objective)
                        && contourPolishCost(after.metrics, objective) < contourPolishCost(bestState.metrics, objective) - kScoreEpsilon) {
                        best = std::move(trial);
                        bestState = after;
                    }
                }
            }
            if (!best.isEmpty()) {
                *pieces = std::move(best);
                current = std::move(bestState);
                ++commits;
            }
        }
    }
    objective.contourPolishDiagnostics = QJsonObject{
        {QStringLiteral("placements"), order.size()},
        {QStringLiteral("selected"), selected},
        {QStringLiteral("evaluations"), objective.evaluations - initialEvaluations},
        {QStringLiteral("commits"), commits},
        {QStringLiteral("energyBefore"), initialEnergy},
        {QStringLiteral("energyAfter"), objective.boundary->energy(current.metrics)}};
}

void repairResiduals(QVector<Piece> *pieces, const Objective &objective,
                     const QVector<catalog::Primitive> &primitives,
                     const QVector<catalog::Primitive> &dictionary, int shapeBudget,
                     int evaluationLimit, const std::function<bool()> &cancelled) {
    const auto repairPrimitives = catalog::primitivesForTask(primitives, catalog::ShapeTask::ResidualRepair);
    const auto stopRepair = [&] {
        return stopped(cancelled) || objective.evaluations >= evaluationLimit;
    };
    const auto connectorEvent = [&](const QString &reason) {
        objective.connectorDiagnostics[reason] = objective.connectorDiagnostics.value(reason).toInt() + 1;
    };
    while (!stopRepair()) {
        const auto before = reductionStateFor(support(*pieces), objective);
        const auto residual = repairResidual(before, objective.target, objective.inner, objective.targetMetrics);
        auto components = residual;
        std::stable_sort(components.begin(), components.end(), [](const auto &first, const auto &second) {
            return catalog::signedArea(first) > catalog::signedArea(second);
        });
        bool inserted = false;
        for (const auto &outline : components) {
            if (catalog::signedArea(outline) <= kScoreEpsilon || stopRepair()) {
                continue;
            }
            auto component = catalog::intersect({outline}, residual);
            const auto center = residualCenter(component, stopRepair);
            if (!center) {
                continue;
            }
            const int componentLimit = objective.evaluations
                + std::min(kResidualTrialsPerComponent, evaluationLimit - objective.evaluations);
            QVector<std::pair<double, int>> neighbors;
            for (int index = 0; index < pieces->size(); ++index) {
                neighbors.push_back({boundaryDistanceSquared((*pieces)[index].polygons, *center), index});
            }
            std::sort(neighbors.begin(), neighbors.end());
            if (!neighbors.isEmpty()) {
                const double scale = objective.cornerAllowance * 2.0;
                const double radius = std::clamp(std::sqrt((*pieces)[neighbors.front().second].placement.area) * 0.25,
                    scale * 8.0, scale * 64.0);
                const auto bounds = catalog::painterPath(component).boundingRect().adjusted(-radius, -radius, radius, radius);
                const auto clustered = catalog::intersect(residual, {QPolygonF(bounds)});
                if (catalog::area(clustered) > catalog::area(component) + kScoreEpsilon) {
                    component = clustered;
                    ++objective.repairClusters;
                }
            }
            const int jointLimit = objective.evaluations + (componentLimit - objective.evaluations) / 3;
            if (repairJointNeighborhood(pieces, neighbors, component, *center, before,
                    objective, dictionary, jointLimit, stopRepair)) {
                inserted = true;
                break;
            }
            const auto gapBounds = catalog::painterPath(component).boundingRect();
            const double clearance = std::sqrt(boundaryDistanceSquared(objective.target, *center));
            const double side = std::sqrt(2.0) * clearance * 0.99;
            const double padding = objective.inwardAllowance * 2.0;
            const QRectF localBounds = gapBounds.adjusted(-padding, -padding, padding, padding);
            const QRectF safeBounds(*center - QPointF(side, side) * 0.5, QSizeF(side, side));
            const BoundaryModel currentBoundary(catalog::intersect(
                visibleSupport(before.coverage, objective), objective.visibleTarget), objective.inwardAllowance);
            const QPointF connection = currentBoundary.reference(*center).point;
            const QPointF delta = connection - *center;
            const double bridgeAngle = std::atan2(delta.y(), delta.x());
            const QPointF tangent(std::cos(bridgeAngle), std::sin(bridgeAngle));
            const QPointF normal(-tangent.y(), tangent.x());
            const double bridgeRadius = std::max(catalog::kVerificationClearance * 4.0,
                std::min(padding, clearance * 0.5));
            const QPointF start = *center - tangent * padding;
            const QPointF end = connection + tangent * padding;
            const std::array<QPolygonF, 3> frames{
                QPolygonF({localBounds.topLeft(), localBounds.topRight(), localBounds.bottomRight(), localBounds.bottomLeft()}),
                QPolygonF({safeBounds.topLeft(), safeBounds.topRight(), safeBounds.bottomRight(), safeBounds.bottomLeft()}),
                QPolygonF({start - normal * bridgeRadius, end - normal * bridgeRadius,
                    end + normal * bridgeRadius, start + normal * bridgeRadius})};
            const double componentArea = catalog::area(component);
            QVector<Piece> best;
            Polygons replacementOthers;
            QVector<int> bestReplacements;
            bool bestConnector = false;
            std::optional<Piece> connector;
            const auto square = std::find_if(primitives.cbegin(), primitives.cend(), [](const auto &primitive) {
                return primitive.shape.shapeId == 101
                    && catalog::usesTask(primitive, catalog::ShapeTask::ResidualRepair);
            });
            if (square != primitives.cend() && pieces->size() < shapeBudget) {
                for (double width : {1.0, 0.5, 0.125}) {
                    if (stopRepair() || objective.evaluations >= componentLimit) {
                        break;
                    }
                    ++objective.evaluations;
                    connectorEvent(QStringLiteral("attempts"));
                    QTransform narrowing;
                    narrowing.translate((start.x() + end.x()) * 0.5, (start.y() + end.y()) * 0.5);
                    narrowing.rotateRadians(bridgeAngle);
                    narrowing.scale(1.0, width);
                    narrowing.rotateRadians(-bridgeAngle);
                    narrowing.translate(-(start.x() + end.x()) * 0.5, -(start.y() + end.y()) * 0.5);
                    auto bridge = makePiece(square->shape, boundsTransform(square->shape, frames[2], bridgeAngle, false) * narrowing);
                    if (!catalog::subtract(bridge.polygons, objective.outer).isEmpty()) {
                        connectorEvent(QStringLiteral("outer envelope"));
                    } else if (catalog::intersect(bridge.polygons, before.coverage).isEmpty()) {
                        connectorEvent(QStringLiteral("no support overlap"));
                    } else {
                        connector = std::move(bridge);
                        connectorEvent(QStringLiteral("legal"));
                        break;
                    }
                }
            } else {
                connectorEvent(square == primitives.cend() ? QStringLiteral("square unavailable") : QStringLiteral("shape limit"));
            }
            double bestGain = kScoreEpsilon;
            double bestScore = 0.0;
            double bestMissingGain = 0.0;
            bool bestConnected = false;
            const auto consider = [&](const PenPrimitive &shape, const QTransform &transform, const QVector<int> &replacements = {}) {
                if (stopRepair() || objective.evaluations >= componentLimit) {
                    return;
                }
                if (pieces->size() + 1 - replacements.size() > shapeBudget) {
                    return;
                }
                ++objective.evaluations;
                if (objective.workProgress && objective.evaluations % kWorkReportInterval == 0) {
                    objective.workProgress(objective.evaluations);
                }
                auto piece = makePiece(shape, transform);
                if (!catalog::subtract(piece.polygons, objective.outer).isEmpty()) {
                    return;
                }
                QVector<Piece> proposal{piece};
                auto proposed = piece.polygons;
                const auto &unchanged = replacements.isEmpty() ? before.coverage : replacementOthers;
                const bool overlaps = !catalog::intersect(proposed, unchanged).isEmpty();
                if (!overlaps && connector) {
                    if (pieces->size() + 2 - replacements.size() > shapeBudget) {
                        connectorEvent(QStringLiteral("compound shape limit"));
                    } else if (catalog::intersect(proposed, connector->polygons).isEmpty()) {
                        connectorEvent(QStringLiteral("no body overlap"));
                    } else if (catalog::intersect(connector->polygons, unchanged).isEmpty()) {
                        connectorEvent(QStringLiteral("removed support"));
                    } else {
                        proposal.push_back(*connector);
                        proposed = catalog::unite(proposed + connector->polygons);
                        connectorEvent(QStringLiteral("compound trials"));
                    }
                }
                const double gained = catalog::area(catalog::intersect(proposed, residual));
                if (gained <= kScoreEpsilon && replacements.size() <= 1) {
                    if (proposal.size() > 1) {
                        connectorEvent(QStringLiteral("compound no residual gain"));
                    }
                    return;
                }
                const int added = proposal.size() - replacements.size();
                const double shapeCost = kRepairPlacementCost * std::pow(objective.cornerAllowance * 2.0, 2.0);
                const double placementCost = 1.0 + std::max(0, added);
                const double upperScore = gained * kRepairConnectionBonus / placementCost - added * shapeCost;
                if (!best.isEmpty() && upperScore < bestScore - kScoreEpsilon) {
                    if (proposal.size() > 1) {
                        connectorEvent(QStringLiteral("compound score bound"));
                    }
                    return;
                }
                const auto after = reductionStateFor(catalog::unite(unchanged + proposed), objective);
                const double missingGain = before.missingArea - after.missingArea;
                const bool connected = std::abs(after.metrics.components - objective.targetMetrics.components)
                    <= std::abs(before.metrics.components - objective.targetMetrics.components);
                if (!connected || std::abs(after.metrics.holes - objective.targetMetrics.holes)
                    > std::abs(before.metrics.holes - objective.targetMetrics.holes)
                    || missingGain < -kScoreEpsilon || after.missingArea + after.spillArea
                        > std::max(objective.areaBudget, before.missingArea + before.spillArea) + kScoreEpsilon
                    || !repairQualityAllowed(after, before, objective)) {
                    if (proposal.size() > 1) {
                        connectorEvent(QStringLiteral("compound coverage or topology"));
                    }
                    return;
                }
                const bool topologyImproved = after.metrics.components < before.metrics.components
                    || catalog::area(after.observedHoles) < catalog::area(before.observedHoles) - kScoreEpsilon;
                const double deepGain = catalog::area(before.deepMissing) - catalog::area(after.deepMissing);
                const double visibleGain = missingGain + kMissingWeight * deepGain
                    + catalog::area(before.observedHoles) - catalog::area(after.observedHoles);
                if (added > 0 && visibleGain <= added * shapeCost && deepGain <= kScoreEpsilon) {
                    ++objective.repairBenefitRejected;
                    return;
                }
                const double score = gained * (topologyImproved ? kRepairConnectionBonus : 1.0) / placementCost - added * shapeCost;
                const bool improves = best.isEmpty() || score > bestScore + kScoreEpsilon
                    || (std::abs(score - bestScore) <= kScoreEpsilon && missingGain > bestMissingGain);
                if (improves) {
                    if (bestConnector) {
                        connectorEvent(QStringLiteral("compound superseded"));
                    }
                    if (proposal.size() > 1) {
                        connectorEvent(QStringLiteral("compound finalists"));
                    }
                    bestGain = gained;
                    bestScore = score;
                    bestMissingGain = missingGain;
                    bestConnected = connected;
                    bestReplacements = replacements;
                    bestConnector = proposal.size() > 1;
                    best = std::move(proposal);
                } else if (proposal.size() > 1) {
                    connectorEvent(QStringLiteral("compound lower score"));
                }
            };
            const int neighborhoodLimit = objective.evaluations + (componentLimit - objective.evaluations) / 3;
            const int groupLimit = objective.evaluations + (neighborhoodLimit - objective.evaluations) / 2;
            QVector<int> members;
            for (int neighbor = 0; neighbor < std::min(kRepairNeighbors, static_cast<int>(neighbors.size())); ++neighbor) {
                members.push_back(neighbors[neighbor].second);
                if (members.size() < 2) {
                    continue;
                }
                replacementOthers = support(*pieces, members);
                Polygons removed;
                for (int member : members) {
                    removed += (*pieces)[member].polygons;
                }
                const auto necessary = catalog::unite(catalog::subtract(catalog::unite(removed), replacementOthers) + component);
                const int groupsRemaining = std::min(kRepairNeighbors, static_cast<int>(neighbors.size())) - neighbor;
                const int currentGroupLimit = objective.evaluations
                    + std::max(0, groupLimit - objective.evaluations) / groupsRemaining;
                QPolygonF anchors;
                for (const auto &polygon : necessary) {
                    anchors += polygon;
                }
                for (const auto &primitive : repairPrimitives) {
                    if (stopRepair() || objective.evaluations >= currentGroupLimit) {
                        break;
                    }
                    const double angle = std::atan2((*pieces)[members.front()].placement.transform.m12(),
                        (*pieces)[members.front()].placement.transform.m11());
                    for (double rotation : {angle, 0.0}) {
                        if (stopRepair() || objective.evaluations >= currentGroupLimit) {
                            break;
                        }
                        consider(primitive.shape, boundsTransform(primitive.shape, anchors, rotation, false), members);
                    }
                }
            }
            for (int neighbor = 0; neighbor < std::min(kRepairNeighbors, static_cast<int>(neighbors.size()))
                && !stopRepair() && objective.evaluations < neighborhoodLimit; ++neighbor) {
                const int index = neighbors[neighbor].second;
                const auto &original = (*pieces)[index];
                const int neighborLimit = objective.evaluations + (neighborhoodLimit - objective.evaluations)
                    / (std::min(kRepairNeighbors, static_cast<int>(neighbors.size())) - neighbor);
                replacementOthers = support(*pieces, {index});
                QPolygonF anchors;
                for (const auto &polygon : original.polygons) {
                    anchors += polygon;
                }
                for (const auto &polygon : component) {
                    anchors += polygon;
                }
                const double angle = std::atan2(original.placement.transform.m12(), original.placement.transform.m11());
                QVector<const PenPrimitive *> shapes;
                const auto same = std::find_if(dictionary.cbegin(), dictionary.cend(), [&](const auto &primitive) {
                    return primitive.shape.shapeId == original.placement.shapeId;
                });
                if (same != dictionary.cend()) {
                    shapes.push_back(&same->shape);
                }
                for (const auto &primitive : repairPrimitives) {
                    if (primitive.shape.shapeId != original.placement.shapeId) {
                        shapes.push_back(&primitive.shape);
                    }
                }
                for (const auto *shape : shapes) {
                    for (double rotation : {angle, 0.0, angle + std::numbers::pi / 2.0}) {
                        if (stopRepair() || objective.evaluations >= neighborLimit) {
                            break;
                        }
                        consider(*shape, boundsTransform(*shape, anchors, rotation, false), {index});
                    }
                    if (stopRepair() || objective.evaluations >= neighborLimit) {
                        break;
                    }
                }
            }
            for (double scale : {1.0, 2.0, 0.5}) {
                if (bestConnected && bestGain >= componentArea - kScoreEpsilon) {
                    break;
                }
                for (int orientation = 0; orientation < 4; ++orientation) {
                    if (bestConnected && bestGain >= componentArea - kScoreEpsilon) {
                        break;
                    }
                    for (const auto &primitive : repairPrimitives) {
                        for (int frame = 0; frame < static_cast<int>(frames.size()); ++frame) {
                            const auto &anchors = frames[frame];
                            const auto bounds = anchors.boundingRect();
                            QTransform sizing;
                            sizing.translate(bounds.center().x(), bounds.center().y());
                            sizing.scale(scale, scale);
                            sizing.translate(-bounds.center().x(), -bounds.center().y());
                            consider(primitive.shape, boundsTransform(primitive.shape, anchors,
                                orientation * std::numbers::pi / 4.0 + (frame == 2 ? bridgeAngle : 0.0), false) * sizing);
                            if (stopRepair() || objective.evaluations >= componentLimit) {
                                break;
                            }
                        }
                        if (stopRepair() || objective.evaluations >= componentLimit) {
                            break;
                        }
                    }
                }
            }
            if (!best.isEmpty()) {
                objective.residualInsertions += std::max(0, static_cast<int>(best.size() - bestReplacements.size()));
                objective.residualConnectors += bestConnector;
                if (bestConnector) {
                    connectorEvent(QStringLiteral("accepted"));
                }
                if (!bestReplacements.isEmpty()) {
                    std::sort(bestReplacements.begin(), bestReplacements.end(), std::greater<int>());
                    for (int member : bestReplacements) {
                        pieces->removeAt(member);
                    }
                    ++objective.neighborhoodRepairs;
                    objective.repairGroupReplacements += bestReplacements.size() > best.size();
                }
                if (catalog::intersect(component, before.deepMissing).isEmpty()) {
                    ++objective.topologyRepairs;
                }
                *pieces += best;
                inserted = true;
                break;
            }
        }
        if (!inserted) {
            break;
        }
    }
}

void consolidateRepairPatches(QVector<Piece> *pieces, const Objective &objective,
    const QVector<catalog::Primitive> &primitives, int evaluationLimit,
    const std::function<bool()> &cancelled) {
    const auto circle = std::find_if(primitives.cbegin(), primitives.cend(), [](const auto &primitive) {
        return primitive.shape.shapeId == 102
            && catalog::usesTask(primitive, catalog::ShapeTask::PatchConsolidation);
    });
    if (circle == primitives.cend() || pieces->size() < 4) {
        return;
    }
    const double radius = kBroadRepairRadius * objective.cornerAllowance * 2.0;
    const double footprintLimit = kBroadRepairFootprint * std::pow(objective.cornerAllowance * 2.0, 2.0);
    QVector<bool> visited(pieces->size(), false);
    int clusters = 0;
    for (int anchor = pieces->size() - 1; anchor >= 0 && clusters < kBroadRepairClusters
        && !stopped(cancelled) && objective.evaluations < evaluationLimit; --anchor) {
        if (visited[anchor] || (*pieces)[anchor].placement.area > footprintLimit) {
            continue;
        }
        QVector<std::pair<double, int>> nearby;
        for (int index = 0; index < pieces->size(); ++index) {
            if ((*pieces)[index].placement.area > footprintLimit) {
                continue;
            }
            const QPointF delta = (*pieces)[index].bounds.center() - (*pieces)[anchor].bounds.center();
            const double distanceSquared = QPointF::dotProduct(delta, delta);
            if (distanceSquared <= radius * radius) {
                nearby.push_back({distanceSquared, index});
            }
        }
        std::sort(nearby.begin(), nearby.end());
        if (nearby.size() < 4) {
            continue;
        }
        nearby.resize(std::min(kBroadRepairMembers, static_cast<int>(nearby.size())));
        ++clusters;
        for (const auto &[distance, index] : nearby) {
            visited[index] = true;
        }
        const auto before = reductionStateFor(support(*pieces), objective);
        QVector<Piece> best;
        int bestSaving = 0;
        double bestError = std::numeric_limits<double>::infinity();
        QVector<int> groupSizes{4, 8, static_cast<int>(nearby.size())};
        std::sort(groupSizes.begin(), groupSizes.end());
        groupSizes.erase(std::unique(groupSizes.begin(), groupSizes.end()), groupSizes.end());
        for (int size : groupSizes) {
            if (nearby.size() < size || stopped(cancelled) || objective.evaluations >= evaluationLimit) {
                continue;
            }
            QVector<int> members;
            Polygons removed;
            QPolygonF anchors;
            for (int index = 0; index < size; ++index) {
                members.push_back(nearby[index].second);
                removed += (*pieces)[nearby[index].second].polygons;
                for (const auto &polygon : (*pieces)[nearby[index].second].polygons) {
                    anchors += polygon;
                }
            }
            const auto others = support(*pieces, members);
            const auto necessary = catalog::subtract(catalog::unite(removed), others);
            const QRectF frame = anchors.boundingRect();
            QVector<std::pair<double, Piece>> ranked;
            for (double angle : {0.0, std::numbers::pi / 12.0}) {
                for (double factor : {1.0, 2.0, 3.0}) {
                    for (double shift : {-0.25, 0.0, 0.25}) {
                        if (stopped(cancelled) || objective.evaluations >= evaluationLimit) {
                            break;
                        }
                        ++objective.evaluations;
                        ++objective.broadRepairTrials;
                        QTransform adjustment;
                        adjustment.translate(frame.center().x() + shift * frame.width(), frame.center().y());
                        adjustment.scale(factor, factor);
                        adjustment.translate(-frame.center().x(), -frame.center().y());
                        auto candidate = makePiece(circle->shape,
                            boundsTransform(circle->shape, anchors, angle, false) * adjustment);
                        if (!catalog::subtract(candidate.polygons, objective.outer).isEmpty()) {
                            continue;
                        }
                        const double uncovered = catalog::area(catalog::subtract(necessary, candidate.polygons));
                        const double spill = catalog::area(catalog::subtract(candidate.polygons, objective.spillFree));
                        ranked.push_back({uncovered * kMissingWeight + spill, std::move(candidate)});
                    }
                }
            }
            std::stable_sort(ranked.begin(), ranked.end(), [](const auto &left, const auto &right) {
                return left.first < right.first;
            });
            for (int candidateIndex = 0; candidateIndex < std::min(4, static_cast<int>(ranked.size())); ++candidateIndex) {
                if (stopped(cancelled)) {
                    break;
                }
                const auto &candidate = ranked[candidateIndex].second;
                const auto after = reductionStateFor(catalog::unite(others + candidate.polygons), objective);
                if (!repairQualityAllowed(after, before, objective)) {
                    continue;
                }
                const double areaError = after.missingArea + after.spillArea;
                const int saving = size - 1;
                if (saving > bestSaving || (saving == bestSaving && areaError < bestError - kScoreEpsilon)) {
                    best = *pieces;
                    std::sort(members.begin(), members.end(), std::greater<int>());
                    for (int member : members) {
                        best.removeAt(member);
                    }
                    best.push_back(candidate);
                    bestSaving = saving;
                    bestError = areaError;
                }
            }
        }
        if (!best.isEmpty()) {
            *pieces = std::move(best);
            ++objective.broadRepairReplacements;
            return;
        }
    }
}

QVector<QVector<int>> exposedNeighbors(const QVector<Piece> &pieces, const Objective &objective) {
    QVector<QVector<int>> neighbors(pieces.size());
    for (const auto &polygon : objective.boundary->observationSupport(
             visibleSupport(support(pieces), objective))) {
        QVector<int> owners;
        for (int edge = 0; edge < polygon.size(); ++edge) {
            const QPointF point = (polygon[edge] + polygon[(edge + 1) % polygon.size()]) * 0.5;
            int owner = -1;
            double nearest = std::numeric_limits<double>::infinity();
            for (int piece = 0; piece < pieces.size(); ++piece) {
                if (!pieces[piece].bounds.adjusted(-objective.inwardAllowance, -objective.inwardAllowance,
                    objective.inwardAllowance, objective.inwardAllowance).contains(point)) {
                    continue;
                }
                for (const auto &contour : pieces[piece].polygons) {
                    for (int segment = 0; segment < contour.size(); ++segment) {
                        const auto delta = contour[(segment + 1) % contour.size()] - contour[segment];
                        const double length = QPointF::dotProduct(delta, delta);
                        const double parameter = length > catalog::kMinimumDeterminant
                            ? std::clamp(QPointF::dotProduct(point - contour[segment], delta) / length, 0.0, 1.0) : 0.0;
                        const auto displacement = contour[segment] + delta * parameter - point;
                        const double distance = QPointF::dotProduct(displacement, displacement);
                        if (distance < nearest) {
                            nearest = distance;
                            owner = piece;
                        }
                    }
                }
            }
            if (owner >= 0 && (owners.isEmpty() || owners.back() != owner)) {
                owners.push_back(owner);
            }
        }
        for (int index = 0; index < owners.size(); ++index) {
            const int first = owners[index];
            const int second = owners[(index + 1) % owners.size()];
            if (first != second && !neighbors[first].contains(second)) {
                neighbors[first].push_back(second);
                neighbors[second].push_back(first);
            }
        }
    }
    for (auto &adjacent : neighbors) {
        std::sort(adjacent.begin(), adjacent.end());
    }

    return neighbors;
}

QVector<int> boundaryDistances(const QVector<QVector<int>> &neighbors, int source) {
    QVector<int> distances(neighbors.size(), neighbors.size());
    QVector<int> queue = {source};
    distances[source] = 0;
    for (int index = 0; index < queue.size(); ++index) {
        for (int other : neighbors[queue[index]]) {
            if (distances[other] == neighbors.size()) {
                distances[other] = distances[queue[index]] + 1;
                queue.push_back(other);
            }
        }
    }

    return distances;
}

void fitBoundaryPairs(QVector<Piece> *pieces, const Objective &objective,
                      const QVector<catalog::Primitive> &primitives, int evaluationLimit,
                      const std::function<bool()> &cancelled) {
    const auto neighbors = exposedNeighbors(*pieces, objective);
    const auto weights = refitWeights(*pieces, objective);
    QVector<std::pair<int, int>> pairs;
    for (int first = 0; first < neighbors.size(); ++first) {
        for (int second : neighbors[first]) {
            if (first < second) {
                pairs.push_back({first, second});
            }
        }
    }
    std::stable_sort(pairs.begin(), pairs.end(), [&](const auto &first, const auto &second) {
        return weights[first.first] + weights[first.second] > weights[second.first] + weights[second.second];
    });
    for (int index = 0; index < pairs.size() && !stopped(cancelled) && objective.evaluations < evaluationLimit; ++index) {
        const auto [first, second] = pairs[index];
        const auto originalLeft = (*pieces)[first];
        const auto originalRight = (*pieces)[second];
        const auto context = localContextFor(*pieces, {first, second}, objective);
        const int limit = objective.evaluations + std::min(kJointTrialsPerPair,
            (evaluationLimit - objective.evaluations) / std::min(8, static_cast<int>(pairs.size()) - index));
        const auto group = [](const Piece &left, const Piece &right) {
            Piece result;
            result.polygons = catalog::unite(left.polygons + right.polygons);
            result.bounds = left.bounds.united(right.bounds);

            return result;
        };
        if (limit <= objective.evaluations) {
            continue;
        }
        auto current = group((*pieces)[first], (*pieces)[second]);
        double best = qualityGain(current, context);
        auto before = reductionStateFor(completeCoverage(context, current.polygons), objective);
        const double areaLimit = std::max(objective.areaBudget, before.missingArea + before.spillArea);
        const int previousMoves = objective.jointMoves;
        for (int level = 0; level < 4 && objective.evaluations < limit && !stopped(cancelled); ++level) {
            const double extent = std::max(current.bounds.width(), current.bounds.height());
            const double step = std::ldexp(std::min(objective.inwardAllowance * 2.0, extent * kInitialStepFraction), -level);
            for (int parameter = 0; parameter < 6 && objective.evaluations < limit && !stopped(cancelled); ++parameter) {
                for (double firstSign : {-1.0, 1.0}) {
                    for (double secondSign : {-1.0, 1.0}) {
                        if (objective.evaluations >= limit || stopped(cancelled)) {
                            break;
                        }
                        const double amount = parameter < 2 ? step : step / std::max(extent, objective.inwardAllowance);
                        auto left = makePiece(primitiveFor((*pieces)[first].placement.shapeId, primitives),
                            movedTransform((*pieces)[first], parameter, firstSign * amount));
                        auto right = makePiece(primitiveFor((*pieces)[second].placement.shapeId, primitives),
                            movedTransform((*pieces)[second], parameter, secondSign * amount));
                        auto candidate = group(left, right);
                        const double score = qualityGain(candidate, context, best + kScoreEpsilon);
                        if (score <= best + kScoreEpsilon) {
                            continue;
                        }
                        ++objective.globalMoveChecks;
                        auto after = reductionStateFor(completeCoverage(context, candidate.polygons), objective);
                        if (!coverageMoveAllowed(after, before, objective)
                            || std::abs(after.metrics.holes - objective.targetMetrics.holes)
                                > std::abs(before.metrics.holes - objective.targetMetrics.holes)) {
                            ++objective.coverageRejected;
                            continue;
                        }
                        (*pieces)[first] = std::move(left);
                        (*pieces)[second] = std::move(right);
                        current = std::move(candidate);
                        before = std::move(after);
                        best = score;
                        ++objective.jointMoves;
                    }
                }
            }
        }
        if (before.missingArea + before.spillArea > areaLimit + kScoreEpsilon) {
            (*pieces)[first] = originalLeft;
            (*pieces)[second] = originalRight;
            objective.jointMoves = previousMoves;
        }
    }
}

bool reuseCandidates(QVector<Piece> *pieces, const QVector<int> &excluded, const Polygons &required,
                       const Objective &objective, const QVector<catalog::Primitive> &primitives,
                       const ReductionContext &before, const std::function<bool()> &cancelled) {
    if (!objective.replacementCandidates || required.isEmpty()) {
        return false;
    }
    struct Choice {
        Polygons covered;
        int index = 0;
        double gain = 0.0;
    };
    const auto &pool = *objective.replacementCandidates;
    const auto bounds = catalog::painterPath(required).boundingRect();
    const double boundsArea = bounds.width() * bounds.height();
    QVector<std::pair<double, int>> ranked;
    QVector<Choice> choices;
    const auto advance = [&] {
        if (stopped(cancelled) || objective.evaluations >= objective.evaluationLimit) {
            return false;
        }
        ++objective.evaluations;
        if (objective.workProgress && objective.evaluations % kWorkReportInterval == 0) {
            objective.workProgress(objective.evaluations);
        }
        return true;
    };
    for (int index = 0; index < pool.size() && !stopped(cancelled); ++index) {
        const auto overlap = bounds.intersected(pool[index].bounds);
        if (!overlap.isEmpty()) {
            const double area = pool[index].bounds.width() * pool[index].bounds.height();
            ranked.push_back({-overlap.width() * overlap.height() / std::sqrt(std::max(area, boundsArea)), index});
        }
    }
    const int retained = std::min(kReuseCandidates, static_cast<int>(ranked.size()));
    std::partial_sort(ranked.begin(), ranked.begin() + retained, ranked.end());
    for (int position = 0; position < retained; ++position) {
        if (!advance()) {
            return false;
        }
        const int index = ranked[position].second;
        const auto available = std::find_if(primitives.cbegin(), primitives.cend(), [&](const auto &primitive) {
            return primitive.shape.shapeId == pool[index].placement.shapeId;
        });
        if (available == primitives.cend()) {
            continue;
        }
        auto covered = catalog::intersect(required, pool[index].polygons);
        const double gained = catalog::area(covered);
        ++objective.reusedCandidates;
        if (gained > kScoreEpsilon) {
            choices.push_back({std::move(covered), index, gained});
        }
    }
    std::stable_sort(choices.begin(), choices.end(), [](const auto &first, const auto &second) {
        return first.gain > second.gain;
    });
    const auto accept = [&](const QVector<int> &indices) {
        if (indices.size() >= excluded.size() || !advance()) {
            return false;
        }
        QVector<Piece> trial;
        for (int index = 0; index < pieces->size(); ++index) {
            if (!excluded.contains(index)) {
                trial.push_back((*pieces)[index]);
            }
        }
        for (int index : indices) {
            const auto &candidate = pool[choices[index].index];
            trial.push_back(makePiece(primitiveFor(candidate.placement.shapeId, primitives), candidate.placement.transform));
        }
        ++objective.reuseChecks;
        if (reductionAllowed(support(trial), before, objective)) {
            *pieces = std::move(trial);
            ++objective.reusedMerges;
            objective.reusedPairs += indices.size() == 2;
            return true;
        }
        return false;
    };
    for (int first = 0; first < std::min(kReuseFirstChoices, static_cast<int>(choices.size())); ++first) {
        if (stopped(cancelled) || objective.evaluations >= objective.evaluationLimit) {
            return false;
        }
        if (accept({first})) {
            return true;
        }
        if (excluded.size() < 3) {
            continue;
        }
        QVector<std::pair<double, int>> partners;
        for (int second = 0; second < choices.size(); ++second) {
            if (second == first) {
                continue;
            }
            if (!advance()) {
                return false;
            }
            const double gained = catalog::area(catalog::subtract(choices[second].covered, choices[first].covered));
            if (gained > kScoreEpsilon) {
                partners.push_back({-gained, second});
            }
        }
        std::sort(partners.begin(), partners.end());
        for (int partner = 0; partner < std::min(kReuseSecondChoices, static_cast<int>(partners.size())); ++partner) {
            if (stopped(cancelled) || objective.evaluations >= objective.evaluationLimit) {
                return false;
            }
            if (accept({first, partners[partner].second})) {
                return true;
            }
        }
    }

    return false;
}

bool merge(QVector<Piece> *pieces, const Objective &objective,
            const QVector<catalog::Primitive> &primitives,
            const std::function<bool()> &cancelled, bool broad, bool exposed = false) {
    const auto adjacency = exposed ? exposedNeighbors(*pieces, objective) : QVector<QVector<int>>();
    const auto order = removalOrder(*pieces, objective, cancelled);
    const auto before = reductionContext(*pieces, objective);
    for (int index : order) {
        if (stopped(cancelled)) {
            return false;
        }
        QVector<std::pair<double, int>> neighbors;
        const auto distances = exposed ? boundaryDistances(adjacency, index) : QVector<int>();
        for (int other = 0; other < pieces->size(); ++other) {
            if (other != index) {
                const QPointF displacement = (*pieces)[other].bounds.center() - (*pieces)[index].bounds.center();
                const double distance = QPointF::dotProduct(displacement, displacement);
                const double score = exposed && !adjacency[index].isEmpty()
                    ? distances[other] + distance / (distance + 1.0) : distance;
                neighbors.push_back({score, other});
            }
        }
        std::sort(neighbors.begin(), neighbors.end());
        QVector<int> excluded = {index};
        for (int neighbor = 0; neighbor < std::min(kMergeNeighbors, static_cast<int>(neighbors.size())); ++neighbor) {
            if (stopped(cancelled)) {
                return false;
            }
            excluded.push_back(neighbors[neighbor].second);
            if (objective.ownership.failed(excluded, broad)) {
                continue;
            }
            const auto context = contextFor(*pieces, excluded, objective);
            const auto target = objective.ownership.exclusive(excluded);
            ++objective.ownershipMergeTrials;
            if (reuseCandidates(pieces, excluded, target, objective, primitives, before, cancelled)) {
                ++objective.ownershipMerges;
                return true;
            }
            bool complete = false;
            for (const auto &replacement : replacementSeeds(target, context, primitives, cancelled, broad, &complete)) {
                QVector<Piece> trial;
                for (int member = 0; member < pieces->size(); ++member) {
                    if (!excluded.contains(member)) {
                        trial.push_back((*pieces)[member]);
                    }
                }
                trial.push_back(replacement);
                if (reductionAllowed(support(trial), before, objective)) {
                    ++objective.ownershipMerges;
                    *pieces = std::move(trial);
                    return true;
                }
                const auto trialSupport = support(trial);
                if (objective.mergeRefinements < kMaximumMergeRefinements && !stopped(cancelled)
                    && error(trialSupport, objective) < std::max(objective.areaBudget * 1.25,
                        (before.state.missingArea + before.state.spillArea) * 1.05)
                    && catalog::area(catalog::subtract(objective.target,
                        catalog::expanded(trialSupport, objective.inwardAllowance)))
                        < objective.areaBudget * 0.02 + catalog::area(before.state.deepMissing)
                    && catalog::area(catalog::subtract(trialSupport, objective.outer)) < objective.areaBudget * 0.001) {
                    ++objective.mergeRefinements;
                    trial.back() = refine(replacement, primitiveFor(replacement.placement.shapeId, primitives), context, cancelled, true);
                    if (reductionAllowed(support(trial), before, objective)) {
                        ++objective.ownershipMerges;
                        *pieces = std::move(trial);
                        return true;
                    }
                }
            }
            if (complete && !stopped(cancelled) && objective.evaluations < objective.evaluationLimit) {
                objective.ownership.rememberFailure(excluded, broad);
            }
        }
    }

    return false;
}

Objective makeObjective(const catalog::Region &region, const FillOptions &options) {
    Objective result;
    const catalog::Region leewayRegion = catalog::leewayAdjustedRegion(
        region, options.leeway, options.boundaryAllowance);
    if (leewayRegion.required.isEmpty() || leewayRegion.visible.isEmpty()) {
        throw std::runtime_error("Contour leeway leaves no visible fillable area");
    }
    result.target = leewayRegion.required;
    result.visibleTarget = leewayRegion.visible;
    result.preferred = catalog::expanded(leewayRegion.required, options.inwardAllowance * 0.5);
    result.boundary = std::make_shared<BoundaryModel>(leewayRegion.visible, options.observationScale,
        QVector<BoundaryExclusion>{}, false, region.boundaryCorners,
        boundaryOcclusion(leewayRegion.leeway, options.observationScale));
    result.targetMetrics = result.boundary->measure(leewayRegion.visible);
    result.qualityLimit = std::max(1.0, result.boundary->perimeter() * kBoundaryEnergyPerLength);
    result.defectLimit = std::max(1, static_cast<int>(result.boundary->perimeter() / (options.observationScale * kLengthPerDefect)));
    result.inner = catalog::interiorSupport(leewayRegion.required, options.inwardAllowance);
    result.outer = leewayRegion.permitted;
    if (!options.permitted.isEmpty()) result.outer = catalog::intersect(result.outer, options.permitted);
    result.spillFree = leewayRegion.spillFree;
    result.leeway = catalog::unite(options.leeway);
    result.allowance = options.boundaryAllowance;
    result.areaBudget = catalog::area(leewayRegion.visible) * options.areaErrorRatio;
    result.inwardAllowance = options.inwardAllowance;
    result.fittingInwardAllowance = std::max(options.inwardAllowance * 0.5,
        options.inwardAllowance - options.observationScale * 0.1);
    result.cornerAllowance = options.observationScale * 0.5;
    result.gpuRankingEnabled = options.useGpu && fill::gpuBackend() != fill::GpuBackend::Cpu;

    return result;
}

double hullArea(const Polygons &polygons) {
    QPolygonF points;
    for (const auto &polygon : polygons) {
        points += polygon;
    }

    return catalog::area({catalog::convexHull(points)});
}

QVector<catalog::Primitive> wholeRegionCatalog(const Objective &objective,
                                              const QVector<catalog::Primitive> &primitives) {
    QVector<catalog::Primitive> result;
    const double targetArea = catalog::area(objective.target);
    const double lower = (targetArea - objective.areaBudget)
        / std::max(hullArea(objective.outer), catalog::kMinimumDeterminant);
    const double upper = (targetArea + objective.areaBudget)
        / std::max(hullArea(objective.inner), catalog::kMinimumDeterminant);
    for (const auto &primitive : primitives) {
        if (!catalog::usesTask(primitive, catalog::ShapeTask::WholeRegion))
            continue;
        const double convexity = primitive.shape.area
            / std::max(hullArea(primitive.shape.contours), catalog::kMinimumDeterminant);
        if (convexity + kConvexitySlack >= lower && convexity - kConvexitySlack <= upper) {
            result.push_back(primitive);
        }
    }

    return result;
}


} // namespace

bool verifyEmittedFill(const PenFillRequest &request, const QVector<catalog::Primitive> &primitives,
    const FillOptions &options, catalog::FillResult *result) {

    return verifyEmittedRegion(catalog::buildRegion(request, {}), primitives, options, result);
}

bool verifyEmittedRegion(const catalog::Region &region, const QVector<catalog::Primitive> &primitives,
    const FillOptions &options, catalog::FillResult *result) {
    const auto objective = makeObjective(region, options);
    Polygons coverage;

    for (const auto &placement : result->fill.placements)
        coverage += catalog::mapped(primitiveFor(placement.shapeId, primitives), placement.transform);
    coverage = catalog::unite(coverage);
    const auto visible = visibleSupport(coverage, objective);
    const auto metrics = objective.boundary->measure(visible);
    const bool verified = result->fill.placements.size() <= options.shapeBudget
        && acceptableGeometry(coverage, objective) && acceptableBoundary(metrics, objective);

    result->fill.targetArea = catalog::area(objective.visibleTarget);
    result->fill.coveredArea = catalog::area(catalog::intersect(visible, objective.visibleTarget));
    result->fill.outsideArea = catalog::area(catalog::subtract(visible, objective.visibleTarget));
    result->fill.unfilled = catalog::painterPath(catalog::subtract(objective.visibleTarget, visible));
    result->diagnostics.insert(QStringLiteral("areaErrorLimit"), objective.areaBudget);
    result->diagnostics.insert(QStringLiteral("boundaryAllowance"), options.boundaryAllowance);
    result->diagnostics.insert(QStringLiteral("inwardAllowance"), options.inwardAllowance);
    result->diagnostics.insert(QStringLiteral("observationScale"), options.observationScale);
    result->diagnostics.insert(QStringLiteral("maximumExcessTurnLimit"), kMaximumExcessTurn);
    result->diagnostics.insert(QStringLiteral("maximumCornerAngleErrorLimit"), kMaximumExcessTurn);
    result->diagnostics.insert(QStringLiteral("boundaryEnergyLimit"), objective.qualityLimit);
    result->diagnostics.insert(QStringLiteral("cornerDistanceLimit"), objective.cornerAllowance);
    result->diagnostics.insert(QStringLiteral("cornerDefectLimit"), objective.defectLimit);
    result->diagnostics.insert(QStringLiteral("targetBoundary"), objective.boundary->diagnostics(objective.targetMetrics));
    result->diagnostics.insert(QStringLiteral("areaError"), result->fill.targetArea
        - result->fill.coveredArea + result->fill.outsideArea);
    result->diagnostics.insert(QStringLiteral("missingInteriorArea"),
        catalog::area(catalog::subtract(objective.inner, coverage)));
    result->diagnostics.insert(QStringLiteral("missingBeyondInward"), catalog::area(catalog::subtract(
        objective.target, catalog::expanded(coverage, objective.inwardAllowance))));
    result->diagnostics.insert(QStringLiteral("outsideEnvelope"), catalog::area(catalog::subtract(coverage, objective.outer)));
    result->diagnostics.insert(QStringLiteral("boundaryQuality"), objective.boundary->diagnostics(metrics));
    result->diagnostics.insert(QStringLiteral("approximationVerified"), verified);
    result->diagnostics.insert(QStringLiteral("emittedOutputVerified"), verified);
    result->diagnostics.insert(QStringLiteral("emittedQualityTimings"), objective.boundary->performance());

    return verified;
}

catalog::FillResult selectWholeShapeCover(const catalog::Region &region,
    const QVector<catalog::Primitive> &primitives, const FillOptions &options,
    const QVector<ReusableCandidate> &candidates, const std::function<bool()> &cancelled) {
    constexpr int kMaximumChecks = 16;
    constexpr int kRepairChecks = 4;
    constexpr int kRepairEvaluations = 1200;
    constexpr int kGreedyStarts = 8;
    constexpr int kCoverShapes = 8;
    constexpr int kBeamWidth = 16;
    constexpr int kTimingBatch = 16;
    WorkTiming timing(options.timeBudgetMilliseconds == 0, kTimingBatch);
    auto objective = makeObjective(region, options);
    const auto requiredBounds = catalog::painterPath(objective.inner).boundingRect();
    catalog::FillResult result;
    struct Cover { QVector<PenPlacement> placements; Polygons polygons; double error; };
    QVector<Cover> covers;
    QVector<Cover> nearCovers;
    const int candidateCount = static_cast<int>(candidates.size());
    const int coverDepth = std::min(kCoverShapes, options.shapeBudget);
    const int greedyStarts = std::min(kGreedyStarts, candidateCount);
    const int pairChecks = options.shapeBudget >= 2 ? candidateCount * (candidateCount - 1) / 2 : 0;
    const int coverChecks = coverDepth > 2 ? (greedyStarts + kBeamWidth) * coverDepth * candidateCount : 0;
    const int checkCeiling = candidateCount + pairChecks + coverChecks + kMaximumChecks + kRepairChecks;
    int completedChecks = 0;
    int screened = 0;
    bool deadlineReached = false;
    const auto recordCheck = [&] {
        timing.observe(++completedChecks, checkCeiling);
    };
    const auto stopSearch = [&] {
        deadlineReached = timing.deadlineReached();

        return stopped(cancelled) || deadlineReached;
    };
    const auto add = [&](int first, int second) {
        auto bounds = candidates[first].bounds;
        if (second >= 0)
            bounds = bounds.united(candidates[second].bounds);
        if (!bounds.adjusted(-objective.inwardAllowance, -objective.inwardAllowance,
            objective.inwardAllowance, objective.inwardAllowance).contains(requiredBounds))
            return;
        auto polygons = candidates[first].polygons;
        if (second >= 0)
            polygons += candidates[second].polygons;
        ++screened;
        polygons = catalog::unite(polygons);
        QVector<PenPlacement> placements{candidates[first].placement};
        if (second >= 0)
            placements.push_back(candidates[second].placement);
        const double areaError = error(polygons, objective);
        if (acceptableGeometry(polygons, objective))
            covers.push_back({placements, polygons, areaError});
        else if (areaError <= objective.areaBudget)
            nearCovers.push_back({placements, polygons, areaError});
        recordCheck();
    };
    for (int first = 0; first < candidateCount && !stopSearch(); ++first)
        add(first, -1);
    if (options.shapeBudget >= 2)
        for (int first = 0; first < candidateCount && !stopSearch(); ++first)
            for (int second = first + 1; second < candidateCount && !stopSearch(); ++second)
                add(first, second);
    if (covers.isEmpty() && options.shapeBudget > 2) {
        for (int start = 0; start < greedyStarts && !stopSearch(); ++start) {
            auto polygons = candidates[start].polygons;
            QVector<PenPlacement> placements{candidates[start].placement};
            QVector<int> selected{start};
            for (int depth = 1; depth < coverDepth && !stopSearch(); ++depth) {
                const auto missing = catalog::subtract(objective.target, polygons);
                int best = -1;
                double gain = 0;
                for (int index = 0; index < candidateCount && !stopSearch(); ++index) {
                    if (selected.contains(index))
                        continue;
                    const double candidateGain = catalog::area(catalog::intersect(missing, candidates[index].polygons));
                    recordCheck();
                    if (candidateGain > gain) {
                        gain = candidateGain;
                        best = index;
                    }
                }
                if (best < 0 || stopSearch())
                    break;
                selected.push_back(best);
                placements.push_back(candidates[best].placement);
                polygons = catalog::unite(polygons + candidates[best].polygons);
                ++screened;
                const double areaError = error(polygons, objective);
                if (acceptableGeometry(polygons, objective)) {
                    covers.push_back({placements, polygons, areaError});
                    break;
                }
                if (areaError <= objective.areaBudget)
                    nearCovers.push_back({placements, polygons, areaError});
            }
        }
    }
    if (!covers.isEmpty() && covers.front().placements.size() > 2) {
        struct PartialCover { Cover cover; int last; double missing; };
        QVector<PartialCover> beam{{{{}, {}, 0}, -1, catalog::area(objective.target)}};
        const int maximumDepth = std::min(kCoverShapes, int(covers.front().placements.size()) - 1);
        for (int depth = 0; depth < maximumDepth && !beam.isEmpty() && !stopSearch(); ++depth) {
            QVector<PartialCover> next;
            for (const auto &partial : beam) {
                for (int index = partial.last + 1; index < candidateCount && !stopSearch(); ++index) {
                    auto polygons = catalog::unite(partial.cover.polygons + candidates[index].polygons);
                    const double missing = catalog::area(catalog::subtract(objective.target, polygons));
                    recordCheck();
                    if (missing >= partial.missing)
                        continue;
                    auto placements = partial.cover.placements;
                    placements.push_back(candidates[index].placement);
                    ++screened;
                    const double areaError = error(polygons, objective);
                    if (acceptableGeometry(polygons, objective))
                        covers.push_back({placements, polygons, areaError});
                    else
                        next.push_back({{placements, polygons, areaError}, index, missing});
                }
            }
            std::stable_sort(next.begin(), next.end(), [](const auto &left, const auto &right) {
                return left.missing == right.missing ? left.cover.error < right.cover.error : left.missing < right.missing;
            });
            next.resize(std::min(kBeamWidth, int(next.size())));
            beam = std::move(next);
        }
    }
    std::stable_sort(covers.begin(), covers.end(), [](const auto &left, const auto &right) {
        return left.placements.size() == right.placements.size() ? left.error < right.error
            : left.placements.size() < right.placements.size();
    });
    int checks = 0;
    for (const auto &cover : covers) {
        if (stopSearch() || checks >= kMaximumChecks)
            break;
        ++checks;
        if (acceptable(cover.polygons, objective)) {
            result.fill.placements = cover.placements;
            result.fill.shapeLimit = options.shapeBudget;
            if (verifyEmittedRegion(region, primitives, options, &result))
                break;
            result.fill.placements.clear();
        }
        recordCheck();
        nearCovers.push_back(cover);
    }
    int repairChecks = 0;
    const int repairBudget = std::min(kRepairChecks * kRepairEvaluations, options.evaluationBudget / 5);
    if (result.fill.placements.isEmpty()) {
        objective.gpuRankingEnabled = false;
        std::stable_sort(nearCovers.begin(), nearCovers.end(), [](const auto &left, const auto &right) {
            return left.placements.size() == right.placements.size() ? left.error < right.error
                : left.placements.size() < right.placements.size();
        });
        for (const auto &cover : nearCovers) {
            if (stopSearch() || repairChecks >= kRepairChecks || objective.evaluations >= repairBudget)
                break;
            ++repairChecks;
            QVector<Piece> pieces;
            for (const auto &placement : cover.placements)
                pieces.push_back(makePiece(primitiveFor(placement.shapeId, primitives), placement.transform));
            objective.evaluationLimit = std::min(repairBudget, objective.evaluations + kRepairEvaluations);
            correctJointCorners(&pieces, objective, primitives, stopSearch);
            if (!acceptable(support(pieces), objective))
                refit(&pieces, objective, primitives, stopSearch);
            if (acceptableGeometry(support(pieces), objective) && !acceptable(support(pieces), objective))
                repairBoundaryDefects(&pieces, objective, primitives, stopSearch,
                    options.timeBudgetMilliseconds == 0, repairChecks - 1);
            if (!acceptable(support(pieces), objective))
                continue;
            for (const auto &piece : pieces)
                result.fill.placements.push_back(piece.placement);
            result.fill.shapeLimit = options.shapeBudget;
            if (verifyEmittedRegion(region, primitives, options, &result))
                break;
            result.fill.placements.clear();
        }
    }
    result.diagnostics.insert(QStringLiteral("wholeShapeSearch"), QJsonObject{
        {QStringLiteral("candidates"), candidates.size()}, {QStringLiteral("screened"), screened},
        {QStringLiteral("measuredChecks"), completedChecks},
        {QStringLiteral("timeBudgetMilliseconds"), timing.budgetMilliseconds()},
        {QStringLiteral("deadlineReached"), deadlineReached},
        {QStringLiteral("geometryCovers"), covers.size()}, {QStringLiteral("verifiedTrials"), checks},
        {QStringLiteral("repairTrials"), repairChecks}, {QStringLiteral("repairEvaluations"), objective.evaluations},
        {QStringLiteral("jointCornerCorrections"), objective.jointCornerCorrections}});
    result.diagnostics.insert(QStringLiteral("boundaryRepairTimings"), objective.boundaryRepairTimings);

    return result;
}

static catalog::FillResult solveRefinement(const PenFillRequest &request,
                               const QVector<catalog::Primitive> &primitives,
                               const FillOptions &options,
                               const std::function<bool()> &userCancelled,
                               const std::function<void(int, double, double)> &progress,
                               SearchTiming &timing) {
    catalog::FillResult result;
    WorkTiming workTiming(timing.automatic(), kWorkReportInterval);
    bool deadlineReached = false;
    bool searchStarted = false;
    const std::function<bool()> cancelled = [&] {
        deadlineReached = searchStarted && (timing.explicitDeadlineReached()
            || ((!options.adaptiveBudget || workTiming.calibrated()) && timing.deadlineReached())
            || (!options.adaptiveBudget && workTiming.deadlineReached()));

        return stopped(userCancelled) || deadlineReached;
    };
    QJsonObject timings;
    QElapsedTimer stageTimer;
    stageTimer.start();
    const auto recordTime = [&](const QString &name) {
        timings.insert(name, stageTimer.nsecsElapsed() / 1e6);
        stageTimer.start();
    };
    try {
        if (!std::isfinite(options.boundaryAllowance) || options.boundaryAllowance <= 0
            || !std::isfinite(options.areaErrorRatio) || options.areaErrorRatio <= 0
            || options.areaErrorRatio >= 1 || options.shapeBudget < 1 || options.evaluationBudget < 1
            || !std::isfinite(options.inwardAllowance) || options.inwardAllowance <= 0
            || !std::isfinite(options.observationScale) || options.observationScale <= 0) {
            throw std::runtime_error("Compact fit requires positive contour and work allowances and an area ratio between zero and one");
        }
        const auto region = catalog::buildRegion(request, cancelled);
        auto objective = makeObjective(region, options);
        objective.convexShapeIds = convexShapeIds(primitives);
        objective.replacementCandidates = options.replacementCandidates;
        int vertices = request.points.size();
        for (const auto &loop : request.loops)
            vertices += loop.points.size();
        const auto budget = searchBudget(vertices, objective.targetMetrics.holes,
            objective.targetMetrics.components, options.initialPlacements.size(), options.evaluationBudget);
        int activeBudget = options.adaptiveBudget ? budget.initialEvaluations : options.evaluationBudget;
        const int maximumBudget = options.adaptiveBudget ? budget.maximumEvaluations : options.evaluationBudget;
        bool optimumReached = false;
        objective.evaluationLimit = stageLimit(activeBudget, WorkStage::Recognition);
        const auto recognitionCatalog = wholeRegionCatalog(objective, primitives);
        int currentCount = 0;
        int reportedEvaluations = 0;
        int timedWorkStart = 0;
        bool gpuRankingWasDisabled = false;
        const auto observeWork = [&] {
            if (timing.automatic() && objective.gpuRankingDisabled && !gpuRankingWasDisabled) {
                gpuRankingWasDisabled = true;
                timedWorkStart = objective.evaluations;
                workTiming = WorkTiming(true, kWorkReportInterval);
            }
            if (workTiming.observe(objective.evaluations - timedWorkStart, maximumBudget - timedWorkStart)
                && options.adaptiveBudget) {
                timing.extendEstimate(workTiming.remainingMilliseconds());
            }
        };
        objective.workProgress = [&](int evaluated) {
            observeWork();
            reportedEvaluations = std::max(reportedEvaluations, evaluated);
            if (options.workProgress) {
                options.workProgress(currentCount, reportedEvaluations, options.evaluationBudget);
            }
        };
        const auto stopWork = [&] {
            observeWork();
            return optimumReached || stopped(cancelled) || objective.evaluations >= objective.evaluationLimit;
        };
        QJsonObject stageWork;
        int stageStart = 0;
        int stageRefitStart = 0;
        const auto finishStage = [&](const QString &name) {
            stageWork.insert(name, QJsonObject{{QStringLiteral("start"), stageStart},
                {QStringLiteral("ceiling"), objective.evaluationLimit},
                {QStringLiteral("available"), objective.evaluationLimit - stageStart},
                {QStringLiteral("evaluations"), objective.evaluations - stageStart},
                {QStringLiteral("refitPlacements"), objective.refitPlacements - stageRefitStart},
                {QStringLiteral("stopReason"), stopped(userCancelled) ? QStringLiteral("cancelled")
                    : deadlineReached ? QStringLiteral("time budget")
                    : objective.evaluations >= objective.evaluationLimit ? QStringLiteral("stage budget")
                    : QStringLiteral("search completed")}});
            stageStart = objective.evaluations;
            stageRefitStart = objective.refitPlacements;
            if (objective.workProgress) {
                objective.workProgress(objective.evaluations);
            }
        };
        PenFillRequest seedRequest = request;
        QVector<Piece> pieces;
        QVector<Piece> incumbent;
        QVector<catalog::Primitive> searchCatalog;
        QJsonArray history;
        seedRequest.primitives.clear();
        for (const auto &primitive : primitives) {
            seedRequest.primitives.push_back(primitive.shape);
            if (catalog::usesTask(primitive, catalog::ShapeTask::Replacements)
                || (objective.targetMetrics.holes > 0
                    && catalog::usesTask(primitive, catalog::ShapeTask::CutoutReplacements))) {
                searchCatalog.push_back(primitive);
            }
        }
        PenFillResult seed;
        if (options.initialPlacements.isEmpty()) {
            seed = fillPenPath(seedRequest, cancelled);
        } else {
            seed.placements = options.initialPlacements;
        }
        if (!seed.error.isEmpty()) {
            throw std::runtime_error(seed.error.toStdString());
        }
        for (const auto &placement : seed.placements) {
            pieces.push_back(makePiece(primitiveFor(placement.shapeId, primitives), placement.transform));
        }
        if (!primitives.isEmpty() && primitives.front().configuration)
            result.diagnostics.insert(QStringLiteral("shapeConfiguration"), *primitives.front().configuration);
        result.diagnostics.insert(QStringLiteral("seedCount"), pieces.size());
        result.diagnostics.insert(QStringLiteral("searchCatalogSize"), searchCatalog.size());
        result.diagnostics.insert(QStringLiteral("wholeRegionCatalogSize"), recognitionCatalog.size());
        result.diagnostics.insert(QStringLiteral("seedBoundary"), objective.boundary->diagnostics(
            objective.boundary->measure(visibleSupport(support(pieces), objective))));
        if (acceptable(support(pieces), objective)) {
            incumbent = pieces;
        }
        QVector<Piece> reportedPieces;
        auto report = [&] {
            if (reportedPieces.size() == pieces.size()
                && std::equal(pieces.cbegin(), pieces.cend(), reportedPieces.cbegin(),
                    [](const Piece &first, const Piece &second) {
                        return first.placement.shapeId == second.placement.shapeId
                            && first.placement.transform == second.placement.transform;
                    })) {
                return;
            }
            reportedPieces = pieces;
            currentCount = pieces.size();
            const auto coverage = support(pieces);
            const Polygons visibleCoverage = visibleSupport(coverage, objective);
            const double missing = catalog::area(catalog::subtract(objective.visibleTarget, visibleCoverage));
            const double spill = catalog::area(catalog::subtract(visibleCoverage, objective.visibleTarget));
            history.push_back(QJsonObject{{QStringLiteral("count"), pieces.size()},
                {QStringLiteral("missing"), missing}, {QStringLiteral("spill"), spill},
                {QStringLiteral("deepMissing"), catalog::area(catalog::subtract(objective.target,
                    catalog::expanded(coverage, objective.inwardAllowance)))}});
            const bool verified = acceptable(coverage, objective);
            if (verified
                && (incumbent.isEmpty() || pieces.size() < incumbent.size()
                    || (pieces.size() == incumbent.size() && error(coverage, objective) < error(support(incumbent), objective)))) {
                incumbent = pieces;
            }
            optimumReached = incumbent.size() == 1;
            if (options.placementCheckpoint) {
                QVector<PenPlacement> placements;
                for (const auto &piece : pieces) placements.push_back(piece.placement);
                options.placementCheckpoint(placements, verified);
            }
            if (progress) {
                progress(pieces.size(), missing, spill);
            }
        };
        const auto reduceExact = [&](const QString &diagnostic, bool deletionsOnly) {
            if (stopped(cancelled) || optimumReached || pieces.size() < 2) {
                return;
            }
            QVector<PenPlacement> placements;
            for (const auto &piece : pieces) {
                placements.push_back(piece.placement);
            }
            try {
                const auto exact = reduceExactCoverage(placements, primitives,
                    objective.replacementCandidates ? *objective.replacementCandidates : QVector<ReusableCandidate>(),
                    cancelled, deletionsOnly);
                if (exact.placements.size() < pieces.size()) {
                    QVector<Piece> trial;
                    for (const auto &placement : exact.placements) {
                        trial.push_back(makePiece(primitiveFor(placement.shapeId, primitives), placement.transform));
                    }
                    const auto before = support(pieces);
                    const auto after = support(trial);
                    if (catalog::subtract(before, after).isEmpty() && catalog::subtract(after, before).isEmpty()) {
                        if (deletionsOnly) {
                            objective.exactReductions += pieces.size() - trial.size();
                        }
                        pieces = std::move(trial);
                        report();
                    }
                }
                result.diagnostics.insert(diagnostic, exact.diagnostics);
            } catch (const std::exception &failure) {
                result.diagnostics.insert(diagnostic + QStringLiteral("Error"), QString::fromUtf8(failure.what()));
            }
        };
        report();
        recordTime(QStringLiteral("setup"));
        searchStarted = true;
        bool gpuPipelineApplied = false;
        int gpuPipelineEvaluations = 0;
        if (pieces.size() > 1 && !recognitionCatalog.isEmpty() && !stopWork()) {
            const auto context = contextFor({}, {}, objective);
            for (const auto &replacement : replacementSeeds(objective.target, context, recognitionCatalog, stopWork, true)) {
                if (acceptable(replacement.polygons, objective)) {
                    pieces = {replacement};
                    report();
                    break;
                }
            }
        }
        recordTime(QStringLiteral("recognition"));
        finishStage(QStringLiteral("recognition"));
        if (options.adaptiveBudget && options.evaluationBudget >= kInitialSearchWork && !optimumReached
            && !stopped(cancelled) && pieces.size() <= kEarlyBoundaryRepairPieces
            && error(support(pieces), objective) <= objective.areaBudget * kNearBoundaryAreaRatio
            && catalog::subtract(support(pieces), objective.outer).isEmpty()
            && boundaryNeedsRepair(reductionStateFor(support(pieces), objective), objective)) {
            objective.evaluationLimit = std::min(stageLimit(activeBudget, WorkStage::Repair) / 2,
                objective.evaluations + kBoundaryRepairChunk);
            repairBoundaryDefects(&pieces, objective, primitives, stopWork, timing.automatic(), 0);
            report();
            recordTime(QStringLiteral("initialBoundaryRepair"));
            finishStage(QStringLiteral("initialBoundaryRepair"));
        }
#ifdef FLS_HAS_FILL_GPU
        if (objective.gpuRankingEnabled && !pieces.isEmpty() && !stopped(cancelled)
            && catalog::area(catalog::intersect(support(pieces), objective.target))
                >= catalog::area(objective.target) * kMinimumGpuSeedCoverage) {
            const int gpuStart = objective.evaluations;
            objective.evaluationLimit = stageLimit(activeBudget, WorkStage::Repair) / kGpuRepairBudgetDivisor;
            gpuPipelineApplied = optimizeGpu(&pieces, objective, primitives, options.shapeBudget, stopWork);
            gpuPipelineEvaluations = objective.evaluations - gpuStart;
        }
#endif
        if (gpuPipelineApplied || gpuPipelineEvaluations > 0) {
            report();
            recordTime(QStringLiteral("gpuPipeline"));
            finishStage(QStringLiteral("gpuPipeline"));
        }
        objective.evaluationLimit = stageLimit(activeBudget, WorkStage::Repair);
        if (pieces.size() > 1 && !stopWork()) {
            const auto original = pieces;
            const auto originalState = reductionStateFor(support(original), objective);
            const auto score = [&](const QVector<Piece> &candidate) {
                const auto coverage = support(candidate);
                if (!catalog::subtract(coverage, objective.outer).isEmpty()) {
                    return -std::numeric_limits<double>::infinity();
                }
                return kMissingWeight * catalog::area(catalog::intersect(coverage, objective.preferred))
                    - catalog::area(catalog::subtract(coverage, objective.target))
                    - kDeepErrorWeight * catalog::area(catalog::subtract(coverage, objective.outer))
                    - boundaryCost(coverage, objective);
            };
            double bestScore = score(pieces);
            for (double padding : {0.125, 0.25, 0.5, 0.75}) {
                auto trial = original;
                for (auto &piece : trial) {
                    QTransform expansion;
                    expansion.translate(piece.bounds.center().x(), piece.bounds.center().y());
                    expansion.scale(1 + 2 * padding / std::max(piece.bounds.width(), padding),
                        1 + 2 * padding / std::max(piece.bounds.height(), padding));
                    expansion.translate(-piece.bounds.center().x(), -piece.bounds.center().y());
                    piece = makePiece(primitiveFor(piece.placement.shapeId, primitives), piece.placement.transform * expansion);
                }
                const double candidateScore = score(trial);
                const auto after = reductionStateFor(support(trial), objective);
                if (candidateScore > bestScore && coverageMoveAllowed(after, originalState, objective)
                    && after.missingArea + after.spillArea <= std::max(objective.areaBudget,
                        originalState.missingArea + originalState.spillArea) + kScoreEpsilon) {
                    pieces = std::move(trial);
                    bestScore = candidateScore;
                }
            }
            report();
        }
        if (!stopWork()) {
            repairInteriorCoverage(&pieces, objective, primitives, options.shapeBudget,
                std::min(objective.evaluationLimit, objective.evaluations + kGpuExactTailTrials), stopWork);
            report();
        }
        const int repairLimit = objective.evaluationLimit;
        const int availableRepair = repairLimit - objective.evaluations;
        const int broadWork = availableRepair > kBroadRepairMinimumWork
            ? std::min(kBroadRepairWork, availableRepair / 8) : 0;
        const int broadStart = repairLimit - broadWork;
        objective.evaluationLimit = objective.evaluations + (broadStart - objective.evaluations) / 2;
        for (int pass = 0; pass < kRefitPasses && !stopWork(); ++pass) {
            refitFeasible(&pieces, objective, primitives, stopWork);
            report();
            if (acceptable(support(pieces), objective)) {
                break;
            }
        }
        objective.evaluationLimit = repairLimit;
        repairResiduals(&pieces, objective, searchCatalog, primitives,
            options.shapeBudget, broadStart, stopWork);
        report();
        consolidateRepairPatches(&pieces, objective, primitives, repairLimit, stopWork);
        report();
        if (!stopWork() && !acceptable(support(pieces), objective)) {
            refitFeasible(&pieces, objective, primitives, stopWork);
            report();
        }
        if (!acceptable(support(pieces), objective) && !incumbent.isEmpty()) {
            pieces = incumbent;
        }
        recordTime(QStringLiteral("initialRefit"));
        finishStage(QStringLiteral("repair"));
        reduceExact(QStringLiteral("exactEarlyReduction"), true);
        recordTime(QStringLiteral("earlyExactReduction"));
        objective.reductionBaseline = reductionStateFor(support(pieces), objective);
        objective.evaluationLimit = stageLimit(activeBudget, WorkStage::SpatialReduction);
        prune(&pieces, objective, stopWork);
        report();
        for (int round = 0; round < kMergeRounds && pieces.size() > 1 && !stopWork(); ++round) {
            bool reduced = false;
            const auto order = removalOrder(pieces, objective, stopWork);
            const auto before = reductionContext(pieces, objective);
            for (int trialIndex = 0; trialIndex < std::min(kDeletionTrials, static_cast<int>(order.size())); ++trialIndex) {
                if (stopWork()) {
                    break;
                }
                auto trial = pieces;
                const auto changed = trial[order[trialIndex]].bounds;
                trial.removeAt(order[trialIndex]);
                refitNeighborhood(&trial, changed, objective, primitives, stopWork);
                if (reductionAllowed(support(trial), before, objective)) {
                    pieces = std::move(trial);
                    reduced = true;
                    break;
                }
            }
            if (!reduced) {
                reduced = merge(&pieces, objective, searchCatalog, stopWork, false);
            }
            if (!reduced && !stopWork()) {
                reduced = merge(&pieces, objective, searchCatalog, stopWork, true);
            }
            if (!reduced) {
                break;
            }
            prune(&pieces, objective, stopWork);
            report();
        }
        finishStage(QStringLiteral("spatialReduction"));
        objective.evaluationLimit = stageLimit(activeBudget, WorkStage::ExposedReduction);
        fitBoundaryPairs(&pieces, objective, primitives,
            objective.evaluations + (objective.evaluationLimit - objective.evaluations) / 2, stopWork);
        report();
        int exposedMerges = 0;
        while (pieces.size() > 1 && !stopWork()
                && merge(&pieces, objective, searchCatalog, stopWork, false, true)) {
            ++exposedMerges;
            prune(&pieces, objective, stopWork);
            report();
        }
        result.diagnostics.insert(QStringLiteral("exposedBoundaryMerges"), exposedMerges);
        recordTime(QStringLiteral("compaction"));
        finishStage(QStringLiteral("exposedReduction"));
        objective.evaluationLimit = stageLimit(activeBudget, WorkStage::Polish);
        if (!incumbent.isEmpty()) {
            pieces = incumbent;
        }
        if (!pieces.isEmpty()) {
            auto polished = pieces;
            objective.boundaryWeight *= 4.0;
            refit(&polished, objective, primitives, stopWork, 1);
            const auto before = support(pieces);
            const auto after = support(polished);
            const bool preservesQuality = acceptable(after, objective)
                || (!acceptable(before, objective) && catalog::subtract(after, objective.outer).isEmpty()
                    && nonWorseningReduction(reductionStateFor(after, objective),
                        reductionStateFor(before, objective), objective.targetMetrics));
            if (preservesQuality
                && objective.boundary->energy(objective.boundary->measure(after))
                    < objective.boundary->energy(objective.boundary->measure(before))) {
                pieces = std::move(polished);
            }
        }
        recordTime(QStringLiteral("polish"));
        finishStage(QStringLiteral("polish"));
        reduceExact(QStringLiteral("exactFinalReduction"), false);
        recordTime(QStringLiteral("exactReduction"));
        if (pieces.size() > 1 && objective.evaluations < activeBudget
            && !stopped(cancelled)) {
            objective.evaluationLimit = activeBudget;
            compactSmallSupport(&pieces, objective, primitives,
                std::min(activeBudget, objective.evaluations + kGpuExactTailTrials), stopWork);
            report();
        }
        recordTime(QStringLiteral("smallSupportCompaction"));
        finishStage(QStringLiteral("smallSupportCompaction"));
        if (gpuPipelineApplied && pieces.size() > 1 && objective.evaluations < activeBudget
            && !stopped(cancelled)) {
            objective.evaluationLimit = std::min(activeBudget, objective.evaluations + kClusterCompactionTrials);
            compactClusters(&pieces, objective, primitives, objective.evaluationLimit, stopWork);
            report();
        }
        recordTime(QStringLiteral("clusterCompaction"));
        finishStage(QStringLiteral("clusterCompaction"));
        result.diagnostics.insert(QStringLiteral("clusterCompaction"), objective.clusterCompactionDiagnostics);
        if (gpuPipelineApplied && !pieces.isEmpty() && objective.evaluations < activeBudget
            && !stopped(cancelled)) {
            objective.evaluationLimit = std::min(activeBudget, objective.evaluations + kContourPolishTrials);
            polishContour(&pieces, objective, primitives, objective.evaluationLimit, stopWork);
            report();
        }
        recordTime(QStringLiteral("contourPolish"));
        finishStage(QStringLiteral("contourPolish"));
        result.diagnostics.insert(QStringLiteral("contourPolish"), objective.contourPolishDiagnostics);
        if (gpuPipelineApplied && pieces.size() > 1 && objective.evaluations < activeBudget
            && !stopped(cancelled)) {
            objective.evaluationLimit = activeBudget;
            compactSmallSupport(&pieces, objective, primitives,
                std::min(activeBudget, objective.evaluations + kGpuExactTailTrials), stopWork,
                kNeighborCompactionArea, kNeighborCompactionPadding, true);
            report();
        }
        recordTime(QStringLiteral("neighborCompaction"));
        finishStage(QStringLiteral("neighborCompaction"));
        QJsonArray rounds;
        int stagnantRounds = 0;
        int roundIndex = 0;
        while (options.adaptiveBudget && !optimumReached && !stopped(cancelled)
            && activeBudget < maximumBudget && stagnantRounds < kStagnantSearchRounds) {
            const double previousError = feasibilityCost(reductionStateFor(support(pieces), objective), objective);
            const int roundStart = objective.evaluations;
            const int previousCount = incumbent.isEmpty() ? options.shapeBudget + 1 : incumbent.size();
            activeBudget = static_cast<int>(std::min<std::int64_t>(maximumBudget,
                static_cast<std::int64_t>(activeBudget) * 2));
            objective.evaluationLimit = activeBudget;
            if (!incumbent.isEmpty())
                pieces = incumbent;
            objective.reductionBaseline = reductionStateFor(support(pieces), objective);
            if (incumbent.isEmpty()) {
                const int roundLimit = objective.evaluationLimit;
                if (!acceptableGeometry(support(pieces), objective)) {
                    objective.evaluationLimit = objective.evaluations
                        + (roundLimit - objective.evaluations) / 2;
                    repairInteriorCoverage(&pieces, objective, primitives, options.shapeBudget,
                        objective.evaluationLimit, stopWork);
                    repairResiduals(&pieces, objective, searchCatalog, primitives,
                        options.shapeBudget, objective.evaluationLimit, stopWork);
                    report();
                    objective.evaluationLimit = roundLimit;
                }
                const auto state = reductionStateFor(support(pieces), objective);
                if (!stopWork() && acceptableGeometry(state.coverage, objective) && boundaryNeedsRepair(state, objective)) {
                    objective.evaluationLimit = objective.evaluations
                        + (roundLimit - objective.evaluations) / 2;
                    repairBoundaryDefects(&pieces, objective, primitives, stopWork, timing.automatic(), roundIndex);
                    report();
                    objective.evaluationLimit = roundLimit;
                }
                if (!stopWork() && incumbent.isEmpty()) {
                    refitFeasible(&pieces, objective, primitives, stopWork);
                    report();
                }
            } else {
                prune(&pieces, objective, stopWork);
                report();
                while (pieces.size() > 1 && !stopWork()
                    && merge(&pieces, objective, searchCatalog, stopWork, roundIndex % 2 != 0, roundIndex % 2 == 0)) {
                    report();
                }
                compactSmallSupport(&pieces, objective, primitives, activeBudget, stopWork);
                report();
            }
            const int nextCount = incumbent.isEmpty() ? options.shapeBudget + 1 : incumbent.size();
            const bool improved = nextCount < previousCount
                || (incumbent.isEmpty()
                    && feasibilityCost(reductionStateFor(support(pieces), objective), objective) < previousError - kScoreEpsilon);
            stagnantRounds = improved ? 0 : stagnantRounds + 1;
            rounds.push_back(QJsonObject{{QStringLiteral("ceiling"), activeBudget},
                {QStringLiteral("evaluations"), objective.evaluations},
                {QStringLiteral("spent"), objective.evaluations - roundStart},
                {QStringLiteral("feasibilityCost"), feasibilityCost(reductionStateFor(support(pieces), objective), objective)},
                {QStringLiteral("verifiedCount"), incumbent.size()},
                {QStringLiteral("stagnantRounds"), stagnantRounds}});
            ++roundIndex;
        }
        if (!incumbent.isEmpty())
            pieces = incumbent;
        result.diagnostics.insert(QStringLiteral("adaptiveSearch"), QJsonObject{
            {QStringLiteral("enabled"), options.adaptiveBudget},
            {QStringLiteral("complexity"), budget.complexity},
            {QStringLiteral("initialEvaluations"), budget.initialEvaluations},
            {QStringLiteral("maximumEvaluations"), maximumBudget},
            {QStringLiteral("timeBudgetMilliseconds"), timing.budgetMilliseconds()},
            {QStringLiteral("refinementEstimateMilliseconds"), workTiming.budgetMilliseconds()},
            {QStringLiteral("deadlineReached"), deadlineReached},
            {QStringLiteral("rounds"), rounds},
            {QStringLiteral("stopReason"), stopped(userCancelled) ? QStringLiteral("cancelled")
                : optimumReached ? QStringLiteral("one shape")
                : deadlineReached ? QStringLiteral("time budget")
                : stagnantRounds >= kStagnantSearchRounds ? QStringLiteral("stagnation")
                : QStringLiteral("evaluation ceiling")}});
        const auto coverage = support(pieces);
        const auto missingInterior = catalog::subtract(objective.inner, coverage);
        result.diagnostics.insert(QStringLiteral("missingInteriorArea"), catalog::area(missingInterior));
        result.diagnostics.insert(QStringLiteral("smallSupportRemovals"), objective.smallSupportRemovals);
        result.diagnostics.insert(QStringLiteral("interiorRepair"), objective.interiorRepairDiagnostics);
        result.diagnostics.insert(QStringLiteral("boundaryRepairTimings"), objective.boundaryRepairTimings);
        result.diagnostics.insert(QStringLiteral("stageWork"), stageWork);
        result.diagnostics.insert(QStringLiteral("approximateReductions"), objective.approximateReductions);
        result.diagnostics.insert(QStringLiteral("exactReductions"), objective.exactReductions);
        result.diagnostics.insert(QStringLiteral("coverageOwnership"), objective.ownership.diagnostics());
#ifdef FLS_HAS_FILL_GPU
        if (objective.gpuRanker) {
            const auto stats = objective.gpuRanker->stats();
            result.diagnostics.insert(QStringLiteral("gpuRasterRank"), QJsonObject{
                {QStringLiteral("backend"), QString::fromLatin1(fill::gpuBackendName(fill::gpuBackend()))},
                {QStringLiteral("adapter"), QString::fromStdString(stats.adapter)},
                {QStringLiteral("error"), QString::fromStdString(stats.error)},
                {QStringLiteral("columns"), stats.columns},
                {QStringLiteral("rows"), stats.rows},
                {QStringLiteral("cellSize"), stats.cellSize},
                {QStringLiteral("calls"), stats.calls},
                {QStringLiteral("refinementPreparations"), stats.refinementPreparations},
                {QStringLiteral("refinementCalls"), stats.refinementCalls},
                {QStringLiteral("persistentPreparations"), stats.persistentPreparations},
                {QStringLiteral("persistentCommits"), stats.persistentCommits},
                {QStringLiteral("setupMilliseconds"), stats.setupMilliseconds},
                {QStringLiteral("evaluationMilliseconds"), stats.evaluationMilliseconds},
                {QStringLiteral("refinementMilliseconds"), stats.refinementMilliseconds},
                {QStringLiteral("fallbacks"), objective.gpuRankerFallbacks}});
        }
#endif
        result.diagnostics.insert(QStringLiteral("gpuRefinementBatches"),
            objective.gpuRefinementBatches);
        result.diagnostics.insert(QStringLiteral("gpuRefinementCandidates"),
            objective.gpuRefinementCandidates);
        result.diagnostics.insert(QStringLiteral("gpuRefinementCommits"),
            objective.gpuRefinementCommits);
        result.diagnostics.insert(QStringLiteral("gpuRefinementCheckpoints"),
            objective.gpuRefinementCheckpoints);
        result.diagnostics.insert(QStringLiteral("gpuPipelinePasses"),
            objective.gpuPipelinePasses);
        result.diagnostics.insert(QStringLiteral("gpuPipelinePruned"),
            objective.gpuPipelinePruned);
        result.diagnostics.insert(QStringLiteral("gpuPipelineRestores"),
            objective.gpuPipelineRestores);
        result.diagnostics.insert(QStringLiteral("gpuPipelineExpanded"),
            objective.gpuPipelineExpanded);
        result.diagnostics.insert(QStringLiteral("gpuGroupTrials"),
            objective.gpuGroupTrials);
        result.diagnostics.insert(QStringLiteral("gpuGroupReplacements"),
            objective.gpuGroupReplacements);
        result.diagnostics.insert(QStringLiteral("gpuEnvelopeRejected"),
            objective.gpuEnvelopeRejected);
        result.diagnostics.insert(QStringLiteral("gpuPipelineCandidate"),
            objective.gpuPipelineCandidate);
        result.diagnostics.insert(QStringLiteral("optimizerBackend"),
            gpuPipelineApplied ? QString::fromLatin1(fill::gpuBackendName(fill::gpuBackend())) + QStringLiteral(" raster + CPU exact")
            : QStringLiteral("CPU exact"));
        result.diagnostics.insert(QStringLiteral("gpuPipelineEvaluations"), gpuPipelineEvaluations);
        result.diagnostics.insert(QStringLiteral("ownershipMergeTrials"), objective.ownershipMergeTrials);
        result.diagnostics.insert(QStringLiteral("ownershipMerges"), objective.ownershipMerges);
        result.diagnostics.insert(QStringLiteral("reusePoolSize"), objective.replacementCandidates ? objective.replacementCandidates->size() : 0);
        result.diagnostics.insert(QStringLiteral("reusedCandidates"), objective.reusedCandidates);
        result.diagnostics.insert(QStringLiteral("reuseChecks"), objective.reuseChecks);
        result.diagnostics.insert(QStringLiteral("reusedMerges"), objective.reusedMerges);
        result.diagnostics.insert(QStringLiteral("reusedPairs"), objective.reusedPairs);
        result.diagnostics.insert(QStringLiteral("localContexts"), objective.localContexts);
        result.diagnostics.insert(QStringLiteral("localEvaluations"), objective.localEvaluations);
        result.diagnostics.insert(QStringLiteral("globalMoveChecks"), objective.globalMoveChecks);
        result.diagnostics.insert(QStringLiteral("jointRepairTrials"), objective.jointRepairTrials);
        result.diagnostics.insert(QStringLiteral("jointRepairs"), objective.jointRepairs);
        result.diagnostics.insert(QStringLiteral("repairClusters"), objective.repairClusters);
        result.diagnostics.insert(QStringLiteral("repairGroupReplacements"), objective.repairGroupReplacements);
        result.diagnostics.insert(QStringLiteral("repairBenefitRejected"), objective.repairBenefitRejected);
        result.diagnostics.insert(QStringLiteral("broadRepairTrials"), objective.broadRepairTrials);
        result.diagnostics.insert(QStringLiteral("broadRepairReplacements"), objective.broadRepairReplacements);
        result.diagnostics.insert(QStringLiteral("coverageRejected"), objective.coverageRejected);
        result.diagnostics.insert(QStringLiteral("coverageRejections"), objective.coverageRejections);
        result.diagnostics.insert(QStringLiteral("residualInsertions"), objective.residualInsertions);
        result.diagnostics.insert(QStringLiteral("residualConnectors"), objective.residualConnectors);
        result.diagnostics.insert(QStringLiteral("connectorDiagnostics"), objective.connectorDiagnostics);
        result.diagnostics.insert(QStringLiteral("neighborhoodRepairs"), objective.neighborhoodRepairs);
        result.diagnostics.insert(QStringLiteral("topologyRepairs"), objective.topologyRepairs);
        result.diagnostics.insert(QStringLiteral("feasibleCheckpoints"), objective.feasibleCheckpoints);
        result.diagnostics.insert(QStringLiteral("feasibleRestores"), objective.feasibleRestores);
        result.diagnostics.insert(QStringLiteral("jointBoundaryMoves"), objective.jointMoves);
        result.diagnostics.insert(QStringLiteral("jointCornerCorrections"), objective.jointCornerCorrections);
        result.diagnostics.insert(QStringLiteral("qualityReference"), QStringLiteral("matched observation support; raw protected corners"));
        result.fill.cancelled = stopped(userCancelled);
        result.fill.shapeLimit = options.shapeBudget;
        const Polygons visibleCoverage = visibleSupport(coverage, objective);
        result.fill.targetArea = catalog::area(objective.visibleTarget);
        result.fill.coveredArea = catalog::area(catalog::intersect(visibleCoverage, objective.visibleTarget));
        result.fill.outsideArea = catalog::area(catalog::subtract(visibleCoverage, objective.visibleTarget));
        result.fill.unfilled = catalog::painterPath(catalog::subtract(objective.visibleTarget, visibleCoverage));
        result.diagnostics.insert(QStringLiteral("history"), history);
        result.diagnostics.insert(QStringLiteral("boundaryAllowance"), options.boundaryAllowance);
        result.diagnostics.insert(QStringLiteral("areaErrorRatio"), options.areaErrorRatio);
        result.diagnostics.insert(QStringLiteral("leewayArea"), catalog::area(objective.leeway));
        result.diagnostics.insert(QStringLiteral("requiredTargetArea"), catalog::area(objective.target));
        result.diagnostics.insert(QStringLiteral("visibleTargetArea"), result.fill.targetArea);
        result.diagnostics.insert(QStringLiteral("inwardAllowance"), options.inwardAllowance);
        result.diagnostics.insert(QStringLiteral("fittingInwardAllowance"), objective.fittingInwardAllowance);
        result.diagnostics.insert(QStringLiteral("targetBoundary"), objective.boundary->diagnostics(objective.targetMetrics));
        result.diagnostics.insert(QStringLiteral("observationScale"), options.observationScale);
        result.diagnostics.insert(QStringLiteral("maximumExcessTurnLimit"), kMaximumExcessTurn);
        result.diagnostics.insert(QStringLiteral("maximumCornerAngleErrorLimit"), kMaximumExcessTurn);
        result.diagnostics.insert(QStringLiteral("cornerDistanceLimit"), objective.cornerAllowance);
        result.diagnostics.insert(QStringLiteral("cornerDefectLimit"), objective.defectLimit);
        result.diagnostics.insert(QStringLiteral("missingBeyondInward"), catalog::area(catalog::subtract(objective.target,
            catalog::expanded(coverage, objective.inwardAllowance))));
        const auto finalState = reductionStateFor(coverage, objective);
        result.diagnostics.insert(QStringLiteral("repairResidualArea"), catalog::area(
            repairResidual(finalState, objective.target, objective.inner, objective.targetMetrics)));
        result.diagnostics.insert(QStringLiteral("observedHoleDefectArea"), catalog::area(finalState.observedHoles));
        result.diagnostics.insert(QStringLiteral("outsideEnvelope"), catalog::area(catalog::subtract(coverage, objective.outer)));
        result.diagnostics.insert(QStringLiteral("boundaryQuality"), objective.boundary->diagnostics(
            objective.boundary->measure(visibleCoverage)));
        result.diagnostics.insert(QStringLiteral("boundaryEnergyLimit"), objective.qualityLimit);
        result.diagnostics.insert(QStringLiteral("qualityEvaluations"), objective.qualityEvaluations);
        result.diagnostics.insert(QStringLiteral("qualityBoundsRejected"), objective.qualityBoundsRejected);
        result.diagnostics.insert(QStringLiteral("qualityTimings"), objective.boundary->performance());
        result.diagnostics.insert(QStringLiteral("gpuGeometryTimings"), QJsonObject{
            {QStringLiteral("cornerContexts"), objective.gpuCornerContextNanoseconds / 1e6},
            {QStringLiteral("cornerPenalties"), objective.gpuCornerPenaltyNanoseconds / 1e6},
            {QStringLiteral("candidateGeometry"), objective.gpuCandidateGeometryNanoseconds / 1e6},
            {QStringLiteral("envelope"), objective.gpuEnvelopeNanoseconds / 1e6}});
        result.diagnostics.insert(QStringLiteral("gpuPipelineTimings"), objective.gpuPipelineTimings);
        result.diagnostics.insert(QStringLiteral("mergeRefinements"), objective.mergeRefinements);
        result.diagnostics.insert(QStringLiteral("evaluations"), objective.evaluations);
        result.diagnostics.insert(QStringLiteral("evaluationBudget"), options.evaluationBudget);
        result.diagnostics.insert(QStringLiteral("evaluationBudgetReached"), objective.evaluations >= options.evaluationBudget);
        result.diagnostics.insert(QStringLiteral("geometryModel"), QStringLiteral("triangle union, 1e-6 grid, reconstructed float transforms"));
        result.diagnostics.insert(QStringLiteral("displacementMetric"), QStringLiteral("asymmetric support distance, L-infinity world units"));
        QJsonObject histogram;
        for (const auto &piece : pieces) {
            const auto key = QString::number(piece.placement.shapeId);
            histogram[key] = histogram[key].toInt() + 1;
        }
        result.diagnostics.insert(QStringLiteral("shapeCounts"), histogram);
        const auto metrics = objective.boundary->measure(visibleCoverage);
        const double areaError = result.fill.targetArea - result.fill.coveredArea + result.fill.outsideArea;
        QStringList failedChecks;
        if (coverage.isEmpty()) {
            failedChecks.push_back(QStringLiteral("nonempty coverage"));
        }
        if (areaError > objective.areaBudget) {
            failedChecks.push_back(QStringLiteral("area error"));
        }
        if (!missingInterior.isEmpty()
            || result.diagnostics.value(QStringLiteral("missingBeyondInward")).toDouble() > 0) {
            failedChecks.push_back(QStringLiteral("interior coverage"));
        }
        if (result.diagnostics.value(QStringLiteral("outsideEnvelope")).toDouble() > 0) {
            failedChecks.push_back(QStringLiteral("outward margin"));
        }
        if (objective.boundary->energy(metrics) > objective.qualityLimit
            || metrics.maximumExcessTurn > kMaximumExcessTurn || metrics.cornerDefects > objective.defectLimit) {
            failedChecks.push_back(QStringLiteral("contour continuity"));
        }
        if (metrics.maximumCornerDistance > objective.cornerAllowance) {
            failedChecks.push_back(QStringLiteral("sharp-corner position"));
        }
        if (metrics.maximumCornerAngleError > kMaximumExcessTurn || metrics.unmatchedCorners > 0)
            failedChecks.push_back(QStringLiteral("sharp-corner correspondence"));
        if (metrics.components != objective.targetMetrics.components || metrics.holes != objective.targetMetrics.holes) {
            failedChecks.push_back(QStringLiteral("region topology"));
        }
        result.diagnostics.insert(QStringLiteral("failedChecks"), QJsonArray::fromStringList(failedChecks));
        result.diagnostics.insert(QStringLiteral("areaError"), areaError);
        result.diagnostics.insert(QStringLiteral("areaErrorLimit"), objective.areaBudget);
        result.diagnostics.insert(QStringLiteral("approximationVerified"), acceptable(coverage, objective));
        recordTime(QStringLiteral("verification"));
        if (!result.fill.cancelled) {
            for (const auto &piece : pieces) {
                result.fill.placements.push_back(piece.placement);
            }
        }
        if (!result.fill.cancelled && !acceptable(coverage, objective)) {
            throw std::runtime_error(QStringLiteral("Compact fit failed: %1. The outward margin does not relax the other limits.")
                .arg(failedChecks.join(QStringLiteral(", "))).toStdString());
        }
        if (pieces.size() > options.shapeBudget) {
            throw std::runtime_error("Compact fit exceeds the shape budget");
        }
    } catch (const std::exception &exception) {
        result.fill.error = QString::fromUtf8(exception.what());
        result.fill.cancelled = stopped(userCancelled);
        if (!options.retainFailedFill || result.fill.cancelled) {
            result.fill.placements.clear();
        }
    }
    result.diagnostics.insert(QStringLiteral("retainedAfterError"),
        !result.fill.error.isEmpty() && !result.fill.placements.isEmpty());
    result.fill.timedOut = deadlineReached;
    result.diagnostics.insert(QStringLiteral("stageMilliseconds"), timings);

    return result;
}

catalog::FillResult fillRegion(const PenFillRequest &request, const QVector<catalog::Primitive> &primitives,
    const FillOptions &options, const std::function<bool()> &cancelled,
    const std::function<void(int, double, double)> &progress) {
    SearchTiming timing(options.timeBudgetMilliseconds);

    return refineRegion(request, primitives, options, cancelled, progress, timing);
}

catalog::FillResult refineRegion(const PenFillRequest &request, const QVector<catalog::Primitive> &primitives,
    const FillOptions &options, const std::function<bool()> &cancelled,
    const std::function<void(int, double, double)> &progress, SearchTiming &timing) {
    return fitInObservationUnits(request, primitives, options, cancelled, progress, timing,
        [&](const PenFillRequest &workingRequest, const FillOptions &workingOptions,
            const std::function<void(int, double, double)> &workingProgress) {
            return solveRefinement(workingRequest, primitives, workingOptions, cancelled, workingProgress, timing);
        });
}

} // namespace gui::compact
