#include "fill_vulkan.h"

#include <QtGlobal>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <stdexcept>

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE

namespace gui::fill::vulkan {
namespace {

constexpr uint32_t kAmdVendor = 0x1002;
constexpr uint32_t kNvidiaVendor = 0x10de;
constexpr uint32_t kPushConstantBytes = 128;
constexpr uint32_t kMaximumPipelines = 12;
constexpr size_t kDispatchWorkLimit = 4 * 1024 * 1024;
constexpr size_t kMaximumChunksPerSubmit = 32;
constexpr size_t kMaximumTimedChunksPerSubmit = 128;
constexpr uint32_t kSubmissionTimestampCount = 2;
constexpr auto kSubmissionTarget = std::chrono::milliseconds(8);
constexpr auto kFencePollDuration = std::chrono::milliseconds(1);
constexpr vk::DeviceSize kStagedReadbackThreshold = 64 * 1024;
constexpr vk::DeviceSize kReadbackChunkSize = 64 * 1024 * 1024;
constexpr uint32_t kApiVersion = VK_API_VERSION_1_1;
constexpr auto kDeviceLocal = vk::MemoryPropertyFlagBits::eDeviceLocal;
constexpr auto kVisible = vk::MemoryPropertyFlagBits::eHostVisible;
constexpr auto kCoherent = vk::MemoryPropertyFlagBits::eHostCoherent;
constexpr auto kCached = vk::MemoryPropertyFlagBits::eHostCached;
constexpr auto kStorage = vk::DescriptorType::eStorageBuffer;
constexpr auto kCompute = vk::ShaderStageFlagBits::eCompute;
constexpr auto kComputeBindPoint = vk::PipelineBindPoint::eCompute;

bool matchesDevice(const vk::PhysicalDeviceProperties &properties, const QByteArray &filter) {
    if (filter == "amd") {
        return properties.vendorID == kAmdVendor;
    }
    if (filter == "nvidia") {
        return properties.vendorID == kNvidiaVendor;
    }

    return filter.isEmpty() || QByteArray(properties.deviceName.data()).toLower().contains(filter);
}

bool supportsFill(const vk::PhysicalDeviceProperties &properties, vk::PhysicalDeviceFeatures features) {
    const auto &limits = properties.limits;

    return properties.apiVersion >= kApiVersion && features.shaderFloat64
        && limits.maxPerStageDescriptorStorageBuffers >= kMaximumBindings
        && limits.maxDescriptorSetStorageBuffers >= kMaximumBindings
        && limits.maxComputeWorkGroupInvocations >= kWorkgroupSize
        && limits.maxComputeWorkGroupSize[0] >= kWorkgroupSize
        && properties.deviceType != vk::PhysicalDeviceType::eCpu;
}

vk::MemoryPropertyFlags requiredMemory(BufferMemory memoryType) {
    switch (memoryType) {
    case BufferMemory::HostVisible:
        return kVisible;
    case BufferMemory::DeviceLocal:
        return kDeviceLocal;
    case BufferMemory::CachedHost:
        return kVisible | kCached;
    }

    return {};
}

size_t nextChunkCount(size_t chunks, std::chrono::duration<double, std::milli> elapsed, size_t limit) {
    if (elapsed > kSubmissionTarget) {
        return std::max<size_t>(1, chunks / 2);
    }
    if (elapsed < kSubmissionTarget / 2) {
        return std::min(limit, chunks * 2);
    }

    return chunks;
}

} // namespace

Buffer::Buffer(Context &context, BufferMemory memoryType)
    : context_(context), memoryType_(memoryType) {
}

void Buffer::reserve(vk::DeviceSize bytes) {
    const auto device = *context_.device_;
    const auto limit = context_.properties_.limits.maxStorageBufferRange;
    const auto usage = vk::BufferUsageFlagBits::eStorageBuffer
        | vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst;
    const auto capacity = std::max<vk::DeviceSize>(4, (bytes + 3) & ~vk::DeviceSize(3));
    const auto requiredFlags = requiredMemory(memoryType_);
    const auto preferredFlags = memoryType_ == BufferMemory::CachedHost
        ? vk::MemoryPropertyFlags{kCoherent} : kCoherent | kDeviceLocal;

    if (!context_.available()) {
        throw std::runtime_error("Vulkan fill device was lost");
    }
    if (capacity <= capacity_) {
        return;
    }
    if (capacity > limit) {
        throw std::runtime_error("Vulkan storage buffer exceeds the adapter limit");
    }
    auto buffer = device.createBufferUnique({{}, capacity, usage});
    const auto requirements = device.getBufferMemoryRequirements(*buffer);
    for (const auto preferred : {preferredFlags, vk::MemoryPropertyFlags{}}) {
        for (uint32_t index = 0; index < context_.memory_.memoryTypeCount; ++index) {
            const auto flags = context_.memory_.memoryTypes[index].propertyFlags;
            if (!(requirements.memoryTypeBits & (1u << index))
                || (flags & (requiredFlags | preferred)) != (requiredFlags | preferred)) {
                continue;
            }
            try {
                auto memory = device.allocateMemoryUnique({requirements.size, index});
                device.bindBufferMemory(*buffer, *memory, 0);
                buffer_ = std::move(buffer);
                memory_ = std::move(memory);
                capacity_ = capacity;
                memoryFlags_ = flags;

                return;
            } catch (const vk::OutOfDeviceMemoryError &) {
                continue;
            }
        }
    }

    throw std::runtime_error("Vulkan storage buffer memory is unavailable");
}

void Buffer::write(const void *data, vk::DeviceSize bytes) {
    reserve(bytes);
    if (!bytes) {
        return;
    }
    const auto device = *context_.device_;

    auto mapped = device.mapMemory(*memory_, 0, VK_WHOLE_SIZE);
    std::memcpy(mapped, data, static_cast<size_t>(bytes));
    if (!(memoryFlags_ & kCoherent)) {
        try {
            device.flushMappedMemoryRanges(vk::MappedMemoryRange{*memory_, 0, VK_WHOLE_SIZE});
        } catch (...) {
            device.unmapMemory(*memory_);
            throw;
        }
    }
    device.unmapMemory(*memory_);
}

void Buffer::read(void *data, vk::DeviceSize bytes) const {
    if (!bytes) {
        return;
    }
    if (bytes > capacity_) {
        throw std::runtime_error("Vulkan read exceeds the storage buffer");
    }
    if (!context_.available()) {
        throw std::runtime_error("Vulkan fill device was lost");
    }
    if (bytes >= kStagedReadbackThreshold && (memoryFlags_ & kDeviceLocal)
        && !(memoryFlags_ & kCached) && context_.readback(*this, data, bytes)) {
        return;
    }
    readMapped(data, bytes);
}

void Buffer::readMapped(void *data, vk::DeviceSize bytes) const {
    const auto device = *context_.device_;

    auto mapped = device.mapMemory(*memory_, 0, VK_WHOLE_SIZE);
    if (!(memoryFlags_ & kCoherent)) {
        try {
            device.invalidateMappedMemoryRanges(vk::MappedMemoryRange{*memory_, 0, VK_WHOLE_SIZE});
        } catch (...) {
            device.unmapMemory(*memory_);
            throw;
        }
    }
    std::memcpy(data, mapped, static_cast<size_t>(bytes));
    device.unmapMemory(*memory_);
}

vk::DescriptorBufferInfo Buffer::descriptor() const {
    return {*buffer_, 0, capacity_};
}

Context::Context(const QByteArray &deviceFilter) : readback_(*this, BufferMemory::CachedHost) {
#ifdef _WIN32
    loader_.setFileName(QStringLiteral("vulkan-1"));
#else
    loader_.setFileNameAndVersion(QStringLiteral("vulkan"), 1);
#endif
    if (!loader_.load()) {
        throw std::runtime_error("Vulkan loader is unavailable");
    }
    const auto getProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(loader_.resolve("vkGetInstanceProcAddr"));
    if (!getProc) {
        throw std::runtime_error("Vulkan loader entry point is unavailable");
    }
    VULKAN_HPP_DEFAULT_DISPATCHER.init(getProc);
    const vk::ApplicationInfo application("Forza Livery Studio", 0, nullptr, 0, kApiVersion);
    instance_ = vk::createInstanceUnique({{}, &application});
    VULKAN_HPP_DEFAULT_DISPATCHER.init(*instance_);

    uint32_t queueFamily = 0;
    for (const auto adapter : instance_->enumeratePhysicalDevices()) {
        const auto properties = adapter.getProperties();
        const auto discrete = properties.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
        if (!matchesDevice(properties, deviceFilter) || !supportsFill(properties, adapter.getFeatures())) {
            continue;
        }
        const auto families = adapter.getQueueFamilyProperties();
        const auto family = std::find_if(families.begin(), families.end(), [](const auto &entry) {
            return entry.queueCount && (entry.queueFlags & vk::QueueFlagBits::eCompute);
        });
        if (family == families.end()) {
            continue;
        }
        if (!physicalDevice_ || (discrete && properties_.deviceType != vk::PhysicalDeviceType::eDiscreteGpu)) {
            physicalDevice_ = adapter;
            properties_ = properties;
            queueFamily = static_cast<uint32_t>(family - families.begin());
            timestampBits_ = family->timestampValidBits;
        }
    }
    if (!physicalDevice_) {
        throw std::runtime_error("No selected Vulkan fill adapter meets the compute requirements");
    }

    memory_ = physicalDevice_.getMemoryProperties();
    adapter_ = properties_.deviceName.data();
    constexpr float kQueuePriority = 1.0f;
    const vk::DeviceQueueCreateInfo queueInfo{{}, queueFamily, 1, &kQueuePriority};
    vk::PhysicalDeviceFeatures features;
    features.shaderFloat64 = VK_TRUE;
    device_ = physicalDevice_.createDeviceUnique({{}, queueInfo, {}, {}, &features});
    VULKAN_HPP_DEFAULT_DISPATCHER.init(*device_);
    queue_ = device_->getQueue(queueFamily, 0);
    commandPool_ = device_->createCommandPoolUnique({vk::CommandPoolCreateFlagBits::eResetCommandBuffer, queueFamily});
    command_ = device_->allocateCommandBuffers({*commandPool_, vk::CommandBufferLevel::ePrimary, 1}).front();
    fence_ = device_->createFenceUnique({});
    const vk::DescriptorPoolSize descriptors{kStorage, kMaximumBindings * kMaximumPipelines};
    descriptorPool_ = device_->createDescriptorPoolUnique({{}, kMaximumPipelines, descriptors});
    if (properties_.vendorID == kNvidiaVendor && timestampBits_ != 0) {
        submissionTimestamps_ = device_->createQueryPoolUnique(
            {{}, vk::QueryType::eTimestamp, kSubmissionTimestampCount});
    }
}

const std::string &Context::adapter() const {
    return adapter_;
}

bool Context::available() const {
    return available_.load();
}

Context::Pipeline &Context::pipelineFor(std::span<const uint32_t> shader, uint32_t bindings) {
    if (const auto found = pipelines_.find(shader.data()); found != pipelines_.end()) {
        return found->second;
    }
    std::vector<vk::DescriptorSetLayoutBinding> entries;
    entries.reserve(bindings);
    for (uint32_t index = 0; index < bindings; ++index) {
        entries.emplace_back(index, kStorage, 1, kCompute);
    }
    Pipeline pipeline;
    pipeline.descriptors = device_->createDescriptorSetLayoutUnique({{}, entries});
    const vk::PushConstantRange range{kCompute, 0, kPushConstantBytes};
    pipeline.layout = device_->createPipelineLayoutUnique({{}, *pipeline.descriptors, range});
    const auto module = device_->createShaderModuleUnique({{}, shader});
    pipeline.pipeline = device_->createComputePipelineUnique({},
        {{}, {{}, kCompute, *module, "main"}, *pipeline.layout}).value;
    pipeline.set = device_->allocateDescriptorSets({*descriptorPool_, *pipeline.descriptors}).front();

    return pipelines_.emplace(shader.data(), std::move(pipeline)).first->second;
}

void Context::beginCommands() {
    if (!available()) {
        throw std::runtime_error("Vulkan fill device was lost");
    }
    command_.reset();
    command_.begin({vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
}

void Context::submitCommands() {
    try {
        command_.end();
        device_->resetFences(*fence_);
        const vk::SubmitInfo submit{{}, {}, command_};
        queue_.submit(submit, *fence_);
        if (properties_.vendorID == kNvidiaVendor) {
            const auto pollUntil = std::chrono::steady_clock::now() + kFencePollDuration;
            do {
                if (device_->getFenceStatus(*fence_) == vk::Result::eSuccess) {
                    return;
                }
            } while (std::chrono::steady_clock::now() < pollUntil);
        }
        const auto result = device_->waitForFences(*fence_, VK_TRUE, UINT64_MAX);
        if (result != vk::Result::eSuccess) {
            throw std::runtime_error("Vulkan fill dispatch was interrupted");
        }
    } catch (const vk::DeviceLostError &) {
        available_ = false;
        throw;
    }
}

void Context::run(std::span<const uint32_t> shader, std::initializer_list<const Buffer *> buffers,
                  const void *parameters, size_t parameterBytes, size_t groups,
                  std::initializer_list<Buffer *> clear, size_t groupLimit) {
    if (!groups && clear.size() == 0) {
        return;
    }
    const std::lock_guard lock(mutex_);
    const size_t deviceGroupLimit = properties_.limits.maxComputeWorkGroupCount[0];
    const size_t groupsPerChunk = std::min(groupLimit, deviceGroupLimit);
    const size_t groupsPerDispatch = properties_.vendorID == kNvidiaVendor ? deviceGroupLimit : groupsPerChunk;
    const bool timeBatches = submissionTimestamps_ && groups > groupsPerChunk;

    if (!available() || groups > UINT32_MAX || groupsPerChunk == 0
        || parameterBytes > kPushConstantBytes - sizeof(Dispatch) || buffers.size() > kMaximumBindings) {
        throw std::runtime_error("Vulkan fill dispatch exceeds the adapter limits");
    }
    Pipeline *pipeline = groups ? &pipelineFor(shader, static_cast<uint32_t>(buffers.size())) : nullptr;
    if (pipeline) {
        std::array<vk::DescriptorBufferInfo, kMaximumBindings> descriptions;
        std::array<vk::WriteDescriptorSet, kMaximumBindings> writes;
        uint32_t index = 0;
        for (const auto buffer : buffers) {
            descriptions[index] = buffer->descriptor();
            writes[index] = vk::WriteDescriptorSet(pipeline->set, index, 0, 1, kStorage,
                                                   nullptr, &descriptions[index]);
            ++index;
        }
        device_->updateDescriptorSets({index, writes.data()}, {});
    }
    size_t first = 0;
    size_t chunks = 1;
    do {
        const auto started = std::chrono::steady_clock::now();
        const size_t end = std::min(groups, first + chunks * groupsPerChunk);

        beginCommands();
        if (timeBatches && end < groups) {
            command_.resetQueryPool(*submissionTimestamps_, 0, kSubmissionTimestampCount);
            command_.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, *submissionTimestamps_, 0);
        }
        if (first == 0 && clear.size() != 0) {
            const vk::MemoryBarrier transfer{
                vk::AccessFlagBits::eTransferWrite | vk::AccessFlagBits::eShaderWrite,
                vk::AccessFlagBits::eTransferWrite};
            command_.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                vk::PipelineStageFlagBits::eTransfer, {}, transfer, {}, {});
            for (const auto buffer : clear) {
                command_.fillBuffer(*buffer->buffer_, 0, VK_WHOLE_SIZE, 0);
            }
        }
        if (pipeline) {
            const vk::MemoryBarrier before{
                vk::AccessFlagBits::eTransferWrite | vk::AccessFlagBits::eShaderWrite,
                vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite};

            command_.bindPipeline(kComputeBindPoint, *pipeline->pipeline);
            command_.bindDescriptorSets(kComputeBindPoint, *pipeline->layout, 0, pipeline->set, {});
            if (parameterBytes) {
                command_.pushConstants(*pipeline->layout, kCompute, sizeof(Dispatch),
                                       static_cast<uint32_t>(parameterBytes), parameters);
            }
            for (size_t group = first; group < end; group += groupsPerDispatch) {
                const Dispatch grid{static_cast<uint32_t>(groups), static_cast<uint32_t>(group)};
                const auto dispatchSize = static_cast<uint32_t>(std::min(groupsPerDispatch, end - group));

                command_.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                    vk::PipelineStageFlagBits::eComputeShader, {}, before, {}, {});
                command_.pushConstants(*pipeline->layout, kCompute, 0, sizeof(grid), &grid);
                command_.dispatch(dispatchSize, 1, 1);
            }
        }
        if (end == groups) {
            const vk::MemoryBarrier after{
                vk::AccessFlagBits::eTransferWrite | vk::AccessFlagBits::eShaderWrite,
                vk::AccessFlagBits::eHostRead};
            command_.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                vk::PipelineStageFlagBits::eHost, {}, after, {}, {});
        } else if (timeBatches) {
            command_.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *submissionTimestamps_, 1);
        }
        submitCommands();
        if (end == groups) {
            break;
        }
        std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - started;
        size_t chunkLimit = kMaximumChunksPerSubmit;
        if (timeBatches) {
            std::array<uint64_t, kSubmissionTimestampCount> ticks{};
            const auto result = device_->getQueryPoolResults(*submissionTimestamps_, 0, kSubmissionTimestampCount,
                sizeof(ticks), ticks.data(), sizeof(ticks[0]), vk::QueryResultFlagBits::e64);
            if (result == vk::Result::eSuccess) {
                const uint64_t mask = timestampBits_ == 64 ? UINT64_MAX : (uint64_t{1} << timestampBits_) - 1;
                const auto nanoseconds = ((ticks[1] - ticks[0]) & mask) * double(properties_.limits.timestampPeriod);
                elapsed = std::chrono::duration<double, std::nano>(nanoseconds);
                chunkLimit = kMaximumTimedChunksPerSubmit;
            }
        }
        first = end;
        chunks = nextChunkCount(std::min(chunks, chunkLimit), elapsed, chunkLimit);
    } while (first < groups);
}

