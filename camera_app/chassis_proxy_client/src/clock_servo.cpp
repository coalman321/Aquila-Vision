#include "chassis_proxy_client/clock_servo.hpp"

#include <algorithm>
#include <cmath>

namespace proxy_client {

ClockServo::ClockServo(const ClockServoConfig& config) : config_(config) {
    config_.rtt_window = std::max<std::size_t>(config_.rtt_window, 1);
    config_.step_confirm_count = std::max(config_.step_confirm_count, 1);
    config_.lock_count = std::max(config_.lock_count, 1);
}

ClockServo::SampleResult ClockServo::addSample(double client_send, double server_recv, double client_recv) {
    const double rtt = client_recv - client_send;
    last_rtt_ = rtt;

    if (!(rtt >= 0.0) || rtt > config_.max_rtt_sec) {
        return SampleResult::kBadRtt;
    }

    // Track the floor of recent round trips. Slow ones are kept in the window too, so a network that
    // stays slower raises the floor and samples resume once the window turns over.
    rtts_.push_back(rtt);
    while (rtts_.size() > config_.rtt_window) {
        rtts_.pop_front();
    }
    const double min_rtt = *std::min_element(rtts_.begin(), rtts_.end());

    // A long round trip was most likely queued on one leg, which breaks the symmetric-delay assumption
    if (state_ != State::kUnsynced && rtt > min_rtt + config_.rtt_outlier_margin_sec) {
        return SampleResult::kRttOutlier;
    }

    // The server stamped the request at the midpoint of the round trip, assuming symmetric delay
    const double local_mid = client_send + rtt / 2.0;
    const double measured_offset = server_recv - local_mid;

    if (state_ == State::kUnsynced) {
        step(measured_offset, local_mid);
        drift_ = 0.0;
        return SampleResult::kStepped;
    }

    const double predicted = offsetAt(local_mid);
    const double error = measured_offset - predicted;
    last_error_ = error;

    if (std::abs(error) > config_.step_threshold_sec) {
        lock_votes_ = 0;
        if (++step_votes_ < config_.step_confirm_count) {
            return SampleResult::kStepPending;
        }
        // Several samples agree: the server clock really moved. Keep the drift estimate, it still holds.
        step(measured_offset, local_mid);
        return SampleResult::kStepped;
    }
    step_votes_ = 0;

    // PI update. The proportional term moves the offset part of the way to the measurement; the integral
    // term turns the remaining error into a drift correction so the next prediction lands closer.
    const double dt = local_mid - ref_time_;
    if (dt > 0.0) {
        offset_ = predicted + config_.kp * error;
        drift_ = std::clamp(drift_ + config_.ki * error / dt, -config_.max_drift, config_.max_drift);
        ref_time_ = local_mid;
    } else {
        // Sample older than the reference (local clock went backwards): shift the line, leave the drift
        offset_ += config_.kp * error;
    }

    if (std::abs(error) <= config_.lock_threshold_sec) {
        if (++lock_votes_ >= config_.lock_count) {
            state_ = State::kLocked;
        }
    } else {
        lock_votes_ = 0;
        state_ = State::kLocking;
    }

    return SampleResult::kAccepted;
}

double ClockServo::offsetAt(double local_sec) const {
    if (state_ == State::kUnsynced) {
        return 0.0;
    }
    return offset_ + drift_ * (local_sec - ref_time_);
}

std::optional<double> ClockServo::minRtt() const {
    if (rtts_.empty()) {
        return std::nullopt;
    }
    return *std::min_element(rtts_.begin(), rtts_.end());
}

void ClockServo::reset() {
    state_ = State::kUnsynced;
    offset_ = 0.0;
    drift_ = 0.0;
    ref_time_ = 0.0;
    rtts_.clear();
    step_votes_ = 0;
    lock_votes_ = 0;
    last_error_ = 0.0;
    last_rtt_ = 0.0;
}

void ClockServo::step(double measured_offset, double local_time) {
    offset_ = measured_offset;
    ref_time_ = local_time;
    state_ = State::kLocking;
    step_votes_ = 0;
    lock_votes_ = 0;
    last_error_ = 0.0;
}

const char* toString(ClockServo::State state) {
    switch (state) {
        case ClockServo::State::kUnsynced:
            return "unsynced";
        case ClockServo::State::kLocking:
            return "locking";
        case ClockServo::State::kLocked:
            return "locked";
    }
    return "unknown";
}

const char* toString(ClockServo::SampleResult result) {
    switch (result) {
        case ClockServo::SampleResult::kAccepted:
            return "accepted";
        case ClockServo::SampleResult::kStepped:
            return "stepped";
        case ClockServo::SampleResult::kBadRtt:
            return "bad round trip";
        case ClockServo::SampleResult::kRttOutlier:
            return "round trip outlier";
        case ClockServo::SampleResult::kStepPending:
            return "step pending";
    }
    return "unknown";
}

}  // namespace proxy_client
