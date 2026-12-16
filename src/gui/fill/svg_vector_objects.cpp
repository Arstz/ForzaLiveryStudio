#include "svg_vector_objects.h"

#include "fill_contour.h"

#include <QtSvg/QSvgRenderer>

#include <algorithm>
#include <cmath>

namespace gui {
namespace {

QString unsupportedSvgFeature(const QByteArray &svg, const std::function<bool()> &cancelled) {
    QXmlStreamReader reader(svg);
    const QSet<QString> unsupportedElements = {
        QStringLiteral("clippath"),
        QStringLiteral("filter"),
        QStringLiteral("foreignobject"),
        QStringLiteral("image"),
        QStringLiteral("lineargradient"),
        QStringLiteral("mask"),
        QStringLiteral("pattern"),
        QStringLiteral("radialgradient"),
        QStringLiteral("style"),
        QStringLiteral("textpath"),
    };
    while (!reader.atEnd()) {
        if (cancelled && cancelled()) return {};
        reader.readNext();
        if (!reader.isStartElement()) {
            continue;
        }
        const QString element = reader.name().toString().toLower();
        if (unsupportedElements.contains(element)) {
            return element;
        }
        for (const QXmlStreamAttribute &attribute : reader.attributes()) {
            const QString name = attribute.name().toString().toLower();
            const QString value = attribute.value().toString().toLower();
            if (name == QLatin1String("clip-path")
                || name == QLatin1String("filter")
                || name == QLatin1String("mask")
                || value.contains(QStringLiteral("url("))
                || value.contains(QStringLiteral("mix-blend-mode"))) {
                return name;
            }
        }
    }
    return reader.hasError() ? QStringLiteral("invalid XML") : QString();
}

struct SvgBoundary {
    QPainterPath path;
    QRectF bounds;
    int winding = 0;
    int component = -1;
};

QVector<SvgBoundary> svgBoundaries(const QPainterPath &path,
                                   const std::function<bool()> &cancelled) {
    QVector<SvgBoundary> boundaries;
    for (int i = 0; i < path.elementCount();) {
        const QPointF start = path.elementAt(i++);
        QPainterPath outline(start);
        double area = 0.0;
        while (i < path.elementCount() && !path.elementAt(i).isMoveTo()) {
            if (cancelled && cancelled()) return {};
            const auto element = path.elementAt(i++);
            FillBoundarySegment segment{outline.currentPosition(), {}, element};
            if (element.isCurveTo()) {
                segment = {outline.currentPosition(), element, path.elementAt(i + 1),
                           true, path.elementAt(i)};
                i += 2;
            }
            segment.appendTo(outline);
            area += segment.signedArea();
        }
        area += FillBoundarySegment{outline.currentPosition(), {}, start}.signedArea();
        outline.closeSubpath();
        if (!outline.isEmpty()) {
            boundaries.push_back({outline, outline.boundingRect(), area < 0 ? -1 : 1});
        }
    }

    return boundaries;
}

// A Pen contour has one outer boundary. Keep the original cubics for each
// filled component, including any holes, even when SVG packs a word into one path.
QVector<QPainterPath> svgFillComponents(const QPainterPath &path,
                                       const std::function<bool()> &cancelled) {
    int next = 1;
    while (next < path.elementCount() && !path.elementAt(next).isMoveTo()) ++next;
    if (next >= path.elementCount()) return {path};

    auto boundaries = svgBoundaries(path, cancelled);
    std::sort(boundaries.begin(), boundaries.end(), [](const auto &a, const auto &b) {
        if (a.bounds.left() != b.bounds.left()) return a.bounds.left() < b.bounds.left();
        if (a.bounds.width() != b.bounds.width()) return a.bounds.width() > b.bounds.width();
        return a.bounds.height() > b.bounds.height();
    });

    QVector<QPainterPath> components;
    QVector<const SvgBoundary *> active;
    for (SvgBoundary &boundary : boundaries) {
        if (cancelled && cancelled()) return {};
        active.removeIf([&](const SvgBoundary *other) {
            return other->bounds.right() < boundary.bounds.left();
        });
        const SvgBoundary *parent = nullptr;
        for (const SvgBoundary *other : active) {
            if (!other->bounds.intersects(boundary.bounds)) continue;
            if (other->bounds.contains(boundary.bounds) && other->path.contains(boundary.path)) {
                parent = other;
            } else if (other->path.intersects(boundary.path)) {
                // Crossing outlines share a fill rule and cannot be separated by containment.
                return {path};
            }
        }
        const int outside = parent ? parent->winding : 0;
        boundary.winding = path.fillRule() == Qt::OddEvenFill
            ? 1 - outside : outside + boundary.winding;
        if (outside == 0) {
            boundary.component = components.size();
            components.push_back(boundary.path);
            components.back().setFillRule(path.fillRule());
        } else {
            boundary.component = parent->component;
            if (boundary.winding == 0) {
                components[boundary.component].addPath(boundary.path);
            }
        }
        active.push_back(&boundary);
    }

    return components;
}

class SvgCaptureEngine final : public QPaintEngine {
public:
    explicit SvgCaptureEngine(const std::function<bool()> &cancelled)
        : QPaintEngine(QPaintEngine::AllFeatures), cancelled_(cancelled) {
    }

