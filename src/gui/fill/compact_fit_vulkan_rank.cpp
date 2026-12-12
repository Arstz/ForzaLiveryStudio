#include "compact_fit_gpu_rank.h"
#include "compact_fit_vulkan_geometry.h"
#include "fill_vulkan.h"

#include <array>
#include <chrono>
#include <limits>

namespace gui::compact::gpu::vulkan {
namespace {

using fill::vulkan::Buffer;
using fill::vulkan::BufferMemory;
using fill::vulkan::Context;
using fill::vulkan::boundedWorkgroups;
using fill::vulkan::context;
using fill::vulkan::kWorkgroupSize;
using fill::vulkan::workgroups;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kRankShader[]{
#include "raster_rank.inc"
};
constexpr int kBoundaryFieldPasses = 12;
constexpr int kMaximumCells = 32 * 1024 * 1024;
constexpr size_t kOwnershipCounts = 4;
constexpr size_t kAdditionCounts = 6;

enum class RasterMode : uint32_t {
    Mask, Boundary, Propagate, Owners, OwnershipScores, Coverage, Delta, Additions, Transforms, Verify
};

struct Parameters {
    float originX;
    float originY;
    float cellSize;
    int columns;
    int rows;
    RasterMode mode;
    int amount;
};

struct Bounds {
    Point min{std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()};
    Point max{-std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()};

    void add(const Point &point) {
        min = {std::min(min.x, point.x), std::min(min.y, point.y)};
        max = {std::max(max.x, point.x), std::max(max.y, point.y)};
    }
};

struct GridBounds {
    int left;
    int top;
    int right;
    int bottom;
};

struct CandidateTransform {
    Affine transform;
    uint32_t tileEnd;
    int left;
    int top;
    int width;
    int height;
};

struct RowEdge {
    uint32_t first;
    uint32_t second;
    int firstRow;
    int lastRow;
};

double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

static_assert(sizeof(Point) == 8 && sizeof(Loop) == 8 && sizeof(Piece) == 8 && sizeof(Affine) == 24);
static_assert(sizeof(CandidateTransform) == 44);

class VulkanRasterRanker final : public RasterRanker {
public:
    VulkanRasterRanker(Context &device, const std::array<const Geometry *, 5> &geometry, double requestedCellSize)
        : device_(device), points_(device), loops_(device), pieces_(device), tiles_(device), data_(device),
          masks_(device, BufferMemory::DeviceLocal), field_(device, BufferMemory::DeviceLocal),
          scratch_(device, BufferMemory::DeviceLocal), coverage_(device, BufferMemory::DeviceLocal),
          persistent_(device, BufferMemory::DeviceLocal), counts_(device), unused_(device) {
        const auto start = Clock::now();
        Bounds bounds;
        for (const auto &point : geometry[3]->points) {
            bounds.add(point);
        }
        if (geometry[3]->points.empty() || !std::isfinite(requestedCellSize) || requestedCellSize <= 0) {
            throw std::runtime_error("Invalid Vulkan raster geometry");
        }
        const double width = bounds.max.x - bounds.min.x + 2 * requestedCellSize;
        const double height = bounds.max.y - bounds.min.y + 2 * requestedCellSize;
        params_.cellSize = static_cast<float>(std::max(requestedCellSize, std::sqrt(width * height / kMaximumCells)));
        params_.originX = std::floor(bounds.min.x / params_.cellSize) * params_.cellSize - params_.cellSize;
        params_.originY = std::floor(bounds.min.y / params_.cellSize) * params_.cellSize - params_.cellSize;
        const double columns = std::ceil((bounds.max.x - params_.originX) / params_.cellSize) + 1;
        const double rows = std::ceil((bounds.max.y - params_.originY) / params_.cellSize) + 1;
        if (!std::isfinite(columns * rows) || columns <= 0 || rows <= 0 || columns * rows > kMaximumCells) {
            throw std::runtime_error("Vulkan raster grid exceeds the supported dimensions");
        }
        params_.columns = static_cast<int>(columns);
        params_.rows = static_cast<int>(rows);
        cells_ = params_.columns * params_.rows;
        for (auto buffer : {&masks_, &field_, &scratch_, &coverage_, &persistent_}) {
            buffer->reserve(cells_ * sizeof(uint32_t));
        }
        unused_.reserve(4);

        std::vector<Point> points;
        std::vector<uint32_t> rowIndex(geometry.size() * (params_.rows + 1));
        for (size_t set = 0; set < geometry.size(); ++set) {
            addIndex(*geometry[set], set, &points, &rowIndex);
        }
        size_t maximumRowEdges = 0;
        for (int row = 0; row < params_.rows; ++row) {
            size_t rowEdges = 0;
            for (size_t set = 0; set < geometry.size(); ++set) {
                const auto offset = set * (params_.rows + 1) + row;
                rowEdges += (rowIndex[offset + 1] - rowIndex[offset]) / 2;
            }
            maximumRowEdges = std::max(maximumRowEdges, rowEdges);
        }
        points_.upload(points);
        data_.upload(rowIndex);
        loops_.reserve(0);
        pieces_.reserve(0);
        tiles_.reserve(0);
        dispatch(RasterMode::Mask, workgroups(cells_), coverage_, unused_, unused_, 0, {}, maximumRowEdges);
        dispatch(RasterMode::Boundary, workgroups(cells_), coverage_, unused_, field_);
        for (int pass = 0; pass < kBoundaryFieldPasses; ++pass) {
            const bool odd = pass % 2 != 0;
            dispatch(RasterMode::Propagate, workgroups(cells_), coverage_,
                     odd ? scratch_ : field_, odd ? field_ : scratch_);
        }
        stats_.adapter = device.adapter();
        stats_.columns = params_.columns;
        stats_.rows = params_.rows;
        stats_.cellSize = params_.cellSize;
        stats_.setupMilliseconds = elapsed(start);
    }

