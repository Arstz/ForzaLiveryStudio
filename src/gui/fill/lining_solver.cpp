#include "lining_fill.h"
#include "thin_fit.h"
#include "compact_fit_catalog_internal.h"
#include "compact_fit_quality.h"
#include "fill_geometry.h"
#include "lining_score.h"

#include <clipper2/clipper.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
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
constexpr int kProfileSections = 33;
constexpr int kFitSections = 13;
constexpr int kVerificationSections = 33;
constexpr int kDensePredecessors = 6;
constexpr int kChainAlternatives = 12;
constexpr int kRefinementAlternatives = 6;
constexpr int kMaximumVerificationSections = 512;
constexpr int kPolishLevels = 4;
constexpr double kPolishStepFraction = 0.5;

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

auto scoreKey(const Score &score) {
    return std::tuple(score.gaps, score.widthError > kWidthTolerance, score.deviation, score.widthError);
}

struct GuidePoint {
    QPointF center;
    QPointF direction;
    double width = 0.0;
};

Sample probe(const GuidePoint &point, double widthRatio = 1.0) {
    return {numeric(point.center), numeric(normal(point.direction) * point.width), widthRatio};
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

struct Profile {
    QPolygonF centers;
    double width = 0.0;
};

struct Shape {
    const PenPrimitive *primitive = nullptr;
    QVector<Profile> profiles;
    int firstEdge = 0;
    int endEdge = 0;
};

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
    for (int index = 0; index < kProfileSections; ++index) {
        const double x = bounds.left() + (index + 0.5) * step;
        QVector<double> crossings;
        for (const auto &contour : local) {
            for (qsizetype vertex = 0; vertex < contour.size(); ++vertex) {
                const auto &first = contour[vertex];
                const auto &last = contour[(vertex + 1) % contour.size()];
                if ((first.x() > x) != (last.x() > x)) {
                    crossings.push_back(std::lerp(first.y(), last.y(), (x - first.x()) / (last.x() - first.x())));
                }
            }
        }
        std::sort(crossings.begin(), crossings.end());
        if (crossings.isEmpty()) {
            run = {};
            continue;
        }
        const double prior = run.centers.isEmpty() ? bounds.center().y() : component(run.centers.back(), across);
        double nearest = std::numeric_limits<double>::infinity();
        double center = 0.0;
        double width = 0.0;
        for (qsizetype edge = 0; edge + 1 < crossings.size(); edge += 2) {
            const double left = crossings[edge];
            const double right = crossings[edge + 1];
            const double miss = std::max({left - prior, prior - right, 0.0});
            if (right > left && miss < nearest) {
                nearest = miss;
                center = std::midpoint(left, right);
                width = right - left;
            }
        }
        if (width <= catalog::kVerificationClearance) {
            run = {};
            continue;
        }
        run.centers.push_back(world.map(QPointF(x, center)));
        run.width += width;
        if (run.centers.size() > best.centers.size()) {
            best = run;
        }
    }
    if (best.centers.size() < 2) {
        return {};
    }
    best.width /= best.centers.size();
    best.centers.front() -= along * (step * 0.5);
    best.centers.back() += along * (step * 0.5);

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
};

struct Pose {
    const Shape *shape = nullptr;
    int span = 0;
    QTransform transform;
    Score score;
};

struct Link {
    Pose pose;
    int first = 0;
    int previous = -1;
    int count = 0;
    Score quality;
};

auto linkKey(const Link &link) {
    return std::tuple(link.count, link.quality.deviation, link.quality.widthError);
}

