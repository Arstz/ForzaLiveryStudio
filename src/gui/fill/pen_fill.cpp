#include "pen_fill.h"
#include "fill_geometry.h"
#include "polygon_mesh.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <numeric>
#include <optional>

namespace gui {
namespace {

using fill_geometry::affineFromTriangles;
using fill_geometry::cross;
using fill_geometry::signedArea;
using fill_geometry::pathArea;

constexpr double kEpsilon = 1e-8;
constexpr double kIntersectionRoundoffFactor = 64.0;
constexpr int kCurveSamples = 32;
constexpr double kMinimumCurveCrossingSamples = 8.0;
constexpr double kMaximumCurveCrossingSamples = 128.0;
constexpr int kSquareShapeId = 101;
constexpr int kCircleShapeId = 102;
constexpr int kTriangleShapeId = 103;
constexpr int kHalfCircleShapeId = 109;
constexpr int kFangShapeId = 127;
constexpr int kConcaveArcShapeId = 129;
constexpr int kQuarterCircleShapeId = 130;
constexpr int kGarlicShapeId = 139;
constexpr int kToothShapeId = 2123;
constexpr double kConcaveArcInnerRadiusRatio = 0.65;
constexpr double kMaximumCurveOutsideRatio = 1e-5;
constexpr double kMaximumCoreOutsideRatio = 1e-5;
constexpr double kMaximumNegligiblePlacementAreaRatio = 1e-3;
constexpr double kMaximumDiscardedAreaRatio = 1e-3;
constexpr double kMaximumDiscardedThicknessRatio = 0.0025;
constexpr int kInteriorCoreSteps = 16;
constexpr int kChordContainmentSamples = 32;
constexpr double kMaximumTangentJump = 0.35;
constexpr double kMaximumCurvatureJump = 0.75;
constexpr double kMaximumSpanErrorRatio = 0.05;
constexpr int kSpanSamples = 64;
constexpr int kMaximumSpanEvaluations = 2048;

int curveEvaluationBudget(int segmentCount) {
    if (segmentCount > 384) {
        return 4;
    }
    if (segmentCount > 192) {
        return 8;
    }
    if (segmentCount > 96) {
        return 16;
    }
    if (segmentCount > 48) {
        return 32;
    }
    return kMaximumSpanEvaluations;
}

bool isAllowedPenShape(int shapeId) {
    return shapeId == kSquareShapeId
        || shapeId == kCircleShapeId
        || shapeId == kTriangleShapeId
        || shapeId == kHalfCircleShapeId
        || shapeId == kFangShapeId
        || shapeId == kConcaveArcShapeId
        || shapeId == kQuarterCircleShapeId
        || shapeId == kGarlicShapeId
        || shapeId == kToothShapeId;
}

bool isCurveShape(int shapeId) {
    return shapeId == kCircleShapeId
        || shapeId == kHalfCircleShapeId
        || shapeId == kFangShapeId
        || shapeId == kConcaveArcShapeId
        || shapeId == kQuarterCircleShapeId
        || shapeId == kGarlicShapeId
        || shapeId == kToothShapeId;
}

QPointF segmentPoint(const PenBoundarySegment &segment, double t) {
    return segment.point(t);
}

QVector<QPointF> sampleSegment(const PenBoundarySegment &segment, int samples) {
    QVector<QPointF> result;
    result.reserve(samples + 1);
    for (int i = 0; i <= samples; ++i) {
        result.push_back(segmentPoint(segment, static_cast<double>(i) / samples));
    }
    return result;
}

QPointF segmentDerivative(const PenBoundarySegment &segment, double t) {
    return segment.derivative(t);
}

double segmentCurvature(const PenBoundarySegment &segment, double t) {
    if (!segment.curved) {
        return 0.0;
    }
    const QPointF derivative = segmentDerivative(segment, t);
    const double speed = std::hypot(derivative.x(), derivative.y());
    if (speed <= kEpsilon) {
        return 0.0;
    }
    const QPointF second = segment.secondDerivative(t);
    return cross(derivative, second) / (speed * speed * speed);
}

bool isOutwardCurve(const PenBoundarySegment &segment, double orientationSign) {
    if (!segment.curved) {
        return false;
    }
    const QPointF chord = segment.end - segment.start;
    const QPointF chordMiddle = (segment.start + segment.end) * 0.5;
    const QPointF curveMiddle = segmentPoint(segment, 0.5);
    return cross(chord, curveMiddle - chordMiddle) * orientationSign < -kEpsilon;
}

double junctionSeparation(const PenBoundarySegment &left,
                          const PenBoundarySegment &right) {
    const QPointF incoming = segmentDerivative(left, 1.0);
    const QPointF outgoing = segmentDerivative(right, 0.0);
    const double incomingLength = std::hypot(incoming.x(), incoming.y());
    const double outgoingLength = std::hypot(outgoing.x(), outgoing.y());
    if (incomingLength <= kEpsilon || outgoingLength <= kEpsilon) {
        return std::numeric_limits<double>::max();
    }
    const double cosine = std::clamp(QPointF::dotProduct(incoming, outgoing)
                                         / (incomingLength * outgoingLength),
                                     -1.0,
                                     1.0);
    const double tangentJump = std::acos(cosine);
    const double leftCurvature = segmentCurvature(left, 1.0);
    const double rightCurvature = segmentCurvature(right, 0.0);
    const double curvatureScale = std::max({std::abs(leftCurvature),
                                            std::abs(rightCurvature),
                                            1.0 / std::max(1.0, (incomingLength + outgoingLength) * 0.5)});
    const double curvatureJump = std::abs(leftCurvature - rightCurvature) / curvatureScale;
    return tangentJump / kMaximumTangentJump
        + curvatureJump / kMaximumCurvatureJump;
}

bool curvatureBreak(const PenBoundarySegment &left,
                    const PenBoundarySegment &right) {
    const QPointF incoming = segmentDerivative(left, 1.0);
    const QPointF outgoing = segmentDerivative(right, 0.0);
    const double incomingLength = std::hypot(incoming.x(), incoming.y());
    const double outgoingLength = std::hypot(outgoing.x(), outgoing.y());
    if (incomingLength <= kEpsilon || outgoingLength <= kEpsilon) {
        return true;
    }
    const double cosine = std::clamp(QPointF::dotProduct(incoming, outgoing)
                                         / (incomingLength * outgoingLength),
                                     -1.0,
                                     1.0);
    if (std::acos(cosine) > kMaximumTangentJump) {
        return true;
    }
    const double leftCurvature = segmentCurvature(left, 1.0);
    const double rightCurvature = segmentCurvature(right, 0.0);
    if ((leftCurvature < -kEpsilon && rightCurvature > kEpsilon)
        || (leftCurvature > kEpsilon && rightCurvature < -kEpsilon)) {
        return true;
    }
    const double curvatureScale = std::max({std::abs(leftCurvature),
                                            std::abs(rightCurvature),
                                            1.0 / std::max(1.0, (incomingLength + outgoingLength) * 0.5)});
    return std::abs(leftCurvature - rightCurvature) / curvatureScale
        > kMaximumCurvatureJump;
}

QVector<QPointF> sampleSegmentSpan(const QVector<PenBoundarySegment> &segments,
                                   int first,
                                   int last) {
    const int segmentCount = last - first + 1;
    const int samplesPerSegment = std::clamp(kSpanSamples / std::max(1, segmentCount), 2, 8);
    QVector<QPointF> result;
    result.reserve(segmentCount * samplesPerSegment + 1);
    result.push_back(segments[first].start);
    for (int i = first; i <= last; ++i) {
        for (int sample = 1; sample <= samplesPerSegment; ++sample) {
            result.push_back(segmentPoint(segments[i],
                                          static_cast<double>(sample) / samplesPerSegment));
        }
    }
    return result;
}

QPolygonF flattenedContour(const PenContour &contour, int curvedSamples) {
    QPolygonF result;
    if (contour.segments.isEmpty()) {
        return result;
    }
    result.push_back(contour.segments.front().start);
    for (const PenBoundarySegment &segment : contour.segments) {
        const int samples = segment.curved ? curvedSamples : 1;
        for (int i = 1; i <= samples; ++i) {
            result.push_back(segmentPoint(segment, static_cast<double>(i) / samples));
        }
    }
    if (result.size() > 1 && result.front() == result.back()) {
        result.removeLast();
    }
    return result;
}

double distanceSquaredToSegment(const QPointF &point, const QPointF &a, const QPointF &b) {
    return fill_geometry::distanceSquaredToSegment(point, a, b, kEpsilon);
}

double segmentBow(const PenBoundarySegment &segment) {
    return std::sqrt(
        std::max(distanceSquaredToSegment(segment.control, segment.start, segment.end),
                 distanceSquaredToSegment(segment.control2, segment.start, segment.end)));
}

double distanceToPolygons(const QPointF &point, const QVector<QPolygonF> &polygons) {
    double best = std::numeric_limits<double>::max();
    for (const QPolygonF &polygon : polygons) {
        for (int i = 0; i < polygon.size(); ++i) {
            best = std::min(best,
                            distanceSquaredToSegment(point,
                                                     polygon[i],
                                                     polygon[(i + 1) % polygon.size()]));
        }
    }
    return best == std::numeric_limits<double>::max() ? best : std::sqrt(best);
}

bool lineIntersection(const QPointF &a,
                      const QPointF &b,
                      const QPointF &c,
                      const QPointF &d,
                      QPointF *intersection) {
    const QLineF first(a, b);
    const QLineF second(c, d);
    const auto result = first.intersects(second, intersection);
    if (result != QLineF::NoIntersection) return result == QLineF::BoundedIntersection;
    const QPointF direction = b - a;
    const double length = first.length();
    const double otherLength = second.length();
    const double extent = std::max({std::abs(a.x()), std::abs(a.y()), std::abs(b.x()), std::abs(b.y()),
                                    std::abs(c.x()), std::abs(c.y()), std::abs(d.x()), std::abs(d.y()), length, otherLength});
    const double roundoff = kIntersectionRoundoffFactor * std::numeric_limits<double>::epsilon() * extent;

    if (length == 0.0 || otherLength == 0.0) return false;
    if (std::abs(cross(c - a, direction)) > roundoff * length
        || std::abs(cross(d - a, direction)) > roundoff * length) return false;
    const double start = QPointF::dotProduct(c - a, direction) / (length * length);
    const double end = QPointF::dotProduct(d - a, direction) / (length * length);
    const double low = std::max(0.0, std::min(start, end));
    const double high = std::min(1.0, std::max(start, end));
    if (low > high + roundoff / length) return false;
    if (intersection != nullptr) *intersection = a + direction * ((low + high) * 0.5);

    return true;
}

struct SampledPenSegment {
    QVector<QPointF> points;
    QRectF bounds;
};

QVector<SampledPenSegment> sampleContourSegments(const QVector<PenBoundarySegment> &segments,
                                                std::optional<double> tolerance) {
    QVector<SampledPenSegment> sampled;
    sampled.reserve(segments.size());
    for (const auto &segment : segments) {
        int samples = kCurveSamples;
        if (tolerance) {
            const double sampleCount = 2.0 * std::ceil(std::sqrt(std::max(1.0, segment.flatness() / *tolerance)));
            samples = segment.curved
                ? static_cast<int>(std::clamp(sampleCount, kMinimumCurveCrossingSamples, kMaximumCurveCrossingSamples))
                : 1;
        }
        auto points = sampleSegment(segment, samples);
        QRectF bounds = QPolygonF(points).boundingRect();
        const double extent = std::max({std::abs(bounds.left()), std::abs(bounds.right()),
                                        std::abs(bounds.top()), std::abs(bounds.bottom()),
                                        bounds.width() + bounds.height()});
        const double padding = 2.0 * kIntersectionRoundoffFactor * std::numeric_limits<double>::epsilon() * extent;
        sampled.push_back({std::move(points), bounds.adjusted(-padding, -padding, padding, padding)});
    }

    return sampled;
}

bool penBoundsOverlap(const QRectF &first, const QRectF &last) {

    return first.left() <= last.right() && last.left() <= first.right()
        && first.top() <= last.bottom() && last.top() <= first.bottom();
}

QRectF unitedPenBounds(const QRectF &first, const QRectF &last) {

    return QRectF(QPointF(std::min(first.left(), last.left()), std::min(first.top(), last.top())),
                  QPointF(std::max(first.right(), last.right()), std::max(first.bottom(), last.bottom())));
}

class PenSegmentIndex {
public:
    explicit PenSegmentIndex(const QVector<SampledPenSegment> &segments)
        : segments_(segments), order_(segments.size()), bounds_(segments.size() * 4) {
        if (segments.isEmpty()) return;
        const auto extent = std::accumulate(std::next(segments.cbegin()), segments.cend(), segments.front().bounds,
            [](const QRectF &combined, const auto &segment) { return unitedPenBounds(combined, segment.bounds); });
        const bool horizontal = extent.width() >= extent.height();
        std::iota(order_.begin(), order_.end(), 0);
        std::sort(order_.begin(), order_.end(), [&](int first, int last) {
            const auto a = segments[first].bounds.center();
            const auto b = segments[last].bounds.center();

            return horizontal ? a.x() < b.x() : a.y() < b.y();
        });
        build(0, 0, static_cast<int>(order_.size()));
    }