    bool evaluate(const Geometry &geometry, std::vector<double> *scores) override {
        if (!scores || geometry.pieces.empty()) {
            return false;
        }

        return record(stats_.calls, stats_.evaluationMilliseconds, [&] {
            const auto tiles = uploadGeometry(geometry);
            counts_.reserve(geometry.pieces.size() * kOwnershipCounts * sizeof(uint32_t));
            dispatch(RasterMode::Owners, tiles, coverage_, unused_, scratch_, 0, {&coverage_, &scratch_},
                     maximumPieceEdges_);
            dispatch(RasterMode::OwnershipScores, workgroups(cells_), coverage_, scratch_, counts_,
                     static_cast<int>(geometry.pieces.size()), {&counts_});
            std::vector<uint32_t> values;
            counts_.download(geometry.pieces.size() * kOwnershipCounts, &values);
            scores->resize(geometry.pieces.size());
            for (size_t index = 0; index < scores->size(); ++index) {
                const auto count = &values[index * kOwnershipCounts];
                (*scores)[index] = cellArea() * (4.0 * count[0] - 4.0 * count[1]
                    + 16.0 * count[2] - 16.0 * count[3]);
            }
        });
    }

    bool prepareAdditionCoverage(const Geometry &coverage) override {
        return record(stats_.refinementPreparations, stats_.refinementMilliseconds, [&] {
            const auto tiles = uploadGeometry(coverage);
            dispatch(RasterMode::Coverage, tiles, coverage_, unused_, unused_, 0, {&coverage_}, maximumPieceEdges_);
        });
    }

    bool preparePlacementCoverage(const Geometry &coverage) override {
        return record(stats_.persistentPreparations, stats_.refinementMilliseconds, [&] {
            const auto tiles = uploadGeometry(coverage);
            dispatch(RasterMode::Delta, tiles, persistent_, unused_, unused_, 1, {&persistent_}, maximumPieceEdges_);
        });
    }

