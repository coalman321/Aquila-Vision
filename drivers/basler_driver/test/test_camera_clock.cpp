#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <random>

#include "basler_driver/camera_clock.hpp"

using basler_driver::CameraClockModel;

namespace {

constexpr int64_t SECOND = 1'000'000'000;

// A camera whose counter started at `start_ticks` when the host clock read `start_host`, and runs
// `drift_ppm` fast with `ns_per_tick` nanoseconds per tick.
struct SimulatedCamera {
    int64_t start_host = 1'765'000'000LL * SECOND;  // a plausible ROS time
    int64_t start_ticks = 0;
    double drift_ppm = 0.0;
    double ns_per_tick = 1.0;

    int64_t ticksAt(int64_t host_ns) const {
        const double elapsed = static_cast<double>(host_ns - start_host) * (1.0 + drift_ppm * 1e-6);
        return start_ticks + static_cast<int64_t>(std::llround(elapsed / ns_per_tick));
    }

    // A latch at `host_ns`, whose round-trip midpoint is `error_ns` off.
    CameraClockModel::Sample latch(int64_t host_ns, int64_t error_ns = 0, int64_t round_trip_ns = 200'000) const {
        return { ticksAt(host_ns), host_ns + error_ns, round_trip_ns };
    }
};

int64_t mappingError(const CameraClockModel& model, const SimulatedCamera& camera, int64_t host_ns) {
    const std::optional<int64_t> mapped = model.toHost(camera.ticksAt(host_ns));
    EXPECT_TRUE(mapped.has_value());
    return mapped ? *mapped - host_ns : INT64_MAX;
}

TEST(CameraClockModel, MapsNothingBeforeTheFirstSample) {
    CameraClockModel model;
    EXPECT_FALSE(model.toHost(12345).has_value());
    EXPECT_EQ(model.status().samples, 0u);
}

TEST(CameraClockModel, OneSampleGivesTheOffsetAtTheNominalRate) {
    SimulatedCamera camera;
    camera.start_ticks = 42 * SECOND;  // powered up 42 s before
    CameraClockModel model;
    EXPECT_TRUE(model.addSample(camera.latch(camera.start_host)));

    EXPECT_EQ(mappingError(model, camera, camera.start_host), 0);
    // A frame 10 ms later, before the rate is known.
    EXPECT_LE(std::abs(mappingError(model, camera, camera.start_host + 10'000'000)), 1);
}

TEST(CameraClockModel, LearnsTheDriftOfTheCamerasCrystal) {
    SimulatedCamera camera;
    camera.drift_ppm = 50.0;
    CameraClockModel model;
    for (int i = 0; i < 30; ++i) {
        ASSERT_TRUE(model.addSample(camera.latch(camera.start_host + i * SECOND)));
    }
    EXPECT_NEAR(model.status().drift_ppm, 50.0, 0.01);
    // Frames between and after the readings: 50 ppm would be 50 us a second if it weren't measured.
    EXPECT_LE(std::abs(mappingError(model, camera, camera.start_host + 29 * SECOND + SECOND / 2)), 10);
    EXPECT_LE(std::abs(mappingError(model, camera, camera.start_host + 31 * SECOND)), 10);
}

TEST(CameraClockModel, AveragesOutLatchJitter) {
    SimulatedCamera camera;
    camera.drift_ppm = -30.0;
    CameraClockModel model;
    std::mt19937 rng(7);
    std::uniform_int_distribution<int64_t> jitter(-50'000, 50'000);  // +-50 us on every reading
    for (int i = 0; i < 30; ++i) {
        ASSERT_TRUE(model.addSample(camera.latch(camera.start_host + i * SECOND, jitter(rng))));
    }
    EXPECT_NEAR(model.status().drift_ppm, -30.0, 3.0);
    EXPECT_GT(model.status().rms_residual_ns, 10'000.0);
    EXPECT_LE(std::abs(mappingError(model, camera, camera.start_host + 29 * SECOND + SECOND / 2)), 30'000);
}

TEST(CameraClockModel, StartsOverWhenTheCameraRestarts) {
    SimulatedCamera camera;
    CameraClockModel model;
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(model.addSample(camera.latch(camera.start_host + i * SECOND)));
    }

    // Power-cycled: the counter is back near zero while the host clock carries on.
    SimulatedCamera restarted = camera;
    restarted.start_host = camera.start_host + 6 * SECOND;
    restarted.start_ticks = 0;
    EXPECT_FALSE(model.addSample(restarted.latch(restarted.start_host + SECOND)));
    EXPECT_EQ(model.status().resets, 1u);
    EXPECT_EQ(model.status().samples, 1u);
    EXPECT_LE(std::abs(mappingError(model, restarted, restarted.start_host + SECOND + 1'000'000)), 1);
}

TEST(CameraClockModel, StartsOverWhenTheHostClockSteps) {
    SimulatedCamera camera;
    CameraClockModel model;
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(model.addSample(camera.latch(camera.start_host + i * SECOND)));
    }
    // The host clock jumps 100 ms ahead (a step from NTP/PTP): the same counter now means a later time.
    SimulatedCamera stepped = camera;
    stepped.start_host += 100'000'000;
    EXPECT_FALSE(model.addSample(stepped.latch(stepped.start_host + 6 * SECOND)));
    EXPECT_LE(std::abs(mappingError(model, stepped, stepped.start_host + 6 * SECOND)), 1);
}

TEST(CameraClockModel, ToleratesReadingsWithinTheResidualLimit) {
    SimulatedCamera camera;
    CameraClockModel model;
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(model.addSample(camera.latch(camera.start_host + i * SECOND)));
    }
    // A reading 1 ms off (a slow latch) is noise, not a jump.
    EXPECT_TRUE(model.addSample(camera.latch(camera.start_host + 5 * SECOND, 1'000'000)));
    EXPECT_EQ(model.status().resets, 0u);
    EXPECT_EQ(model.status().samples, 6u);
}

TEST(CameraClockModel, KeepsOnlyTheLatestWindowAndFollowsAChangingDrift) {
    SimulatedCamera warm;
    warm.drift_ppm = 40.0;
    CameraClockModel model(30);
    int64_t host = warm.start_host;
    for (int i = 0; i < 40; ++i, host += SECOND) {
        ASSERT_TRUE(model.addSample(warm.latch(host)));
    }
    // The crystal warms up and its drift changes; the counter carries on from where it was.
    SimulatedCamera warmer;
    warmer.drift_ppm = 10.0;
    warmer.start_host = host;
    warmer.start_ticks = warm.ticksAt(host);
    for (int i = 0; i < 40; ++i, host += SECOND) {
        ASSERT_TRUE(model.addSample(warmer.latch(host)));
    }
    EXPECT_EQ(model.status().samples, 30u);
    EXPECT_NEAR(model.status().drift_ppm, 10.0, 0.01);
    EXPECT_LE(std::abs(mappingError(model, warmer, host)), 10);
}

TEST(CameraClockModel, MeasuresACounterThatIsNotInNanoseconds) {
    SimulatedCamera camera;
    camera.ns_per_tick = 8.0;  // a 125 MHz counter, while the model assumes 1 ns ticks
    CameraClockModel model;
    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(model.addSample(camera.latch(camera.start_host + i * SECOND))) << "sample " << i;
    }
    EXPECT_LE(std::abs(mappingError(model, camera, camera.start_host + 9 * SECOND + SECOND / 2)), 10);
}

}  // namespace
