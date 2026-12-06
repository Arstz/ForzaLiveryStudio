#pragma once

#include <QElapsedTimer>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace gui::compact {

enum class WorkStage { Recognition, Repair, SpatialReduction, ExposedReduction, Polish };
inline constexpr std::array<int, 5> kStagePercentages{5, 55, 80, 90, 100};

inline int stageLimit(int total, WorkStage stage) {
    return static_cast<int>(static_cast<std::int64_t>(total) * kStagePercentages[static_cast<int>(stage)] / 100);
}

struct SearchBudget {
    int initialEvaluations;
    int maximumEvaluations;
    int complexity;
};

inline constexpr int kInitialSearchWork = 3000;
inline constexpr int kMinimumSearchCeiling = 12000;
inline constexpr int kInitialComplexityWork = 250;
inline constexpr int kMaximumInitialWork = 12000;
inline constexpr int kComplexityWork = 1500;
inline constexpr int kStagnantSearchRounds = 2;
inline constexpr int kAnchorsPerComplexity = 8;
inline constexpr int kHoleComplexity = 4;
inline constexpr int kComponentComplexity = 4;
inline constexpr int kSearchTimeMargin = 5;

inline SearchBudget searchBudget(int vertices, int holes, int components, int seedCount, int ceiling) {
    const int complexity = std::max(0, vertices - 4) / kAnchorsPerComplexity + holes * kHoleComplexity
        + std::max(0, components - 1) * kComponentComplexity
        + static_cast<int>(std::log2(std::max(1, seedCount)));
    const int maximum = static_cast<int>(std::min<std::int64_t>(ceiling,
        kMinimumSearchCeiling + static_cast<std::int64_t>(complexity) * kComplexityWork));

    const int initial = static_cast<int>(std::min<std::int64_t>(kMaximumInitialWork,
        kInitialSearchWork + static_cast<std::int64_t>(complexity) * kInitialComplexityWork));

    return {std::min(maximum, initial), maximum, complexity};
}

class SearchTiming {
public:
    explicit SearchTiming(int requestedMilliseconds) : requestedMilliseconds_(requestedMilliseconds) {
        timer_.start();
    }

    bool automatic() const { return requestedMilliseconds_ == 0; }
    double elapsedMilliseconds() const { return timer_.nsecsElapsed() / 1e6; }
    double budgetMilliseconds() const { return automatic() ? estimatedMilliseconds_ : requestedMilliseconds_; }

    bool explicitDeadlineReached() const {
        return requestedMilliseconds_ > 0 && elapsedMilliseconds() >= requestedMilliseconds_;
    }

    bool deadlineReached() const {
        const double budget = budgetMilliseconds();

        return budget > 0 && elapsedMilliseconds() >= budget;
    }

    void seedReady() {
        if (automatic()) {
            estimatedMilliseconds_ = std::max(estimatedMilliseconds_, elapsedMilliseconds() * kSearchTimeMargin);
        }
    }

    void extendEstimate(double remainingMilliseconds) {
        if (automatic()) {
            estimatedMilliseconds_ = std::max(estimatedMilliseconds_, elapsedMilliseconds() + remainingMilliseconds);
        }
    }

private:
    QElapsedTimer timer_;
    int requestedMilliseconds_;
    double estimatedMilliseconds_ = 0;
};

class WorkTiming {
public:
    WorkTiming(bool enabled, int batchSize) : enabled_(enabled), batchSize_(batchSize) {
        timer_.start();
    }

    bool observe(int completed, int ceiling) {
        if (!enabled_ || completed - sampledWork_ < batchSize_ || completed >= ceiling) {
            return false;
        }
        const double elapsed = elapsedMilliseconds();
        const double remaining = static_cast<double>(ceiling - completed) / completed;
        sampledWork_ = completed;
        budgetMilliseconds_ = elapsed + elapsed * remaining * kSearchTimeMargin;

        return true;
    }

    double elapsedMilliseconds() const { return timer_.nsecsElapsed() / 1e6; }
    double budgetMilliseconds() const { return budgetMilliseconds_; }
    double remainingMilliseconds() const { return std::max(0.0, budgetMilliseconds_ - elapsedMilliseconds()); }
    bool calibrated() const { return sampledWork_ > 0; }

    bool deadlineReached() const {
        return calibrated() && elapsedMilliseconds() >= budgetMilliseconds_;
    }

private:
    QElapsedTimer timer_;
    bool enabled_;
    int batchSize_;
    int sampledWork_ = 0;
    double budgetMilliseconds_ = 0;
};

} // namespace gui::compact
