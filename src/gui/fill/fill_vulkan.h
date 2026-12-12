#pragma once

#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <vulkan/vulkan.hpp>

#include <QLibrary>
#include <atomic>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>

namespace gui::fill::vulkan {

inline constexpr uint32_t kMaximumBindings = 9;
inline constexpr uint32_t kWorkgroupSize = 64;
inline constexpr size_t kMaximumDispatchGroups = 1024;

struct Dispatch {
    uint32_t groupCount;
    uint32_t firstGroup;
};

class Context;

enum class BufferMemory { HostVisible, DeviceLocal, CachedHost };

class Buffer {
public:
    explicit Buffer(Context &context, BufferMemory memoryType = BufferMemory::HostVisible);
    Buffer(Buffer &&) = default;
    Buffer &operator=(Buffer &&) = delete;

    void reserve(vk::DeviceSize bytes);
    void write(const void *data, vk::DeviceSize bytes);
    void read(void *data, vk::DeviceSize bytes) const;
    vk::DescriptorBufferInfo descriptor() const;

    template<typename T>
    void upload(const std::vector<T> &data) {
        write(data.data(), data.size() * sizeof(T));
    }

    template<typename T>
    void download(size_t count, std::vector<T> *data) const {
        data->resize(count);
        read(data->data(), count * sizeof(T));
    }

private:
    friend class Context;

    void readMapped(void *data, vk::DeviceSize bytes) const;

    Context &context_;
    vk::UniqueDeviceMemory memory_;
    vk::UniqueBuffer buffer_;
    vk::MemoryPropertyFlags memoryFlags_;
    vk::DeviceSize capacity_ = 0;
    BufferMemory memoryType_;
};

class Context {
public:
    explicit Context(const QByteArray &deviceFilter);

    const std::string &adapter() const;
    bool available() const;
    void run(std::span<const uint32_t> shader, std::initializer_list<const Buffer *> buffers,
             const void *parameters, size_t parameterBytes, size_t groups,
             std::initializer_list<Buffer *> clear = {}, size_t groupLimit = kMaximumDispatchGroups);
    void reset(Buffer &buffer);
    void copy(const Buffer &source, Buffer &destination);

    template<typename Parameters>
    void dispatch(std::span<const uint32_t> shader, std::initializer_list<const Buffer *> buffers,
                  const Parameters &parameters, size_t groups,
                  std::initializer_list<Buffer *> clear = {}, size_t groupLimit = kMaximumDispatchGroups) {
        run(shader, buffers, &parameters, sizeof(parameters), groups, clear, groupLimit);
    }

private:
    friend class Buffer;

    struct Pipeline {
        vk::UniqueDescriptorSetLayout descriptors;
        vk::UniquePipelineLayout layout;
        vk::UniquePipeline pipeline;
        vk::DescriptorSet set;
    };

    Pipeline &pipelineFor(std::span<const uint32_t> shader, uint32_t bindings);
    void beginCommands();
    void submitCommands();
    void copyRange(const Buffer &source, Buffer &destination, vk::DeviceSize sourceOffset, vk::DeviceSize bytes);
    bool readback(const Buffer &source, void *data, vk::DeviceSize bytes);

    QLibrary loader_;
    vk::UniqueInstance instance_;
    vk::PhysicalDevice physicalDevice_;
    vk::PhysicalDeviceProperties properties_;
    vk::PhysicalDeviceMemoryProperties memory_;
    vk::UniqueDevice device_;
    vk::Queue queue_;
    vk::UniqueCommandPool commandPool_;
    vk::CommandBuffer command_;
    vk::UniqueFence fence_;
    vk::UniqueDescriptorPool descriptorPool_;
    vk::UniqueQueryPool submissionTimestamps_;
    Buffer readback_;
    std::unordered_map<const uint32_t *, Pipeline> pipelines_;
    std::string adapter_;
    std::mutex mutex_;
    std::atomic<bool> available_{true};
    uint32_t timestampBits_ = 0;
};

Context *context();
size_t workgroups(size_t count);
size_t boundedWorkgroups(size_t operationsPerGroup);

} // namespace gui::fill::vulkan