QVector<QTransform> seeds(const Profile &profile, const Span &span, const Guide &guide, bool reverse) {
    const QPointF first = reverse ? profile.centers.back() : profile.centers.front();
    const QPointF last = reverse ? profile.centers.front() : profile.centers.back();
    const QPointF sourceAcross = normal(unit(last - first));
    const QPointF targetAcross = normal(unit(span.end - span.start));
    const double targetWidth = guide.at(std::midpoint(span.bodyStart, span.bodyEnd)).width;
    QVector<QTransform> transforms;
    if (sourceAcross.isNull()) {
        return transforms;
    }
    if (!targetAcross.isNull()) {
        for (const double reflection : {1.0, -1.0}) {
            const QPointF across = targetAcross * (reflection * targetWidth / profile.width);
            transforms.push_back(catalog::affineFromAnchors({first, last, first + sourceAcross},
                                                            {span.start, span.end, span.start + across}));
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
        transforms.push_back(catalog::affineFromAnchors({first, last, profile.centers[pivot]},
                                                        {span.start, span.end, bend}));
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

struct PlacementInk {
    Polygons polygons;
    QRectF bounds;
};

PlacementInk placementInk(const Pose &pose) {
    const auto &shape = *pose.shape->primitive;

    return {catalog::mapped(shape, pose.transform), pose.transform.mapRect(shape.bounds)};
}

struct JoinContour {
    QRectF window;
    QRectF context;
    Polygons clip;
    QVector<compact::BoundaryExclusion> intentionalTurns;
    compact::ExposedTurnMetrics metrics;
    double observationRadius = 0.0;
    double minimumOverlap = 0.0;

    compact::ExposedTurnMetrics measure(const Polygons &ink) const {
        return compact::BoundaryModel::measureExposedTurns(ink, window, observationRadius, intentionalTurns);
    }
};

Polygons nearbyInk(const QVector<PlacementInk> &ink, const JoinContour &join, qsizetype skip = -1) {
    Polygons nearby;
    for (qsizetype index = 0; index < ink.size(); ++index) {
        if (index != skip && ink[index].bounds.intersects(join.context)) {
            nearby += ink[index].polygons;
        }
    }

    return catalog::intersect(catalog::unite(nearby), join.clip);
}

struct TurnScore {
    double maximum = 0.0;
    double energy = 0.0;
    int count = 0;

    void add(const compact::ExposedTurnMetrics &metrics) {
        maximum = std::max(maximum, metrics.maximumTurn);
        energy += metrics.energy;
        count += metrics.sharpTurns;
    }
};

bool improvesTurns(const TurnScore &candidate, const TurnScore &current) {
    const double difference = candidate.maximum - current.maximum;
    if (std::abs(difference) > catalog::kVerificationClearance) {
        return difference < 0.0;
    }

    return candidate.energy + catalog::kVerificationClearance < current.energy;
}

QVector<QTransform> polishMoves(const Span &span, const QRectF &bounds, double step) {
    const auto chord = unit(span.end - span.start);
    const auto along = chord.isNull() ? span.from.direction : chord;
    const auto across = normal(along);
    QVector<QTransform> result;
    for (const auto &direction : {along, across, unit(along + across), unit(along - across)}) {
        for (const double sign : {-1.0, 1.0}) {
            const auto translation = direction * (sign * step);
            result.push_back(QTransform::fromTranslate(translation.x(), translation.y()));
        }
    }
    for (const auto &pivot : {span.start, span.end}) {
        const QTransform axes(along.x(), along.y(), across.x(), across.y(), pivot.x(), pivot.y());
        const auto local = axes.inverted();
        const double radius = QLineF(pivot, bounds.center()).length() + std::hypot(bounds.width(), bounds.height()) * 0.5;
        const double length = std::max({radius, span.from.width, span.to.width});
        for (const double sign : {-1.0, 1.0}) {
            const double movement = sign * step / length;
            QTransform rotation;
            rotation.rotateRadians(movement);
            result.push_back(local * rotation * axes);
            result.push_back(local * QTransform::fromScale(1.0 + movement, 1.0) * axes);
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
#ifdef FLS_HAS_CUDA
        if (options_.useGpu && !edges_.empty() && !stopped()) {
            gpu_ = lining::createGpuScorer(edges_);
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
                chain.push_back({best, 0, -1, 1, best.score});
            } else if (options_.shapeBudget > 1) {
                chain = fitChain();
            }
        }
        if (stopped()) {
            result.fill.cancelled = true;
            return result;
        }
        const auto ribbon = chain.isEmpty() ? Polygons{} : ribbonPolygons(buildLiningRibbon(points, width), width);
        const auto contourPolish = polishContour(&chain, ribbon);
        if (stopped()) {
            result.fill.cancelled = true;
            return result;
        }
        QJsonObject shapeCounts;
        QJsonArray selectedSpans;
        Polygons ink;
        Score quality;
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
                {QStringLiteral("guideGaps"), link.pose.score.gaps}});
            quality = lining::combine(quality, link.pose.score);
        }
        result.diagnostics = {{QStringLiteral("liningWidth"), width},
            {QStringLiteral("testedPoses"), trials_}, {QStringLiteral("cudaBatches"), cudaBatches_},
            {QStringLiteral("candidateShapes"), shapes_.size()}, {QStringLiteral("shapeCounts"), shapeCounts},
            {QStringLiteral("maximumCurveDeviationInWidths"), quality.deviation},
            {QStringLiteral("maximumWidthErrorInWidths"), quality.widthError},
            {QStringLiteral("guideGaps"), quality.gaps},
            {QStringLiteral("spans"), selectedSpans}, {QStringLiteral("contourPolish"), contourPolish}};
        if (chain.isEmpty()) {
            result.fill.error = QStringLiteral("Lining could not follow the path with connected shapes within the fitting limits");
            return result;
        }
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
        result.start = guide_.at(result.bodyStart).center - result.from.direction * firstOverlap;
        result.end = guide_.at(result.bodyEnd).center + result.to.direction * lastOverlap;

        return result;
    }

    void appendSamples(const Span &span, int steps, std::vector<Sample> *samples) const {
        const auto interval = span.bodyEnd - span.bodyStart;
        for (int index = 0; index < steps; ++index) {
            samples->push_back(probe(guide_.at(span.bodyStart + interval * (index + 0.5) / steps)));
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
                samples->push_back(probe(cap, std::sqrt(0.75)));
            }
        }
    }

    std::vector<Sample> verificationSamples(const Span &span) const {
        std::vector<Sample> probes;
        const int steps = std::clamp((span.last - span.first) * 2, kVerificationSections, kMaximumVerificationSections);
        appendSamples(span, steps, &probes);

        return probes;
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
        const double maximumReach = 0.5 + kWidthTolerance * 0.5 + kCurveTolerance;
        const auto nearAxis = [&axis, maximumReach](const QPointF &point) {
            for (qsizetype index = 1; index < axis.size(); ++index) {
                const auto &[first, firstWidth] = axis[index - 1];
                const auto &[last, lastWidth] = axis[index];
                const auto chord = last - first;
                const double square = component(chord, chord);
                const double fraction = square > 0 ? std::clamp(component(point - first, chord) / square, 0.0, 1.0) : 0.0;
                const auto deviation = point - (first + chord * fraction);
                const double reach = std::lerp(firstWidth, lastWidth, fraction) * maximumReach;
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
            ++cudaBatches_;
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

    QVector<Pose> candidates(const QVector<Span> &spans) {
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
                            for (const auto &transform : seeds(profile, segment, guide_, reverse)) {
                                if (transform.isInvertible()) {
                                    poses.push_back({&shape, index, catalog::emittedTransform(transform)});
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
            return std::tuple(first.span, scoreKey(first.score)) < std::tuple(second.span, scoreKey(second.score));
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
                        refined.push_back({pose.shape, pose.span, transform});
                    }
                }
            }
        }
        scoreBatch(&refined, ranges, samples);
        poses += refined;
        std::stable_sort(poses.begin(), poses.end(), order);
        QVector<Pose> result;
        QVector<QSet<int>> verifiedShapes(spans.size());
        QVector<std::vector<Sample>> verification(spans.size());
        for (auto pose : poses) {
            if (stopped()) {
                break;
            }
            auto &seen = verifiedShapes[pose.span];
            const int id = pose.shape->primitive->shapeId;
            if (!fits(pose.score) || seen.size() >= kChainAlternatives || seen.contains(id)) {
                continue;
            }
            auto &probes = verification[pose.span];
            if (probes.empty()) {
                probes = verificationSamples(spans[pose.span]);
            }
            pose.score = evaluate(jobFor(pose, 0, static_cast<int>(probes.size())), probes);
            if (fits(pose.score) && containedNearGuide(pose, spans[pose.span])) {
                seen.insert(id);
                result.push_back(std::move(pose));
            }
        }
        std::stable_sort(result.begin(), result.end(), order);

        return result;
    }

    bool joins(const Link &before, const Pose &after, const Span &span) const {
        const auto &knot = guide_[span.first];
        const auto incoming = guide_.direction(span.first, false);
        const auto outgoing = guide_.direction(span.first, true);
        const auto previous = jobFor(before.pose);
        const auto next = jobFor(after);
        if (!lining::inkSection(edges_.data(), previous, probe({knot.center, incoming, knot.width})).covered
            || !lining::inkSection(edges_.data(), next, probe({knot.center, outgoing, knot.width})).covered) {
            return false;
        }
        const auto tangent = unit(incoming + outgoing);
        if (knot.hard && (tangent.isNull() || component(incoming, outgoing) < 1.0 - kCurveTolerance * kCurveTolerance)) {
            return true;
        }
        const auto shared = probe({knot.center, tangent, knot.width});
        const auto left = lining::inkSection(edges_.data(), previous, shared);
        const auto right = lining::inkSection(edges_.data(), next, shared);
        if (!left.covered || !right.covered) {
            return false;
        }
        const auto center = [](const lining::Section &section) { return std::midpoint(section.left, section.right); };
        const double reach = std::min({knot.width * 0.5, (knot.distance - guide_[before.first].distance) * 0.5,
                                       (guide_[span.last].distance - knot.distance) * 0.5});
        const auto earlier = lining::inkSection(edges_.data(), previous, probe(guide_.at(knot.distance - reach)));
        const auto later = lining::inkSection(edges_.data(), next, probe(guide_.at(knot.distance + reach)));

        return earlier.covered && later.covered && std::abs(center(left) - center(right)) <= kCurveTolerance
            && std::abs((center(left) - center(earlier)) - (center(later) - center(right))) <= kCurveTolerance;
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
                if (first == 0 || (!states[first].isEmpty() && states[first].front().count < options_.shapeBudget)) {
                    spans.push_back(span(first, end));
                }
            }
            QVector<Link> next;
            for (const auto &pose : candidates(spans)) {
                const auto &segment = spans[pose.span];
                if (segment.first == 0) {
                    next.push_back({pose, 0, -1, 1, pose.score});
                    continue;
                }
                const auto &previous = states[segment.first];
                for (int index = 0; index < previous.size(); ++index) {
                    const auto &link = previous[index];
                    if (link.count < options_.shapeBudget && joins(link, pose, segment)) {
                        next.push_back({pose, segment.first, index, link.count + 1, lining::combine(link.quality, pose.score)});
                    }
                }
            }
            std::stable_sort(next.begin(), next.end(), [](const Link &first, const Link &second) {
                return linkKey(first) < linkKey(second);
            });
            QSet<QPair<int, int>> retained;
            QSet<int> shapes;
            for (const bool distinct : {true, false}) {
                for (const auto &link : next) {
                    if (states[end].size() >= kChainAlternatives) {
                        break;
                    }
                    const int id = link.pose.shape->primitive->shapeId;
                    const auto key = qMakePair(link.first, id);
                    if (retained.contains(key) || (distinct && shapes.contains(id))) {
                        continue;
                    }
                    states[end].push_back(link);
                    retained.insert(key);
                    shapes.insert(id);
                }
            }
            std::stable_sort(states[end].begin(), states[end].end(), [](const Link &first, const Link &second) {
                return linkKey(first) < linkKey(second);
            });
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

    QJsonObject polishContour(QVector<Link> *chain, const Polygons &ribbon) const {
        if (chain->size() < 2) {
            return {};
        }
        if (options_.phaseProgress) {
            options_.phaseProgress(QStringLiteral("contourPolish"));
        }
        QVector<Span> spans;
        QVector<PlacementInk> ink;
        std::vector<JoinContour> contours;
        for (qsizetype index = 0; index < chain->size() && !stopped(); ++index) {
            const auto &link = (*chain)[index];
            const int end = index + 1 < chain->size() ? (*chain)[index + 1].first : guide_.last();
            spans.push_back(span(link.first, end));
            ink.push_back(placementInk(link.pose));
        }
        QVector<int> authoredCorners{0, guide_.last()};
        for (int index = 1; index < guide_.last(); ++index) {
            if (guide_[index].hard
                && component(guide_.direction(index, false), guide_.direction(index, true))
                    < std::cos(compact::kMaximumBoundaryTurn)) {
                authoredCorners.push_back(index);
            }
        }
        TurnScore initial;
        for (qsizetype index = 1; index < chain->size() && !stopped(); ++index) {
            const auto &knot = guide_[(*chain)[index].first];
            const auto padding = QPointF(knot.width, knot.width);
            const auto overlap = catalog::intersect(ink[index - 1].polygons, ink[index].polygons);
            const auto joint = catalog::painterPath(overlap).boundingRect();
            const QRectF anchor(knot.center - padding, knot.center + padding);
            const auto window = (joint.isEmpty() ? anchor : anchor.united(joint))
                .adjusted(-knot.width, -knot.width, knot.width, knot.width);
            const QRectF context(window.topLeft() - padding, window.bottomRight() + padding);
            const Polygons clip{QPolygonF(context)};
            const double radius = knot.width * kCurveTolerance * 0.5;
            const double minimumOverlap = std::max(catalog::kVerificationClearance * catalog::kVerificationClearance,
                std::min(catalog::area(overlap), radius * radius));
            auto &contour = contours.emplace_back(JoinContour{window, context, clip,
                intentionalTurns(ribbon, clip, window, authoredCorners, radius), {}, radius, minimumOverlap});
            contour.metrics = contour.measure(nearbyInk(ink, contour));
            initial.add(contour.metrics);
        }
        int accepted = 0;
        for (int level = 0; level < kPolishLevels && !stopped(); ++level) {
            for (qsizetype order = 0; order < chain->size() && !stopped(); ++order) {
                const qsizetype index = level % 2 == 0 ? order : chain->size() - 1 - order;
                if (polishPlacement(index, level, spans[index], chain, &ink, &contours)) {
                    ++accepted;
                }
            }
        }
        TurnScore final;
        for (const auto &contour : contours) {
            final.add(contour.metrics);
        }

        return {{QStringLiteral("joins"), static_cast<qsizetype>(contours.size())}, {QStringLiteral("acceptedMoves"), accepted},
                {QStringLiteral("initialSharpTurns"), initial.count}, {QStringLiteral("finalSharpTurns"), final.count},
                {QStringLiteral("initialSharpestTurnDegrees"), initial.maximum * 180.0 / std::numbers::pi},
                {QStringLiteral("finalSharpestTurnDegrees"), final.maximum * 180.0 / std::numbers::pi},
                {QStringLiteral("initialEnergy"), initial.energy}, {QStringLiteral("finalEnergy"), final.energy}};
    }

    QVector<compact::BoundaryExclusion> intentionalTurns(const Polygons &ribbon, const Polygons &clip,
                                                           const QRectF &window, const QVector<int> &authored,
                                                           double observationRadius) const {
        QVector<int> local;
        for (const int index : authored) {
            const auto &knot = guide_[index];
            if (window.adjusted(-knot.width, -knot.width, knot.width, knot.width).contains(knot.center)) {
                local.push_back(index);
            }
        }
        if (local.isEmpty()) {
            return {};
        }
        const auto target = catalog::intersect(ribbon, clip);
        if (target.isEmpty()) {
            return {};
        }
        const compact::BoundaryModel boundary(target, observationRadius);
        QVector<compact::BoundaryExclusion> result;
        for (const auto &corner : boundary.protectedCorners()) {
            if (!window.contains(corner)) {
                continue;
            }
            for (const int index : local) {
                const auto &knot = guide_[index];
                if (QLineF(knot.center, corner).length() <= knot.width) {
                    result.push_back({corner, knot.width * kCurveTolerance});
                    break;
                }
            }
        }

        return result;
    }

    bool polishPlacement(qsizetype index, int level, const Span &span, QVector<Link> *chain,
                         QVector<PlacementInk> *ink, std::vector<JoinContour> *contours) const {
        struct Observation {
            JoinContour *contour;
            Polygons unchanged;
        };
        struct Move {
            Pose pose;
            PlacementInk ink;
            QVector<compact::ExposedTurnMetrics> metrics;
        };
        const auto &bounds = (*ink)[index].bounds;
        const double step = std::ldexp(kPolishStepFraction * std::min(span.from.width, span.to.width), -level);
        const auto influence = bounds.adjusted(-step, -step, step, step);
        QVector<Observation> observations;
        TurnScore bestScore;
        for (auto &contour : *contours) {
            if (contour.context.intersects(influence)) {
                observations.push_back({&contour, nearbyInk(*ink, contour, index)});
                bestScore.add(contour.metrics);
            }
        }
        if (bestScore.count == 0) {
            return false;
        }
        auto &link = (*chain)[index];
        std::optional<Move> best;
        for (const auto &adjustment : polishMoves(span, bounds, step)) {
            if (stopped()) {
                return false;
            }
            auto candidate = link.pose;
            candidate.transform = catalog::emittedTransform(candidate.transform * adjustment);
            if (candidate.transform == link.pose.transform || !candidate.transform.isInvertible()) {
                continue;
            }
            auto moved = placementInk(candidate);
            const auto connected = [&](qsizetype neighbor, qsizetype join) {
                return moved.bounds.intersects((*ink)[neighbor].bounds)
                    && catalog::area(catalog::intersect(moved.polygons, (*ink)[neighbor].polygons))
                        >= (*contours)[join].minimumOverlap;
            };
            if ((index > 0 && !connected(index - 1, index - 1))
                || (index + 1 < chain->size() && !connected(index + 1, index))) {
                continue;
            }
            QVector<compact::ExposedTurnMetrics> metrics;
            TurnScore score;
            for (const auto &observation : observations) {
                const auto &contour = *observation.contour;
                const auto clipped = catalog::intersect(moved.polygons, contour.clip);
                const auto measured = contour.measure(catalog::unite(observation.unchanged + clipped));
                if (measured.components > contour.metrics.components || measured.holes > contour.metrics.holes) {
                    break;
                }
                score.add(measured);
                metrics.push_back(measured);
            }
            if (metrics.size() == observations.size() && improvesTurns(score, bestScore)) {
                bestScore = score;
                best = Move{candidate, std::move(moved), std::move(metrics)};
            }
        }
        if (!best) {
            return false;
        }
        const auto probes = verificationSamples(span);
        link.pose = best->pose;
        link.pose.score = evaluate(jobFor(link.pose, 0, static_cast<int>(probes.size())), probes);
        (*ink)[index] = std::move(best->ink);
        for (qsizetype observed = 0; observed < observations.size(); ++observed) {
            observations[observed].contour->metrics = best->metrics[observed];
        }

        return true;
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
    int cudaBatches_ = 0;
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
