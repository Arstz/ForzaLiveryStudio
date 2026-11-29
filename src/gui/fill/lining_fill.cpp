#include "lining_fill.h"
#include "fill_geometry.h"

#include <algorithm>
#include <cmath>

namespace gui {
namespace {

using fill_geometry::signedArea;

constexpr double kEpsilon = 1e-8;
constexpr double kLiningCurveThreshold = 0.0001;

} // namespace

double liningPointWidth(const PenPoint &point, double defaultWidth) {

    return std::isfinite(point.strokeWidth) && point.strokeWidth > 0.0 ? point.strokeWidth : defaultWidth;
}

QVector<LiningStrokeSegment> buildLiningStroke(const QVector<PenPoint> &points, double defaultWidth) {
    QVector<LiningStrokeSegment> result;
    const auto segments = penSegments(points, false);

    for (int index = 0; index < segments.size(); ++index)
        result.push_back({segments[index], liningPointWidth(points[index], defaultWidth),
            liningPointWidth(points[index + 1], defaultWidth)});

    return result;
}

QPainterPath buildLiningRibbon(const QVector<LiningStrokeSegment> &segments, double widthRatio, bool flatEnds) {
    constexpr double kRibbonStepWidthFraction = 0.1;
    constexpr int kRibbonMinimumSamples = 8;
    constexpr int kRibbonMaximumSamples = 4096;
    QPainterPath result;
    result.setFillRule(Qt::WindingFill);

    if (segments.isEmpty() || !std::isfinite(widthRatio) || widthRatio <= 0.0)
        return result;
    const double uniformWidth = segments.front().startWidth;
    const bool uniform = std::all_of(segments.cbegin(), segments.cend(), [uniformWidth](const auto &segment) {
        return segment.startWidth == uniformWidth && segment.endWidth == uniformWidth;
    });
    if (uniform) {
        QPainterPath centerline(segments.front().centerline.start);
        for (const auto &segment : segments)
            segment.centerline.appendTo(centerline);

        if (!flatEnds) return buildLiningRibbon(centerline, uniformWidth * widthRatio);
        QPainterPathStroker stroker;
        stroker.setWidth(uniformWidth * widthRatio);
        stroker.setCurveThreshold(kLiningCurveThreshold);
        stroker.setCapStyle(Qt::FlatCap);
        stroker.setJoinStyle(Qt::RoundJoin);

        return stroker.createStroke(centerline);
    }
    for (const auto &segment : segments) {
        QPolygonF left;
        QPolygonF right;
        const auto &curve = segment.centerline;
        const double minimumWidth = std::min(segment.startWidth, segment.endWidth) * widthRatio;
        if (!std::isfinite(minimumWidth) || minimumWidth <= 0.0)
            return {};
        const int samples = static_cast<int>(std::clamp(std::ceil(curve.controlLength()
            / (minimumWidth * kRibbonStepWidthFraction)),
            static_cast<double>(kRibbonMinimumSamples), static_cast<double>(kRibbonMaximumSamples)));
        for (int sample = 0; sample <= samples; ++sample) {
            const double fraction = static_cast<double>(sample) / samples;
            const auto point = curve.point(fraction);
            auto direction = curve.derivative(fraction);
            if (QLineF({}, direction).length() <= kEpsilon)
                direction = curve.end - curve.start;
            const double length = QLineF({}, direction).length();
            const auto normal = length > kEpsilon ? QPointF(-direction.y(), direction.x()) / length : QPointF(0.0, 1.0);
            const double radius = (segment.startWidth * (1.0 - fraction) + segment.endWidth * fraction) * widthRatio * 0.5;
            left.push_back(point + normal * radius);
            right.push_back(point - normal * radius);
        }
        std::reverse(right.begin(), right.end());
        auto outline = left + right;
        if (signedArea(outline) < 0.0)
            std::reverse(outline.begin(), outline.end());
        result.addPolygon(outline);
        result.closeSubpath();
        for (const auto &cap : {std::pair{curve.start, segment.startWidth}, std::pair{curve.end, segment.endWidth}}) {
            if (flatEnds && ((&segment == &segments.front() && cap.first == curve.start)
                || (&segment == &segments.back() && cap.first == curve.end))) continue;
            const double radius = cap.second * widthRatio * 0.5;
            result.addEllipse(cap.first, radius, radius);
        }
    }

    return result;
}

LiningPath buildLiningPath(const QVector<PenPoint> &points) {
    LiningPath result;
    if (points.size() < 2) {
        result.error = QStringLiteral("A lining path needs at least two points");
        return result;
    }
    result.segments = penSegments(points, false);
    result.centerline = penPath(points, false);
    if (result.segments.isEmpty()) {
        result.error = QStringLiteral("The lining path has no length");
    }
    return result;
}

QPainterPath buildLiningRibbon(const QPainterPath &centerline, double width) {
    if (centerline.isEmpty() || !std::isfinite(width) || width <= 0.0) {
        return {};
    }
    QPainterPathStroker stroker;
    stroker.setWidth(width);
    stroker.setCurveThreshold(kLiningCurveThreshold);
    stroker.setCapStyle(Qt::RoundCap);
    stroker.setJoinStyle(Qt::RoundJoin);
    return stroker.createStroke(centerline);
}

QPointF liningEndpointDirection(const QVector<PenPoint> &points, int pointIndex) {
    const auto segments = penSegments(points, false);
    if (segments.isEmpty()) return {};
    const bool first = pointIndex == 0;
    const auto &segment = first ? segments.front() : segments.back();
    QPointF direction = segment.derivative(first ? 0.0 : 1.0);
    if (QLineF({}, direction).length() <= kEpsilon) direction = segment.end - segment.start;
    const double length = QLineF({}, direction).length();

    return length > kEpsilon ? direction * ((first ? -1.0 : 1.0) / length) : QPointF();
}

QPainterPath buildLiningRibbon(const QVector<PenPoint> &points, double width) {
    if (points.size() < 2) return {};
    const auto stroke = buildLiningStroke(points, width);
    if (points.front().endCap == 1.0 && points.back().endCap == 1.0) return buildLiningRibbon(stroke);
    QPainterPath ribbon = buildLiningRibbon(stroke, 1.0, true);
    constexpr double kQuarterCircleControl = 0.5522847498307936;
    for (int index : {0, static_cast<int>(points.size()) - 1}) {
        const auto &point = points[index];
        const double radius = liningPointWidth(point, width) * 0.5;
        const QPointF outward = liningEndpointDirection(points, index);
        const QPointF normal(-outward.y(), outward.x());
        const QPointF position = point.position;
        if (point.endCap == 0.0) continue;
        const double depth = std::abs(point.endCap) * radius;
        const QPointF direction = point.endCap > 0.0 ? outward : -outward;
        const QPointF start = position + normal * radius;
        const QPointF tip = position + direction * depth;
        const QPointF end = position - normal * radius;
        QPainterPath cap(start);
        cap.cubicTo(start + direction * (depth * kQuarterCircleControl), tip + normal * (radius * kQuarterCircleControl), tip);
        cap.cubicTo(tip - normal * (radius * kQuarterCircleControl), end + direction * (depth * kQuarterCircleControl), end);
        cap.closeSubpath();
        ribbon = point.endCap > 0.0 ? ribbon.united(cap) : ribbon.subtracted(cap);
    }

    return ribbon.simplified();
}

} // namespace gui
