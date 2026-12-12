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
    double areaWeight = 0.0;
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

struct SectionRay {
    Point origin;
    Point direction;
    double lengthSquared;
};

struct Crossing {
    double offset;
    int winding;
};

struct Score {
    double deviation = 0.0;
    double widthError = 0.0;
    double ribbonError = 0.0;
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

FLS_LINING_HOST_DEVICE inline SectionRay sectionRay(const Job &job, const Sample &sample) {
    const Point origin{job.xx * sample.center.x + job.xy * sample.center.y + job.dx,
                       job.yx * sample.center.x + job.yy * sample.center.y + job.dy};
    const Point direction{job.xx * sample.across.x + job.xy * sample.across.y,
                          job.yx * sample.across.x + job.yy * sample.across.y};

    return {origin, direction, direction.x * direction.x + direction.y * direction.y};
}

FLS_LINING_HOST_DEVICE inline bool sectionCrossing(const SectionRay &ray, const Edge &edge, Crossing *crossing) {
    const Point start{edge.start.x - ray.origin.x, edge.start.y - ray.origin.y};
    const Point end{edge.end.x - ray.origin.x, edge.end.y - ray.origin.y};
    const double first = ray.direction.x * start.y - ray.direction.y * start.x;
    const double last = ray.direction.x * end.y - ray.direction.y * end.x;
    if ((first > 0.0) == (last > 0.0)) {
        return false;
    }
    const double fraction = first / (first - last);
    const Point intersection{start.x + (end.x - start.x) * fraction,
                             start.y + (end.y - start.y) * fraction};
    *crossing = {(intersection.x * ray.direction.x + intersection.y * ray.direction.y) / ray.lengthSquared,
                 first > 0.0 ? 1 : -1};

    return true;
}

FLS_LINING_HOST_DEVICE inline Section inkSection(const Edge *edges, const Job &job, const Sample &sample) {
    const auto ray = sectionRay(job, sample);
    double left = -DBL_MAX;
    double right = DBL_MAX;
    int winding = 0;
    for (int index = job.firstEdge; index < job.endEdge; ++index) {
        Crossing crossing;
        if (!sectionCrossing(ray, edges[index], &crossing)) {
            continue;
        }
        if (crossing.offset < 0.0) {
            left = crossing.offset > left ? crossing.offset : left;
        } else {
            right = crossing.offset < right ? crossing.offset : right;
            winding += crossing.winding;
        }
    }

    return {left, right, winding != 0 && left != -DBL_MAX && right != DBL_MAX};
}

FLS_LINING_HOST_DEVICE inline Score scoreSample(const Edge *edges, const Job &job, const Sample &sample) {
    const auto section = inkSection(edges, job, sample);
    if (!section.covered) {
        return {0.0, 0.0, sample.width * sample.areaWeight, 1};
    }
    const double radius = sample.width * 0.5;
    const double edgeError = absolute(section.left + radius) + absolute(section.right - radius);

    return {absolute((section.left + section.right) * 0.5),
            absolute(section.right - section.left - sample.width), edgeError * sample.areaWeight, 0};
}

FLS_LINING_HOST_DEVICE inline Score combine(const Score &first, const Score &second) {
    return {first.deviation > second.deviation ? first.deviation : second.deviation,
            first.widthError > second.widthError ? first.widthError : second.widthError,
            first.ribbonError + second.ribbonError, first.gaps + second.gaps};
}

#undef FLS_LINING_HOST_DEVICE

class GpuScorer {
public:
    virtual ~GpuScorer() = default;
    virtual bool evaluate(const std::vector<Job> &jobs, const std::vector<Sample> &samples,
                          std::vector<Score> *scores) = 0;
};

#ifdef FLS_HAS_FILL_GPU
std::unique_ptr<GpuScorer> createGpuScorer(const std::vector<Edge> &edges);
#endif

} // namespace gui::lining
