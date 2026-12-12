#include "lining_fill.h"
#include "thin_fit.h"
#include "compact_fit_catalog_internal.h"
#include "fill_geometry.h"
#include "lining_score.h"
#include "fill_gpu_backend.h"

#include <QVarLengthArray>
#include <clipper2/clipper.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numeric>
#include <optional>
#include <tuple>

namespace gui {
namespace {

using catalog::Polygons;
using fill_geometry::cross;
using lining::Edge;
using lining::Job;
using lining::Sample;
using lining::Score;

constexpr double kCurveTolerance = 0.25;
constexpr double kWidthTolerance = 0.5;
constexpr double kMaximumGuideReach = 0.5 + kWidthTolerance * 0.5 + kCurveTolerance;
constexpr int kProfileSections = 33;
constexpr int kFitSections = 13;
constexpr int kVerificationSections = 33;
constexpr int kDensePredecessors = 6;
constexpr int kChainAlternatives = 12;
constexpr int kRefinementAlternatives = 6;
constexpr int kRoundedJoinAlternatives = 2;
constexpr int kMaximumVerificationSections = 512;

QPointF unit(const QPointF &point) {
    const double length = std::hypot(point.x(), point.y());

    return length > catalog::kVerificationClearance ? point / length : QPointF();
}

QPointF normal(const QPointF &direction) {
    return {-direction.y(), direction.x()};
}

double component(const QPointF &point, const QPointF &axis) {
    return QPointF::dotProduct(point, axis);
}

lining::Point numeric(const QPointF &point) {
    return {point.x(), point.y()};
}

bool fits(const Score &score) {
    return score.gaps == 0 && score.deviation <= kCurveTolerance && score.widthError <= kWidthTolerance;
}

auto scoreKey(const Score &score, double placementPenalty) {
    return std::tuple(score.gaps, !fits(score), score.ribbonError + placementPenalty,
                      score.ribbonError, score.deviation, score.widthError);
}

struct GuidePoint {
    QPointF center;
    QPointF direction;
    double width = 0.0;
};

Sample probe(const GuidePoint &point, double widthRatio = 1.0, double length = 0.0) {
    return {numeric(point.center), numeric(normal(point.direction) * point.width), widthRatio, length / point.width};
}

struct Knot {
    QPointF center;
    double width = 0.0;
    double distance = 0.0;
    bool hard = false;
};

class Guide {
public:
    Guide(const QVector<PenPoint> &points, double width) {
        const auto segments = buildLiningStroke(points, width);
        if (segments.isEmpty()) {
            return;
        }
        knots_.push_back({segments.front().centerline.start, segments.front().startWidth, 0.0, true});
        for (qsizetype index = 0; index < segments.size(); ++index) {
            const auto &segment = segments[index];
            const auto [first, second] = segment.centerline.split();
            const double middleWidth = std::midpoint(segment.startWidth, segment.endWidth);
            append(first, segment.startWidth, middleWidth);
            append(second, middleWidth, segment.endWidth);
            knots_.back().hard = points[index + 1].kind == PenPointKind::Hard;
        }
    }

    int last() const { return static_cast<int>(knots_.size()) - 1; }
    const Knot &operator[](int index) const { return knots_[index]; }

    GuidePoint at(double distance) const {
        const auto next = std::upper_bound(knots_.cbegin(), knots_.cend(), distance,
            [](double position, const Knot &knot) { return position < knot.distance; });
        const auto index = std::clamp<qsizetype>(next - knots_.cbegin(), 1, knots_.size() - 1);
        const auto &first = knots_[index - 1];
        const auto &last = knots_[index];
        const double fraction = (distance - first.distance) / (last.distance - first.distance);
        const auto chord = last.center - first.center;

        return {first.center + chord * fraction, unit(chord),
                std::lerp(first.width, last.width, std::clamp(fraction, 0.0, 1.0))};
    }

    QPointF direction(int index, bool outgoing) const {
        const int first = std::clamp(outgoing ? index : index - 1, 0, last() - 1);

        return unit(knots_[first + 1].center - knots_[first].center);
    }

    double joinReach(int index, int step, const QPointF &axis) const {
        const auto &origin = knots_[index];
        const double limit = origin.width * (kCurveTolerance + kMaximumGuideReach);
        double previousDistance = 0.0;
        double previousError = 0.0;
        for (int next = index + step; next >= 0 && next <= last(); next += step) {
            const auto &knot = knots_[next];
            const auto offset = knot.center - origin.center;
            const double distance = component(offset, axis);
            const double error = cross(axis, offset) / knot.width;
            if (distance <= previousDistance) {
                break;
            }
            if (std::abs(error) > kCurveTolerance) {
                const double edge = std::copysign(kCurveTolerance, error);
                const double fraction = (edge - previousError) / (error - previousError);
                return std::min(limit, std::lerp(previousDistance, distance, fraction));
            }
            if (distance >= limit) {
                return limit;
            }
            previousDistance = distance;
            previousError = error;
        }

        return previousDistance;
    }

private:
    void append(const PenBoundarySegment &curve, double fromWidth, double toWidth) {
        const double accuracy = std::max(catalog::kVerificationClearance,
            std::min(fromWidth, toWidth) * kCurveTolerance / kFitSections);
        if (curve.flatness() > accuracy) {
            const auto [first, second] = curve.split();
            const double middleWidth = std::midpoint(fromWidth, toWidth);
            append(first, fromWidth, middleWidth);
            append(second, middleWidth, toWidth);
            return;
        }
        const double length = QLineF(knots_.back().center, curve.end).length();
        if (length <= catalog::kVerificationClearance) {
            return;
        }
        knots_.push_back({curve.end, toWidth, knots_.back().distance + length});
    }

