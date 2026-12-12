#pragma once

namespace gui::fill {

enum class GpuBackend { Cpu, Cuda, Vulkan };

GpuBackend gpuBackend();
const char *gpuBackendName(GpuBackend backend);

} // namespace gui::fill
