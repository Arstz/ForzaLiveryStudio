#include "compact_fit_gpu_rank.h"
#include "compact_fit_vulkan_geometry.h"
#include "fill_vulkan.h"

#include <bit>
#include <limits>

namespace gui::compact::gpu::vulkan {
namespace {

using fill::vulkan::Buffer;
using fill::vulkan::Context;
using fill::vulkan::boundedWorkgroups;
using fill::vulkan::context;
using fill::vulkan::kWorkgroupSize;
using fill::vulkan::workgroups;

constexpr uint32_t kCoverShader[]{
#include "cover_score.inc"
};
constexpr uint32_t kMaskShader[]{
#include "mask_raster.inc"
};
constexpr uint32_t kContainmentShader[]{
#include "containment.inc"
};

struct CoverParameters {
    uint32_t candidates;
    uint32_t cellWords;
    int removeCandidate;
};

struct CoverWord {
    int index;
    uint32_t low;
    uint32_t high;
};

struct MaskParameters {
    double originX;
    double originY;
    double step;
    uint32_t width;
    uint32_t words;
    uint32_t boundaryWords;
    uint32_t witnessCount;
    uint32_t mode;
};

struct IndexPair {
    int first;
    int second;
};

enum class ContainmentMode : uint32_t { Screen, Radius, Proof };

struct ContainmentParameters {
    double clearance;
    double maximumRadius;
    uint32_t loopCount;
    uint32_t probeCount;
    uint32_t iterations;
    ContainmentMode mode;
};

constexpr uint32_t kBitsPerWord = 64;
constexpr uint32_t kMaskGrid = 0;
constexpr uint32_t kMaskWitnesses = 1;
constexpr int kScoreCover = -1;

static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(MaskPoint) == 16 && sizeof(MaskAffine) == 48 && sizeof(Loop) == 8
              && sizeof(Piece) == 8 && sizeof(Tile) == 20 && sizeof(CoverWord) == 12
              && sizeof(MaskCounts) == 8);

class VulkanBitmaskCover final : public BitmaskCover {
public:
    VulkanBitmaskCover(Context &device, const std::vector<MaskWord> &words,
                       const std::vector<int> &offsets, const std::vector<uint64_t> &missing, int cellWords)
        : device_(device), offsets_(offsets), words_(device), deviceOffsets_(device),
          missing_(device), counts_(device), cellWords_(cellWords) {
        if (offsets.empty() || offsets.front() != 0 || !std::is_sorted(offsets.begin(), offsets.end())
            || missing.empty() || cellWords < 0 || size_t(cellWords) > missing.size()
            || size_t(offsets.back()) != words.size()) {
            throw std::runtime_error("Invalid Vulkan bitmask cover");
        }
        std::vector<CoverWord> packed;
        packed.reserve(words.size());
        for (const auto &word : words) {
            if (word.index < 0 || size_t(word.index) >= missing.size()) {
                throw std::runtime_error("Invalid Vulkan bitmask cover word index");
            }
            packed.push_back({word.index, static_cast<uint32_t>(word.bits), static_cast<uint32_t>(word.bits >> 32)});
        }
        words_.upload(packed);
        deviceOffsets_.upload(offsets);
        missing_.upload(missing);
        counts_.reserve((offsets.size() - 1) * sizeof(MaskCounts));
        for (size_t index = 1; index < offsets.size(); ++index) {
            maximumWords_ = std::max(maximumWords_, size_t(offsets[index] - offsets[index - 1]));
        }
    }

    bool score(std::vector<MaskCounts> *counts) override {
        const auto candidates = static_cast<uint32_t>(offsets_.size() - 1);

        try {
            dispatch(kScoreCover, workgroups(candidates));
            counts_.download(candidates, counts);

            return true;
        } catch (const std::exception &failure) {
            error_ = failure.what();
            return false;
        }
    }

    bool remove(int candidate) override {
        try {
            if (candidate < 0 || size_t(candidate) + 1 >= offsets_.size()) {
                throw std::runtime_error("Invalid Vulkan bitmask cover candidate");
            }
            dispatch(candidate, workgroups(offsets_[candidate + 1] - offsets_[candidate]));

            return true;
        } catch (const std::exception &failure) {
            error_ = failure.what();
            return false;
        }
    }

    std::string error() const override {
        return error_;
    }

private:
    void dispatch(int candidate, size_t groups) {
        const CoverParameters parameters{static_cast<uint32_t>(offsets_.size() - 1),
                                         static_cast<uint32_t>(cellWords_), candidate};
        const auto limit = boundedWorkgroups(kWorkgroupSize * (candidate == kScoreCover ? maximumWords_ : 1));

        device_.dispatch(kCoverShader, {&words_, &deviceOffsets_, &missing_, &counts_}, parameters, groups, {}, limit);
    }