    QVector<Knot> knots_;
};

struct ProfileEnd {
    double roundedError = 1.0;
    double supportDepth = 0.0;
    double shoulderDepth = 0.0;
};

struct Profile {
    QPolygonF centers;
    std::array<ProfileEnd, 2> ends;
    double width = 0.0;
    double bodyWidth = 0.0;
};

struct ProfileSection {
    double center = 0.0;
    double width = 0.0;
};

struct Shape {
    const PenPrimitive *primitive = nullptr;
    QVector<Profile> profiles;
    int firstEdge = 0;
    int endEdge = 0;
};

ProfileSection profileSection(const Polygons &contours, double distance, double prior) {
    QVector<double> crossings;
    double nearest = std::numeric_limits<double>::infinity();
    ProfileSection result;
    for (const auto &contour : contours) {
        for (qsizetype vertex = 0; vertex < contour.size(); ++vertex) {
            const auto &first = contour[vertex];
            const auto &last = contour[(vertex + 1) % contour.size()];
            if ((first.x() > distance) != (last.x() > distance)) {
                crossings.push_back(std::lerp(first.y(), last.y(), (distance - first.x()) / (last.x() - first.x())));
            }
        }
    }
    std::sort(crossings.begin(), crossings.end());
    for (qsizetype edge = 0; edge + 1 < crossings.size(); edge += 2) {
        const double left = crossings[edge];
        const double right = crossings[edge + 1];
        const double miss = std::max({left - prior, prior - right, 0.0});
        if (right > left && miss < nearest) {
            nearest = miss;
            result = {std::midpoint(left, right), right - left};
        }
    }

    return result;
}

ProfileEnd profileEnd(const Polygons &contours, const QPointF &tip, double depth, double width) {
    constexpr int kEndProfileSections = (kProfileSections + 1) / 2;
    const double stableWidth = width * (1.0 - kCurveTolerance / kFitSections);
    double error = 0.0;
    double flatError = 0.0;
    double supportDepth = 0.0;
    double shoulderDepth = 0.0;
    for (int index = 0; index < kEndProfileSections; ++index) {
        const double fraction = (index + 0.5) / kEndProfileSections;
        const double rounded = std::sqrt(fraction * (2.0 - fraction));
        const auto section = profileSection(contours, tip.x() + depth * fraction, tip.y());
        error += std::abs(section.width / width - rounded);
        flatError += 1.0 - rounded;
        if (section.width < width * (1.0 - kWidthTolerance)) {
            supportDepth = std::abs(depth) * (index + 1) / kEndProfileSections;
        }
        if (section.width < stableWidth) {
            shoulderDepth = std::abs(depth) * (index + 1) / kEndProfileSections;
        }
    }

    return {std::min(1.0, error / flatError), supportDepth, shoulderDepth};
}

Profile sectionProfile(const Polygons &polygons, const QPointF &along) {
    const auto across = normal(along);
    const QTransform axes(along.x(), across.x(), along.y(), across.y(), 0, 0);
    Polygons local;
    QRectF bounds;
    for (const auto &polygon : polygons) {
        local.push_back(axes.map(polygon));
        bounds |= local.back().boundingRect();
    }
    const double step = bounds.width() / kProfileSections;
    const auto world = axes.inverted();
    Profile best;
    Profile run;
    double widest = 0.0;
    double runWidest = 0.0;
    for (int index = 0; index < kProfileSections; ++index) {
        const double x = bounds.left() + (index + 0.5) * step;
        const double prior = run.centers.isEmpty() ? bounds.center().y() : component(run.centers.back(), across);
        const auto section = profileSection(local, x, prior);
        if (section.width <= catalog::kVerificationClearance) {
            run = {};
            runWidest = 0.0;
            continue;
        }
        run.centers.push_back(world.map(QPointF(x, section.center)));
        run.width += section.width;
        runWidest = std::max(runWidest, section.width);
        if (run.centers.size() > best.centers.size()) {
            best = run;
            widest = runWidest;
        }
    }
    if (best.centers.size() < 2) {
        return {};
    }
    best.width /= best.centers.size();
    best.centers.front() -= along * (step * 0.5);
    best.centers.back() += along * (step * 0.5);
    const double capDepth = std::min(widest, step * best.centers.size()) * 0.5;
    best.ends = {profileEnd(local, axes.map(best.centers.front()), capDepth, widest),
                 profileEnd(local, axes.map(best.centers.back()), -capDepth, widest)};
    best.bodyWidth = widest;

    return best;
}

QVector<Profile> buildProfiles(const PenPrimitive &primitive) {
    QPolygonF points;
    for (const auto &polygon : primitive.contours) {
        points += polygon;
    }
    const auto hull = catalog::convexHull(std::move(points));
    QPointF diameter;
    double lengthSquared = 0.0;
    for (qsizetype index = 0; index < hull.size(); ++index) {
        for (qsizetype other = index + 1; other < hull.size(); ++other) {
            const auto difference = hull[other] - hull[index];
            const double square = component(difference, difference);
            if (square > lengthSquared) {
                diameter = difference;
                lengthSquared = square;
            }
        }
    }
    QVector<Profile> profiles;
    QVector<QPointF> directions;
    for (const auto &direction : {QPointF(1, 0), QPointF(0, 1), unit(diameter)}) {
        if (direction.isNull() || std::any_of(directions.cbegin(), directions.cend(), [&](const QPointF &prior) {
                return qFuzzyIsNull(cross(prior, direction));
            })) {
            continue;
        }
        directions.push_back(direction);
        auto profile = sectionProfile(primitive.contours, direction);
        if (!profile.centers.isEmpty()) {
            profiles.push_back(std::move(profile));
        }
    }

    return profiles;
}

struct Span {
    int first = 0;
    int last = 0;
    double bodyStart = 0.0;
    double bodyEnd = 0.0;
    GuidePoint from;
    GuidePoint to;
    QPointF start;
    QPointF end;
    double startCap = 0.0;
    double endCap = 0.0;
    double roundedEndWeight = 0.0;
    double shortSpanPenalty = 0.0;
    double startRunout = 0.0;
    double endRunout = 0.0;
};

struct Pose {
    QTransform transform;
    Score score;
    std::array<double, 2> joinAdjustments{};
    const Shape *shape = nullptr;
    int span = 0;
    double roundedEndPenalty = 0.0;
    double shortSpanPenalty = 0.0;
};

double placementPenalty(const Pose &pose) {
    return pose.roundedEndPenalty + pose.shortSpanPenalty;
}

struct Link {
    Pose pose;
    int first = 0;
    int previous = -1;
    int count = 0;
    Score quality;
    int candidate = -1;
    double totalPlacementPenalty = 0.0;
    double incomingEdgeStep = 0.0;
    double totalEdgeStep = 0.0;
};

double linkCost(const Link &link) {
    return link.count + link.quality.ribbonError + link.totalPlacementPenalty + link.totalEdgeStep / kCurveTolerance;
}

bool betterLink(const Link &first, const Link &second) {
    const auto key = [](const Link &link) {
        return std::tuple(linkCost(link), link.count, link.quality.deviation, link.quality.widthError);
    };

    return key(first) < key(second);
}

lining::Section joinedSection(const Edge *edges, const std::array<Job, 2> &jobs, const Sample &sample) {
    struct ShapeCrossing {
        lining::Crossing crossing;
        size_t shape;
    };
    constexpr int kInlineCrossings = 16;
    QVarLengthArray<ShapeCrossing, kInlineCrossings> crossings;
    std::array<int, 2> winding{};
    for (size_t shape = 0; shape < jobs.size(); ++shape) {
        const auto &job = jobs[shape];
        const auto ray = lining::sectionRay(job, sample);
        for (int index = job.firstEdge; index < job.endEdge; ++index) {
            lining::Crossing crossing;
            if (lining::sectionCrossing(ray, edges[index], &crossing)) {
                crossings.push_back({crossing, shape});
            }
        }
    }
    std::sort(crossings.begin(), crossings.end(), [](const ShapeCrossing &first, const ShapeCrossing &second) {
        return first.crossing.offset > second.crossing.offset;
    });
    double right = 0.0;
    for (auto entry = crossings.cbegin(); entry != crossings.cend();) {
        const double offset = entry->crossing.offset;
        const bool wasInside = winding[0] != 0 || winding[1] != 0;
        do {
            winding[entry->shape] += entry->crossing.winding;
            ++entry;
        } while (entry != crossings.cend() && entry->crossing.offset == offset);
        const bool inside = winding[0] != 0 || winding[1] != 0;
        if (inside == wasInside) {
            continue;
        }
        if (offset >= 0.0) {
            right = offset;
        } else {
            return wasInside ? lining::Section{offset, right, true} : lining::Section{};
        }
    }

    return {};
}

struct RoundedJoinEnd {
    double support = 0.0;
    double shoulder = 0.0;
    double overlap = 0.0;
    double runout = 0.0;
};

RoundedJoinEnd roundedJoinEnd(const ProfileEnd &end, double overlap, double runout) {
    if (end.roundedError >= 1.0 || end.shoulderDepth <= catalog::kVerificationClearance) {
        return {};
    }

    return {end.supportDepth, end.shoulderDepth, overlap, std::max(overlap, runout)};
}

double roundedJoinScale(double targetBody, double sourceLength, const std::array<double, 2> &depths,
                        const std::array<RoundedJoinEnd, 2> &ends) {
    const auto bound = [&](size_t index) {
        return depths[index] > 0.0 ? ends[index].runout / depths[index] : std::numeric_limits<double>::infinity();
    };
    const size_t tighterEnd = bound(0) < bound(1) ? 0 : 1;
    double sourceBody = sourceLength - depths[0] - depths[1];
    if (sourceBody <= catalog::kVerificationClearance) {
        return 0.0;
    }
    for (const size_t index : {tighterEnd, 1 - tighterEnd}) {
        if (depths[index] * targetBody > ends[index].runout * sourceBody) {
            targetBody += ends[index].runout;
            sourceBody += depths[index];
        }
    }

    return targetBody / sourceBody;
}

QVector<std::array<double, 2>> roundedJoinAdjustments(const Profile &profile, const Span &span,
                                                     const Guide &guide, bool reverse) {
    QVector<std::array<double, 2>> adjustments;
    if (span.roundedEndWeight == 0.0) {
        return adjustments;
    }
    const auto along = unit(span.end - span.start);
    const auto first = span.first > 0 ? roundedJoinEnd(profile.ends[reverse ? 1 : 0],
        component(span.from.center - span.start, along), span.startRunout) : RoundedJoinEnd{};
    const auto last = span.last < guide.last() ? roundedJoinEnd(profile.ends[reverse ? 0 : 1],
        component(span.end - span.to.center, along), span.endRunout) : RoundedJoinEnd{};
    const std::array ends{first, last};
    if (first.shoulder == 0.0 && last.shoulder == 0.0) {
        return adjustments;
    }
    const double targetBody = QLineF(span.start, span.end).length() - first.overlap - last.overlap;
    const double sourceLength = QLineF(profile.centers.front(), profile.centers.back()).length();

    for (const std::array depths : {std::array{first.shoulder, last.shoulder},
            std::array{first.support, last.shoulder}, std::array{first.shoulder, last.support},
            std::array{first.support, last.support},
            std::array{std::midpoint(first.support, first.shoulder), std::midpoint(last.support, last.shoulder)}}) {
        const double scale = roundedJoinScale(targetBody, sourceLength, depths, ends);
        const double start = std::min(first.runout, depths[0] * scale) - first.overlap;
        const double end = std::min(last.runout, depths[1] * scale) - last.overlap;
        const std::array adjustment{start, end};
        if (scale > 0.0 && std::abs(start) + std::abs(end) > catalog::kVerificationClearance
            && !adjustments.contains(adjustment)) {
            adjustments.push_back(adjustment);
        }
    }

    return adjustments;
}

struct Seed {
    QTransform transform;
    std::array<double, 2> joinAdjustments{};
};

QVector<Seed> seeds(const Profile &profile, const Span &span, const Guide &guide, bool reverse) {
    const QPointF first = reverse ? profile.centers.back() : profile.centers.front();
    const QPointF last = reverse ? profile.centers.front() : profile.centers.back();
    const QPointF sourceAcross = normal(unit(last - first));
    const QPointF targetAlong = unit(span.end - span.start);
    const QPointF targetAcross = normal(targetAlong);
    const double targetWidth = guide.at(std::midpoint(span.bodyStart, span.bodyEnd)).width;
    QVector<Seed> transforms;
    if (sourceAcross.isNull()) {
        return transforms;
    }
    if (!targetAcross.isNull()) {
        const auto adjustments = roundedJoinAdjustments(profile, span, guide, reverse);
        for (const double reflection : {1.0, -1.0}) {
            const QPointF across = targetAcross * (reflection * targetWidth / profile.width);
            transforms.push_back({catalog::affineFromAnchors({first, last, first + sourceAcross},
                                                             {span.start, span.end, span.start + across})});
            for (const auto &[startAdjustment, endAdjustment] : adjustments) {
                const auto start = span.start - targetAlong * startAdjustment;
                const auto end = span.end + targetAlong * endAdjustment;
                const auto bodyAcross = targetAcross * (reflection * targetWidth / profile.bodyWidth);
                transforms.push_back({catalog::affineFromAnchors({first, last, first + sourceAcross},
                                                                  {start, end, start + bodyAcross}),
                    {startAdjustment / span.from.width, endAdjustment / span.to.width}});
            }
        }
    }
    qsizetype pivot = 0;
    double excursion = 0.0;
    for (qsizetype index = 1; index + 1 < profile.centers.size(); ++index) {
        const double side = std::abs(component(profile.centers[index] - first, sourceAcross));
        if (side > excursion) {
            excursion = side;
            pivot = index;
        }
    }
    if (excursion > catalog::kVerificationClearance) {
        const double order = double(reverse ? profile.centers.size() - 1 - pivot : pivot);
        const double fraction = order / (profile.centers.size() - 1);
        const auto bend = guide.at(std::lerp(span.bodyStart, span.bodyEnd, fraction)).center;
        transforms.push_back({catalog::affineFromAnchors({first, last, profile.centers[pivot]},
                                                         {span.start, span.end, bend})});
    }

    return transforms;
}

Polygons ribbonPolygons(const QPainterPath &path, double width) {
    constexpr int kClipperPrecision = 6;
    const double scale = std::max(1.0, kVerificationSections / width);
    Clipper2Lib::PathsD paths;
    for (const auto &polygon : path.toSubpathPolygons(QTransform::fromScale(scale, scale))) {
        auto &contour = paths.emplace_back();
        contour.reserve(polygon.size());
        for (const auto &point : polygon) {
            contour.emplace_back(point.x() / scale, point.y() / scale);
        }
    }
    const auto rule = path.fillRule() == Qt::OddEvenFill ? Clipper2Lib::FillRule::EvenOdd : Clipper2Lib::FillRule::NonZero;
    Polygons result;
    for (const auto &contour : Clipper2Lib::Union(paths, rule, kClipperPrecision)) {
        auto &polygon = result.emplaceBack();
        polygon.reserve(contour.size());
        for (const auto &point : contour) {
            polygon.push_back({point.x, point.y});
        }
    }

    return result;
}

class Solver {
public:
    Solver(const QVector<PenPoint> &points, double width, const QVector<catalog::Primitive> &primitives,
           const thin::FillOptions &options, const std::function<bool()> &cancelled)
        : guide_(points, width), options_(options), cancelled_(cancelled),
          startCap_(points.front().endCap), endCap_(points.back().endCap) {
        for (const auto &primitive : primitives) {
            if (stopped()) {
                break;
            }
            auto profiles = buildProfiles(primitive.shape);
            if (profiles.isEmpty()) {
                continue;
            }
            const int first = static_cast<int>(edges_.size());
            for (const auto &polygon : primitive.shape.contours) {
                for (qsizetype vertex = 0; vertex < polygon.size(); ++vertex) {
                    const auto &start = polygon[vertex];
                    const auto &end = polygon[(vertex + 1) % polygon.size()];
                    if (start != end) {
                        edges_.push_back({numeric(start), numeric(end)});
                    }
                }
            }
            shapes_.push_back({&primitive.shape, std::move(profiles), first, static_cast<int>(edges_.size())});
        }
        std::stable_sort(shapes_.begin(), shapes_.end(), [](const Shape &first, const Shape &second) {
            return first.primitive->shapeId < second.primitive->shapeId;
        });
#ifdef FLS_HAS_FILL_GPU
        if (options_.useGpu && !edges_.empty() && !stopped()) {
            gpu_ = lining::createGpuScorer(edges_);
            if (gpu_) {
                backend_ = fill::gpuBackend();
            }
        }
#endif
    }

