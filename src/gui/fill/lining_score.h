#pragma once

#include <cfloat>
#include <memory>
#include <vector>

namespace gui::lining {

struct Point {
    double x = 0.0;
    double y = 0.0;
};

struct Edge {
    Point start;
    Point end;
};

struct Sample {
    Point center;
    Point across;
    double width = 1.0;
};

struct Job {
    double xx = 0.0;
    double yx = 0.0;
    double xy = 0.0;
    double yy = 0.0;
    double dx = 0.0;
    double dy = 0.0;
    int firstEdge = 0;
    int endEdge = 0;
    int firstSample = 0;
    int endSample = 0;
};

struct Section {
    double left = 0.0;
    double right = 0.0;
    bool covered = false;
};

struct Score {
    double deviation = 0.0;
    double widthError = 0.0;
    int gaps = 0;
};

#ifdef __CUDACC__
#define FLS_LINING_HOST_DEVICE __host__ __device__
#else
#define FLS_LINING_HOST_DEVICE
#endif

FLS_LINING_HOST_DEVICE inline double absolute(double value) {
    return value < 0.0 ? -value : value;
}

FLS_LINING_HOST_DEVICE inline Section inkSection(const Edge *edges, const Job &job, const Sample &sample) {
    const Point origin{job.xx * sample.center.x + job.xy * sample.center.y + job.dx,
                       job.yx * sample.center.x + job.yy * sample.center.y + job.dy};
    const Point ray{job.xx * sample.across.x + job.xy * sample.across.y,
                    job.yx * sample.across.x + job.yy * sample.across.y};
    const double lengthSquared = ray.x * ray.x + ray.y * ray.y;
    double left = -DBL_MAX;
    double right = DBL_MAX;
    int winding = 0;
    for (int index = job.firstEdge; index < job.endEdge; ++index) {
        const auto &edge = edges[index];
        const Point start{edge.start.x - origin.x, edge.start.y - origin.y};
        const Point end{edge.end.x - origin.x, edge.end.y - origin.y};
        const double first = ray.x * start.y - ray.y * start.x;
        const double last = ray.x * end.y - ray.y * end.x;
        if ((first > 0.0) == (last > 0.0)) {
            continue;
        }
        const double fraction = first / (first - last);
        const Point intersection{start.x + (end.x - start.x) * fraction,
                                 start.y + (end.y - start.y) * fraction};
        const double crossing = (intersection.x * ray.x + intersection.y * ray.y) / lengthSquared;
        if (crossing < 0.0) {
            left = crossing > left ? crossing : left;
        } else {
            right = crossing < right ? crossing : right;
            winding += first > 0.0 ? 1 : -1;
        }
    }

    return {left, right, winding != 0 && left != -DBL_MAX && right != DBL_MAX};
}

FLS_LINING_HOST_DEVICE inline Score scoreSample(const Edge *edges, const Job &job, const Sample &sample) {
    const auto section = inkSection(edges, job, sample);
    if (!section.covered) {
        return {0.0, 0.0, 1};
    }

    return {absolute((section.left + section.right) * 0.5),
            absolute(section.right - section.left - sample.width), 0};
}

FLS_LINING_HOST_DEVICE inline Score combine(const Score &first, const Score &second) {
    return {first.deviation > second.deviation ? first.deviation : second.deviation,
            first.widthError > second.widthError ? first.widthError : second.widthError,
            first.gaps + second.gaps};
}

#undef FLS_LINING_HOST_DEVICE

class GpuScorer {
public:
    virtual ~GpuScorer() = default;
    virtual bool evaluate(const std::vector<Job> &jobs, const std::vector<Sample> &samples,
                          std::vector<Score> *scores) = 0;
};

#ifdef FLS_HAS_CUDA
std::unique_ptr<GpuScorer> createGpuScorer(const std::vector<Edge> &edges);
#endif

} // namespace gui::lining
