#include "compact_fit_gpu_rank.h"
#include "fill_gpu_backend.h"

namespace gui::compact::gpu {

#ifdef FLS_HAS_CUDA
namespace cuda {
decltype(gpu::verifyRasterMaskIndex) verifyRasterMaskIndex;
decltype(gpu::rasterizeBitmasks) rasterizeBitmasks;
decltype(gpu::screenTransformContainment) screenTransformContainment;
decltype(gpu::fitContainmentRadii) fitContainmentRadii;
decltype(gpu::proveTransformContainment) proveTransformContainment;
decltype(gpu::createBitmaskCover) createBitmaskCover;
decltype(gpu::createRasterRanker) createRasterRanker;
} // namespace cuda
#endif

#ifdef FLS_HAS_VULKAN
namespace vulkan {
decltype(gpu::verifyRasterMaskIndex) verifyRasterMaskIndex;
decltype(gpu::rasterizeBitmasks) rasterizeBitmasks;
decltype(gpu::screenTransformContainment) screenTransformContainment;
decltype(gpu::fitContainmentRadii) fitContainmentRadii;
decltype(gpu::proveTransformContainment) proveTransformContainment;
decltype(gpu::createBitmaskCover) createBitmaskCover;
decltype(gpu::createRasterRanker) createRasterRanker;
} // namespace vulkan
#endif

namespace {

struct Backend {
    decltype(&verifyRasterMaskIndex) verifyRasterMaskIndex;
    decltype(&rasterizeBitmasks) rasterizeBitmasks;
    decltype(&screenTransformContainment) screenTransformContainment;
    decltype(&fitContainmentRadii) fitContainmentRadii;
    decltype(&proveTransformContainment) proveTransformContainment;
    decltype(&createBitmaskCover) createBitmaskCover;
    decltype(&createRasterRanker) createRasterRanker;
};

const Backend *selected() {
    const auto backend = fill::gpuBackend();
#ifdef FLS_HAS_CUDA
    static constexpr Backend kCuda{cuda::verifyRasterMaskIndex, cuda::rasterizeBitmasks,
        cuda::screenTransformContainment, cuda::fitContainmentRadii, cuda::proveTransformContainment,
        cuda::createBitmaskCover, cuda::createRasterRanker};
    if (backend == fill::GpuBackend::Cuda) {
        return &kCuda;
    }
#endif
#ifdef FLS_HAS_VULKAN
    static constexpr Backend kVulkan{vulkan::verifyRasterMaskIndex, vulkan::rasterizeBitmasks,
        vulkan::screenTransformContainment, vulkan::fitContainmentRadii, vulkan::proveTransformContainment,
        vulkan::createBitmaskCover, vulkan::createRasterRanker};
    if (backend == fill::GpuBackend::Vulkan) {
        return &kVulkan;
    }
#endif

    return nullptr;
}

} // namespace

bool verifyRasterMaskIndex(const Geometry &geometry, double cellSize, std::string *error) {
    const auto backend = selected();

    return backend && backend->verifyRasterMaskIndex(geometry, cellSize, error);
}

bool rasterizeBitmasks(const MaskGeometry &geometry, const MaskGrid &grid,
                       const std::vector<MaskPoint> &witnesses, std::vector<uint64_t> *masks,
                       std::vector<uint64_t> *boundaryMasks, std::string *error) {
    const auto backend = selected();

    return backend && backend->rasterizeBitmasks(geometry, grid, witnesses, masks, boundaryMasks, error);
}

bool screenTransformContainment(const MaskGeometry &envelope, const std::vector<MaskPoint> &probes,
                                const std::vector<MaskAffine> &transforms, double clearance,
                                std::vector<uint8_t> *possible, std::string *error) {
    const auto backend = selected();

    return backend && backend->screenTransformContainment(envelope, probes, transforms, clearance, possible, error);
}

bool fitContainmentRadii(const MaskGeometry &envelope, const std::vector<MaskPoint> &probes,
                         const std::vector<MaskPoint> &centers, const std::vector<MaskAffine> &transforms,
                         double maximumRadius, int iterations, double clearance,
                         std::vector<double> *radii, std::string *error) {
    const auto backend = selected();

    return backend && backend->fitContainmentRadii(envelope, probes, centers, transforms, maximumRadius,
                                                   iterations, clearance, radii, error);
}

bool proveTransformContainment(const MaskGeometry &envelope, const MaskGeometry &shape,
                               const std::vector<MaskAffine> &transforms, double clearance,
                               std::vector<uint8_t> *contained, std::string *error) {
    const auto backend = selected();

    return backend && backend->proveTransformContainment(envelope, shape, transforms, clearance, contained, error);
}

std::unique_ptr<BitmaskCover> createBitmaskCover(const std::vector<MaskWord> &words,
        const std::vector<int> &offsets, const std::vector<uint64_t> &missing, int cellWords) {
    const auto backend = selected();

    return backend ? backend->createBitmaskCover(words, offsets, missing, cellWords) : nullptr;
}

std::unique_ptr<RasterRanker> createRasterRanker(const Geometry &preferred, const Geometry &target,
        const Geometry &inner, const Geometry &outer, const Geometry &spillFree, double cellSize) {
    const auto backend = selected();

    return backend ? backend->createRasterRanker(preferred, target, inner, outer, spillFree, cellSize) : nullptr;
}

} // namespace gui::compact::gpu