    catalog::FillResult fill(const QVector<PenPoint> &points, double width) {
        catalog::FillResult result;
        result.fill.shapeLimit = options_.shapeBudget;
        QVector<Link> chain;
        if (!stopped() && guide_.last() > 0 && !shapes_.isEmpty()) {
            if (options_.phaseProgress) {
                options_.phaseProgress(QStringLiteral("curveMatching"));
            }
            const auto whole = candidates({span(0, guide_.last())});
            if (!whole.isEmpty()) {
                const auto &best = whole.front();
                chain.push_back({best, 0, -1, 1, best.score, -1, placementPenalty(best)});
            }
            if (options_.shapeBudget > 1 && (chain.isEmpty() || linkCost(chain.back()) > chain.back().count + 1)) {
                auto alternative = fitChain();
                if (!alternative.isEmpty() && (chain.isEmpty() || betterLink(alternative.back(), chain.back()))) {
                    chain = std::move(alternative);
                }
            }
        }
        if (stopped()) {
            result.fill.cancelled = true;
            return result;
        }
        QJsonObject shapeCounts;
        QJsonArray selectedSpans;
        Polygons ink;
        Score quality;
        double maximumJoinEdgeStep = 0.0;
        for (qsizetype index = 0; index < chain.size(); ++index) {
            const auto &link = chain[index];
            const auto &shape = *link.pose.shape->primitive;
            const int end = index + 1 < chain.size() ? chain[index + 1].first : guide_.last();
            result.fill.placements.push_back({shape.shapeId, link.pose.transform, shape.area * std::abs(link.pose.transform.determinant())});
            ink += catalog::mapped(shape, link.pose.transform);
            const auto id = QString::number(shape.shapeId);
            shapeCounts.insert(id, shapeCounts.value(id).toInt() + 1);
            selectedSpans.append(QJsonObject{{QStringLiteral("shapeId"), shape.shapeId},
                {QStringLiteral("from"), guide_[link.first].distance}, {QStringLiteral("to"), guide_[end].distance},
                {QStringLiteral("curveDeviationInWidths"), link.pose.score.deviation},
                {QStringLiteral("widthErrorInWidths"), link.pose.score.widthError},
                {QStringLiteral("ribbonEdgeErrorInWidthSquares"), link.pose.score.ribbonError},
                {QStringLiteral("incomingJoinEdgeStepInWidths"), link.incomingEdgeStep},
                {QStringLiteral("roundedEndPenalty"), link.pose.roundedEndPenalty},
                {QStringLiteral("shortSpanPenalty"), link.pose.shortSpanPenalty},
                {QStringLiteral("extendedForRoundedJoin"), link.pose.joinAdjustments[0] > 0.0 || link.pose.joinAdjustments[1] > 0.0},
                {QStringLiteral("startJoinAdjustmentInWidths"), link.pose.joinAdjustments[0]},
                {QStringLiteral("endJoinAdjustmentInWidths"), link.pose.joinAdjustments[1]}});
            quality = lining::combine(quality, link.pose.score);
            maximumJoinEdgeStep = std::max(maximumJoinEdgeStep, link.incomingEdgeStep);
        }
        result.diagnostics = {{QStringLiteral("liningWidth"), width},
            {QStringLiteral("testedPoses"), trials_},
            {QStringLiteral("cudaBatches"), backend_ == fill::GpuBackend::Cuda ? gpuBatches_ : 0},
            {QStringLiteral("vulkanBatches"), backend_ == fill::GpuBackend::Vulkan ? gpuBatches_ : 0},
            {QStringLiteral("backend"), QString::fromLatin1(fill::gpuBackendName(backend_))},
            {QStringLiteral("candidateShapes"), shapes_.size()}, {QStringLiteral("shapeCounts"), shapeCounts},
            {QStringLiteral("maximumCurveDeviationInWidths"), quality.deviation},
            {QStringLiteral("maximumWidthErrorInWidths"), quality.widthError},
            {QStringLiteral("ribbonEdgeErrorInWidthSquares"), quality.ribbonError},
            {QStringLiteral("maximumJoinEdgeStepInWidths"), maximumJoinEdgeStep},
            {QStringLiteral("spans"), selectedSpans}};
        if (chain.isEmpty()) {
            result.fill.error = QStringLiteral("Lining could not follow the path with connected shapes within the fitting limits");
            return result;
        }
        const auto ribbon = ribbonPolygons(buildLiningRibbon(points, width), width);
        const auto coverage = catalog::unite(ink);
        const auto missing = catalog::subtract(ribbon, coverage);
        result.fill.targetArea = catalog::area(ribbon);
        result.fill.coveredArea = result.fill.targetArea - catalog::area(missing);
        result.fill.outsideArea = catalog::area(catalog::subtract(coverage, ribbon));
        result.fill.unfilled = catalog::painterPath(missing);

        return result;
    }

private:
    bool stopped() const { return cancelled_ && cancelled_(); }