    void find(const QRectF &bounds, int minimumIndex, QVector<int> &result) const {
        result.clear();
        if (order_.isEmpty()) return;
        appendOverlaps(bounds, minimumIndex, 0, 0, static_cast<int>(order_.size()), result);
        std::sort(result.begin(), result.end());
    }

private:
    QRectF build(int node, int first, int last) {
        if (last - first == 1) return bounds_[node] = segments_[order_[first]].bounds;
        const int middle = first + (last - first) / 2;
        const auto left = build(node * 2 + 1, first, middle);
        const auto right = build(node * 2 + 2, middle, last);

        return bounds_[node] = unitedPenBounds(left, right);
    }

    void appendOverlaps(const QRectF &bounds, int minimumIndex, int node, int first, int last,
                        QVector<int> &result) const {
        if (!penBoundsOverlap(bounds, bounds_[node])) return;
        if (last - first == 1) {
            if (order_[first] >= minimumIndex) result.push_back(order_[first]);
            return;
        }
        const int middle = first + (last - first) / 2;
        appendOverlaps(bounds, minimumIndex, node * 2 + 1, first, middle, result);
        appendOverlaps(bounds, minimumIndex, node * 2 + 2, middle, last, result);
    }

    const QVector<SampledPenSegment> &segments_;
    QVector<int> order_;
    QVector<QRectF> bounds_;
};


void appendPenCrossing(QVector<QPointF> &crossings, const QPointF &a, const QPointF &b,
                       const QPointF &c, const QPointF &d, double tolerance) {
    QPointF point;
    if (!lineIntersection(a, b, c, d, &point)) return;
    const bool duplicate = std::any_of(crossings.cbegin(), crossings.cend(), [&](const QPointF &existing) {
        return QLineF(existing, point).length() <= tolerance * 2.0;
    });
    if (!duplicate) crossings.push_back(point);
}

QVector<QPointF> contourCrossings(const QVector<PenBoundarySegment> &segments, double tolerance,
                                 const std::function<void()> &checkpoint) {
    const auto sampled = sampleContourSegments(segments, tolerance);
    const PenSegmentIndex spatialIndex(sampled);
    QVector<int> candidates;
    QVector<QPointF> crossings;
    const int lastSegment = static_cast<int>(sampled.size()) - 1;

    for (int index = 0; index < sampled.size(); ++index) {
        spatialIndex.find(sampled[index].bounds, index + 1, candidates);
        const auto &left = sampled[index].points;
        for (int sample = 0; sample + 1 < left.size(); ++sample) {
            if (checkpoint) checkpoint();
            const auto &a = left[sample];
            const auto &b = left[sample + 1];
            for (int next = sample + 2; next + 1 < left.size(); ++next) {
                appendPenCrossing(crossings, a, b, left[next], left[next + 1], tolerance);
            }
            for (const int other : candidates) {
                const auto &right = sampled[other].points;
                const bool adjacent = other == index + 1 || (index == 0 && other == lastSegment);
                for (int next = 0; next + 1 < right.size(); ++next) {
                    const auto &c = right[next];
                    const auto &d = right[next + 1];
                    if (adjacent && ((b - c).manhattanLength() <= tolerance
                        || (a - d).manhattanLength() <= tolerance
                        || (a - c).manhattanLength() <= tolerance
                        || (b - d).manhattanLength() <= tolerance)) continue;
                    appendPenCrossing(crossings, a, b, c, d, tolerance);
                }
            }
        }
    }

    return crossings;
}

QVector<QPointF> contourPairCrossings(
    const QVector<SampledPenSegment> &left,
    const QVector<SampledPenSegment> &right,
    double tolerance,
    const std::function<void()> &checkpoint) {
    const PenSegmentIndex spatialIndex(right);
    QVector<int> candidates;
    QVector<QPointF> crossings;
    for (int index = 0; index < left.size(); ++index) {
        if (checkpoint) checkpoint();
        spatialIndex.find(left[index].bounds, 0, candidates);
        const auto &leftPoints = left[index].points;
        for (const int other : candidates) {
            if (checkpoint) checkpoint();
            const auto &rightPoints = right[other].points;
            for (int first = 0; first + 1 < leftPoints.size(); ++first) {
                for (int last = 0; last + 1 < rightPoints.size(); ++last) {
                    appendPenCrossing(crossings, leftPoints[first], leftPoints[first + 1],
                                      rightPoints[last], rightPoints[last + 1], tolerance);
                }
            }
        }
    }

    return crossings;
}


QTransform centeredTransform(const QRectF &bounds,
                             const QPointF &center,
                             double scaleX,
                             double scaleY) {
    QTransform result;
    result.translate(center.x(), center.y());
    result.scale(scaleX, scaleY);
    result.translate(-bounds.center().x(), -bounds.center().y());
    return result;
}

QPolygonF primitiveHull(const PenPrimitive &primitive) {
    QVector<QPointF> points;
    for (const QPolygonF &contour : primitive.contours) {
        for (const QPointF &point : contour) {
            const bool duplicate = std::any_of(points.begin(), points.end(), [&](const QPointF &existing) {
                return QLineF(existing, point).length() <= kEpsilon;
            });
            if (!duplicate) {
                points.push_back(point);
            }
        }
    }
    if (points.size() < 3) {
        return {};
    }
    std::sort(points.begin(), points.end(), [](const QPointF &a, const QPointF &b) {
        if (a.x() != b.x()) {
            return a.x() < b.x();
        }
        return a.y() < b.y();
    });
    return fill_geometry::convexHullFromSortedPoints(points, kEpsilon);
}

PolygonMeshSources penMeshSources(const QVector<PenPrimitive> &primitives) {
    PolygonMeshSources sources;
    for (const PenPrimitive &primitive : primitives) {
        if (primitive.shapeId == kSquareShapeId) {
            sources.square = primitiveHull(primitive);
        } else if (primitive.shapeId == kCircleShapeId) {
            sources.circle = primitiveHull(primitive);
        } else if (primitive.shapeId == kTriangleShapeId) {
            sources.triangle = primitiveHull(primitive);
        }
    }
    return sources;
}

const PenPrimitive *primitiveForId(const QVector<PenPrimitive> &primitives, int shapeId) {
    for (const PenPrimitive &primitive : primitives) {
        if (primitive.shapeId == shapeId) {
            return &primitive;
        }
    }
    return nullptr;
}

bool discardNegligiblePlacements(
    QVector<PenPlacement> *placements,
    QPainterPath *coverage,
    const QVector<PenPrimitive> &primitives,
    const QPainterPath &target,
    double targetArea,
    double boundaryTolerance,
    const std::function<bool()> &cancelled) {
    if (placements->size() < 2 || targetArea <= kEpsilon) {
        return true;
    }
    struct Candidate {
        int index = -1;
        double area = 0.0;
    };

    QVector<QPainterPath> placementPaths;
    placementPaths.reserve(placements->size());
    for (const PenPlacement &placement : std::as_const(*placements)) {
        const PenPrimitive *primitive = primitiveForId(primitives, placement.shapeId);
        if (primitive == nullptr) {
            return true;
        }
        placementPaths.push_back(
            placement.transform.map(primitive->silhouette).simplified());
    }
    const double maximumPlacementArea =
        targetArea * kMaximumNegligiblePlacementAreaRatio;
    const double maximumDiscardedArea =
        targetArea * kMaximumDiscardedAreaRatio;
    const double baselineMissingArea =
        pathArea(target.subtracted(*coverage));
    const double baselineOutsideArea =
        pathArea(coverage->subtracted(target));
    const double booleanAreaNoise =
        std::max(kEpsilon, targetArea * 1e-8);
    const QRectF targetBounds = target.boundingRect();
    const double targetDiagonal =
        std::hypot(targetBounds.width(), targetBounds.height());
    const double maximumResidualThickness =
        std::max(boundaryTolerance * 4.0,
                 targetDiagonal * kMaximumDiscardedThicknessRatio);
    QVector<Candidate> candidates;
    QVector<bool> active(placements->size(), true);
    for (int i = 0; i < placements->size(); ++i) {
        if (cancelled && cancelled()) {
            return false;
        }
        const double placementArea = (*placements)[i].area;
        if (placementArea > maximumPlacementArea) {
            continue;
        }
        const QRectF placementBounds = placementPaths[i].boundingRect();
        const double placementDiameter =
            std::hypot(placementBounds.width(), placementBounds.height());
        const double placementThickness =
            placementArea * 2.0 / std::max(placementDiameter, kEpsilon);
        if (placementThickness <= maximumResidualThickness) {
            candidates.push_back({i, placementArea});
        }
    }
    std::sort(candidates.begin(),
              candidates.end(),
              [](const Candidate &left, const Candidate &right) {
        if (std::abs(left.area - right.area) > kEpsilon) {
            return left.area < right.area;
        }
        return left.index < right.index;
    });
    double discardedArea = 0.0;
    QVector<int> discardedIndices;
    for (const Candidate &candidate : std::as_const(candidates)) {
        if (discardedArea + candidate.area > maximumDiscardedArea + kEpsilon) {
            break;
        }
        active[candidate.index] = false;
        discardedArea += candidate.area;
        discardedIndices.push_back(candidate.index);
    }
    if (discardedIndices.isEmpty()) {
        return true;
    }
    const auto rebuiltCoverage = [&]() {
        QPainterPath result;
        result.setFillRule(Qt::WindingFill);
        for (int i = 0; i < placements->size(); ++i) {
            if (active[i]) {
                result = result.united(placementPaths[i]);
            }
        }
        return result;
    };
    const auto coverageIsSafe = [&](const QPainterPath &candidateCoverage) {
        const double missingArea =
            pathArea(target.subtracted(candidateCoverage));
        const double outsideArea =
            pathArea(candidateCoverage.subtracted(target));
        return missingArea <= baselineMissingArea + maximumDiscardedArea
                + booleanAreaNoise
            && outsideArea <= baselineOutsideArea + booleanAreaNoise;
    };
    QPainterPath retainedCoverage = rebuiltCoverage();
    if (cancelled && cancelled()) {
        return false;
    }
    if (!coverageIsSafe(retainedCoverage)) {
        int acceptedCount = 0;
        int rejectedCount = discardedIndices.size();
        QPainterPath acceptedCoverage;
        while (acceptedCount + 1 < rejectedCount) {
            if (cancelled && cancelled()) {
                return false;
            }
            const int trialCount = (acceptedCount + rejectedCount) / 2;
            active.fill(true);
            for (int i = 0; i < trialCount; ++i) {
                active[discardedIndices[i]] = false;
            }
            QPainterPath trialCoverage = rebuiltCoverage();
            if (coverageIsSafe(trialCoverage)) {
                acceptedCount = trialCount;
                acceptedCoverage = std::move(trialCoverage);
            } else {
                rejectedCount = trialCount;
            }
        }
        if (acceptedCount == 0) {
            if (cancelled && cancelled()) {
                return false;
            }
            active.fill(true);
            active[discardedIndices.front()] = false;
            acceptedCoverage = rebuiltCoverage();
            if (!coverageIsSafe(acceptedCoverage)) {
                return true;
            }
            acceptedCount = 1;
        }
        active.fill(true);
        for (int i = 0; i < acceptedCount; ++i) {
            active[discardedIndices[i]] = false;
        }
        retainedCoverage = std::move(acceptedCoverage);
        if (retainedCoverage.isEmpty()) {
            return true;
        }
    }
    QVector<PenPlacement> retained;
    retained.reserve(placements->size());
    for (int i = 0; i < placements->size(); ++i) {
        if (active[i]) {
            retained.push_back((*placements)[i]);
        }
    }
    *placements = std::move(retained);
    *coverage = std::move(retainedCoverage);

    return true;
}

struct CurvePlacement {
    PenPlacement placement;
    QPainterPath path;
    double boundaryError = 0.0;
    double outsideArea = 0.0;
    double insideArea = 0.0;
};

struct ArcProfile {
    QPointF start;
    QPointF middle;
    QPointF end;
    QPointF coreMiddle;
};

struct CurvePrimitive {
    const PenPrimitive *primitive = nullptr;
    QVector<ArcProfile> profiles;
};

QPointF supportPoint(const PenPrimitive &primitive, const QPointF &direction) {
    QPointF result;
    double bestProjection = std::numeric_limits<double>::lowest();
    for (const QPolygonF &contour : primitive.contours) {
        for (const QPointF &point : contour) {
            const double projection = QPointF::dotProduct(point, direction);
            if (projection > bestProjection) {
                bestProjection = projection;
                result = point;
            }
        }
    }
    return result;
}

QVector<ArcProfile> primitiveArcProfiles(const PenPrimitive &primitive) {
    QVector<ArcProfile> result;
    const QRectF bounds = primitive.bounds;
    if (primitive.shapeId == kHalfCircleShapeId) {
        result.push_back({{bounds.left(), bounds.bottom()},
                          {bounds.center().x(), bounds.top()},
                          {bounds.right(), bounds.bottom()},
                          {bounds.center().x(), bounds.bottom()}});
        return result;
    }
    const QPointF center(bounds.left(), bounds.bottom());
    if (primitive.shapeId == kQuarterCircleShapeId) {
        const double radiusX = bounds.width();
        const double radiusY = bounds.height();
        result.push_back({{center.x(), center.y() - radiusY},
                          {center.x() + radiusX / std::numbers::sqrt2,
                           center.y() - radiusY / std::numbers::sqrt2},
                          {center.x() + radiusX, center.y()},
                          center});
        return result;
    }
    if (primitive.shapeId == kConcaveArcShapeId) {
        const double innerRadiusX = bounds.width() * kConcaveArcInnerRadiusRatio;
        const double innerRadiusY = bounds.height() * kConcaveArcInnerRadiusRatio;
        result.push_back({{center.x(), center.y() - innerRadiusY},
                          {center.x() + innerRadiusX / std::numbers::sqrt2,
                           center.y() - innerRadiusY / std::numbers::sqrt2},
                          {center.x() + innerRadiusX, center.y()},
                          {center.x() + bounds.width() / std::numbers::sqrt2,
                           center.y() - bounds.height() / std::numbers::sqrt2}});
        return result;
    }
    if (primitive.shapeId != kFangShapeId
        && primitive.shapeId != kGarlicShapeId
        && primitive.shapeId != kToothShapeId) {
        return result;
    }
    constexpr int directions = 4;
    std::optional<ArcProfile> best;
    double bestDepthRatio = -1.0;
    for (int i = 0; i < directions; ++i) {
        const double angle = 2.0 * std::numbers::pi * i / directions;
        const QPointF axis(std::cos(angle), std::sin(angle));
        const QPointF perpendicular(-axis.y(), axis.x());
        ArcProfile profile{supportPoint(primitive, -axis - perpendicular),
                           supportPoint(primitive, -axis),
                           supportPoint(primitive, -axis + perpendicular),
                           supportPoint(primitive, axis)};
        if (std::abs(cross(profile.middle - profile.start,
                           profile.end - profile.start)) <= kEpsilon) {
            continue;
        }
        const QPointF chord = profile.end - profile.start;
        const double chordLength = std::hypot(chord.x(), chord.y());
        const double middleSide = cross(chord, profile.middle - profile.start);
        const double coreSide = cross(chord, profile.coreMiddle - profile.start);
        if (middleSide * coreSide >= 0.0 || chordLength <= kEpsilon) {
            continue;
        }
        const double depthRatio = std::abs(coreSide)
            / std::max(std::abs(middleSide), kEpsilon);
        if (depthRatio > bestDepthRatio) {
            bestDepthRatio = depthRatio;
            best = profile;
        }
    }
    if (best) {
        result.push_back(*best);
        result.push_back({best->end, best->middle, best->start, best->coreMiddle});
    }
    return result;
}

std::optional<QTransform> arcThroughPoints(const ArcProfile &profile,
                                           const QPointF &start,
                                           const QPointF &middle,
                                           const QPointF &end) {
    bool ok = false;
    const QTransform transform = affineFromTriangles(profile.start,
                                                      profile.middle,
                                                      profile.end,
                                                      start,
                                                      middle,
                                                      end,
                                                      kEpsilon,
                                                      &ok);
    return ok ? std::optional<QTransform>(transform) : std::nullopt;
}

QVector<QTransform> arcTransforms(const ArcProfile &profile,
                                  const QPointF &start,
                                  const QPointF &middle,
                                  const QPointF &end,
                                  double maximumInset) {
    const auto base = arcThroughPoints(profile, start, middle, end);
    if (!base) {
        return {};
    }
    QVector<QTransform> result{*base};
    QPointF inward = base->map(profile.coreMiddle) - middle;
    const double inwardLength = std::hypot(inward.x(), inward.y());
    if (inwardLength <= kEpsilon || maximumInset <= kEpsilon) {
        return result;
    }
    inward /= inwardLength;
    for (const double fraction : {0.25, 0.5, 0.75, 1.0}) {
        const QPointF offset = inward * (maximumInset * fraction);
        if (const auto transform = arcThroughPoints(profile,
                                                    start + offset,
                                                    middle + offset,
                                                    end + offset)) {
            result.push_back(*transform);
        }
    }
    return result;
}

std::optional<QTransform> circleThroughPoints(const PenPrimitive &primitive,
                                              const QPointF &a,
                                              const QPointF &b,
                                              const QPointF &c) {
    const double determinant = 2.0 * (a.x() * (b.y() - c.y())
                                      + b.x() * (c.y() - a.y())
                                      + c.x() * (a.y() - b.y()));
    if (std::abs(determinant) <= kEpsilon) {
        return std::nullopt;
    }
    const double a2 = QPointF::dotProduct(a, a);
    const double b2 = QPointF::dotProduct(b, b);
    const double c2 = QPointF::dotProduct(c, c);
    const QPointF center((a2 * (b.y() - c.y()) + b2 * (c.y() - a.y())
                          + c2 * (a.y() - b.y())) / determinant,
                         (a2 * (c.x() - b.x()) + b2 * (a.x() - c.x())
                          + c2 * (b.x() - a.x())) / determinant);
    const double radius = QLineF(center, a).length();
    if (!std::isfinite(radius) || radius <= kEpsilon) {
        return std::nullopt;
    }
    return centeredTransform(primitive.bounds,
                             center,
                             radius * 2.0 / std::max(primitive.bounds.width(), kEpsilon),
                             radius * 2.0 / std::max(primitive.bounds.height(), kEpsilon));
}

std::optional<QTransform> ellipseThroughCurve(const PenPrimitive &primitive,
                                              const QPointF &start,
                                              const QPointF &middle,
                                              const QPointF &end,
                                              bool lowerHalf) {
    const QPointF sourceStart(primitive.bounds.left(), primitive.bounds.center().y());
    const QPointF sourceMiddle(primitive.bounds.center().x(),
                               lowerHalf ? primitive.bounds.bottom() : primitive.bounds.top());
    const QPointF sourceEnd(primitive.bounds.right(), primitive.bounds.center().y());
    bool ok = false;
    const QTransform transform = affineFromTriangles(sourceStart,
                                                     sourceMiddle,
                                                     sourceEnd,
                                                     start,
                                                     middle,
                                                     end,
                                                     kEpsilon,
                                                     &ok);
    return ok ? std::optional<QTransform>(transform) : std::nullopt;
}

std::optional<QTransform> ellipseLeastSquares(const PenPrimitive &primitive,
                                              const QVector<QPointF> &samples) {
    if (samples.size() < 3) {
        return std::nullopt;
    }
    const QPointF start = samples.front();
    const QPointF end = samples.back();
    if (QLineF(start, end).length() <= kEpsilon) {
        return std::nullopt;
    }
    QVector<double> distances(samples.size(), 0.0);
    for (int i = 1; i < samples.size(); ++i) {
        distances[i] = distances[i - 1] + QLineF(samples[i - 1], samples[i]).length();
    }
    const double totalLength = distances.back();
    if (totalLength <= kEpsilon) {
        return std::nullopt;
    }
    const QPointF center = (start + end) * 0.5;
    const QPointF horizontal = (end - start) * 0.5;
    QPointF vertical;
    double denominator = 0.0;
    for (int i = 1; i + 1 < samples.size(); ++i) {
        const double parameter = distances[i] / totalLength;
        const double x = -std::cos(std::numbers::pi * parameter);
        const double y = std::sin(std::numbers::pi * parameter);
        vertical += (samples[i] - center - horizontal * x) * y;
        denominator += y * y;
    }
    if (denominator <= kEpsilon) {
        return std::nullopt;
    }
    vertical /= denominator;
    const QPointF sourceStart(primitive.bounds.left(), primitive.bounds.center().y());
    const QPointF sourceMiddle(primitive.bounds.center().x(), primitive.bounds.bottom());
    const QPointF sourceEnd(primitive.bounds.right(), primitive.bounds.center().y());
    bool ok = false;
    const QTransform transform = affineFromTriangles(sourceStart,
                                                     sourceMiddle,
                                                     sourceEnd,
                                                     start,
                                                     center + vertical,
                                                     end,
                                                     kEpsilon,
                                                     &ok);
    return ok ? std::optional<QTransform>(transform) : std::nullopt;
}

std::optional<CurvePlacement> evaluateCurvePlacement(const PenPrimitive &primitive,
                                                     const QVector<QPointF> &samples,
                                                     const QTransform &transform,
                                                     const QPainterPath &target,
                                                     double targetArea,
                                                     double maximumBoundaryError = std::numeric_limits<double>::max()) {
    if (!transform.isAffine() || std::abs(transform.determinant()) <= kEpsilon) {
        return std::nullopt;
    }
    CurvePlacement result;
    result.path = transform.map(primitive.silhouette).simplified();
    const double area = pathArea(result.path);
    if (area <= kEpsilon) {
        return std::nullopt;
    }
    const QVector<QPolygonF> boundaries = result.path.toSubpathPolygons();
    for (const QPointF &point : samples) {
        result.boundaryError = std::max(result.boundaryError,
                                        distanceToPolygons(point, boundaries));
        if (result.boundaryError > maximumBoundaryError) {
            return std::nullopt;
        }
    }
    result.insideArea = pathArea(result.path.intersected(target));
    result.outsideArea = std::max(0.0, area - result.insideArea);
    if (targetArea <= kEpsilon
        || result.outsideArea / targetArea > kMaximumCurveOutsideRatio) {
        return std::nullopt;
    }
    result.placement.shapeId = primitive.shapeId;
    result.placement.transform = transform;
    result.placement.area = area;
    return result;
}

bool betterCurvePlacement(const CurvePlacement &candidate, const CurvePlacement &best) {
    if (std::abs(candidate.insideArea - best.insideArea) > kEpsilon) {
        return candidate.insideArea > best.insideArea;
    }
    if (std::abs(candidate.boundaryError - best.boundaryError) > kEpsilon) {
        return candidate.boundaryError < best.boundaryError;
    }
    if (std::abs(candidate.outsideArea - best.outsideArea) > kEpsilon) {
        return candidate.outsideArea < best.outsideArea;
    }
    return candidate.placement.shapeId < best.placement.shapeId;
}

void considerCurveTransforms(const PenPrimitive &primitive,
                              const QVector<QPointF> &samples,
                              const QVector<QTransform> &transforms,
                              const QPainterPath &target,
                              double targetArea,
                              double maximumBoundaryError,
                              std::optional<CurvePlacement> *best) {
    for (const QTransform &transform : transforms) {
        const auto candidate = evaluateCurvePlacement(primitive,
                                                      samples,
                                                      transform,
                                                      target,
                                                      targetArea,
                                                      maximumBoundaryError);
        if (candidate && (!*best || betterCurvePlacement(*candidate, **best))) {
            *best = candidate;
        }
    }
}

std::optional<CurvePlacement> outwardCurvePlacement(const QVector<CurvePrimitive> &caps,
                                                     const PenBoundarySegment &segment,
                                                     const QPainterPath &target,
                                                     double targetArea,
                                                     double maximumBoundaryError) {
    const QVector<QPointF> samples = sampleSegment(segment, kCurveSamples);
    const QPointF middle = segmentPoint(segment, 0.5);
    std::optional<CurvePlacement> best;
    for (const CurvePrimitive &cap : caps) {
        const PenPrimitive *primitive = cap.primitive;
        QVector<QTransform> transforms;
        if (primitive->shapeId == kCircleShapeId) {
            if (const auto circleTransform = circleThroughPoints(*primitive,
                                                                 segment.start,
                                                                 middle,
                                                                 segment.end)) {
                transforms.push_back(*circleTransform);
            }
            for (bool lowerHalf : {false, true}) {
                if (const auto ellipseTransform = ellipseThroughCurve(*primitive,
                                                                      segment.start,
                                                                      middle,
                                                                      segment.end,
                                                                      lowerHalf)) {
                    transforms.push_back(*ellipseTransform);
                }
            }
        } else {
            for (const ArcProfile &profile : cap.profiles) {
                transforms += arcTransforms(profile,
                                            segment.start,
                                            middle,
                                            segment.end,
                                            maximumBoundaryError);
            }
        }
        considerCurveTransforms(*primitive, samples, transforms, target,
            targetArea, maximumBoundaryError, &best);
    }
    return best;
}

bool chordInsideTarget(const QPointF &start,
                       const QPointF &end,
                       const QPainterPath &target) {
    for (int i = 1; i < kChordContainmentSamples; ++i) {
        const double fraction =
            static_cast<double>(i) / kChordContainmentSamples;
        const QPointF point = start * (1.0 - fraction) + end * fraction;
        if (!target.contains(point)) {
            return false;
        }
    }
    return true;
}

std::optional<QPointF> interiorCorePoint(const PenBoundarySegment &segment,
                                         const QPainterPath &target) {
    const QPointF curveMiddle = segmentPoint(segment, 0.5);
    QVector<QPointF> candidates{segment.control, segment.control2,
                                (segment.control + segment.control2) * 0.5};
    const QPointF incoming = segment.derivative(0), outgoing = segment.derivative(1);
    const double determinant = cross(incoming, outgoing);
    if (std::abs(determinant) > 1e-9) {
        const double t = cross(segment.end - segment.start, outgoing) / determinant;
        const QPointF intersection = segment.start + incoming * t;
        if (QLineF(intersection, curveMiddle).length() < segment.controlLength() * 2)
            candidates.prepend(intersection);
    }
    for (const auto support : candidates)
        for (int step = 1; step <= kInteriorCoreSteps; ++step) {
            const QPointF candidate =
                curveMiddle + (support - curveMiddle) * (double(step) / kInteriorCoreSteps);
            if (target.contains(candidate) && chordInsideTarget(segment.start, candidate, target) &&
                chordInsideTarget(candidate, segment.end, target))
                return candidate;
        }
    return std::nullopt;
}

struct InwardCurvePlacement {
    CurvePlacement curve;
    QPointF coreMiddle;
};

std::optional<InwardCurvePlacement> inwardCurvePlacement(
    const QVector<CurvePrimitive> &arcs,
    const PenBoundarySegment &segment,
    const QPainterPath &target,
    double targetArea,
    double boundaryTolerance) {
    const QPointF middle = segmentPoint(segment, 0.5);
    QPolygonF controlPoints({segment.start, segment.control, segment.control2, segment.end});
    const QRectF bounds = controlPoints.boundingRect();
    const double diagonal = std::hypot(bounds.width(), bounds.height());
    const double maximumError = std::max(boundaryTolerance,
                                         diagonal * kMaximumSpanErrorRatio);
    const QVector<QPointF> samples = sampleSegment(segment, kCurveSamples);
    std::optional<InwardCurvePlacement> best;
    for (const CurvePrimitive &arc : arcs) {
        for (const ArcProfile &profile : arc.profiles) {
            for (const QTransform &transform : arcTransforms(profile,
                                                             segment.start,
                                                             middle,
                                                             segment.end,
                                                             maximumError)) {
                const auto placement = evaluateCurvePlacement(*arc.primitive,
                                                              samples,
                                                              transform,
                                                              target,
                                                              targetArea,
                                                              maximumError);
                if (!placement) {
                    continue;
                }
                const QPointF coreMiddle = transform.map(profile.coreMiddle);
                if (!target.contains(coreMiddle)
                    || !chordInsideTarget(segment.start, coreMiddle, target)
                    || !chordInsideTarget(coreMiddle, segment.end, target)) {
                    continue;
                }
                InwardCurvePlacement candidate{*placement, coreMiddle};
                if (!best || betterCurvePlacement(candidate.curve, best->curve)) {
                    best = std::move(candidate);
                }
            }
        }
    }
    return best;
}

std::optional<CurvePlacement> outwardSpanPlacement(const QVector<CurvePrimitive> &caps,
                                                    const QVector<PenBoundarySegment> &segments,
                                                   int first,
                                                   int last,
                                                   const QPainterPath &target,
                                                   double targetArea,
                                                   double maximumBoundaryError) {
    const QVector<QPointF> samples = sampleSegmentSpan(segments, first, last);
    if (!chordInsideTarget(samples.front(), samples.back(), target)) {
        return std::nullopt;
    }
    const QPointF middle = samples[samples.size() / 2];
    const QPointF chordMiddle = (samples.front() + samples.back()) * 0.5;
    std::optional<CurvePlacement> best;
    for (const CurvePrimitive &cap : caps) {
        const PenPrimitive *primitive = cap.primitive;
        QVector<QTransform> transforms;
        if (primitive->shapeId == kCircleShapeId) {
            if (const auto fit = ellipseLeastSquares(*primitive, samples)) {
                transforms.push_back(*fit);
            }
            if (const auto circleTransform = circleThroughPoints(*primitive,
                                                                 samples.front(),
                                                                 middle,
                                                                 samples.back())) {
                transforms.push_back(*circleTransform);
            }
            for (double scale : {0.80, 0.85, 0.90, 0.95, 1.0, 1.05}) {
                const QPointF apex = chordMiddle + (middle - chordMiddle) * scale;
                if (const auto ellipseTransform = ellipseThroughCurve(*primitive,
                                                                      samples.front(),
                                                                      apex,
                                                                      samples.back(),
                                                                      false)) {
                    transforms.push_back(*ellipseTransform);
                }
            }
        } else {
            for (const ArcProfile &profile : cap.profiles) {
                transforms += arcTransforms(profile,
                                            samples.front(),
                                            middle,
                                            samples.back(),
                                            maximumBoundaryError);
            }
        }
        considerCurveTransforms(*primitive, samples, transforms, target,
            targetArea, maximumBoundaryError, &best);
    }
    return best;
}

std::optional<PenBoundarySegment> mergedHalfCubic(const PenBoundarySegment &left,
                                                   const PenBoundarySegment &right) {
    if (!left.curved || !right.curved || QLineF(left.end, right.start).length() > 1e-8)
        return std::nullopt;
    PenBoundarySegment merged{left.start, left.start + (left.control - left.start) * 2,
        right.end, true, right.end + (right.control2 - right.end) * 2};
    const auto [first, second] = merged.split();
    const double tolerance = std::max(1.0, QLineF(merged.start, merged.end).length()) * 1e-7;
    if (QLineF(first.control, left.control).length() > tolerance
        || QLineF(first.control2, left.control2).length() > tolerance
        || QLineF(first.end, left.end).length() > tolerance
        || QLineF(second.control, right.control).length() > tolerance
        || QLineF(second.control2, right.control2).length() > tolerance)
        return std::nullopt;
    return merged;
}

QVector<PenBoundarySegment> curvatureOrderedSegments(const QVector<PenBoundarySegment> &segments,
                                                     double orientationSign) {
    if (segments.size() < 2) {
        return segments;
    }
    QVector<PenBoundarySegment> consolidated;
    consolidated.reserve(segments.size());
    for (int i = 0; i < segments.size(); ++i) {
        if (i + 1 < segments.size()) {
            if (auto merged = mergedHalfCubic(segments[i], segments[i + 1])) {
                consolidated.push_back(*merged);
                ++i;
                continue;
            }
        }
        consolidated.push_back(segments[i]);
    }
    if (consolidated.size() < 2)
        return consolidated;
    int seam = 0;
    double bestSeparation = -1.0;
    for (int i = 0; i < consolidated.size(); ++i) {
        const PenBoundarySegment &left = consolidated[(i + consolidated.size() - 1) % consolidated.size()];
        const PenBoundarySegment &right = consolidated[i];
        double separation = junctionSeparation(left, right);
        if (!isOutwardCurve(left, orientationSign)
            || !isOutwardCurve(right, orientationSign)) {
            separation += 1000.0;
        }
        if (separation > bestSeparation) {
            bestSeparation = separation;
            seam = i;
        }
    }
    QVector<PenBoundarySegment> result;
    result.reserve(consolidated.size());
    for (int i = 0; i < consolidated.size(); ++i) {
        result.push_back(consolidated[(seam + i) % consolidated.size()]);
    }
    return result;
}

struct CurveSpanPlacement {
    int first = 0;
    int last = 0;
    CurvePlacement curve;
};

struct CoreLayout {
    QVector<QPointF> points;
    QVector<int> spanAtStart;
};

enum class CoreFitKind {
    None,
    Span,
    InwardCurve,
};

struct SpanSelectionCost {
    bool valid = false;
    int fallbackSegments = 0;
    int placementCount = 0;
    double boundaryError = 0.0;
    double outsideArea = 0.0;
    int decision = -1;
};

bool betterSpanSelection(const SpanSelectionCost &candidate,
                         const SpanSelectionCost &best) {
    if (!best.valid) {
        return true;
    }
    if (candidate.fallbackSegments != best.fallbackSegments) {
        return candidate.fallbackSegments < best.fallbackSegments;
    }
    if (candidate.placementCount != best.placementCount) {
        return candidate.placementCount < best.placementCount;
    }
    if (std::abs(candidate.boundaryError - best.boundaryError) > kEpsilon) {
        return candidate.boundaryError < best.boundaryError;
    }
    return candidate.outsideArea < best.outsideArea;
}

QVector<CurveSpanPlacement> selectCurveSpans(const QVector<CurvePrimitive> &caps,
                                              const QVector<PenBoundarySegment> &segments,
                                             const QPainterPath &target,
                                             double targetArea,
                                             double orientationSign,
                                             double boundaryTolerance,
                                             const std::function<bool()> &cancelled,
                                             bool *wasCancelled) {
    const int count = segments.size();
    QVector<bool> outward(count, false);
    QVector<CurveSpanPlacement> candidates;
    QVector<QVector<int>> candidatesAt(count);
    QVector<int> outwardIndices;
    for (int i = 0; i < count; ++i) {
        outward[i] = isOutwardCurve(segments[i], orientationSign);
        if (outward[i]) {
            outwardIndices.push_back(i);
        }
    }
    std::sort(outwardIndices.begin(), outwardIndices.end(), [&](int left, int right) {
        const PenBoundarySegment &a = segments[left];
        const PenBoundarySegment &b = segments[right];
        const double aChord = QLineF(a.start, a.end).length();
        const double bChord = QLineF(b.start, b.end).length();
        const double aBow = segmentBow(a);
        const double bBow = segmentBow(b);
        const double aImportance = aChord * std::max(aBow, boundaryTolerance * 0.25);
        const double bImportance = bChord * std::max(bBow, boundaryTolerance * 0.25);
        if (std::abs(aImportance - bImportance) > kEpsilon) {
            return aImportance > bImportance;
        }
        return left < right;
    });
    const int maximumEvaluations = curveEvaluationBudget(count);
    const int maximumSingleEvaluations = count > 96
        ? maximumEvaluations * 2 / 3
        : maximumEvaluations;
    int evaluations = 0;
    for (const int i : std::as_const(outwardIndices)) {
        if (evaluations >= maximumSingleEvaluations) {
            break;
        }
        if (cancelled && cancelled()) {
            *wasCancelled = true;
            return {};
        }
        QPolygonF controlPoints(
            {segments[i].start, segments[i].control, segments[i].control2, segments[i].end});
        const QRectF bounds = controlPoints.boundingRect();
        const double diagonal = std::hypot(bounds.width(), bounds.height());
        const double maximumError = std::max(boundaryTolerance,
                                             diagonal * kMaximumSpanErrorRatio);
        ++evaluations;
        if (const auto placement = outwardCurvePlacement(caps,
                                                         segments[i],
                                                         target,
                                                         targetArea,
                                                         maximumError)) {
            candidatesAt[i].push_back(candidates.size());
            candidates.push_back({i, i, *placement});
        }
    }
    int runStart = 0;
    while (runStart < count) {
        while (runStart < count && !outward[runStart]) {
            ++runStart;
        }
        if (runStart >= count) {
            break;
        }
        int runEnd = runStart;
        while (runEnd + 1 < count
               && outward[runEnd + 1]
               && !curvatureBreak(segments[runEnd], segments[runEnd + 1])) {
            ++runEnd;
        }
        const int runLength = runEnd - runStart + 1;
        const int maximumSpanLength = std::min(runLength, count - 2);
        bool acceptedWholeRun = false;
        for (int spanLength = maximumSpanLength;
             spanLength >= 2 && evaluations < maximumEvaluations;
             --spanLength) {
            for (int first = runStart;
                 first + spanLength - 1 <= runEnd && evaluations < maximumEvaluations;
                 ++first) {
                if (cancelled && cancelled()) {
                    *wasCancelled = true;
                    return {};
                }
                const int last = first + spanLength - 1;
                QPolygonF spanControlPoints;
                for (int i = first; i <= last; ++i) {
                    spanControlPoints.push_back(segments[i].start);
                    spanControlPoints.push_back(segments[i].control);
                    spanControlPoints.push_back(segments[i].control2);
                    spanControlPoints.push_back(segments[i].end);
                }
                const QRectF bounds = spanControlPoints.boundingRect();
                const double diagonal = std::hypot(bounds.width(), bounds.height());
                const double maximumError = std::max(boundaryTolerance,
                                                     diagonal * kMaximumSpanErrorRatio);
                ++evaluations;
                const auto placement = outwardSpanPlacement(caps,
                                                             segments,
                                                             first,
                                                             last,
                                                             target,
                                                             targetArea,
                                                             maximumError);
                if (!placement) {
                    continue;
                }
                candidatesAt[first].push_back(candidates.size());
                candidates.push_back({first, last, *placement});
                acceptedWholeRun = first == runStart && last == runEnd;
            }
            if (acceptedWholeRun) {
                break;
            }
        }
        runStart = runEnd + 1;
    }
    QVector<SpanSelectionCost> costs(count + 1);
    costs[count].valid = true;
    for (int i = count - 1; i >= 0; --i) {
        SpanSelectionCost best = costs[i + 1];
        best.fallbackSegments += outward[i] ? 1 : 0;
        best.decision = -1;
        for (int candidateIndex : candidatesAt[i]) {
            const CurveSpanPlacement &candidate = candidates[candidateIndex];
            SpanSelectionCost cost = costs[candidate.last + 1];
            if (!cost.valid) {
                continue;
            }
            ++cost.placementCount;
            cost.boundaryError += candidate.curve.boundaryError;
            cost.outsideArea += candidate.curve.outsideArea;
            cost.decision = candidateIndex;
            if (betterSpanSelection(cost, best)) {
                best = cost;
            }
        }
        best.valid = true;
        costs[i] = best;
    }
    QVector<CurveSpanPlacement> selected;
    for (int i = 0; i < count;) {
        const int decision = costs[i].decision;
        if (decision < 0) {
            ++i;
            continue;
        }
        selected.push_back(candidates[decision]);
        i = candidates[decision].last + 1;
    }
    return selected;
}

std::optional<QVector<std::optional<InwardCurvePlacement>>> selectInwardCurves(
    const QVector<CurvePrimitive> &inwardCaps,
    const QVector<PenBoundarySegment> &segments,
    const QVector<bool> &spanCovered,
    const QPainterPath &target,
    double targetArea,
    double orientationSign,
    double boundaryTolerance,
    const std::function<bool()> &cancelled) {
    QVector<std::optional<InwardCurvePlacement>> inwardCurves(segments.size());
    QVector<int> inwardCandidates;
    for (int segmentIndex = 0; segmentIndex < segments.size(); ++segmentIndex) {
        if (segments[segmentIndex].curved
            && !spanCovered[segmentIndex]
            && !isOutwardCurve(segments[segmentIndex], orientationSign)) {
            inwardCandidates.push_back(segmentIndex);
        }
    }
    std::sort(inwardCandidates.begin(), inwardCandidates.end(), [&](int left, int right) {
        const PenBoundarySegment &a = segments[left];
        const PenBoundarySegment &b = segments[right];
        const double aImportance =
            QLineF(a.start, a.end).length() *
            std::max(segmentBow(a), boundaryTolerance * 0.25);
        const double bImportance =
            QLineF(b.start, b.end).length() *
            std::max(segmentBow(b), boundaryTolerance * 0.25);
        if (std::abs(aImportance - bImportance) > kEpsilon) {
            return aImportance > bImportance;
        }
        return left < right;
    });
    const int maximumInwardEvaluations = curveEvaluationBudget(segments.size());
    for (int candidateIndex = 0;
         candidateIndex < std::min(maximumInwardEvaluations,
                                   static_cast<int>(inwardCandidates.size()));
         ++candidateIndex) {
        if (cancelled && cancelled()) {
            return std::nullopt;
        }
        const int segmentIndex = inwardCandidates[candidateIndex];
        inwardCurves[segmentIndex] = inwardCurvePlacement(
            inwardCaps,
            segments[segmentIndex],
            target,
            targetArea,
            boundaryTolerance);
    }

    return inwardCurves;
}

struct LoopCurveSelection {
    QVector<CurveSpanPlacement> spans;
    QVector<int> spanAtStart;
    QVector<std::optional<InwardCurvePlacement>> inwardCurves;
    QString error;
};

LoopCurveSelection selectLoopCurves(const QVector<CurvePrimitive> &outwardCaps,
                                    const QVector<CurvePrimitive> &inwardCaps,
                                    const QVector<PenBoundarySegment> &segments,
                                    const QPainterPath &target,
                                    double targetArea,
                                    double orientationSign,
                                    double boundaryTolerance,
                                    const std::function<bool()> &cancelled) {
    LoopCurveSelection result;
    QVector<bool> spanCovered(segments.size(), false);
    bool selectionCancelled = false;

    result.spans = selectCurveSpans(outwardCaps, segments, target, targetArea,
        orientationSign, boundaryTolerance, cancelled, &selectionCancelled);
    if (selectionCancelled) {
        result.error = QStringLiteral("Pen curve-span selection timed out");
        return result;
    }
    result.spanAtStart.fill(-1, segments.size());
    for (int index = 0; index < result.spans.size(); ++index) {
        const auto &span = result.spans[index];
        result.spanAtStart[span.first] = index;
        for (int segment = span.first; segment <= span.last; ++segment) {
            spanCovered[segment] = true;
        }
    }
    auto inwardCurves = selectInwardCurves(inwardCaps, segments, spanCovered,
        target, targetArea, orientationSign, boundaryTolerance, cancelled);
    if (!inwardCurves) {
        result.error = QStringLiteral("Pen inward-curve selection timed out");
        return result;
    }
    result.inwardCurves = std::move(*inwardCurves);

    return result;
}

QVector<QPointF> normalizedCorePoints(const QVector<QPointF> &points) {
    QVector<QPointF> normalized;
    normalized.reserve(points.size());
    for (const QPointF &point : points) {
        if (normalized.isEmpty()
            || QLineF(normalized.back(), point).length() > kEpsilon) {
            normalized.push_back(point);
        }
    }
    if (normalized.size() > 1
        && QLineF(normalized.front(), normalized.back()).length() <= kEpsilon) {
        normalized.removeLast();
    }

    return normalized;
}

bool appendPenCorePlacements(const QVector<PolygonMeshPlacement> &placements,
                             const QVector<PenPrimitive> &primitives,
                             PenFillResult *result,
                             QPainterPath *coverage) {
    for (const PolygonMeshPlacement &placement : placements) {
        const PenPrimitive *primitive = primitiveForId(primitives, placement.shapeId);
        if (primitive == nullptr) {
            result->error = QStringLiteral("Pen core selected unavailable Primitive %1").arg(placement.shapeId);
            return false;
        }
        PenPlacement penPlacement;
        penPlacement.shapeId = placement.shapeId;
        penPlacement.transform = placement.transform;
        penPlacement.area = primitive->area * std::abs(placement.transform.determinant());
        penPlacement.coreEllipse = placement.shapeId == kCircleShapeId;
        result->placements.push_back(penPlacement);
        *coverage = coverage->united(placement.transform.map(primitive->silhouette));
    }

    return true;
}

PenFillResult finalizePenFill(PenFillResult result,
                              QPainterPath coverage,
                              const PenFillRequest &request,
                              const QVector<PenPrimitive> &primitives,
                              const QPainterPath &target,
                              const std::function<bool()> &cancelled) {
    if (result.placements.size() > result.shapeLimit) {
        result.error = QStringLiteral("Pen fill exceeded its shape limit");
        result.placements.clear();
        return result;
    }
    if (request.discardNegligiblePlacements
        && !discardNegligiblePlacements(&result.placements,
                                        &coverage,
                                        primitives,
                                        target,
                                        result.targetArea,
                                        request.boundaryTolerance,
                                        cancelled)) {
        result.placements.clear();
        result.cancelled = true;
        result.error = QStringLiteral("Pen placement cleanup timed out");
        return result;
    }
    result.coveredArea = pathArea(coverage.intersected(target));
    result.outsideArea = pathArea(coverage.subtracted(target));
    result.unfilled = target.subtracted(coverage);
    return result;
}

} // namespace

void splitCurvedHardSpans(QVector<PenPoint> &points) {
    if (points.size() < 2)
        return;
    for (int index = points.size() - 1; index >= 0; --index) {
        const int next = (index + 1) % points.size();
        const PenPoint &start = points[index], &end = points[next];
        if (start.kind != PenPointKind::Hard || end.kind != PenPointKind::Hard
            || !start.explicitHandles || !end.explicitHandles)
            continue;
        const FillBoundarySegment curve{start.position, start.position + start.outgoing,
            end.position, true, end.position + end.incoming};
        if (curve.flatness() <= 1e-9)
            continue;
        const auto [left, right] = curve.split();
        points[index].outgoing = left.control - left.start;
        points[next].incoming = right.control2 - right.end;
        points.insert(index + 1, {left.end, PenPointKind::Soft,
            left.control2 - left.end, right.control - right.start, true});
    }
    for (int index = 0; index < points.size(); ++index) {
        const int next = (index + 1) % points.size();
        if (points[index].kind == PenPointKind::Hard
            && points[next].kind == PenPointKind::Hard) {
            points[index].outgoing = {};
            points[next].incoming = {};
        }
    }
}

namespace {

PenBoundarySegment penSegment(const QVector<PenPoint> &points, int index, bool closed) {
    const int count = static_cast<int>(points.size());
    const int next = (index + 1) % count;
    const auto &first = points[index];
    const auto &last = points[next];
    const QPointF chord = last.position - first.position;
    const double length = std::hypot(chord.x(), chord.y());
    const auto tangent = [&](int anchor) {
        const int before = closed ? (anchor + count - 1) % count : std::max(0, anchor - 1);
        const int after = closed ? (anchor + 1) % count : std::min(count - 1, anchor + 1);
        const QPointF direction = points[after].position - points[before].position;
        const double magnitude = std::hypot(direction.x(), direction.y());

        return magnitude > 1e-12 ? direction / magnitude : QPointF{};
    };

    if (closed && first.kind == PenPointKind::Hard && last.kind == PenPointKind::Hard) {
        return {first.position, first.position + chord / 3, last.position,
                false, first.position + chord * (2.0 / 3.0)};
    }
    const QPointF control = first.position + (first.explicitHandles ? first.outgoing
        : first.kind == PenPointKind::Soft ? tangent(index) * (length / 3) : chord / 3);
    const QPointF control2 = last.position + (last.explicitHandles ? last.incoming
        : last.kind == PenPointKind::Soft ? -tangent(next) * (length / 3) : -chord / 3);
    const bool curved = QLineF(control, first.position + chord / 3).length() > 1e-9
        || QLineF(control2, last.position - chord / 3).length() > 1e-9;

    return {first.position, control, last.position, curved, control2};
}

QPainterPath penPathFromSegments(const QVector<PenPoint> &points,
                                 const QVector<PenBoundarySegment> &segments, bool closed) {
    QPainterPath path;

    if (points.isEmpty()) return path;
    path.moveTo(points.front().position);
    for (const auto &segment : segments) segment.appendTo(path);
    if (closed) path.closeSubpath();

    return path;
}

bool samePenPointGeometry(const PenPoint &first, const PenPoint &last) {
    const auto samePosition = [](const QPointF &a, const QPointF &b) {
        return a.x() == b.x() && a.y() == b.y();
    };

    return first.kind == last.kind && first.explicitHandles == last.explicitHandles
        && samePosition(first.position, last.position)
        && samePosition(first.incoming, last.incoming)
        && samePosition(first.outgoing, last.outgoing);
}

} // namespace

QVector<PenBoundarySegment> penSegments(const QVector<PenPoint> &points, bool closed) {
    QVector<PenBoundarySegment> result;
    const int count = static_cast<int>(points.size());

    if (count < 2) return result;
    const int segmentCount = closed ? count : count - 1;
    result.reserve(segmentCount);
    for (int index = 0; index < segmentCount; ++index) {
        result.push_back(penSegment(points, index, closed));
    }

    return result;
}

QPainterPath penPath(const QVector<PenPoint> &points, bool closed) {

    return penPathFromSegments(points, penSegments(points, closed), closed);
}

bool PenPathCache::update(const QVector<PenPoint> &points, bool closed) {
    if (closed == closed_ && points.constData() == points_.constData() && points.size() == points_.size()) return false;
    if (closed != closed_ || points.size() != points_.size()) {
        segments_ = penSegments(points, closed);
    } else if (!segments_.isEmpty()) {
        const int count = static_cast<int>(points.size());
        const int segmentCount = static_cast<int>(segments_.size());
        QVector<bool> dirty(segmentCount);
        bool changed = false;
        for (int index = 0; index < count; ++index) {
            if (samePenPointGeometry(points[index], points_.at(index))) continue;
            changed = true;
            for (int span = index - 2; span <= index + 1; ++span) {
                const int segment = closed ? (span + count) % count : span;
                if (segment >= 0 && segment < segmentCount) dirty[segment] = true;
            }
        }
        if (!changed) return false;
        for (int segment = 0; segment < segmentCount; ++segment) {
            if (dirty[segment]) segments_[segment] = penSegment(points, segment, closed);
        }
    }
    points_ = points;
    closed_ = closed;
    pathDirty_ = true;

    return true;
}

const QPainterPath &PenPathCache::path() const {
    if (pathDirty_) {
        path_ = penPathFromSegments(points_, segments_, closed_);
        pathDirty_ = false;
    }

    return path_;
}


void materializePenHandles(QVector<PenPoint> &points, bool closed) {
    if (std::all_of(points.cbegin(), points.cend(), [](const PenPoint &point) {
        return point.explicitHandles;
    })) return;
    const auto segments = penSegments(points, closed);
    if (segments.isEmpty())
        return;
    for (int i = 0; i < points.size(); ++i) {
        if (points[i].explicitHandles)
            continue;
        if (i < segments.size())
            points[i].outgoing = segments[i].control - points[i].position;
        if (i > 0 || closed)
            points[i].incoming =
                segments[(i + segments.size() - 1) % segments.size()].control2 - points[i].position;
        points[i].explicitHandles = true;
    }
}

void transformPenPoint(PenPoint &point, const QTransform &transform) {
    const QPointF position = transform.map(point.position);
    point.incoming = transform.map(point.position + point.incoming) - position;
    point.outgoing = transform.map(point.position + point.outgoing) - position;
    point.position = position;
}

void insertPenAnchor(QVector<PenPoint> &points, int insertIndex, const QPointF &nearPoint) {
    if (points.size() < 2)
        return;
    const int next = insertIndex % points.size(),
              previous = (next + points.size() - 1) % points.size();
    const auto segment = penSegments(points)[previous];
    double bestT = 0.5, bestDistance = std::numeric_limits<double>::max();
    for (int i = 1; i < 128; ++i) {
        const double t = i / 128.0, distance = QLineF(segment.point(t), nearPoint).length();
        if (distance < bestDistance) {
            bestDistance = distance;
            bestT = t;
        }
    }
    double lo = std::max(0.001, bestT - 1.0 / 128), hi = std::min(0.999, bestT + 1.0 / 128);
    for (int i = 0; i < 50; ++i) {
        const double a = (2 * lo + hi) / 3, b = (lo + 2 * hi) / 3;
        if (QLineF(segment.point(a), nearPoint).length() <
            QLineF(segment.point(b), nearPoint).length())
            hi = b;
        else
            lo = a;
    }
    // Freeze automatic handles before splitting, preserving every adjacent span.
    const auto segments = penSegments(points);
    for (int i = 0; i < points.size(); ++i) {
        points[i].outgoing = segments[i].curved ? segments[i].control - points[i].position
                                                : (segments[i].end - points[i].position) / 3;
        const auto &before = segments[(i + points.size() - 1) % points.size()];
        points[i].incoming = before.curved ? before.control2 - points[i].position
                                           : (before.start - points[i].position) / 3;
        points[i].explicitHandles = true;
    }
    auto [left, right] = segment.split((lo + hi) * 0.5);
    if (!segment.curved) {
        left.control = left.start + (left.end - left.start) / 3;
        left.control2 = left.start + (left.end - left.start) * (2.0 / 3);
        right.control = right.start + (right.end - right.start) / 3;
        right.control2 = right.start + (right.end - right.start) * (2.0 / 3);
    }
    points[previous].outgoing = left.control - left.start;
    points[next].incoming = right.control2 - right.end;
    points.insert(insertIndex, {left.end, PenPointKind::Soft, left.control2 - left.end,
                                right.control - right.start, true});
}

namespace {

PenContour buildPenContourLoop(const QVector<PenPoint> &points, double flatnessTolerance,
                               const std::function<void()> &checkpoint, PenPathCache *geometry) {
    PenContour result;
    if (points.size() < 3) {
        result.error = QStringLiteral("A Pen path needs at least three points");
        return result;
    }
    for (const auto &point : points) {
        for (const QPointF value : {point.position, point.incoming, point.outgoing}) {
            if (!std::isfinite(value.x()) || !std::isfinite(value.y())) {
                result.error = QStringLiteral("The Pen path contains non-finite coordinates");
                return result;
            }
        }
    }
    if (geometry != nullptr) {
        geometry->update(points, true);
        result.segments = geometry->segments();
        result.path = geometry->path();
    } else {
        result.segments = penSegments(points);
        result.path = penPathFromSegments(points, result.segments, true);
    }
    result.path.setFillRule(Qt::WindingFill);
    if (result.segments.size() < 2) {
        result.path = {};
        result.segments.clear();
        result.error = QStringLiteral("The Pen path has no fillable area");
        return result;
    }
    result.crossings = contourCrossings(result.segments, std::max(flatnessTolerance, 1e-5), checkpoint);
    if (!result.crossings.isEmpty()) {
        result.error = QStringLiteral("The Pen path crosses itself");
        return result;
    }
    if (pathArea(result.path) <= kEpsilon) {
        result.path = {};
        result.segments.clear();
        result.error = QStringLiteral("The Pen path has no fillable area");
        return result;
    }
    result.loops.push_back({result.path, result.segments, PenLoopKind::Outer});
    return result;
}

} // namespace

PenContour buildPenContour(const QVector<PenPoint> &points, double flatnessTolerance,
                           const std::function<void()> &checkpoint) {

    return buildPenContourLoop(points, flatnessTolerance, checkpoint, nullptr);
}

PenContour buildPenContour(const QVector<PenLoop> &loops, double flatnessTolerance,
                           const std::function<void()> &checkpoint, QVector<PenPathCache> *geometry) {
    PenContour result;
    if (loops.isEmpty()) {
        result.error = QStringLiteral("A Pen contour needs an outer path");
        return result;
    }

    int outerIndex = -1;
    for (int loopIndex = 0; loopIndex < loops.size(); ++loopIndex) {
        if (loops[loopIndex].kind != PenLoopKind::Outer) {
            continue;
        }
        if (outerIndex >= 0) {
            result.error = QStringLiteral("A Pen contour can only have one outer path");
            return result;
        }
        outerIndex = loopIndex;
    }
    if (outerIndex < 0) {
        result.error = QStringLiteral("A Pen contour needs an outer path");
        return result;
    }
    if (outerIndex != 0) {
        result.error = QStringLiteral("The outer Pen path must be the first boundary");
        return result;
    }

    result.loops.reserve(loops.size());
    if (geometry != nullptr) geometry->resize(loops.size());
    for (int loopIndex = 0; loopIndex < loops.size(); ++loopIndex) {
        if (checkpoint) checkpoint();
        auto *loopGeometry = geometry != nullptr ? &(*geometry)[loopIndex] : nullptr;
        PenContour loop = buildPenContourLoop(loops[loopIndex].points, flatnessTolerance, checkpoint, loopGeometry);
        if (!loop.valid()) {
            result.crossings += loop.crossings;
            result.error = loop.error.isEmpty()
                ? QStringLiteral("Invalid Pen contour boundary")
                : loop.error;
            return result;
        }
        result.loops.push_back({loop.path, loop.segments, loops[loopIndex].kind});
        result.segments += loop.segments;
    }

    const PenContourLoop &outer = result.loops[outerIndex];
    for (int leftIndex = 0; leftIndex < result.loops.size(); ++leftIndex) {
        if (leftIndex == outerIndex) {
            continue;
        }
        const PenContourLoop &cutout = result.loops[leftIndex];
        if (cutout.kind != PenLoopKind::Cutout
            || cutout.segments.isEmpty()
            || !outer.path.contains(cutout.segments.front().start)) {
            result.error = QStringLiteral("A Pen cutout must be inside the outer path");
            return result;
        }
        for (int rightIndex = leftIndex + 1;
             rightIndex < result.loops.size(); ++rightIndex) {
            if (checkpoint) checkpoint();
            if (rightIndex == outerIndex) {
                continue;
            }
            if (cutout.path.intersects(result.loops[rightIndex].path)
                || cutout.path.contains(result.loops[rightIndex].segments.front().start)
                || result.loops[rightIndex].path.contains(cutout.segments.front().start)) {
                result.error = QStringLiteral("Pen cutouts cannot overlap or contain one another");
                return result;
            }
        }
    }

    QVector<QVector<SampledPenSegment>> sampledLoops;
    if (result.loops.size() > 1) {
        for (const auto &loop : std::as_const(result.loops)) {
            sampledLoops.push_back(sampleContourSegments(loop.segments, std::nullopt));
        }
    }
    for (int leftIndex = 0; leftIndex < sampledLoops.size(); ++leftIndex) {
        for (int rightIndex = leftIndex + 1;
             rightIndex < sampledLoops.size(); ++rightIndex) {
            result.crossings += contourPairCrossings(
                sampledLoops[leftIndex], sampledLoops[rightIndex],
                std::max(flatnessTolerance, 1e-5), checkpoint);
        }
    }
    if (!result.crossings.isEmpty()) {
        result.error = QStringLiteral("Pen contour boundaries cross");
        return result;
    }

    const auto flattenedLoop = [](const PenContourLoop &loop) {
        PenContour contour;
        contour.segments = loop.segments;
        return flattenedContour(contour, 16);
    };
    const double outerOrientation = signedArea(flattenedLoop(result.loops[outerIndex]));
    result.path.setFillRule(Qt::WindingFill);
    for (int loopIndex = 0; loopIndex < result.loops.size(); ++loopIndex) {
        const PenContourLoop &loop = result.loops[loopIndex];
        const QPolygonF flattened = flattenedLoop(loop);
        const bool sameOrientation = signedArea(flattened) * outerOrientation >= 0.0;
        const bool reverse = loop.kind == PenLoopKind::Cutout
            ? sameOrientation
            : !sameOrientation;
        result.path.addPath(reverse ? loop.path.toReversed() : loop.path);
    }
    if (pathArea(result.path) <= kEpsilon) {
        result.path = {};
        result.error = QStringLiteral("The Pen contour has no fillable area");
    }

    return result;
}

PenPrimitive buildPenPrimitive(int shapeId, const ShapeGeometry &geometry) {
    PenPrimitive result;
    result.shapeId = shapeId;
    result.silhouette.setFillRule(Qt::WindingFill);
    for (const ShapeTriangle &triangle : geometry.triangles) {
        if (triangle.alpha0 <= 0.0 && triangle.alpha1 <= 0.0 && triangle.alpha2 <= 0.0) {
            continue;
        }
        QPolygonF polygon({triangle.p0, triangle.p1, triangle.p2});
        if (signedArea(polygon) < 0.0) {
            std::swap(polygon[1], polygon[2]);
        }
        result.silhouette.addPolygon(polygon);
        result.silhouette.closeSubpath();
    }
    if (result.silhouette.isEmpty()) {
        result.silhouette.addRect(QRectF(-geometry.width * 0.5,
                                        -geometry.height * 0.5,
                                        geometry.width,
                                        geometry.height));
    }
    result.silhouette = result.silhouette.simplified();
    result.silhouette.setFillRule(Qt::WindingFill);
    result.contours = result.silhouette.toSubpathPolygons();
    result.bounds = result.silhouette.boundingRect();
    result.area = pathArea(result.silhouette);
    return result;
}

QVector<PenPrimitive> buildPenPrimitiveCatalog(const ShapeGeometryStore &geometry,
                                               int firstShapeId,
                                               int lastShapeId) {
    QVector<PenPrimitive> result;
    for (int shapeId = firstShapeId; shapeId <= lastShapeId; ++shapeId) {
        if (!isAllowedPenShape(shapeId)) {
            continue;
        }
        const ShapeGeometry *shape = geometry.shape(shapeId);
        if (shape == nullptr) {
            continue;
        }
        PenPrimitive primitive = buildPenPrimitive(shapeId, *shape);
        if (!primitive.silhouette.isEmpty() && primitive.area > kEpsilon) {
            result.push_back(std::move(primitive));
        }
    }
    return result;
}

PenFillResult fillPenPath(const PenFillRequest &request,
                         const std::function<bool()> &cancelled) {
    PenFillResult result;
    if (request.boundaryTolerance <= 0.0 || !std::isfinite(request.boundaryTolerance)) {
        result.error = QStringLiteral("Pen boundary tolerance must be positive");
        return result;
    }
    QVector<PenPrimitive> primitives;
    for (const PenPrimitive &primitive : request.primitives) {
        if (isAllowedPenShape(primitive.shapeId)) {
            primitives.push_back(primitive);
        }
    }
    QVector<PenLoop> loops = request.loops;
    if (loops.isEmpty() && !request.points.isEmpty()) {
        loops.push_back({request.points, PenLoopKind::Outer});
    }
    const PenContour contour = buildPenContour(
        loops, request.boundaryTolerance * 0.25);
    if (!contour.valid()) {
        result.error = contour.error.isEmpty() ? QStringLiteral("Invalid Pen contour") : contour.error;
        return result;
    }
    int pointCount = 0;
    for (const PenLoop &loop : loops) {
        pointCount += loop.points.size();
    }
    result.targetArea = pathArea(contour.path);
    result.shapeLimit = pointCount * 2;
    const PolygonMeshSources meshSources = penMeshSources(primitives);
    QVector<CurvePrimitive> outwardCaps;
    QVector<CurvePrimitive> inwardCaps;
    for (const PenPrimitive &primitive : primitives) {
        if (!isCurveShape(primitive.shapeId)) {
            continue;
        }
        CurvePrimitive candidate{&primitive, primitiveArcProfiles(primitive)};
        outwardCaps.push_back(candidate);
        if (primitive.shapeId == kFangShapeId
            || primitive.shapeId == kConcaveArcShapeId
            || primitive.shapeId == kGarlicShapeId
            || primitive.shapeId == kToothShapeId) {
            inwardCaps.push_back(std::move(candidate));
        }
    }
    if (!meshSources.valid() || outwardCaps.isEmpty() || inwardCaps.isEmpty()) {
        result.error = QStringLiteral("Pen Primitive geometry is unavailable");
        return result;
    }

    if (loops.size() > 1) {
        QVector<QVector<QPointF>> coreContours;
        coreContours.reserve(contour.loops.size());
        QPainterPath coverage;
        coverage.setFillRule(Qt::WindingFill);
        for (const PenContourLoop &loop : contour.loops) {
            PenContour loopContour;
            loopContour.segments = loop.segments;
            const QPolygonF flattened = flattenedContour(loopContour, 16);
            double orientationSign = signedArea(flattened) >= 0.0 ? 1.0 : -1.0;
            if (loop.kind == PenLoopKind::Cutout) {
                orientationSign *= -1.0;
            }
            const QVector<PenBoundarySegment> segments =
                curvatureOrderedSegments(loop.segments, orientationSign);
            const auto curves = selectLoopCurves(outwardCaps, inwardCaps, segments,
                contour.path, result.targetArea, orientationSign, request.boundaryTolerance, cancelled);
            if (!curves.error.isEmpty()) {
                result.cancelled = true;
                result.error = curves.error;
                return result;
            }
            const auto &curveSpans = curves.spans;
            const auto &inwardCurves = curves.inwardCurves;
            const auto &spanAtStart = curves.spanAtStart;
            QVector<QPointF> corePoints;
            corePoints.push_back(segments.front().start);
            for (int segmentIndex = 0; segmentIndex < segments.size();) {
                const int spanIndex = spanAtStart[segmentIndex];
                if (spanIndex >= 0) {
                    const CurveSpanPlacement &span = curveSpans[spanIndex];
                    result.placements.push_back(span.curve.placement);
                    coverage = coverage.united(span.curve.path);
                    corePoints.push_back(segments[span.last].end);
                    segmentIndex = span.last + 1;
                    continue;
                }
                const PenBoundarySegment &segment = segments[segmentIndex];
                if (inwardCurves[segmentIndex]) {
                    result.placements.push_back(inwardCurves[segmentIndex]->curve.placement);
                    coverage = coverage.united(inwardCurves[segmentIndex]->curve.path);
                    corePoints.push_back(inwardCurves[segmentIndex]->coreMiddle);
                } else if (segment.curved
                           && !chordInsideTarget(segment.start,
                                                 segment.end,
                                                 contour.path)) {
                    const auto point = interiorCorePoint(segment, contour.path);
                    corePoints.push_back(point ? *point
                                               : (segment.control + segment.control2) * 0.5);
                }
                corePoints.push_back(segment.end);
                ++segmentIndex;
            }
            QVector<QPointF> normalized = normalizedCorePoints(corePoints);
            if (normalized.size() < 3) {
                result.error = QStringLiteral("The Pen contour left no polygonal core");
                result.placements.clear();
                return result;
            }
            coreContours.push_back(std::move(normalized));
        }

        PolygonMeshRequest meshRequest;
        meshRequest.sources = meshSources;
        meshRequest.mergeSquares = false;
        meshRequest.contours = std::move(coreContours);
        const PolygonMeshResult mesh = meshPolygon(meshRequest, cancelled);
        if (mesh.cancelled || (cancelled && cancelled())) {
            result.placements.clear();
            result.cancelled = true;
            result.error = QStringLiteral("Pen core mesh timed out");
            return result;
        }
        if (!mesh.error.isEmpty()) {
            result.placements.clear();
            result.error = QStringLiteral("Could not fill the Pen core: %1").arg(mesh.error);
            return result;
        }
        const QVector<PolygonMeshPlacement> corePlacements = optimizePolygonMeshWithEllipses(
            mesh.placements, meshSources, mesh.contour, cancelled);
        if (!appendPenCorePlacements(corePlacements, primitives, &result, &coverage)) {
            result.placements.clear();
            return result;
        }
        return finalizePenFill(std::move(result), std::move(coverage), request,
                               primitives, contour.path, cancelled);
    }
    const QPolygonF flattened = flattenedContour(contour, 16);
    const double orientationSign = signedArea(flattened) >= 0.0 ? 1.0 : -1.0;
    const QVector<PenBoundarySegment> segments = curvatureOrderedSegments(contour.segments,
                                                                          orientationSign);
    const auto curves = selectLoopCurves(outwardCaps, inwardCaps, segments,
        contour.path, result.targetArea, orientationSign, request.boundaryTolerance, cancelled);
    if (!curves.error.isEmpty()) {
        result.cancelled = true;
        result.error = curves.error;
        return result;
    }
    const auto &curveSpans = curves.spans;
    const auto &inwardCurves = curves.inwardCurves;
    QVector<bool> activeSpans(curveSpans.size(), true);
    QVector<bool> activeInwardCurves(segments.size(), false);
    for (int i = 0; i < inwardCurves.size(); ++i) {
        activeInwardCurves[i] = inwardCurves[i].has_value();
    }
    const auto coreLayout = [&](const QVector<bool> &enabledSpans,
                                const QVector<bool> &enabledInwardCurves) {
        CoreLayout layout;
        layout.spanAtStart.fill(-1, segments.size());
        QVector<bool> activeSpanCovered(segments.size(), false);
        int activeSpanCount = 0;
        int activeInwardCount = 0;
        int activeRemovedVertices = 0;
        for (int spanIndex = 0; spanIndex < curveSpans.size(); ++spanIndex) {
            if (!enabledSpans[spanIndex]) {
                continue;
            }
            const CurveSpanPlacement &span = curveSpans[spanIndex];
            layout.spanAtStart[span.first] = spanIndex;
            activeRemovedVertices += span.last - span.first;
            ++activeSpanCount;
            for (int i = span.first; i <= span.last; ++i) {
                activeSpanCovered[i] = true;
            }
        }
        QHash<int, QPointF> interiorCorePoints;
        QVector<int> activeMidpointCandidates;
        for (int i = 0; i < segments.size(); ++i) {
            if (enabledInwardCurves[i]) {
                ++activeInwardCount;
            } else if (segments[i].curved && !activeSpanCovered[i]) {
                const QPointF curveMiddle = segmentPoint(segments[i], 0.5);
                if (chordInsideTarget(segments[i].start,
                                      segments[i].end,
                                      contour.path)) {
                    activeMidpointCandidates.push_back(i);
                } else if (chordInsideTarget(segments[i].start,
                                             curveMiddle,
                                             contour.path)
                           && chordInsideTarget(curveMiddle,
                                                segments[i].end,
                                                contour.path)) {
                    interiorCorePoints.insert(i, curveMiddle);
                } else {
                    const auto point = interiorCorePoint(segments[i], contour.path);
                    if (point) {
                        interiorCorePoints.insert(i, *point);
                    } else {
                        interiorCorePoints.insert(i, (segments[i].control + segments[i].control2) *
                                                         0.5);
                    }
                }
            }
        }
        const int capCount = activeSpanCount + activeInwardCount;
        const int baseVertices = segments.size() - activeRemovedVertices
            + activeInwardCount + interiorCorePoints.size();
        const int maximumCoreVertices = std::max(3, result.shapeLimit - capCount + 2);
        const int midpointBudget = std::max(0, maximumCoreVertices - baseVertices);
        std::sort(activeMidpointCandidates.begin(),
                  activeMidpointCandidates.end(),
                  [&](int a, int b) {
            const PenBoundarySegment &left = segments[a];
            const PenBoundarySegment &right = segments[b];
            const double leftCurvature = segmentBow(left);
            const double rightCurvature = segmentBow(right);
            if (std::abs(leftCurvature - rightCurvature) > kEpsilon) {
                return leftCurvature > rightCurvature;
            }
            return a < b;
        });
        QSet<int> midpointSegments;
        for (int i = 0;
             i < std::min(midpointBudget, static_cast<int>(activeMidpointCandidates.size()));
             ++i) {
            midpointSegments.insert(activeMidpointCandidates[i]);
        }
        layout.points.push_back(segments.front().start);
        for (int i = 0; i < segments.size();) {
            const int spanIndex = layout.spanAtStart[i];
            if (spanIndex >= 0) {
                const CurveSpanPlacement &span = curveSpans[spanIndex];
                layout.points.push_back(segments[span.last].end);
                i = span.last + 1;
                continue;
            }
            const PenBoundarySegment &segment = segments[i];
            if (enabledInwardCurves[i]) {
                layout.points.push_back(inwardCurves[i]->coreMiddle);
            } else if (interiorCorePoints.contains(i)) {
                layout.points.push_back(interiorCorePoints.value(i));
            } else if (segment.curved && midpointSegments.contains(i)) {
                layout.points.push_back(segmentPoint(segment, 0.5));
            }
            layout.points.push_back(segment.end);
            ++i;
        }
        layout.points = normalizedCorePoints(layout.points);

        return layout;
    };
    CoreLayout layout = coreLayout(activeSpans, activeInwardCurves);
    PolygonContour coreContour = buildPolygonContour(layout.points);
    const double maximumCoreOutsideArea =
        std::max(1e-6, result.targetArea * kMaximumCoreOutsideRatio);
    const auto coreOutsideArea = [&](const PolygonContour &candidateContour) {
        if (!candidateContour.valid()) {
            return std::numeric_limits<double>::max();
        }
        return pathArea(candidateContour.path.subtracted(contour.path));
    };
    double outsideCoreArea = coreOutsideArea(coreContour);
    while (!coreContour.valid() || outsideCoreArea > maximumCoreOutsideArea) {
        CoreFitKind bestKind = CoreFitKind::None;
        int bestIndex = -1;
        int bestCrossingCount = std::numeric_limits<int>::max();
        double bestOutsideArea = std::numeric_limits<double>::max();
        CoreLayout bestLayout;
        PolygonContour bestContour;
        const auto consider = [&](CoreFitKind kind, int index) {
            CoreLayout candidateLayout = coreLayout(activeSpans, activeInwardCurves);
            PolygonContour candidateContour = buildPolygonContour(candidateLayout.points);
            const double candidateOutsideArea =
                coreOutsideArea(candidateContour);
            const int crossingCount = candidateContour.crossings.size();
            if (crossingCount < bestCrossingCount
                || (crossingCount == bestCrossingCount
                    && candidateOutsideArea < bestOutsideArea)) {
                bestKind = kind;
                bestIndex = index;
                bestCrossingCount = crossingCount;
                bestOutsideArea = candidateOutsideArea;
                bestLayout = std::move(candidateLayout);
                bestContour = std::move(candidateContour);
            }
        };
        const auto considerRemovals = [&](QVector<bool> &enabled, CoreFitKind kind) {
            for (int i = 0; i < enabled.size()
                 && (bestCrossingCount != 0
                     || bestOutsideArea > maximumCoreOutsideArea); ++i) {
                if (!enabled[i]) {
                    continue;
                }
                enabled[i] = false;
                consider(kind, i);
                enabled[i] = true;
                if (cancelled && cancelled()) {
                    return false;
                }
            }

            return true;
        };
        if (!considerRemovals(activeSpans, CoreFitKind::Span)
            || !considerRemovals(activeInwardCurves, CoreFitKind::InwardCurve)) {
            result.cancelled = true;
            result.error = QStringLiteral("Pen core repair timed out");
            return result;
        }
        if (bestKind == CoreFitKind::None) {
            break;
        }
        if (bestKind == CoreFitKind::Span) {
            activeSpans[bestIndex] = false;
        } else {
            activeInwardCurves[bestIndex] = false;
        }
        layout = std::move(bestLayout);
        coreContour = std::move(bestContour);
        outsideCoreArea = bestOutsideArea;
    }
    if (layout.points.size() < 3) {
        result.error = QStringLiteral("The Pen contour left no polygonal core");
        return result;
    }
    if (!coreContour.valid()) {
        result.error = coreContour.error.isEmpty()
            ? QStringLiteral("The Pen core is invalid")
            : QStringLiteral("Could not fill the Pen core: %1").arg(coreContour.error);
        return result;
    }
    if (outsideCoreArea > maximumCoreOutsideArea) {
        result.error = QStringLiteral("The Pen core could not remain within its contour");
        return result;
    }
    QPainterPath coverage;
    coverage.setFillRule(Qt::WindingFill);
    for (int i = 0; i < segments.size();) {
        const int spanIndex = layout.spanAtStart[i];
        if (spanIndex >= 0) {
            const CurveSpanPlacement &span = curveSpans[spanIndex];
            result.placements.push_back(span.curve.placement);
            coverage = coverage.united(span.curve.path);
            i = span.last + 1;
            continue;
        }
        if (activeInwardCurves[i]) {
            result.placements.push_back(inwardCurves[i]->curve.placement);
            coverage = coverage.united(inwardCurves[i]->curve.path);
        }
        ++i;
    }
    PolygonMeshRequest meshRequest;
    meshRequest.points = layout.points;
    meshRequest.sources = meshSources;
    meshRequest.mergeSquares = true;
    const PolygonMeshResult mesh = meshPolygon(meshRequest, cancelled);
    if (mesh.cancelled || (cancelled && cancelled())) {
        result.placements.clear();
        result.cancelled = true;
        result.error = QStringLiteral("Pen core mesh timed out");
        return result;
    }
    if (!mesh.error.isEmpty()) {
        result.error = QStringLiteral("Could not fill the Pen core: %1").arg(mesh.error);
        return result;
    }
    const QVector<PolygonMeshPlacement> corePlacements = optimizePolygonMeshWithEllipses(
        mesh.placements, meshSources, mesh.contour, cancelled);
    if (cancelled && cancelled()) {
        result.placements.clear();
        result.cancelled = true;
        result.error = QStringLiteral("Pen core ellipse selection timed out");
        return result;
    }
    if (!appendPenCorePlacements(corePlacements, primitives, &result, &coverage)) {
        return result;
    }
    return finalizePenFill(std::move(result), std::move(coverage), request,
                           primitives, contour.path, cancelled);
}

} // namespace gui