void Context::reset(Buffer &buffer) {
    run({}, {}, nullptr, 0, 0, {&buffer});
}

void Context::copy(const Buffer &source, Buffer &destination) {
    const std::lock_guard lock(mutex_);
    const auto bytes = std::min(source.capacity_, destination.capacity_);

    copyRange(source, destination, 0, bytes);
}

void Context::copyRange(const Buffer &source, Buffer &destination, vk::DeviceSize sourceOffset, vk::DeviceSize bytes) {
    const vk::MemoryBarrier barrier{
        vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite,
        vk::AccessFlagBits::eTransferRead};

    beginCommands();
    command_.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
        vk::PipelineStageFlagBits::eTransfer, {}, barrier, {}, {});
    command_.copyBuffer(*source.buffer_, *destination.buffer_, vk::BufferCopy{sourceOffset, 0, bytes});
    if (destination.memoryType_ == BufferMemory::CachedHost) {
        const vk::MemoryBarrier hostRead{vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eHostRead};
        command_.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eHost, {}, hostRead, {}, {});
    }
    submitCommands();
}

bool Context::readback(const Buffer &source, void *data, vk::DeviceSize bytes) {
    const std::lock_guard lock(mutex_);
    const auto chunkSize = std::min(bytes, kReadbackChunkSize);

    if (!available()) {
        throw std::runtime_error("Vulkan fill device was lost");
    }
    try {
        readback_.reserve(chunkSize);
    } catch (const vk::DeviceLostError &) {
        available_ = false;
        throw;
    } catch (const std::exception &) {
        return false;
    }
    for (vk::DeviceSize offset = 0; offset < bytes; offset += chunkSize) {
        const auto size = std::min(chunkSize, bytes - offset);
        copyRange(source, readback_, offset, size);
        readback_.readMapped(static_cast<unsigned char *>(data) + offset, size);
    }

    return true;
}

Context *context() {
    static const auto selected = []() -> std::unique_ptr<Context> {
        const auto backend = qgetenv("FLS_FILL_BACKEND").trimmed().toLower();
        const auto filter = qgetenv("FLS_VULKAN_DEVICE").trimmed().toLower();
        if (backend == "cpu" || backend == "cuda") {
            return {};
        }
        try {
            return std::make_unique<Context>(filter);
        } catch (const std::exception &) {
            return {};
        }
    }();

    return selected && selected->available() ? selected.get() : nullptr;
}

size_t workgroups(size_t count) {
    return (count + kWorkgroupSize - 1) / kWorkgroupSize;
}

size_t boundedWorkgroups(size_t operationsPerGroup) {
    const auto groups = kDispatchWorkLimit / std::max<size_t>(operationsPerGroup, 1);
    if (groups == 0) {
        throw std::runtime_error("Vulkan fill job exceeds the per-dispatch work limit");
    }

    return std::min(groups, kMaximumDispatchGroups);
}

} // namespace gui::fill::vulkan
