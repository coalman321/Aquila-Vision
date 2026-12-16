#include "chassis_proxy_client/clock_servo.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <random>

namespace proxy_client {
namespace {

using SampleResult = ClockServo::SampleResult;
using State = ClockServo::State;

/// A server clock that runs at (1 + drift) of the local clock from offset0 at local time t0, reached
/// over a link with a fixed base latency per leg and uniform jitter on each leg.
class SimulatedLink {
   public:
    SimulatedLink(double offset0, double drift, double t0 = 1000.0) : offset0_(offset0), drift_(drift), t0_(t0) {}

    double trueOffset(double local) const { return offset0_ + step_ + drift_ * (local - t0_); }

    void stepServer(double amount) { step_ += amount; }

    /// Sends one request at local time `send` and feeds the round trip to the servo
    SampleResult exchange(ClockServo& servo, double send, double out_latency, double back_latency) {
        const double arrive = send + out_latency;
        const double server_recv = arrive + trueOffset(arrive);
        return servo.addSample(send, server_recv, arrive + back_latency);
    }

    /// As exchange(), with base latency plus jitter on each leg
    SampleResult jittered(ClockServo& servo, double send, double base = 0.0005, double jitter = 20e-6) {
        std::uniform_real_distribution<double> dist(-jitter, jitter);
        return exchange(servo, send, base + dist(rng_), base + dist(rng_));
    }