    bool begin(QPaintDevice *) override {
        setActive(true);
        return true;
    }

    bool end() override {
        setActive(false);
        return true;
    }

    Type type() const override {
        return QPaintEngine::User;
    }

    void updateState(const QPaintEngineState &) override {
    }

    void drawPath(const QPainterPath &path) override {
        if (cancelled_ && cancelled_()) return;
        if (state == nullptr || path.isEmpty()) {
            return;
        }
        if (painter() != nullptr && painter()->hasClipping()) {
            markUnsupported(QStringLiteral("clip paths"));
            return;
        }

        const qreal opacity = state->opacity();
        if (!std::isfinite(opacity) || opacity <= 0.0) {
            return;
        }
        const QTransform transform = state->transform();
        const QBrush brush = state->brush();
        if (brush.style() != Qt::NoBrush) {
            if (brush.style() != Qt::SolidPattern) {
                markUnsupported(QStringLiteral("gradients, patterns, or textured fills"));
                return;
            }
            QColor color = brush.color();
            color.setAlphaF(std::clamp(color.alphaF() * opacity, 0.0, 1.0));
            if (color.alpha() > 0) {
                appendFill(transform.map(path), color);
            }
            return;
        }

        const QPen pen = state->pen();
        if (pen.style() == Qt::NoPen || pen.color().alpha() == 0) {
            return;
        }
        if (pen.brush().style() != Qt::SolidPattern) {
            markUnsupported(QStringLiteral("gradient or textured strokes"));
            return;
        }
        QPainterPathStroker stroker(pen);
        QPainterPath stroke = stroker.createStroke(path);
        if (stroke.isEmpty()) {
            return;
        }
        QColor color = pen.color();
        color.setAlphaF(std::clamp(color.alphaF() * opacity, 0.0, 1.0));
        appendFill(transform.map(stroke), color);
    }

    void drawPixmap(const QRectF &, const QPixmap &, const QRectF &) override {
        markUnsupported(QStringLiteral("embedded raster images, masks, or patterns"));
    }

    void drawImage(const QRectF &, const QImage &, const QRectF &,
                   Qt::ImageConversionFlags) override {
        markUnsupported(QStringLiteral("embedded raster images, masks, or patterns"));
    }

    void drawTextItem(const QPointF &position, const QTextItem &textItem) override {
        if (cancelled_ && cancelled_()) return;
        if (state == nullptr || textItem.text().isEmpty()) {
            return;
        }
        if (painter() != nullptr && painter()->hasClipping()) {
            markUnsupported(QStringLiteral("clipped text"));
            return;
        }
        const qreal opacity = state->opacity();
        if (!std::isfinite(opacity) || opacity <= 0.0) {
            return;
        }
        const QPen pen = state->pen();
        if (pen.style() == Qt::NoPen || pen.brush().style() != Qt::SolidPattern) {
            markUnsupported(QStringLiteral("gradient or patterned text"));
            return;
        }

        QColor color = pen.color();
        color.setAlphaF(std::clamp(color.alphaF() * opacity, 0.0, 1.0));
        if (color.alpha() == 0) {
            return;
        }

        const QString text = textItem.text();
        const QFont font = textItem.font();
        const QFontMetricsF metrics(font);
        const QTransform transform = state->transform();
        const bool separable = !(textItem.renderFlags() & QTextItem::RightToLeft)
            && std::all_of(text.cbegin(), text.cend(), [](QChar character) {
                   return !character.isHighSurrogate()
                       && !character.isLowSurrogate()
                       && character.combiningClass() == 0;
               });
        if (separable) {
            QString prefix;
            prefix.reserve(text.size());
            for (const QChar character : text) {
                if (cancelled_ && cancelled_()) return;
                const qreal offset = metrics.horizontalAdvance(prefix);
                QPainterPath glyph;
                glyph.addText(position + QPointF(offset, 0.0), font, QString(character));
                if (!glyph.isEmpty()) {
                    appendFill(transform.map(glyph), color);
                }
                prefix.append(character);
            }
            if (!objects.isEmpty()) {
                return;
            }
        }

        QPainterPath glyphs;
        glyphs.addText(position, font, text);
        if (glyphs.isEmpty()) {
            markUnsupported(QStringLiteral("a font without vector glyph outlines"));
        } else {
            appendFill(transform.map(glyphs), color);
        }
    }

