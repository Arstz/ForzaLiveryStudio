#include <QCoreApplication>
#include <QDebug>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRectF>
#include <QSaveFile>
#include <QTransform>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <vector>

namespace {

constexpr int kRasterSize = 160;
constexpr int kCoarseSize = 32;
constexpr int kAngleCount = 48;
constexpr int kRingCount = 8;
constexpr double kExtent = 4.0;
constexpr double kFullTurn = 2.0 * std::numbers::pi;
constexpr int kVerificationSize = 256;
constexpr double kMinimumScore = 0.93;

struct Vertex {
    QPointF position;
    double alpha;
};

using Triangle = std::array<int, 3>;
using Polar = std::array<std::array<float, kAngleCount>, kRingCount>;

double cross(QPointF first, QPointF second) {
    return first.x() * second.y() - first.y() * second.x();
}

class Raster {
public:
    explicit Raster(int size) : size_(size), alpha_(size * size) {}

    double sample(QPointF point) const {
        const double x = toPixel(point.x()) - 0.5;
        const double y = toPixel(point.y()) - 0.5;
        if (x < 0 || x >= size_ - 1 || y < 0 || y >= size_ - 1) {
            return 0;
        }
        const auto left = static_cast<int>(x);
        const auto top = static_cast<int>(y);
        const auto start = top * size_ + left;
        const double upper = std::lerp(alpha_[start], alpha_[start + 1], x - left);
        const double lower = std::lerp(alpha_[start + size_], alpha_[start + size_ + 1], x - left);
        return std::lerp(upper, lower, y - top);
    }

    double coordinate(int pixel) const {
        return (pixel + 0.5) * (2 * kExtent) / size_ - kExtent;
    }

    void draw(const Vertex &a, const Vertex &b, const Vertex &c) {
        const QPointF edge = c.position - a.position;
        const double area = cross(b.position - a.position, edge);
        if (std::abs(area) < 1e-12) {
            return;
        }
        const QRectF bounds = QRectF{
            QPointF{std::min({a.position.x(), b.position.x(), c.position.x()}),
                    std::min({a.position.y(), b.position.y(), c.position.y()})},
            QPointF{std::max({a.position.x(), b.position.x(), c.position.x()}),
                    std::max({a.position.y(), b.position.y(), c.position.y()})}};
        const int left = std::max(0, static_cast<int>(std::floor(toPixel(bounds.left()))));
        const int right = std::min(size_ - 1, static_cast<int>(std::ceil(toPixel(bounds.right()))));
        const int top = std::max(0, static_cast<int>(std::floor(toPixel(bounds.top()))));
        const int bottom = std::min(size_ - 1, static_cast<int>(std::ceil(toPixel(bounds.bottom()))));
        for (int row = top; row <= bottom; ++row) {
            for (int column = left; column <= right; ++column) {
                const QPointF offset{coordinate(column) - a.position.x(), coordinate(row) - a.position.y()};
                const double weightB = cross(offset, edge) / area;
                const double weightC = cross(b.position - a.position, offset) / area;
                const double weightA = 1 - weightB - weightC;
                if (std::min({weightA, weightB, weightC}) >= -1e-9) {
                    const auto alpha = static_cast<float>(a.alpha * weightA + b.alpha * weightB + c.alpha * weightC);
                    auto &pixel = alpha_[row * size_ + column];
                    pixel = std::max(pixel, alpha);
                }
            }
        }
    }

    const std::vector<float> &pixels() const { return alpha_; }

private:
    double toPixel(double coord) const { return (coord + kExtent) * size_ / (2 * kExtent); }

