#include <cuda_runtime.h>

#include "lining_score.h"

namespace gui::lining {
namespace {

constexpr int kBlockSize = 32;

template <typename T>
class DeviceArray {
public:
    ~DeviceArray() {
        if (data_) {
            cudaFree(data_);
        }
    }

    bool reserve(size_t count) {
        if (count <= capacity_) {
            return true;
        }
        if (data_) {
            cudaFree(data_);
            data_ = nullptr;
            capacity_ = 0;
        }
        if (cudaMalloc(&data_, count * sizeof(T)) != cudaSuccess) {
            return false;
        }
        capacity_ = count;

        return true;
    }

    bool upload(const std::vector<T> &values) {
        return reserve(values.size()) && cudaMemcpy(data_, values.data(), values.size() * sizeof(T),
                                                    cudaMemcpyHostToDevice) == cudaSuccess;
    }

    T *data() const { return data_; }

private:
    T *data_ = nullptr;
    size_t capacity_ = 0;
};

__global__ void scorePoses(const Edge *edges, const Job *jobs, const Sample *samples,
                           Score *scores) {
    __shared__ double deviations[kBlockSize];
    __shared__ double widths[kBlockSize];
    __shared__ double ribbonErrors[kBlockSize];
    __shared__ int gaps[kBlockSize];
    const int thread = threadIdx.x;
    const auto job = jobs[blockIdx.x];
    Score total;
    for (int index = job.firstSample + thread; index < job.endSample; index += kBlockSize) {
        total = combine(total, scoreSample(edges, job, samples[index]));
    }
    deviations[thread] = total.deviation;
    widths[thread] = total.widthError;
    ribbonErrors[thread] = total.ribbonError;
    gaps[thread] = total.gaps;
    for (int stride = kBlockSize / 2; stride > 0; stride /= 2) {
        __syncthreads();
        if (thread < stride) {
            const auto merged = combine({deviations[thread], widths[thread], ribbonErrors[thread], gaps[thread]},
                                        {deviations[thread + stride], widths[thread + stride],
                                         ribbonErrors[thread + stride], gaps[thread + stride]});
            deviations[thread] = merged.deviation;
            widths[thread] = merged.widthError;
            ribbonErrors[thread] = merged.ribbonError;
            gaps[thread] = merged.gaps;
        }
    }
    if (thread == 0) {
        scores[blockIdx.x] = {deviations[0], widths[0], ribbonErrors[0], gaps[0]};
    }
}

class CudaScorer final : public GpuScorer {
public:
    bool initialize(const std::vector<Edge> &edges) { return edges_.upload(edges); }

    bool evaluate(const std::vector<Job> &jobs, const std::vector<Sample> &samples,
                  std::vector<Score> *scores) override {
        if (!jobs_.upload(jobs) || !samples_.upload(samples) || !scores_.reserve(jobs.size())) {
            return false;
        }
        scorePoses<<<static_cast<unsigned>(jobs.size()), kBlockSize>>>(
            edges_.data(), jobs_.data(), samples_.data(), scores_.data());

        return cudaGetLastError() == cudaSuccess
            && cudaMemcpy(scores->data(), scores_.data(), jobs.size() * sizeof(Score),
                          cudaMemcpyDeviceToHost) == cudaSuccess;
    }

private:
    DeviceArray<Edge> edges_;
    DeviceArray<Job> jobs_;
    DeviceArray<Sample> samples_;
    DeviceArray<Score> scores_;
};

} // namespace

std::unique_ptr<GpuScorer> createCudaScorer(const std::vector<Edge> &edges) {
    auto scorer = std::make_unique<CudaScorer>();
    if (!scorer->initialize(edges)) {
        return {};
    }

    return scorer;
}

} // namespace gui::lining