    Context &device_;
    std::vector<int> offsets_;
    Buffer words_;
    Buffer deviceOffsets_;
    Buffer missing_;
    Buffer counts_;
    std::string error_;
    size_t maximumWords_ = 0;
    int cellWords_;
};

bool containment(const MaskGeometry &envelope, const std::vector<MaskPoint> &probes,
                 const std::vector<IndexPair> &edges, const std::vector<MaskPoint> &centers,
                 const std::vector<MaskAffine> &affines, const ContainmentParameters &parameters,
                 std::vector<double> *values, std::string *error) {
    try {
        const auto device = context();
        if (!device) {
            throw std::runtime_error("Vulkan fill adapter is unavailable");
        }
        const auto envelopeEdges = envelope.points.size();
        const auto probeWork = parameters.mode == ContainmentMode::Proof
            ? (envelopeEdges * 2 + envelope.loops.size()) * parameters.probeCount
            : envelopeEdges * parameters.probeCount * parameters.iterations;
        const auto limit = boundedWorkgroups(probeWork);
        Buffer points(*device);
        Buffer loops(*device);
        Buffer probeBuffer(*device);
        Buffer edgeBuffer(*device);
        Buffer transforms(*device);
        Buffer centerBuffer(*device);
        Buffer results(*device);

        points.upload(envelope.points);
        loops.upload(envelope.loops);
        probeBuffer.upload(probes);
        edgeBuffer.upload(edges);
        transforms.upload(affines);
        centerBuffer.upload(centers);
        results.reserve(affines.size() * sizeof(double));
        device->dispatch(kContainmentShader, {&points, &loops, &probeBuffer, &edgeBuffer,
                         &transforms, &centerBuffer, &results}, parameters, affines.size(), {}, limit);
        results.download(affines.size(), values);
        error->clear();

        return true;
    } catch (const std::exception &failure) {
        *error = failure.what();
        return false;
    }
}

} // namespace

std::unique_ptr<BitmaskCover> createBitmaskCover(
        const std::vector<MaskWord> &words, const std::vector<int> &offsets,
        const std::vector<uint64_t> &missing, int cellWords) {
    try {
        if (const auto device = context()) {
            return std::make_unique<VulkanBitmaskCover>(*device, words, offsets, missing, cellWords);
        }
    } catch (const std::exception &) {
    }

    return {};
}

bool rasterizeBitmasks(const MaskGeometry &geometry, const MaskGrid &grid,
                       const std::vector<MaskPoint> &witnesses, std::vector<uint64_t> *masks,
                       std::vector<uint64_t> *boundaryMasks, std::string *error) {
    if (!masks || !boundaryMasks || !error || grid.width <= 0 || grid.height <= 0
        || !std::isfinite(grid.step) || grid.step <= 0
        || geometry.pieces.size() != geometry.bounds.size()) {
        return false;
    }
    try {
        const auto device = context();
        const auto cells = uint64_t(grid.width) * grid.height;
        if (!device || cells > std::numeric_limits<int>::max()
            || witnesses.size() > std::numeric_limits<int>::max()
            || geometry.pieces.size() > std::numeric_limits<int>::max()) {
            throw std::runtime_error("Vulkan bitmask raster grid exceeds the supported dimensions");
        }
        const auto words = static_cast<uint32_t>((cells + kBitsPerWord - 1) / kBitsPerWord);
        const auto boundaryWords = static_cast<uint32_t>((witnesses.size() + kBitsPerWord - 1) / kBitsPerWord);
        const auto maskCount = geometry.pieces.size() * words;
        const auto boundaryCount = geometry.pieces.size() * boundaryWords;
        std::vector<Tile> tiles;
        std::vector<IndexPair> jobs;
        Buffer points(*device);
        Buffer loops(*device);
        Buffer pieces(*device);
        Buffer tileBuffer(*device);
        Buffer witnessBuffer(*device);
        Buffer jobBuffer(*device);
        Buffer maskBuffer(*device);
        Buffer boundaryBuffer(*device);

        maskBuffer.reserve(maskCount * sizeof(uint64_t));
        boundaryBuffer.reserve(boundaryCount * sizeof(uint64_t));
        const auto byY = [](const auto &first, const auto &second) { return first.y < second.y; };
        const bool sorted = std::is_sorted(witnesses.cbegin(), witnesses.cend(), byY);
        size_t maximumEdges = 0;
        for (int piece = 0; piece < static_cast<int>(geometry.pieces.size()); ++piece) {
            const auto bounds = geometry.bounds[piece];
            const auto range = geometry.pieces[piece];
            const int left = clampIndex(std::floor((bounds.left - grid.originX) / grid.step - 0.5) - 1, grid.width);
            const int top = clampIndex(std::floor((bounds.top - grid.originY) / grid.step - 0.5) - 1, grid.height);
            const int right = clampIndex(std::ceil((bounds.right - grid.originX) / grid.step - 0.5) + 1, grid.width);
            const int bottom = clampIndex(std::ceil((bounds.bottom - grid.originY) / grid.step - 0.5) + 1, grid.height);

            appendTiles(&tiles, piece, left, top, right, bottom);
            size_t edgeCount = 0;
            for (int loop = range.loopOffset; loop < range.loopOffset + range.loopCount; ++loop) {
                edgeCount += geometry.loops[loop].pointCount;
            }
            maximumEdges = std::max(maximumEdges, edgeCount);
            const auto begin = sorted ? std::lower_bound(witnesses.cbegin(), witnesses.cend(), MaskPoint{0, bounds.top}, byY)
                                      : witnesses.cbegin();
            const auto end = sorted ? std::upper_bound(begin, witnesses.cend(), MaskPoint{0, bounds.bottom}, byY)
                                    : witnesses.cend();
            for (auto candidate = begin; candidate != end; ++candidate) {
                if (candidate->x >= bounds.left && candidate->x <= bounds.right
                    && candidate->y >= bounds.top && candidate->y <= bounds.bottom) {
                    jobs.push_back({piece, static_cast<int>(candidate - witnesses.cbegin())});
                }
            }
        }
        points.upload(geometry.points);
        loops.upload(geometry.loops);
        pieces.upload(geometry.pieces);
        tileBuffer.upload(tiles);
        witnessBuffer.upload(witnesses);
        jobBuffer.upload(jobs);
        MaskParameters parameters{grid.originX, grid.originY, grid.step, static_cast<uint32_t>(grid.width),
                                  words * 2, boundaryWords * 2, static_cast<uint32_t>(jobs.size()), kMaskGrid};
        const std::initializer_list<const Buffer *> bindings{&points, &loops, &pieces, &tileBuffer,
            &witnessBuffer, &jobBuffer, &maskBuffer, &boundaryBuffer};
        const auto limit = boundedWorkgroups(kWorkgroupSize * maximumEdges);
        device->dispatch(kMaskShader, bindings, parameters, tiles.size(), {&maskBuffer}, limit);
        parameters.mode = kMaskWitnesses;
        device->dispatch(kMaskShader, bindings, parameters, workgroups(jobs.size()), {&boundaryBuffer}, limit);
        maskBuffer.download(maskCount, masks);
        boundaryBuffer.download(boundaryCount, boundaryMasks);
        error->clear();

        return true;
    } catch (const std::exception &failure) {
        *error = failure.what();
        return false;
    }
}