    Span span(int first, int last) const {
        Span result;
        result.first = first;
        result.last = last;
        result.from = {guide_[first].center, guide_.direction(first, true), guide_[first].width};
        result.to = {guide_[last].center, guide_.direction(last, false), guide_[last].width};
        const double firstDepth = first == 0 ? startCap_ * result.from.width * 0.5 : 0.0;
        const double lastDepth = last == guide_.last() ? endCap_ * result.to.width * 0.5 : 0.0;
        result.bodyStart = guide_[first].distance - std::min(firstDepth, 0.0);
        result.bodyEnd = guide_[last].distance + std::min(lastDepth, 0.0);
        result.startCap = std::max(firstDepth, 0.0);
        result.endCap = std::max(lastDepth, 0.0);
        const double firstOverlap = first > 0 ? result.from.width * kCurveTolerance : result.startCap;
        const double lastOverlap = last < guide_.last() ? result.to.width * kCurveTolerance : result.endCap;
        auto bodyStart = guide_.at(result.bodyStart);
        auto bodyEnd = guide_.at(result.bodyEnd);
        if (firstDepth >= 0.0) {
            bodyStart.direction = result.from.direction;
        }
        if (lastDepth >= 0.0) {
            bodyEnd.direction = result.to.direction;
        }
        const double length = result.bodyEnd - result.bodyStart;
        const double bodyWidth = std::midpoint(bodyStart.width, bodyEnd.width);
        result.start = bodyStart.center - result.from.direction * firstOverlap;
        result.end = bodyEnd.center + result.to.direction * lastOverlap;
        result.shortSpanPenalty = 1.0 - std::clamp(length / bodyWidth, 0.0, 1.0);
        if (length > bodyWidth && straightSpan(result, bodyStart, bodyEnd)) {
            const auto axis = unit(result.end - result.start);
            result.roundedEndWeight = 1.0 - bodyWidth / length;
            result.startRunout = guide_.joinReach(first, -1, -axis);
            result.endRunout = guide_.joinReach(last, 1, axis);
        }

        return result;
    }

