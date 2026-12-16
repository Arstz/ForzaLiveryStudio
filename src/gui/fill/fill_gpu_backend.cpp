#include "fill_gpu_backend.h"
#include "lining_score.h"
#include "profile_fit_compute.h"

#include <QByteArray>
#include <QtGlobal>

#ifdef FLS_HAS_CUDA
#include <cuda_runtime_api.h>
#endif
#ifdef FLS_HAS_VULKAN
#include "fill_vulkan.h"
#endif

namespace gui::fill {

GpuBackend gpuBackend() {
    static const auto backend = [] {
        const auto requested = qgetenv("FLS_FILL_BACKEND").trimmed().toLower();
        if (requested == "cpu") {
            return GpuBackend::Cpu;
        }
#ifdef FLS_HAS_CUDA
        if (requested == "cuda"
            || (requested != "vulkan" && qgetenv("FLS_VULKAN_DEVICE").trimmed().isEmpty())) {
            int adapters = 0;
            if (cudaGetDeviceCount(&adapters) == cudaSuccess && adapters > 0) {
                return GpuBackend::Cuda;
            }
        }
#endif
#ifdef FLS_HAS_VULKAN
        if (vulkan::context()) {
            return GpuBackend::Vulkan;
        }
#endif

        return GpuBackend::Cpu;
    }();

    return backend;
}

const char *gpuBackendName(GpuBackend backend) {
    switch (backend) {
    case GpuBackend::Cuda:
        return "CUDA";
    case GpuBackend::Vulkan:
        return "Vulkan";
    case GpuBackend::Cpu:
        return "CPU";
    }

    return "CPU";
}

} // namespace gui::fill

#ifdef FLS_HAS_FILL_GPU
namespace gui::lining {

#ifdef FLS_HAS_CUDA
decltype(createGpuScorer) createCudaScorer;
#endif
#ifdef FLS_HAS_VULKAN
decltype(createGpuScorer) createVulkanScorer;
#endif

std::unique_ptr<GpuScorer> createGpuScorer(const std::vector<Edge> &edges) {
    const auto backend = fill::gpuBackend();
#ifdef FLS_HAS_CUDA
    if (backend == fill::GpuBackend::Cuda) {
        return createCudaScorer(edges);
    }
#endif
#ifdef FLS_HAS_VULKAN
    if (backend == fill::GpuBackend::Vulkan) {
        return createVulkanScorer(edges);
    }
#endif

    return {};
}

} // namespace gui::lining

namespace gui::profile::compute {

#ifdef FLS_HAS_CUDA
decltype(createGpuFitter) createCudaFitter;
#endif
#ifdef FLS_HAS_VULKAN
decltype(createGpuFitter) createVulkanFitter;
#endif

std::unique_ptr<GpuFitter> createGpuFitter(const std::vector<Arc> &sources, const std::vector<Arc> &targets) {
    const auto backend = fill::gpuBackend();
#ifdef FLS_HAS_CUDA
    if (backend == fill::GpuBackend::Cuda) {
        return createCudaFitter(sources, targets);
    }
#endif
#ifdef FLS_HAS_VULKAN
    if (backend == fill::GpuBackend::Vulkan) {
        return createVulkanFitter(sources, targets);
    }
#endif

    return {};
}

} // namespace gui::profile::compute
#endif
