#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

namespace basler_driver {

// Maps a camera's free-running timestamp counter onto a host clock (ROS time), from paired readings of
// the two taken a few times a minute.
//
// USB3 cameras can't sync their clock with PTP, and their counter starts at zero when they power up, so a
// frame's timestamp is only useful once it is translated. Each reading pairs a latched counter value with
// the host time halfway through the latch round trip; a least-squares line through the latest readings
// gives the offset between the clocks and the rate the camera's crystal drifts at (tens of ppm).
//
// Pure arithmetic, so it is tested on its own; BaslerCamera takes the readings.
class CameraClockModel {
   public:
    struct Sample {
        int64_t camera_ticks;
        // Host time at the middle of the latch round trip, in ns.
        int64_t host_ns;
        // The round trip, in ns: the host time is uncertain by half of it.
        int64_t round_trip_ns;
    };

    struct Status {
        std::size_t samples = 0;
        // How much faster the camera's clock runs than the host's, in parts per million, taking the counter
        // to tick at the nominal period (0 until two samples are in).
        double drift_ppm = 0.0;
        // Root mean square of the samples' distance from the fitted line, in ns.
        double rms_residual_ns = 0.0;
        int64_t last_round_trip_ns = 0;
        // Times a sample disagreed with the line and the model started over.
        std::size_t resets = 0;
    };

    // `window`: how many of the latest samples the line is fitted through. `nominal_ns_per_tick`: the
    // counter's assumed period until two samples measure it (Basler USB cameras count nanoseconds).
    // `max_residual_ns`: a sample further than this from the line means one of the clocks jumped (the
    // camera restarted, or the host clock was stepped), and the model restarts from that sample.
    explicit CameraClockModel(std::size_t window = 30, double nominal_ns_per_tick = 1.0,
                              int64_t max_residual_ns = 5'000'000);

    // Adds a reading. Returns false when it was too far from the line and the model restarted from it.
    bool addSample(const Sample& sample);

    // Host time of a camera timestamp, or nullopt before the first sample.
    std::optional<int64_t> toHost(int64_t camera_ticks) const;

    void reset();
    Status status() const;

   private:
    void refit();
    // Host time of a camera timestamp minus the reference sample's host time, on the fitted line.
    double sinceReference(int64_t camera_ticks) const;
    // How far a sample's host time is from the line, in ns.
    double residual(const Sample& sample) const;

    std::size_t window_;
    double nominal_ns_per_tick_;
    int64_t max_residual_ns_;

    std::deque<Sample> samples_;
    // The line is host = ref_host + offset + (nominal + slope_correction) * (ticks - ref_ticks), with the
    // latest sample as the reference so the differences stay small enough for a double.
    int64_t ref_ticks_ = 0;
    int64_t ref_host_ = 0;
    double offset_ns_ = 0.0;
    double slope_correction_ = 0.0;
    double rms_residual_ns_ = 0.0;
    std::size_t resets_ = 0;
};

}  // namespace basler_driver