    int size_;
    std::vector<float> alpha_;
};

struct Shape {
    int id;
    std::vector<Vertex> vertices;
    std::vector<Triangle> triangles;
    std::vector<QPointF> hull;
    std::vector<QPointF> outline;
    QRectF bounds;
    QTransform box;
    QTransform normalize;
    QTransform denormalize;
    Raster ink{kRasterSize};
    Polar polar{};
    std::array<double, kRingCount> rings{};
    std::array<double, kCoarseSize * kCoarseSize> coarse{};
};

Raster rasterize(const Shape &shape, const QTransform &transform, int size) {
    auto vertices = shape.vertices;
    for (auto &vertex : vertices) {
        vertex.position = transform.map(vertex.position);
    }
    Raster raster(size);
    for (const auto &face : shape.triangles) {
        raster.draw(vertices[face[0]], vertices[face[1]], vertices[face[2]]);
    }
    return raster;
}

QTransform whiten(const Raster &raster) {
    double mass = 0, x = 0, y = 0, xx = 0, xy = 0, yy = 0;
    constexpr int size = kRasterSize;
    for (int row = 0; row < size; ++row) {
        for (int column = 0; column < size; ++column) {
            const double alpha = raster.pixels()[row * size + column];
            const double px = raster.coordinate(column);
            const double py = raster.coordinate(row);
            mass += alpha;
            x += alpha * px;
            y += alpha * py;
            xx += alpha * px * px;
            xy += alpha * px * py;
            yy += alpha * py * py;
        }
    }
    if (mass == 0) {
        return {};
    }
    x /= mass;
    y /= mass;
    const double width = std::sqrt(std::max(1e-8, xx / mass - x * x));
    const double skew = (xy / mass - x * y) / width;
    const double height = std::sqrt(std::max(1e-8, yy / mass - y * y - skew * skew));
    return QTransform(width, skew, 0, height, x, y).inverted();
}

std::vector<QPointF> hullCorners(const std::vector<Vertex> &vertices, const QTransform &box,
                                std::vector<QPointF> &outline) {
    std::vector<QPointF> points;
    for (const auto &vertex : vertices) {
        points.push_back(box.map(vertex.position));
    }
    std::ranges::sort(points, [](QPointF a, QPointF b) {
        return std::pair(a.x(), a.y()) < std::pair(b.x(), b.y());
    });
    std::vector<QPointF> hull;
    const auto extend = [&](const auto &range) {
        const size_t start = hull.size();
        for (const QPointF point : range) {
            while (hull.size() >= start + 2
                   && cross(hull.back() - hull[hull.size() - 2], point - hull.back()) <= 1e-8) {
                hull.pop_back();
            }
            hull.push_back(point);
        }
        hull.pop_back();
    };
    extend(points);
    std::ranges::reverse(points);
    extend(points);
    outline = hull;
    while (hull.size() > 3) {
        size_t weakest = 0;
        double closest = 0.006;
        for (size_t index = 0; index < hull.size(); ++index) {
            const QPointF before = hull[(index + hull.size() - 1) % hull.size()];
            const QPointF after = hull[(index + 1) % hull.size()];
            const QPointF edge = after - before;
            const double distance = std::abs(cross(edge, hull[index] - before))
                / std::max(1e-8, std::hypot(edge.x(), edge.y()));
            if (distance < closest) {
                closest = distance;
                weakest = index;
            }
        }
        if (closest == 0.006) {
            break;
        }
        hull.erase(hull.begin() + weakest);
    }
    const auto unbox = box.inverted();
    for (auto *contour : {&hull, &outline}) {
        for (auto &point : *contour) {
            point = unbox.map(point);
        }
    }
    return hull;
}

Shape readShape(int id, const QJsonObject &object) {
    Shape shape{id};
    const auto points = object.value("vertices").toArray();
    const auto faces = object.value("triangles").toArray();
    for (const auto &value : points) {
        const auto vertex = value.toArray();
        shape.vertices.push_back({{vertex[0].toDouble(), vertex[1].toDouble()}, vertex[2].toDouble(1)});
    }
    double left = INFINITY, right = -INFINITY, top = INFINITY, bottom = -INFINITY;
    std::vector<bool> referenced(shape.vertices.size());
    for (const auto &value : faces) {
        const auto ids = value.toArray();
        const Triangle tri{ids[0].toInt(), ids[1].toInt(), ids[2].toInt()};
        if (std::ranges::all_of(tri, [&](int index) { return shape.vertices.at(index).alpha <= 0; })) {
            continue;
        }
        for (const int index : tri) {
            referenced[index] = true;
            const QPointF p = shape.vertices[index].position;
            left = std::min(left, p.x());
            right = std::max(right, p.x());
            top = std::min(top, p.y());
            bottom = std::max(bottom, p.y());
        }
        shape.triangles.push_back(tri);
    }
    if (shape.triangles.empty() || left >= right || top >= bottom) {
        throw std::runtime_error("shape has no visible geometry");
    }
    const double width = (right - left) * 0.5;
    const double height = (bottom - top) * 0.5;
    shape.bounds = QRectF(QPointF(left, top), QPointF(right, bottom));
    shape.box = QTransform(width, 0, 0, height, left + width, top + height).inverted();
    std::vector<Vertex> drawn;
    for (size_t index = 0; index < shape.vertices.size(); ++index) {
        if (referenced[index]) {
            drawn.push_back(shape.vertices[index]);
        }
    }
    shape.hull = hullCorners(drawn, shape.box, shape.outline);
    const auto scaledBox = shape.box * QTransform::fromScale(3, 3);
    shape.normalize = scaledBox * whiten(rasterize(shape, scaledBox, kRasterSize));
    shape.denormalize = shape.normalize.inverted();
    for (auto &point : shape.outline) {
        point = shape.normalize.map(point);
    }
    shape.ink = rasterize(shape, shape.normalize, kRasterSize);
    for (int ring = 0; ring < kRingCount; ++ring) {
        const double radius = kExtent * (ring + 0.5) / kRingCount;
        for (int index = 0; index < kAngleCount; ++index) {
            const double angle = kFullTurn * index / kAngleCount;
            const auto alpha = static_cast<float>(shape.ink.sample({radius * std::cos(angle), radius * std::sin(angle)}) * radius);
            shape.polar[ring][index] = alpha;
            shape.rings[ring] += alpha;
        }
    }
    for (int y = 0; y < kCoarseSize; ++y) {
        for (int x = 0; x < kCoarseSize; ++x) {
            shape.coarse[y * kCoarseSize + x] = shape.ink.sample({
                (x + 0.5) * (2 * kExtent) / kCoarseSize - kExtent,
                (y + 0.5) * (2 * kExtent) / kCoarseSize - kExtent});
        }
    }
    return shape;
}

template<typename Numbers>
double overlap(const Numbers &source, const Numbers &target) {
    double delta = 0, mass = 0;
    for (size_t index = 0; index < source.size(); ++index) {
        delta += std::abs(source[index] - target[index]);
        mass += source[index] + target[index];
    }
    return mass > 0 ? 1 - delta / mass : 0;
}

double coarseOverlap(const Shape &source, const Shape &target, const QTransform &fit) {
    const auto inverse = fit.inverted();
    double delta = 0, mass = 0;
    for (int y = 0; y < kCoarseSize; ++y) {
        for (int x = 0; x < kCoarseSize; ++x) {
            const double a = source.coarse[y * kCoarseSize + x];
            const double b = target.ink.sample(inverse.map(QPointF{
                (x + 0.5) * (2 * kExtent) / kCoarseSize - kExtent,
                (y + 0.5) * (2 * kExtent) / kCoarseSize - kExtent}));
            delta += std::abs(a - b);
            mass += a + b;
        }
    }
    return mass > 0 ? 1 - delta / mass : 0;
}

QTransform basis(QPointF a, QPointF b, QPointF c) {
    return {b.x() - a.x(), b.y() - a.y(), c.x() - a.x(), c.y() - a.y(), a.x(), a.y()};
}

QTransform rotation(double angle, bool reflected) {
    QTransform turn;
    turn.rotateRadians(angle);
    return QTransform::fromScale(1, reflected ? -1 : 1) * turn;
}

QTransform alignHullCorners(const Shape &source, const Shape &target, const QTransform &fit) {
    const QPointF first = source.normalize.map(source.hull.front());
    const auto distance = [](QPointF a, QPointF b) {
        const auto delta = a - b;
        return QPointF::dotProduct(delta, delta);
    };
    const auto opposite = std::ranges::max_element(source.hull, {}, [&](QPointF corner) {
        return distance(first, source.normalize.map(corner));
    });
    const QPointF second = source.normalize.map(*opposite);
    const auto outermost = std::ranges::max_element(source.hull, {}, [&](QPointF corner) {
        return std::abs(cross(second - first, source.normalize.map(corner) - first));
    });
    const QPointF third = source.normalize.map(*outermost);
    const auto corresponding = [&](QPointF point) {
        const auto closest = std::ranges::min_element(target.hull, {}, [&](QPointF corner) {
            return distance(point, fit.map(target.normalize.map(corner)));
        });
        return target.normalize.map(*closest);
    };
    const auto targetBasis = basis(corresponding(first), corresponding(second), corresponding(third));
    return targetBasis.isInvertible() ? targetBasis.inverted() * basis(first, second, third) : fit;
}

struct Fit {
    QTransform matrix;
    double score;
    double change;
};

double placementChange(const Shape &source, const Shape &target, const QTransform &placement) {
    const auto boxFit = target.box.inverted() * placement * source.box;
    return std::abs(boxFit.m11() - 1) + std::abs(boxFit.m22() - 1)
        + std::abs(boxFit.m12()) + std::abs(boxFit.m21()) + std::abs(boxFit.dx()) + std::abs(boxFit.dy());
}

Fit measure(const Shape &source, const Shape &target, const QTransform &normalized) {
    const QTransform placement = target.normalize * normalized * source.denormalize;
    const QRectF bounds = source.bounds.united(placement.mapRect(target.bounds));
    const auto center = bounds.center();
    const auto frame = QTransform::fromTranslate(-center.x(), -center.y())
        * QTransform::fromScale((2 * kExtent - 0.25) / bounds.width(), (2 * kExtent - 0.25) / bounds.height());
    const auto a = rasterize(source, frame, kVerificationSize);
    const auto b = rasterize(target, placement * frame, kVerificationSize);
    const double score = overlap(a.pixels(), b.pixels());
    return {placement, score, placementChange(source, target, placement)};
}

Fit fitMatchingOutlines(const Shape &source, const Shape &target) {
    const int size = static_cast<int>(source.outline.size());
    if (size < 3 || size != static_cast<int>(target.outline.size())) {
        return {};
    }
    const int span = size / 3;
    const auto sourceBasis = basis(source.outline[0], source.outline[span], source.outline[2 * span]);
    const int samples = std::min(size, 9);
    QTransform best;
    double bestChange = INFINITY;
    for (int shift = 0; shift < size; ++shift) {
        for (const int direction : {1, -1}) {
            const auto targetPoint = [&](int index) {
                return target.outline[(shift + index * direction + size) % size];
            };
            const auto targetBasis = basis(targetPoint(0), targetPoint(span), targetPoint(2 * span));
            if (!targetBasis.isInvertible()) {
                continue;
            }
            const auto fit = targetBasis.inverted() * sourceBasis;
            bool matching = true;
            for (int sample = 0; sample < samples && matching; ++sample) {
                const int index = sample * size / samples;
                const QPointF offset = fit.map(targetPoint(index)) - source.outline[index];
                matching = QPointF::dotProduct(offset, offset) < 0.0001;
            }
            if (matching) {
                const double change = placementChange(source, target, target.normalize * fit * source.denormalize);
                if (change < bestChange) {
                    bestChange = change;
                    best = fit;
                }
            }
        }
    }
    if (!std::isfinite(bestChange) || (size <= 4 && coarseOverlap(source, target, best) < 0.85)) {
        return {};
    }
    return measure(source, target, best);
}

Fit fitShape(const Shape &source, const Shape &target) {
    const Fit outline = fitMatchingOutlines(source, target);
    if (outline.score >= 0.9999) {
        return outline;
    }
    const int corners = static_cast<int>(source.hull.size());
    const bool matchCorners = corners >= 3 && corners <= 8 && corners == static_cast<int>(target.hull.size());
    if (!matchCorners && overlap(source.rings, target.rings) < 0.85) {
        return outline;
    }
    const QTransform boxFit = target.denormalize * target.box * source.box.inverted() * source.normalize;
    std::vector<std::pair<double, QTransform>> candidates;
    const auto add = [&](const QTransform &transform) {
        if (transform.isInvertible()) {
            const double coarse = coarseOverlap(source, target, transform);
            if (coarse >= 0.85) {
                candidates.emplace_back(coarse, transform);
            }
        }
    };
    add(boxFit);

    if (matchCorners) {
        const QTransform sourceBasis = basis(source.hull[0], source.hull[corners / 3], source.hull[2 * corners / 3]);
        for (int index = 0; index < corners; ++index) {
            for (const int direction : {1, -1}) {
                const QPointF a = target.hull[index];
                const QPointF b = target.hull[(index + direction * (corners / 3) + corners) % corners];
                const QPointF c = target.hull[(index + direction * (2 * corners / 3) + corners) % corners];
                add(target.denormalize * basis(a, b, c).inverted() * sourceBasis * source.normalize);
            }
        }
    }

    for (const bool reflected : {false, true}) {
        std::array<std::pair<double, int>, kAngleCount> shifts;
        for (int angle = 0; angle < kAngleCount; ++angle) {
            double delta = 0;
            for (int ring = 0; ring < kRingCount; ++ring) {
                for (int index = 0; index < kAngleCount; ++index) {
                    const int rotated = reflected ? angle - index : index - angle;
                    delta += std::abs(source.polar[ring][index]
                        - target.polar[ring][rotated < 0 ? rotated + kAngleCount : rotated]);
                }
            }
            shifts[angle] = {delta, angle};
        }
        std::partial_sort(shifts.begin(), shifts.begin() + 2, shifts.end());
        for (const auto &[_, index] : {shifts[0], shifts[1]}) {
            for (const double offset : {0.0, -0.5, 0.5}) {
                add(rotation(kFullTurn * (index + offset) / kAngleCount, reflected));
            }
        }
    }
    if (candidates.empty()) {
        return outline;
    }
    const auto best = std::max_element(candidates.begin(), candidates.end(), [](const auto &a, const auto &b) {
        return a.first < b.first;
    });
    if (best->first < 0.89) {
        return outline;
    }
    auto [score, transform] = *best;
    for (const double step : {0.04, 0.015}) {
        for (int component = 0; component < 6; ++component) {
            for (const double direction : {-1.0, 1.0}) {
                std::array<double, 6> values{1, 0, 0, 1, 0, 0};
                values[component] += step * direction;
                const auto trial = transform * QTransform(values[0], values[1], values[2], values[3], values[4], values[5]);
                const double next = coarseOverlap(source, target, trial);
                if (next > score) {
                    score = next;
                    transform = trial;
                }
            }
        }
    }
    candidates.emplace_back(score, transform);
    if (source.hull.size() >= 3 && target.hull.size() >= 3) {
        add(alignHullCorners(source, target, transform));
    }
    std::ranges::stable_sort(candidates, std::greater{}, [](const auto &entry) { return entry.first; });
    Fit result = outline;
    for (const auto &[coarse, trial] : candidates) {
        if (coarse < candidates.front().first - 0.025 || coarse < 0.90) {
            break;
        }
        const Fit measured = measure(source, target, trial);
        if (measured.score >= kMinimumScore
            && (result.score == 0 || measured.score - measured.change * 0.001 > result.score - result.change * 0.001)) {
            result = measured;
        }
    }
    return result;
}

QJsonArray entry(int source, int target, double score, const QTransform &matrix) {
    return {source, target, score, matrix.m11(), matrix.m21(), matrix.dx(),
            matrix.m12(), matrix.m22(), matrix.dy()};
}

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (app.arguments().size() != 3) {
        qCritical("Usage: fls_fit_shape_remappings <meshes.json> <fits.json>");
        return 1;
    }
    try {
        QFile input(app.arguments()[1]);
        if (!input.open(QIODevice::ReadOnly)) {
            throw std::runtime_error(input.errorString().toStdString());
        }
        const auto root = QJsonDocument::fromJson(input.readAll()).object();
        std::vector<Shape> shapes;
        shapes.reserve(root.size());
        for (auto it = root.constBegin(); it != root.constEnd(); ++it) {
            shapes.push_back(readShape(it.key().toInt(), it.value().toObject()));
        }
        std::ranges::sort(shapes, {}, &Shape::id);
        QJsonArray fits;
        for (size_t source = 0; source < shapes.size(); ++source) {
            for (size_t target = source + 1; target < shapes.size(); ++target) {
                const auto &a = shapes[source];
                const auto &b = shapes[target];
                const Fit fit = fitShape(a, b);
                if (fit.score >= kMinimumScore) {
                    fits.append(entry(a.id, b.id, fit.score, fit.matrix));
                    fits.append(entry(b.id, a.id, fit.score, fit.matrix.inverted()));
                }
            }
        }
        QSaveFile output(app.arguments()[2]);
        const auto encoded = QJsonDocument(fits).toJson(QJsonDocument::Compact);
        if (!output.open(QIODevice::WriteOnly) || output.write(encoded) != encoded.size() || !output.commit()) {
            throw std::runtime_error(output.errorString().toStdString());
        }
        qInfo() << "Fitted" << fits.size() << "directional shape remaps";
    } catch (const std::exception &error) {
        qCritical("%s", error.what());
        return 1;
    }
    return 0;
}