    QVector<SvgVectorObject> objects;
    QString fallbackReason;

private:
    const std::function<bool()> &cancelled_;

    void appendFill(const QPainterPath &path, const QColor &color) {
        for (const auto &component : svgFillComponents(path, cancelled_)) {
            objects.push_back({component, color});
        }
    }

    void markUnsupported(const QString &feature) {
        if (fallbackReason.isEmpty()) {
            fallbackReason = QStringLiteral("SVG object selection does not support %1")
                                 .arg(feature);
        }
    }
};

class SvgCaptureDevice final : public QPaintDevice {
public:
    SvgCaptureDevice(const QSize &size, const std::function<bool()> &cancelled)
        : engine(cancelled), size_(size) {
    }

    QPaintEngine *paintEngine() const override {
        return const_cast<SvgCaptureEngine *>(&engine);
    }

    SvgCaptureEngine engine;

protected:
    int metric(PaintDeviceMetric metric) const override {
        switch (metric) {
        case PdmWidth:
            return size_.width();
        case PdmHeight:
            return size_.height();
        case PdmWidthMM:
            return qRound(size_.width() * 25.4 / 96.0);
        case PdmHeightMM:
            return qRound(size_.height() * 25.4 / 96.0);
        case PdmDpiX:
        case PdmPhysicalDpiX:
            return 96;
        case PdmDpiY:
        case PdmPhysicalDpiY:
            return 96;
        case PdmDepth:
            return 32;
        case PdmNumColors:
            return 16'777'216;
        case PdmDevicePixelRatio:
            return 1;
        case PdmDevicePixelRatioScaled:
            return 65'536;
        default:
            return 0;
        }
    }

private:
    QSize size_;
};

} // namespace

SvgVectorDocument extractSvgVectorObjects(const QByteArray &svg,
                                           const QSize &logicalSize,
                                           const std::function<bool()> &cancelled) {
    SvgVectorDocument result;
    if (svg.isEmpty() || logicalSize.isEmpty()) {
        result.fallbackReason = QStringLiteral("SVG source or dimensions are empty");
        return result;
    }
    const QString unsupported = unsupportedSvgFeature(svg, cancelled);
    if (cancelled && cancelled()) return result;
    if (!unsupported.isEmpty()) {
        result.fallbackReason = QStringLiteral("SVG object selection does not support %1")
                                    .arg(unsupported);
        return result;
    }
    QSvgRenderer renderer(svg);
    if (!renderer.isValid()) {
        result.fallbackReason = QStringLiteral("SVG source could not be parsed");
        return result;
    }

    if (cancelled && cancelled()) return result;
    SvgCaptureDevice device(logicalSize, cancelled);
    QPainter painter(&device);
    renderer.render(&painter, QRectF(QPointF(), QSizeF(logicalSize)));
    painter.end();
    result.objects = std::move(device.engine.objects);
    result.fallbackReason = device.engine.fallbackReason;
    if (result.fallbackReason.isEmpty() && result.objects.isEmpty()) {
        result.fallbackReason = QStringLiteral("SVG contains no selectable filled objects");
    }
    return result;
}

bool useSvgObjectSelection(const SvgVectorDocument &document,
                           bool rasterFallbackRequested) {
    return !rasterFallbackRequested && document.supportsObjectSelection();
}

SvgVectorObjectHit svgVectorObjectAt(const SvgVectorDocument &document,
                                     const QPointF &point,
                                     const std::function<bool()> &cancelled) {
    SvgVectorObjectHit result;
    if (!document.supportsObjectSelection()) {
        return result;
    }
    for (int index = document.objects.size() - 1; index >= 0; --index) {
        if (cancelled && cancelled()) return result;
        const SvgVectorObject &object = document.objects[index];
        if (object.path.controlPointRect().contains(point)
            && object.path.contains(point)) {
            result.path = object.path;
            result.color = object.color;
            result.objectIndex = index;
            return result;
        }
    }
    return result;
}

} // namespace gui