    bool straightSpan(const Span &span, const GuidePoint &start, const GuidePoint &end) const {
        const auto axis = unit(end.center - start.center);
        const double minimumAlignment = 1.0 - kCurveTolerance * kCurveTolerance;
        if (component(start.direction, axis) < minimumAlignment || component(end.direction, axis) < minimumAlignment) {
            return false;
        }
        for (int index = span.first + 1; index < span.last; ++index) {
            const auto &knot = guide_[index];
            if (knot.distance > span.bodyStart && knot.distance < span.bodyEnd
                && (std::abs(cross(knot.center - start.center, axis)) > knot.width * kCurveTolerance
                    || component(guide_.direction(index, true), axis) < minimumAlignment)) {
                return false;
            }
        }

        return true;
    }

    double roundedEndPenalty(const Profile &profile, const Span &span, bool reverse) const {
        const double start = span.first > 0 || startCap_ > 0.0 ? profile.ends[reverse ? 1 : 0].roundedError : 0.0;
        const double end = span.last < guide_.last() || endCap_ > 0.0 ? profile.ends[reverse ? 0 : 1].roundedError : 0.0;

        return span.roundedEndWeight * std::midpoint(start, end);
    }

    void appendSamples(const Span &span, int steps, std::vector<Sample> *samples) const {
        const double stepLength = (span.bodyEnd - span.bodyStart) / steps;
        for (int index = 0; index < steps; ++index) {
            samples->push_back(probe(guide_.at(span.bodyStart + stepLength * (index + 0.5)), 1.0, stepLength));
        }
        if (span.first > 0) {
            samples->push_back(probe(span.from));
        }
        if (span.last < guide_.last()) {
            samples->push_back(probe(span.to));
        }
        for (const auto &[point, depth] : {std::pair{span.from, -span.startCap}, std::pair{span.to, span.endCap}}) {
            if (depth != 0.0) {
                auto cap = point;
                cap.center += cap.direction * (depth * 0.5);
                samples->push_back(probe(cap, std::sqrt(0.75), std::abs(depth)));
            }
        }
    }

