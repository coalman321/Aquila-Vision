#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

namespace proxy_client {

/// Tunables for ClockServo. Times are in seconds, drift in seconds per second (1e-6 = 1 ppm).
struct ClockServoConfig {
    /// Proportional gain, applied to each accepted sample's offset error (dimensionless, 0..1]
    double kp{ 0.7 };
    /// Integral gain, applied to offset error / time since the last sample to update the drift estimate
    double ki{ 0.3 };

    /// Largest drift estimate the integrator may hold. Keeps a run of bad samples from winding it up.
    double max_drift{ 500e-6 };

    /// Round trips longer than this are never used
    double max_rtt_sec{ 0.050 };
    /// Round trips longer than the recent minimum by more than this are treated as queued and dropped
    double rtt_outlier_margin_sec{ 0.002 };
    /// How many recent round trips (accepted or not) the minimum is taken over
    std::size_t rtt_window{ 16 };

    /// Offset errors larger than this are not fed to the PI loop (likely a bad sample, or a clock step)
    double step_threshold_sec{ 0.010 };
    /// After this many consecutive samples beyond step_threshold_sec, agree they are real and step the offset
    int step_confirm_count{ 3 };

    /// Offset error under which a sample counts toward lock
    double lock_threshold_sec{ 0.001 };
    /// Consecutive in-threshold samples needed to report locked
    int lock_count{ 4 };
};

/// Estimates the offset from a local clock to a server clock from request/response round trips, and
/// steers it with a PI servo so the estimate is smooth and tracks drift between samples.
///
/// The offset at local time t is offset_ + drift_ * (t - ref_time_), so callers can ask for it at the
/// exact stamp they are converting rather than at the last sample.
///
/// Not thread-safe: call it from one thread (the proxy client's executor).
class ClockServo {
   public:
    enum class State {
        kUnsynced,  ///< No sample accepted yet; offsetAt() returns 0
        kLocking,   ///< Tracking, but errors have not settled under lock_threshold_sec yet
        kLocked,    ///< lock_count consecutive samples within lock_threshold_sec
    };

    enum class SampleResult {
        kAccepted,     ///< Fed to the PI loop
        kStepped,      ///< Offset was reset to the measurement (first sample, or a confirmed step)
        kBadRtt,       ///< Negative or over max_rtt_sec round trip
        kRttOutlier,   ///< Round trip well above the recent minimum
        kStepPending,  ///< Large error held back until step_confirm_count confirms it
    };

    explicit ClockServo(const ClockServoConfig& config = {});

    /// Feeds one round trip, all in seconds: local time the request left, server time it arrived, local
    /// time the response arrived.
    SampleResult addSample(double client_send, double server_recv, double client_recv);

    /// Estimated (server - local) offset at local time local_sec
    double offsetAt(double local_sec) const;

    State state() const { return state_; }
    /// Drift estimate in seconds per second (server clock runs fast by this much relative to local)
    double drift() const { return drift_; }
    /// Offset error of the most recent sample that passed the round trip checks
    double lastError() const { return last_error_; }
    /// Round trip of the most recent sample
    double lastRtt() const { return last_rtt_; }
    /// Smallest round trip in the current window, or nullopt before any sample
    std::optional<double> minRtt() const;

    /// Drops all state, back to kUnsynced
    void reset();

   private:
    void step(double measured_offset, double local_time);

    ClockServoConfig config_;

    State state_{ State::kUnsynced };
    double offset_{ 0.0 };    ///< Offset at ref_time_
    double drift_{ 0.0 };     ///< d(offset)/d(local time)
    double ref_time_{ 0.0 };  ///< Local time offset_ applies at

    std::deque<double> rtts_;  ///< Recent round trips, newest at the back
    int step_votes_{ 0 };      ///< Consecutive samples beyond step_threshold_sec
    int lock_votes_{ 0 };      ///< Consecutive samples within lock_threshold_sec
    double last_error_{ 0.0 };
    double last_rtt_{ 0.0 };
};

const char* toString(ClockServo::State state);
const char* toString(ClockServo::SampleResult result);

}  // namespace proxy_client