   private:
    double offset0_;
    double drift_;
    double t0_;
    double step_{ 0.0 };
    std::mt19937 rng_{ 4143 };
};

/// Runs `count` jittered exchanges `period` apart starting at `start`, returns the time after the last
double run(ClockServo& servo, SimulatedLink& link, double start, int count, double period = 1.0) {
    double t = start;
    for (int i = 0; i < count; ++i) {
        link.jittered(servo, t);
        t += period;
    }
    return t;
}

TEST(ClockServo, ReportsZeroOffsetUntilFirstSample) {
    ClockServo servo;
    EXPECT_EQ(servo.state(), State::kUnsynced);
    EXPECT_DOUBLE_EQ(servo.offsetAt(1234.0), 0.0);
}

TEST(ClockServo, FirstSampleStepsToTheMeasurement) {
    ClockServo servo;
    SimulatedLink link(3.25, 0.0);

    EXPECT_EQ(link.exchange(servo, 1000.0, 0.001, 0.001), SampleResult::kStepped);
    EXPECT_EQ(servo.state(), State::kLocking);
    EXPECT_NEAR(servo.offsetAt(1000.001), 3.25, 1e-9);
}

TEST(ClockServo, ConvergesAndTracksDrift) {
    ClockServo servo;
    SimulatedLink link(-2.5, 100e-6);

    const double t = run(servo, link, 1000.0, 200);

    EXPECT_EQ(servo.state(), State::kLocked);
    EXPECT_NEAR(servo.drift(), 100e-6, 10e-6);
    // Between samples the drift term keeps the estimate on track
    EXPECT_NEAR(servo.offsetAt(t), link.trueOffset(t), 100e-6);
    EXPECT_NEAR(servo.offsetAt(t + 0.5), link.trueOffset(t + 0.5), 100e-6);
}

TEST(ClockServo, WorksAtEpochScaleTimes) {
    ClockServo servo;
    SimulatedLink link(-1.7e9 + 12.0, 50e-6, 1.8e9);

    const double t = run(servo, link, 1.8e9, 200);

    EXPECT_EQ(servo.state(), State::kLocked);
    EXPECT_NEAR(servo.offsetAt(t), link.trueOffset(t), 100e-6);
}

TEST(ClockServo, SmoothsMeasurementNoise) {
    ClockServo servo;
    SimulatedLink link(0.75, 0.0);
    double t = run(servo, link, 1000.0, 100);

    // A sample with a 0.4 ms asymmetry shifts the estimate by only part of it
    const double before = servo.offsetAt(t);
    EXPECT_EQ(link.exchange(servo, t, 0.0007, 0.0003), SampleResult::kAccepted);
    const double moved = servo.offsetAt(t) - before;
    EXPECT_GT(std::abs(moved), 0.0);
    EXPECT_LT(std::abs(moved), 0.0002);
}

TEST(ClockServo, RejectsImpossibleAndSlowRoundTrips) {
    ClockServo servo;
    SimulatedLink link(1.0, 0.0);
    const double t = run(servo, link, 1000.0, 20);
    const double before = servo.offsetAt(t);

    EXPECT_EQ(servo.addSample(t, t + 1.0, t - 0.001), SampleResult::kBadRtt);
    EXPECT_EQ(link.exchange(servo, t, 0.030, 0.030), SampleResult::kBadRtt);
    EXPECT_DOUBLE_EQ(servo.offsetAt(t), before);
}

TEST(ClockServo, RejectsQueuedRoundTrip) {
    ClockServo servo;
    SimulatedLink link(1.0, 0.0);
    const double t = run(servo, link, 1000.0, 20);
    const double before = servo.offsetAt(t);

    // 10 ms of queueing on the way back: within max_rtt but far above the recent floor
    EXPECT_EQ(link.exchange(servo, t, 0.0005, 0.0105), SampleResult::kRttOutlier);
    EXPECT_DOUBLE_EQ(servo.offsetAt(t), before);
}

TEST(ClockServo, AdaptsWhenTheLinkStaysSlower) {
    ClockServoConfig config;
    config.rtt_window = 8;
    ClockServo servo(config);
    SimulatedLink link(1.0, 0.0);
    double t = run(servo, link, 1000.0, 20);

    // The link settles at 5 ms per leg. Samples are dropped until the fast round trips leave the window.
    int accepted = 0;
    for (int i = 0; i < 20; ++i, t += 1.0) {
        if (link.jittered(servo, t, 0.005) == SampleResult::kAccepted) {
            ++accepted;
        }
    }
    EXPECT_GT(accepted, 10);
    EXPECT_NEAR(servo.offsetAt(t), link.trueOffset(t), 100e-6);
}

TEST(ClockServo, HoldsBackASingleLargeError) {
    ClockServo servo;
    SimulatedLink link(1.0, 0.0);
    double t = run(servo, link, 1000.0, 50);
    const double before = servo.offsetAt(t);

    // A bogus server stamp 0.5 s off with a normal round trip
    EXPECT_EQ(servo.addSample(t, t + 0.0005 + link.trueOffset(t) + 0.5, t + 0.001), SampleResult::kStepPending);
    EXPECT_DOUBLE_EQ(servo.offsetAt(t), before);
    t += 1.0;

    // Normal samples after it are accepted and the vote resets, so no step ever happens
    for (int i = 0; i < 5; ++i, t += 1.0) {
        EXPECT_EQ(link.jittered(servo, t), SampleResult::kAccepted);
    }
    EXPECT_NEAR(servo.offsetAt(t), link.trueOffset(t), 100e-6);
}

TEST(ClockServo, StepsOnceAServerClockJumpIsConfirmed) {
    ClockServo servo;
    SimulatedLink link(1.0, 20e-6);
    double t = run(servo, link, 1000.0, 50);
    const double drift_before = servo.drift();

    link.stepServer(2.0);
    EXPECT_EQ(link.jittered(servo, t), SampleResult::kStepPending);
    t += 1.0;
    EXPECT_EQ(link.jittered(servo, t), SampleResult::kStepPending);
    t += 1.0;
    EXPECT_EQ(link.jittered(servo, t), SampleResult::kStepped);
    EXPECT_EQ(servo.state(), State::kLocking);
    EXPECT_DOUBLE_EQ(servo.drift(), drift_before);
    EXPECT_NEAR(servo.offsetAt(t), link.trueOffset(t), 100e-6);

    t = run(servo, link, t + 1.0, 20);
    EXPECT_EQ(servo.state(), State::kLocked);
}

TEST(ClockServo, ClampsDrift) {
    ClockServoConfig config;
    config.max_drift = 200e-6;
    ClockServo servo(config);
    SimulatedLink link(0.0, 1000e-6);

    run(servo, link, 1000.0, 100);
    EXPECT_LE(std::abs(servo.drift()), 200e-6);
}

TEST(ClockServo, ResetReturnsToUnsynced) {
    ClockServo servo;
    SimulatedLink link(5.0, 0.0);
    run(servo, link, 1000.0, 10);

    servo.reset();
    EXPECT_EQ(servo.state(), State::kUnsynced);
    EXPECT_DOUBLE_EQ(servo.offsetAt(1100.0), 0.0);
    EXPECT_FALSE(servo.minRtt().has_value());
}

}  // namespace
}  // namespace proxy_client