    bool prepareReplacementCoverage(const Geometry &current) override {
        return record(stats_.refinementPreparations, stats_.refinementMilliseconds, [&] {
            device_.copy(persistent_, coverage_);
            applyDelta(current, -1, coverage_);
        });
    }

    bool commitReplacement(const Geometry &previous, const Geometry &replacement) override {
        return record(stats_.persistentCommits, stats_.refinementMilliseconds, [&] {
            applyDelta(previous, -1, persistent_);
            applyDelta(replacement, 1, persistent_);
        });
    }

    bool evaluateAdditions(const Geometry &candidates, std::vector<double> *scores,
                           const AdditionWeights &weights) override {
        if (!scores || candidates.pieces.empty()) {
            return false;
        }

        return record(stats_.refinementCalls, stats_.refinementMilliseconds, [&] {
            const auto tiles = uploadGeometry(candidates);
            additionScores(RasterMode::Additions, tiles, candidates.pieces.size(), weights, scores);
        });
    }

    bool evaluateTransforms(const Geometry &primitive, const std::vector<Affine> &transforms,
                            std::vector<double> *scores, const AdditionWeights &weights) override {
        if (!scores || primitive.pieces.size() != 1 || transforms.empty()) {
            return false;
        }

        return record(stats_.refinementCalls, stats_.refinementMilliseconds, [&] {
            if (transforms.size() > std::numeric_limits<int>::max()) {
                throw std::runtime_error("Vulkan transform count exceeds the supported size");
            }
            std::vector<CandidateTransform> candidates;
            candidates.reserve(transforms.size());
            size_t groups = 0;
            for (const auto &matrix : transforms) {
                Bounds bounds;
                for (const auto &point : primitive.points) {
                    bounds.add({matrix.m11 * point.x + matrix.m21 * point.y + matrix.dx,
                                matrix.m12 * point.x + matrix.m22 * point.y + matrix.dy});
                }
                const auto rectangle = gridBounds(bounds);
                const int width = std::max(0, rectangle.right - rectangle.left);
                const int height = std::max(0, rectangle.bottom - rectangle.top);
                const size_t columns = (width + kTileExtent - 1) / kTileExtent;
                const size_t rows = (height + kTileExtent - 1) / kTileExtent;

                groups += columns * rows;
                if (groups > std::numeric_limits<uint32_t>::max()) {
                    throw std::runtime_error("Vulkan transform tile count exceeds the supported size");
                }
                candidates.push_back({matrix, static_cast<uint32_t>(groups), rectangle.left, rectangle.top,
                                      width, height});
            }
            uploadPrimitive(primitive);
            data_.upload(candidates);
            additionScores(RasterMode::Transforms, groups, candidates.size(), weights, scores);
        });
    }

    RankStats stats() const override {
        const std::lock_guard lock(mutex_);

        return stats_;
    }

    bool verify(const Geometry &geometry) {
        return record(stats_.calls, stats_.evaluationMilliseconds, [&] {
            uploadPrimitive(geometry);
            counts_.reserve(sizeof(uint32_t));
            dispatch(RasterMode::Verify, workgroups(cells_), coverage_, unused_, counts_,
                     static_cast<int>(geometry.loops.size()), {&counts_}, geometry.points.size());
            uint32_t mismatches = 0;
            counts_.read(&mismatches, sizeof(mismatches));
            if (mismatches) {
                throw std::runtime_error("Vulkan indexed raster mask differs from complete edge traversal");
            }
        });
    }

private:
    template<typename Run>
    bool record(int &calls, double &milliseconds, Run run) {
        const std::lock_guard lock(mutex_);
        const auto start = Clock::now();

        if (!stats_.error.empty()) {
            return false;
        }
        try {
            run();
            ++calls;
            milliseconds += elapsed(start);

            return true;
        } catch (const std::exception &failure) {
            stats_.error = failure.what();
            return false;
        }
    }

