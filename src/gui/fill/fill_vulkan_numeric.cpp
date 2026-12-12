#include "fill_vulkan.h"
#include "lining_score.h"
#include "profile_fit_compute.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>

namespace {

using gui::fill::vulkan::Buffer;
using gui::fill::vulkan::Context;
using gui::fill::vulkan::boundedWorkgroups;
using gui::fill::vulkan::context;
using gui::fill::vulkan::workgroups;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kLiningShader[]{
#include "lining_score.inc"
};
constexpr uint32_t kProfileShader[]{
#include "profile_fit.inc"
};

struct Parameters {
    uint32_t count;
};

double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

} // namespace

namespace gui::lining {
namespace {

static_assert(sizeof(Edge) == 32 && sizeof(Sample) == 48 && sizeof(Job) == 64 && sizeof(Score) == 32);

class VulkanScorer final : public GpuScorer {
public:
    VulkanScorer(Context &device, const std::vector<Edge> &edges)
        : device_(device), edges_(device), jobs_(device), samples_(device), scores_(device) {
        edges_.upload(edges);
    }

    bool evaluate(const std::vector<Job> &jobs, const std::vector<Sample> &samples,
                  std::vector<Score> *scores) override {
        try {
            size_t maximumWork = 0;
            for (const auto &job : jobs) {
                const auto edges = size_t(job.endEdge - job.firstEdge);
                const auto samples = size_t(job.endSample - job.firstSample);
                maximumWork = std::max(maximumWork, edges * samples);
            }
            jobs_.upload(jobs);
            samples_.upload(samples);
            scores_.reserve(jobs.size() * sizeof(Score));
            device_.dispatch(kLiningShader, {&edges_, &jobs_, &samples_, &scores_},
                             Parameters{static_cast<uint32_t>(jobs.size())}, jobs.size(), {},
                             boundedWorkgroups(maximumWork));
            scores_.download(jobs.size(), scores);

            return std::all_of(scores->begin(), scores->end(), [](const Score &score) {
                return std::isfinite(score.deviation) && std::isfinite(score.widthError)
                    && std::isfinite(score.ribbonError) && score.gaps >= 0;
            });
        } catch (const std::exception &) {
            return false;
        }
    }

private:
    Context &device_;
    Buffer edges_;
    Buffer jobs_;
    Buffer samples_;
    Buffer scores_;
};

} // namespace

std::unique_ptr<GpuScorer> createVulkanScorer(const std::vector<Edge> &edges) {
    try {
        if (const auto device = context()) {
            return std::make_unique<VulkanScorer>(*device, edges);
        }
    } catch (const std::exception &) {
    }

    return {};
}

} // namespace gui::lining

namespace gui::profile::compute {
namespace {

static_assert(kSamples == 17 && sizeof(Arc) == 272 && sizeof(Job) == 72 && sizeof(Fit) == 72);
static_assert(offsetof(Job, initialErrorLimit) == 64 && offsetof(Fit, error) == 56);

class VulkanFitter final : public GpuFitter {
public:
    VulkanFitter(Context &device, const std::vector<Arc> &sources, const std::vector<Arc> &targets)
        : device_(device), sources_(device), targets_(device), jobs_(device), results_(device) {
        const auto start = Clock::now();

        stats_.adapter = device.adapter();
        jobs_.reserve(kBatchSize * sizeof(Job));
        results_.reserve(kBatchSize * sizeof(Fit));
        stats_.setupMilliseconds = elapsed(start);
        const auto transfer = Clock::now();
        sources_.upload(sources);
        targets_.upload(targets);
        stats_.transferMilliseconds = elapsed(transfer);
    }

    bool evaluate(const std::vector<Job> &jobs, std::vector<Fit> *results) override {
        try {
            const auto upload = Clock::now();
            jobs_.upload(jobs);
            stats_.transferMilliseconds += elapsed(upload);
            const auto kernel = Clock::now();
            device_.dispatch(kProfileShader, {&sources_, &targets_, &jobs_, &results_},
                             Parameters{static_cast<uint32_t>(jobs.size())}, workgroups(jobs.size()));
            stats_.kernelMilliseconds += elapsed(kernel);
            const auto download = Clock::now();
            results_.download(jobs.size(), results);
            stats_.transferMilliseconds += elapsed(download);
            ++stats_.batches;

            return true;
        } catch (const std::exception &error) {
            stats_.error = error.what();
            return false;
        }
    }

    GpuStats stats() const override {
        return stats_;
    }

private:
    Context &device_;
    Buffer sources_;
    Buffer targets_;
    Buffer jobs_;
    Buffer results_;
    GpuStats stats_;
};

} // namespace

std::unique_ptr<GpuFitter> createVulkanFitter(const std::vector<Arc> &sources, const std::vector<Arc> &targets) {
    try {
        if (const auto device = context()) {
            return std::make_unique<VulkanFitter>(*device, sources, targets);
        }
    } catch (const std::exception &) {
    }

    return {};
}

} // namespace gui::profile::compute
