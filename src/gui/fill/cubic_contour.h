#pragma once

#include "pen_fill.h"
#include <cstdint>
#include <vector>

namespace gui {

inline constexpr double kCubicMaskMissingAreaFraction = 0.005;
inline constexpr double kCubicMaskMismatchFraction = 0.12;

struct CubicFitOptions {
    double tolerance = 1.0; // Source-image pixels, independent of view zoom.
    double cornerScale = 4.0;
    int refinementPasses = 3;
    // For masks, treat measured raster roughness as an uncertainty band. The tolerance
    // above is its minimum; narrow strokes cap how far this band can expand.
    bool adaptToRasterNoise = true;
    int outwardFitPixels = 0;
    double rasterToleranceCeiling = 0.0;
    double outlierFraction = 0.0;
    bool preserveRasterNotches = false;
    bool relaxCornerTangents = false;
    std::function<void()> checkpoint;
};

// Pixel-square boundaries; foreground uses four-neighbour connectivity.
QVector<QPolygonF> pixelBoundaryLoops(const std::vector<std::uint8_t> &mask, QSize size,
                                      QRect bounds, const std::function<void()> &checkpoint = {});
QVector<PenPoint> fitCubicContour(const QPolygonF &boundary, const CubicFitOptions &options = {});
QVector<PenPoint> fitCubicPolyline(const QPolygonF &boundary, const CubicFitOptions &options = {});
QVector<PenLoop> cubicPathLoops(const QPainterPath &path, QString *error = nullptr,
                                const std::function<void()> &checkpoint = {});
QVector<PenLoop> fitMaskContours(const std::vector<std::uint8_t> &mask, QSize size, QRect bounds,
                                 const CubicFitOptions &options = {}, QString *error = nullptr);

} // namespace gui