    Job jobFor(const Pose &pose, int first = 0, int last = 0) const {
        const auto inverse = pose.transform.inverted();

        return {inverse.m11(), inverse.m12(), inverse.m21(), inverse.m22(), inverse.dx(), inverse.dy(),
                pose.shape->firstEdge, pose.shape->endEdge, first, last};
    }

    Score evaluate(const Job &job, const std::vector<Sample> &samples) const {
        Score score;
        for (int index = job.firstSample; index < job.endSample; ++index) {
            score = lining::combine(score, lining::scoreSample(edges_.data(), job, samples[index]));
        }

        return score;
    }

    bool containedNearGuide(const Pose &pose, const Span &span) const {
        const auto &shape = *pose.shape->primitive;
        const auto start = guide_.at(span.bodyStart);
        const auto end = guide_.at(span.bodyEnd);
        QVector<QPair<QPointF, double>> axis{{span.start, start.width}, {start.center, start.width}};
        for (int index = span.first + 1; index < span.last; ++index) {
            const auto &knot = guide_[index];
            if (knot.distance > span.bodyStart && knot.distance < span.bodyEnd) {
                axis.push_back({knot.center, knot.width});
            }
        }
        axis.push_back({end.center, end.width});
        axis.push_back({span.end, end.width});
        const auto nearAxis = [&axis](const QPointF &point) {
            for (qsizetype index = 1; index < axis.size(); ++index) {
                const auto &[first, firstWidth] = axis[index - 1];
                const auto &[last, lastWidth] = axis[index];
                const auto chord = last - first;
                const double square = component(chord, chord);
                const double fraction = square > 0 ? std::clamp(component(point - first, chord) / square, 0.0, 1.0) : 0.0;
                const auto deviation = point - (first + chord * fraction);
                const double reach = std::lerp(firstWidth, lastWidth, fraction) * kMaximumGuideReach;
                if (component(deviation, deviation) <= reach * reach) {
                    return true;
                }
            }

            return false;
        };
        for (const auto &polygon : shape.contours) {
            for (qsizetype index = 0; index < polygon.size(); ++index) {
                const auto &first = polygon[index];
                const auto &last = polygon[(index + 1) % polygon.size()];
                if (!nearAxis(pose.transform.map(first)) || !nearAxis(pose.transform.map((first + last) * 0.5))) {
                    return false;
                }
            }
        }

        return true;
    }

    void scoreBatch(QVector<Pose> *poses, const QVector<QPair<int, int>> &ranges,
                    const std::vector<Sample> &samples) {
        poses->resize(std::min<qsizetype>(poses->size(), options_.profileTrialBudget - trials_));
        if (stopped() || poses->isEmpty()) {
            poses->clear();
            return;
        }
        std::vector<Job> jobs;
        jobs.reserve(poses->size());
        for (const auto &pose : *poses) {
            const auto [first, last] = ranges[pose.span];
            jobs.push_back(jobFor(pose, first, last));
        }
        std::vector<Score> scores(jobs.size());
        trials_ += static_cast<int>(jobs.size());
        if (gpu_ && gpu_->evaluate(jobs, samples, &scores)) {
            ++gpuBatches_;
        } else {
            gpu_.reset();
            for (size_t index = 0; index < jobs.size(); ++index) {
                if (stopped()) {
                    poses->clear();
                    return;
                }
                scores[index] = evaluate(jobs[index], samples);
            }
        }
        for (qsizetype index = 0; index < poses->size(); ++index) {
            (*poses)[index].score = scores[index];
        }
    }

