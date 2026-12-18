#include "basler_driver/camera_clock.hpp"

#include <algorithm>
#include <cmath>

namespace basler_driver {

CameraClockModel::CameraClockModel(std::size_t window, double nominal_ns_per_tick, int64_t max_residual_ns)
    : window_(std::max<std::size_t>(window, 2)),
      nominal_ns_per_tick_(nominal_ns_per_tick),
      max_residual_ns_(max_residual_ns) {}

bool CameraClockModel::addSample(const Sample& sample) {
    bool agreed = true;
    // One sample fixes only the offset, so a second can't disagree with it yet: it measures the rate.
    if (samples_.size() >= 2 && std::abs(residual(sample)) > static_cast<double>(max_residual_ns_)) {
        samples_.clear();
        ++resets_;
        agreed = false;
    }
    samples_.push_back(sample);
    while (samples_.size() > window_) {
        samples_.pop_front();
    }
    refit();
    return agreed;
}

double CameraClockModel::sinceReference(int64_t camera_ticks) const {
    const double dx = static_cast<double>(camera_ticks - ref_ticks_);
    return offset_ns_ + (nominal_ns_per_tick_ + slope_correction_) * dx;
}

double CameraClockModel::residual(const Sample& sample) const {
    return static_cast<double>(sample.host_ns - ref_host_) - sinceReference(sample.camera_ticks);
}

std::optional<int64_t> CameraClockModel::toHost(int64_t camera_ticks) const {
    if (samples_.empty()) {
        return std::nullopt;
    }
    // Only the difference from the reference goes through a double: a ROS time itself is past the 2^53 ns a
    // double holds exactly, and would lose hundreds of nanoseconds.
    return ref_host_ + static_cast<int64_t>(std::llround(sinceReference(camera_ticks)));
}

void CameraClockModel::refit() {
    const Sample& ref = samples_.back();
    ref_ticks_ = ref.camera_ticks;
    ref_host_ = ref.host_ns;
    offset_ns_ = 0.0;
    slope_correction_ = 0.0;
    rms_residual_ns_ = 0.0;
    if (samples_.size() < 2) {
        return;
    }

    // Fit y = offset + slope_correction * x, where x is ticks since the reference and y is how far the host
    // time is from what the nominal rate predicts: both stay small.
    const double n = static_cast<double>(samples_.size());
    double sum_x = 0.0, sum_y = 0.0;
    for (const Sample& s : samples_) {
        const double x = static_cast<double>(s.camera_ticks - ref_ticks_);
        sum_x += x;
        sum_y += static_cast<double>(s.host_ns - ref_host_) - nominal_ns_per_tick_ * x;
    }
    const double mean_x = sum_x / n;
    const double mean_y = sum_y / n;
    double sxx = 0.0, sxy = 0.0;
    for (const Sample& s : samples_) {
        const double x = static_cast<double>(s.camera_ticks - ref_ticks_);
        const double y = static_cast<double>(s.host_ns - ref_host_) - nominal_ns_per_tick_ * x;
        sxx += (x - mean_x) * (x - mean_x);
        sxy += (x - mean_x) * (y - mean_y);
    }
    if (sxx > 0.0) {
        slope_correction_ = sxy / sxx;
    }
    offset_ns_ = mean_y - slope_correction_ * mean_x;

    double sum_sq = 0.0;
    for (const Sample& s : samples_) {
        const double r = residual(s);
        sum_sq += r * r;
    }
    rms_residual_ns_ = std::sqrt(sum_sq / n);
}

void CameraClockModel::reset() {
    samples_.clear();
    ref_ticks_ = 0;
    ref_host_ = 0;
    offset_ns_ = 0.0;
    slope_correction_ = 0.0;
    rms_residual_ns_ = 0.0;
}

CameraClockModel::Status CameraClockModel::status() const {
    Status status;
    status.samples = samples_.size();
    if (samples_.size() >= 2) {
        // The line gives host ns per tick; the camera runs fast when that is below the nominal period.
        status.drift_ppm = (nominal_ns_per_tick_ / (nominal_ns_per_tick_ + slope_correction_) - 1.0) * 1e6;
    }
    status.rms_residual_ns = rms_residual_ns_;
    status.last_round_trip_ns = samples_.empty() ? 0 : samples_.back().round_trip_ns;
    status.resets = resets_;
    return status;
}

}  // namespace basler_driver