    void dispatch(RasterMode mode, size_t groups, Buffer &coverage, const Buffer &field,
                  Buffer &output, int amount = 0, std::initializer_list<Buffer *> clear = {}, size_t workPerCell = 1) {
        auto parameters = params_;
        const auto limit = boundedWorkgroups(kWorkgroupSize * workPerCell);
        parameters.mode = mode;
        parameters.amount = amount;

        device_.dispatch(kRankShader, {&points_, &loops_, &pieces_, &tiles_, &data_,
                          &masks_, &field, &coverage, &output}, parameters, groups, clear, limit);
    }

    void addIndex(const Geometry &geometry, size_t set, std::vector<Point> *points,
                  std::vector<uint32_t> *index) const {
        std::vector<RowEdge> edges;
        const auto pointOffset = static_cast<uint32_t>(points->size());
        const auto base = set * (params_.rows + 1);
        std::vector<uint32_t> counts(params_.rows + 1);

        points->insert(points->end(), geometry.points.begin(), geometry.points.end());
        for (const auto loop : geometry.loops) {
            for (int position = 0; position < loop.pointCount; ++position) {
                const int firstIndex = loop.pointOffset + position;
                const int secondIndex = loop.pointOffset + (position + 1) % loop.pointCount;
                const auto first = geometry.points[firstIndex];
                const auto second = geometry.points[secondIndex];
                if (first.y == second.y) {
                    continue;
                }
                const double rounding = std::max({std::abs(double(params_.originY)), std::abs(double(first.y)),
                    std::abs(double(second.y))}) * std::numeric_limits<float>::epsilon() * 4;
                const auto low = (double(std::min(first.y, second.y)) - params_.originY - rounding) / params_.cellSize;
                const auto high = (double(std::max(first.y, second.y)) - params_.originY + rounding) / params_.cellSize;
                const int firstRow = clampIndex(std::floor(low - 0.5) - 2, params_.rows - 1);
                const int lastRow = clampIndex(std::ceil(high - 0.5) + 2, params_.rows - 1);
                edges.push_back({pointOffset + firstIndex, pointOffset + secondIndex, firstRow, lastRow});
                for (int row = firstRow; row <= lastRow; ++row) {
                    counts[row] += 2;
                }
            }
        }
        size_t end = index->size();
        for (int row = 0; row <= params_.rows; ++row) {
            if (end > std::numeric_limits<uint32_t>::max()) {
                throw std::runtime_error("Vulkan raster row index exceeds the supported size");
            }
            (*index)[base + row] = static_cast<uint32_t>(end);
            end += counts[row];
            counts[row] = (*index)[base + row];
        }
        index->resize(end);
        for (const auto &edge : edges) {
            for (int row = edge.firstRow; row <= edge.lastRow; ++row) {
                (*index)[counts[row]++] = edge.first;
                (*index)[counts[row]++] = edge.second;
            }
        }
    }

    GridBounds gridBounds(const Bounds &bounds) const {
        const auto column = [&](float x) { return (x - params_.originX) / params_.cellSize; };
        const auto row = [&](float y) { return (y - params_.originY) / params_.cellSize; };

        return {clampIndex(std::floor(column(bounds.min.x)), params_.columns),
                clampIndex(std::floor(row(bounds.min.y)), params_.rows),
                clampIndex(std::ceil(column(bounds.max.x)), params_.columns),
                clampIndex(std::ceil(row(bounds.max.y)), params_.rows)};
    }

    void appendBounds(std::vector<Tile> *tiles, int piece, const Bounds &bounds) const {
        const auto rectangle = gridBounds(bounds);

        appendTiles(tiles, piece, rectangle.left, rectangle.top, rectangle.right, rectangle.bottom);
    }

    void uploadPrimitive(const Geometry &geometry) {
        points_.upload(geometry.points);
        loops_.upload(geometry.loops);
        pieces_.upload(geometry.pieces);
        maximumPieceEdges_ = geometry.points.size();
    }