    QVector<Pose> candidates(const QVector<Span> &spans, bool keepJoinAlternatives = false) {
        QVector<Pose> poses;
        QVector<QPair<int, int>> ranges;
        std::vector<Sample> samples;
        for (int index = 0; index < spans.size(); ++index) {
            const auto &segment = spans[index];
            const int start = static_cast<int>(samples.size());
            if (segment.bodyStart < segment.bodyEnd) {
                appendSamples(segment, kFitSections, &samples);
                for (const auto &shape : shapes_) {
                    for (const auto &profile : shape.profiles) {
                        for (const bool reverse : {false, true}) {
                            const double rounded = roundedEndPenalty(profile, segment, reverse);
                            for (const auto &seed : seeds(profile, segment, guide_, reverse)) {
                                if (seed.transform.isInvertible()) {
                                    poses.push_back({catalog::emittedTransform(seed.transform), {}, seed.joinAdjustments,
                                        &shape, index, rounded, segment.shortSpanPenalty});
                                    if (!poses.back().transform.isInvertible()) {
                                        poses.removeLast();
                                    }
                                }
                            }
                        }
                    }
                }
            }
            ranges.push_back({start, static_cast<int>(samples.size())});
        }
        scoreBatch(&poses, ranges, samples);
        const auto order = [](const Pose &first, const Pose &second) {
            return std::tuple(first.span, scoreKey(first.score, placementPenalty(first)))
                < std::tuple(second.span, scoreKey(second.score, placementPenalty(second)));
        };
        std::stable_sort(poses.begin(), poses.end(), order);
        QVector<Pose> refined;
        QVector<QSet<int>> refinedShapes(spans.size());
        for (const auto &pose : poses) {
            auto &seen = refinedShapes[pose.span];
            const int id = pose.shape->primitive->shapeId;
            if (seen.size() >= kRefinementAlternatives || seen.contains(id)) {
                continue;
            }
            seen.insert(id);
            const auto &segment = spans[pose.span];
            const auto middle = guide_.at(std::midpoint(segment.bodyStart, segment.bodyEnd));
            const auto across = normal(middle.direction);
            const auto basis = QTransform(middle.direction.x(), middle.direction.y(), across.x(), across.y(),
                                          middle.center.x(), middle.center.y());
            const auto local = basis.inverted();
            for (const double sign : {-1.0, 1.0}) {
                const double step = sign * kCurveTolerance;
                for (const auto &adjustment : {QTransform::fromTranslate(0, middle.width * step),
                        QTransform::fromScale(1.0, 1.0 + step), QTransform(1.0, 0.0, step, 1.0, 0.0, 0.0)}) {
                    const auto transform = catalog::emittedTransform(pose.transform * local * adjustment * basis);
                    if (transform.isInvertible()) {
                        auto variant = pose;
                        variant.transform = transform;
                        refined.push_back(std::move(variant));
                    }
                }
            }
        }
        scoreBatch(&refined, ranges, samples);
        poses += refined;
        std::stable_sort(poses.begin(), poses.end(), order);
        QVector<Pose> result;
        QVector<QHash<int, QVector<qsizetype>>> verifiedShapes(spans.size());
        QVector<int> verifiedAlternatives(spans.size());
        QVector<std::vector<Sample>> verification(spans.size());
        for (auto pose : poses) {
            if (stopped()) {
                break;
            }
            auto &seen = verifiedShapes[pose.span];
            const int id = pose.shape->primitive->shapeId;
            const auto prior = seen.constFind(id);
            const bool alternate = prior != seen.cend();
            if (!fits(pose.score) || (!alternate && seen.size() >= kChainAlternatives)) {
                continue;
            }
            if (alternate) {
                const bool adjustable = pose.joinAdjustments != std::array<double, 2>{};
                const int variants = adjustable ? kRoundedJoinAlternatives : 1;
                if (!keepJoinAlternatives || prior->size() > variants
                    || verifiedAlternatives[pose.span] >= kRefinementAlternatives
                    || std::any_of(prior->cbegin(), prior->cend(), [&](qsizetype index) {
                        const auto &existing = result[index];
                        return existing.transform == pose.transform
                            || (adjustable && existing.joinAdjustments == pose.joinAdjustments);
                    })) {
                    continue;
                }
            }
            auto &probes = verification[pose.span];
            if (probes.empty()) {
                const auto &segment = spans[pose.span];
                const int steps = std::clamp((segment.last - segment.first) * 2,
                    kVerificationSections, kMaximumVerificationSections);
                appendSamples(segment, steps, &probes);
            }
            pose.score = evaluate(jobFor(pose, 0, static_cast<int>(probes.size())), probes);
            if (fits(pose.score) && containedNearGuide(pose, spans[pose.span])) {
                if (alternate) {
                    ++verifiedAlternatives[pose.span];
                }
                seen[id].push_back(result.size());
                result.push_back(std::move(pose));
            }
        }
        std::stable_sort(result.begin(), result.end(), order);

        return result;
    }

    double joinEdgeStep(const std::array<Job, 2> &jobs, const Sample &shared, double distance, double reach) const {
        const std::array samples{probe(guide_.at(distance - reach)), probe(guide_.at(distance - reach * 0.5)),
                                 shared, probe(guide_.at(distance + reach * 0.5)), probe(guide_.at(distance + reach))};
        auto previous = joinedSection(edges_.data(), jobs, samples.front());
        double step = 0.0;
        for (size_t index = 1; index < samples.size(); ++index) {
            const auto current = joinedSection(edges_.data(), jobs, samples[index]);
            step = std::max({step, std::abs(current.left - previous.left), std::abs(current.right - previous.right)});
            previous = current;
        }

        return step;
    }

    std::optional<double> joinStep(const Link &before, const Pose &after, const Span &span) const {
        const auto &knot = guide_[span.first];
        const auto incoming = guide_.direction(span.first, false);
        const auto outgoing = guide_.direction(span.first, true);
        const auto previous = jobFor(before.pose);
        const auto next = jobFor(after);
        if (!lining::inkSection(edges_.data(), previous, probe({knot.center, incoming, knot.width})).covered
            || !lining::inkSection(edges_.data(), next, probe({knot.center, outgoing, knot.width})).covered) {
            return std::nullopt;
        }
        const auto tangent = unit(incoming + outgoing);
        if (knot.hard && (tangent.isNull() || component(incoming, outgoing) < 1.0 - kCurveTolerance * kCurveTolerance)) {
            return 0.0;
        }
        const auto shared = probe({knot.center, tangent, knot.width});
        const auto left = lining::inkSection(edges_.data(), previous, shared);
        const auto right = lining::inkSection(edges_.data(), next, shared);
        if (!left.covered || !right.covered) {
            return std::nullopt;
        }
        const auto center = [](const lining::Section &section) { return std::midpoint(section.left, section.right); };
        const double halfSpan = std::min(knot.distance - guide_[before.first].distance,
                                         guide_[span.last].distance - knot.distance) * 0.5;
        const double reach = std::min(knot.width * 0.5, halfSpan);
        const auto earlier = lining::inkSection(edges_.data(), previous, probe(guide_.at(knot.distance - reach)));
        const auto later = lining::inkSection(edges_.data(), next, probe(guide_.at(knot.distance + reach)));
        const bool continuous = earlier.covered && later.covered
            && std::abs(center(left) - center(right)) <= kCurveTolerance
            && std::abs((center(left) - center(earlier)) - (center(later) - center(right))) <= kCurveTolerance;
        if (!continuous) {
            return std::nullopt;
        }

        return joinEdgeStep({previous, next}, shared, knot.distance, std::min(knot.width, halfSpan));
    }