bool screenTransformContainment(const MaskGeometry &envelope, const std::vector<MaskPoint> &probes,
                                const std::vector<MaskAffine> &transforms, double clearance,
                                std::vector<uint8_t> *possible, std::string *error) {
    if (!possible || !error || envelope.loops.empty() || probes.empty()
        || !std::isfinite(clearance) || clearance <= 0) {
        return false;
    }
    const ContainmentParameters parameters{clearance, 0, static_cast<uint32_t>(envelope.loops.size()),
        static_cast<uint32_t>(probes.size()), 1, ContainmentMode::Screen};
    std::vector<double> values;
    if (!containment(envelope, probes, {}, {}, transforms, parameters, &values, error)) {
        return false;
    }
    possible->assign(values.begin(), values.end());

    return true;
}

bool fitContainmentRadii(const MaskGeometry &envelope, const std::vector<MaskPoint> &probes,
                         const std::vector<MaskPoint> &centers, const std::vector<MaskAffine> &transforms,
                         double maximumRadius, int iterations, double clearance,
                         std::vector<double> *radii, std::string *error) {
    if (!radii || !error || envelope.loops.empty() || probes.empty() || centers.size() != transforms.size()
        || !std::isfinite(clearance) || clearance <= 0 || !std::isfinite(maximumRadius)
        || maximumRadius <= 0 || iterations <= 0) {
        return false;
    }
    const ContainmentParameters parameters{clearance, maximumRadius, static_cast<uint32_t>(envelope.loops.size()),
        static_cast<uint32_t>(probes.size()), static_cast<uint32_t>(iterations), ContainmentMode::Radius};

    return containment(envelope, probes, {}, centers, transforms, parameters, radii, error);
}

bool proveTransformContainment(const MaskGeometry &envelope, const MaskGeometry &shape,
                               const std::vector<MaskAffine> &transforms, double clearance,
                               std::vector<uint8_t> *contained, std::string *error) {
    if (!contained || !error || envelope.loops.empty() || shape.loops.empty()
        || !std::isfinite(clearance) || clearance <= 0) {
        return false;
    }
    std::vector<IndexPair> edges;
    std::vector<double> values;
    for (const auto loop : shape.loops) {
        for (int index = 0; index < loop.pointCount; ++index) {
            edges.push_back({loop.pointOffset + index, loop.pointOffset + (index + 1) % loop.pointCount});
        }
    }
    const ContainmentParameters parameters{clearance, 0, static_cast<uint32_t>(envelope.loops.size()),
        static_cast<uint32_t>(edges.size()), 1, ContainmentMode::Proof};
    if (!containment(envelope, shape.points, edges, {}, transforms, parameters, &values, error)) {
        return false;
    }
    contained->assign(values.begin(), values.end());

    return true;
}

} // namespace gui::compact::gpu::vulkan