    size_t uploadGeometry(const Geometry &geometry) {
        std::vector<Tile> tiles;
        size_t maximumEdges = 0;
        for (size_t index = 0; index < geometry.pieces.size(); ++index) {
            const auto piece = geometry.pieces[index];
            Bounds bounds;
            size_t edgeCount = 0;
            for (int loop = piece.loopOffset; loop < piece.loopOffset + piece.loopCount; ++loop) {
                const auto range = geometry.loops[loop];
                edgeCount += range.pointCount;
                for (int point = range.pointOffset; point < range.pointOffset + range.pointCount; ++point) {
                    bounds.add(geometry.points[point]);
                }
            }
            appendBounds(&tiles, static_cast<int>(index), bounds);
            maximumEdges = std::max(maximumEdges, edgeCount);
        }
        uploadPrimitive(geometry);
        tiles_.upload(tiles);
        maximumPieceEdges_ = maximumEdges;

        return tiles.size();
    }

    void applyDelta(const Geometry &geometry, int delta, Buffer &coverage) {
        const auto tiles = uploadGeometry(geometry);

        dispatch(RasterMode::Delta, tiles, coverage, unused_, unused_, delta, {}, maximumPieceEdges_);
    }

    void additionScores(RasterMode mode, size_t tiles, size_t candidates,
                        const AdditionWeights &weights, std::vector<double> *scores) {
        std::vector<int32_t> values;
        const int transformCount = mode == RasterMode::Transforms ? static_cast<int>(candidates) : 0;

        counts_.reserve(candidates * kAdditionCounts * sizeof(int32_t));
        dispatch(mode, tiles, coverage_, field_, counts_, transformCount, {&counts_}, maximumPieceEdges_ * 5);
        counts_.download(candidates * kAdditionCounts, &values);
        scores->resize(candidates);
        for (size_t index = 0; index < candidates; ++index) {
            const auto count = &values[index * kAdditionCounts];
            (*scores)[index] = count[3] == 0
                ? cellArea() * (weights.preferred * count[0] + weights.inner * count[1]
                    - weights.spill * count[2] + weights.join * count[4] - weights.boundary * count[5])
                : -std::numeric_limits<double>::infinity();
        }
    }

    double cellArea() const {
        return static_cast<double>(params_.cellSize) * params_.cellSize;
    }

    Context &device_;
    Buffer points_;
    Buffer loops_;
    Buffer pieces_;
    Buffer tiles_;
    Buffer data_;
    Buffer masks_;
    Buffer field_;
    Buffer scratch_;
    Buffer coverage_;
    Buffer persistent_;
    Buffer counts_;
    Buffer unused_;
    RankStats stats_;
    Parameters params_{};
    mutable std::mutex mutex_;
    size_t maximumPieceEdges_ = 0;
    int cells_ = 0;
};

} // namespace

std::unique_ptr<RasterRanker> createRasterRanker(const Geometry &preferred, const Geometry &target,
        const Geometry &inner, const Geometry &outer, const Geometry &spillFree, double cellSize) {
    try {
        if (const auto device = context()) {
            return std::make_unique<VulkanRasterRanker>(*device,
                std::array{&preferred, &target, &inner, &outer, &spillFree}, cellSize);
        }
    } catch (const std::exception &) {
    }

    return {};
}

bool verifyRasterMaskIndex(const Geometry &geometry, double cellSize, std::string *error) {
    try {
        if (const auto device = context()) {
            VulkanRasterRanker ranker(*device, {&geometry, &geometry, &geometry, &geometry, &geometry},
                                      cellSize);
            const bool valid = ranker.verify(geometry);
            if (error) {
                *error = ranker.stats().error;
            }

            return valid;
        }
    } catch (const std::exception &failure) {
        if (error) {
            *error = failure.what();
        }
    }

    return false;
}

} // namespace gui::compact::gpu::vulkan