    QVector<Link> fitChain() {
        QVector<QVector<Link>> states(guide_.last() + 1);
        for (int end = 1; end <= guide_.last() && !stopped() && trials_ < options_.profileTrialBudget; ++end) {
            QSet<int> predecessors{0};
            for (int distance = 1; distance <= end;) {
                predecessors.insert(end - distance);
                if (distance > end / 2 && distance >= kDensePredecessors) {
                    break;
                }
                distance = distance < kDensePredecessors ? distance + 1 : distance * 2;
            }
            for (int first = end - 1; first > 0; --first) {
                if (guide_[first].hard) {
                    predecessors.insert(first);
                    break;
                }
            }
            auto starts = predecessors.values();
            std::sort(starts.begin(), starts.end());
            QVector<Span> spans;
            for (const int first : starts) {
                if (first == 0 || std::any_of(states[first].cbegin(), states[first].cend(), [&](const Link &link) {
                        return link.count < options_.shapeBudget;
                    })) {
                    spans.push_back(span(first, end));
                }
            }
            QVector<Link> next;
            const auto poses = candidates(spans, true);
            for (int candidate = 0; candidate < poses.size() && !stopped(); ++candidate) {
                const auto &pose = poses[candidate];
                const auto &segment = spans[pose.span];
                if (segment.first == 0) {
                    next.push_back({pose, 0, -1, 1, pose.score, candidate, placementPenalty(pose)});
                    continue;
                }
                const auto &previous = states[segment.first];
                for (int index = 0; index < previous.size(); ++index) {
                    const auto &link = previous[index];
                    if (link.count >= options_.shapeBudget) {
                        continue;
                    }
                    if (const auto step = joinStep(link, pose, segment)) {
                        next.push_back({pose, segment.first, index, link.count + 1,
                            lining::combine(link.quality, pose.score), candidate,
                            link.totalPlacementPenalty + placementPenalty(pose), *step, link.totalEdgeStep + *step});
                    }
                }
            }
            std::stable_sort(next.begin(), next.end(), betterLink);
            QSet<int> retained;
            QSet<int> shapes;
            for (const bool distinct : {true, false}) {
                for (const auto &link : next) {
                    if (states[end].size() >= kChainAlternatives) {
                        break;
                    }
                    const int id = link.pose.shape->primitive->shapeId;
                    if (retained.contains(link.candidate) || (distinct && shapes.contains(id))) {
                        continue;
                    }
                    states[end].push_back(link);
                    retained.insert(link.candidate);
                    shapes.insert(id);
                }
            }
            const auto lowestCount = [](const Link &first, const Link &second) { return first.count < second.count; };
            const auto fewest = std::min_element(next.cbegin(), next.cend(), lowestCount);
            auto &state = states[end];
            if (fewest != next.cend() && std::none_of(state.cbegin(), state.cend(), [&](const Link &link) {
                    return link.count == fewest->count;
                })) {
                state.push_back(*fewest);
            }
            std::stable_sort(state.begin(), state.end(), betterLink);
            if (options_.workProgress) {
                options_.workProgress(states[end].isEmpty() ? 0 : states[end].front().count, end, guide_.last());
            }
        }
        QVector<Link> result;
        for (int end = guide_.last(), index = 0; end > 0 && index >= 0 && index < states[end].size();) {
            const auto &link = states[end][index];
            result.push_back(link);
            end = link.first;
            index = link.previous;
        }
        std::reverse(result.begin(), result.end());

        return result;
    }

    Guide guide_;
    const thin::FillOptions &options_;
    const std::function<bool()> &cancelled_;
    QVector<Shape> shapes_;
    std::vector<Edge> edges_;
    std::unique_ptr<lining::GpuScorer> gpu_;
    double startCap_ = 0.0;
    double endCap_ = 0.0;
    int trials_ = 0;
    int gpuBatches_ = 0;
    fill::GpuBackend backend_ = fill::GpuBackend::Cpu;
};

} // namespace

namespace thin {

catalog::FillResult fillLiningPath(const QVector<PenPoint> &points, double width,
                                   const QVector<catalog::Primitive> &primitives,
                                   const FillOptions &options, const std::function<bool()> &cancelled) {
    catalog::FillResult result;
    result.fill.shapeLimit = options.shapeBudget;
    if (cancelled && cancelled()) {
        result.fill.cancelled = true;
        return result;
    }
    const auto finitePoint = [](const QPointF &point) {
        return std::abs(point.x()) <= catalog::kMaximumCoordinate && std::abs(point.y()) <= catalog::kMaximumCoordinate;
    };
    if (points.size() < 2 || !std::isfinite(width) || width <= catalog::kVerificationClearance
        || std::any_of(points.cbegin(), points.cend(), [&](const PenPoint &point) {
            return !finitePoint(point.position) || !finitePoint(point.incoming) || !finitePoint(point.outgoing)
                || !std::isfinite(point.strokeWidth) || point.strokeWidth < 0 || !std::isfinite(point.endCap);
        })) {
        result.fill.error = QStringLiteral("Lining needs an open path with valid anchors and widths");
        return result;
    }
    if (options.shapeBudget < 1 || options.profileTrialBudget < 1 || primitives.isEmpty()) {
        result.fill.error = QStringLiteral("Lining needs native shapes and a positive work budget");
        return result;
    }
    try {
        return Solver(points, width, primitives, options, cancelled).fill(points, width);
    } catch (const std::exception &failure) {
        result.fill.error = QString::fromUtf8(failure.what());

        return result;
    }
}

} // namespace thin

QVector<PenPrimitive> buildLiningPrimitiveCatalog(const ShapeGeometryStore &geometry) {
    auto catalog = thin::buildCatalog(geometry);
    QVector<PenPrimitive> primitives;
    primitives.reserve(catalog.size());
    for (auto &primitive : catalog) {
        primitives.push_back(std::move(primitive.shape));
    }

    return primitives;
}

PenFillResult fillLiningPath(const LiningFillRequest &request, const std::function<bool()> &cancelled) {
    QVector<catalog::Primitive> primitives;
    primitives.reserve(request.primitives.size());
    for (const auto &shape : request.primitives) {
        catalog::Primitive primitive;
        primitive.shape = shape;
        primitives.push_back(std::move(primitive));
    }

    return thin::fillLiningPath(request.points, request.width, primitives, thin::qualityOptions(), cancelled).fill;
}

} // namespace gui
