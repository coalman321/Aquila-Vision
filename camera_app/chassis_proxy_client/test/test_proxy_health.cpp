#include "chassis_proxy_client/proxy_health.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

namespace proxy_client {
namespace {

rclcpp::Time at(double sec) { return rclcpp::Time(static_cast<int64_t>(sec * 1e9), RCL_ROS_TIME); }

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

/// Feeds the servo clean samples until it locks, returns the local time after the last one
double lockServo(ClockServo& servo, double t) {
    for (int i = 0; i < 6; ++i, t += 0.5) {
        servo.addSample(t, t + 0.0005 + 10.0, t + 0.001);
    }
    return t;
}

/// One sample 2 ms off: past the lock threshold, short of a step, so the servo drops to LOCKING
void knockOutOfLock(ClockServo& servo, double t) { servo.addSample(t, t + 0.0005 + 10.002, t + 0.001); }

/// A sample that lands exactly on the servo's prediction, so it counts toward lock
void agreeWithServo(ClockServo& servo, double t) {
    const double mid = t + 0.0005;
    servo.addSample(t, mid + servo.offsetAt(mid), t + 0.001);
}

class ProxyHealthTest : public ::testing::Test {
   protected:
    ProxyHealthConfig config_{};  // link 3 s, sample age 3 s, unlock settle 3 s
    ProxyHealth health_{ config_, at(100.0) };
    ClockServo servo_;

    ProxyHealth::Status eval(double sec, bool socket_open = true) { return health_.evaluate(at(sec), socket_open, servo_); }

    /// Locks the servo and lets the health check see it, ending at t = 104
    void lockAndSettle() {
        lockServo(servo_, 100.0);
        health_.packetReceived(at(103.0));
        health_.syncSampleAccepted(at(103.0));
        eval(103.0);
        ASSERT_TRUE(eval(103.1).sync.ok);
    }
};

TEST_F(ProxyHealthTest, LinkHasGraceAfterStartupThenFails) {
    EXPECT_TRUE(eval(102.9).link.ok);

    const ProxyHealth::Check link = eval(103.5).link;
    EXPECT_FALSE(link.ok);
    EXPECT_TRUE(contains(link.desc, "since startup")) << link.desc;
}

TEST_F(ProxyHealthTest, PacketsKeepTheLinkUp) {
    health_.packetReceived(at(103.0));
    EXPECT_TRUE(eval(105.9).link.ok);

    const ProxyHealth::Check link = eval(106.5).link;
    EXPECT_FALSE(link.ok);
    EXPECT_TRUE(contains(link.desc, "for 3.5 s")) << link.desc;

    health_.packetReceived(at(106.6));
    EXPECT_TRUE(eval(106.7).link.ok);
}

TEST_F(ProxyHealthTest, ClosedSocketFailsTheLinkImmediately) {
    health_.packetReceived(at(100.5));

    const ProxyHealth::Check link = eval(101.0, false).link;
    EXPECT_FALSE(link.ok);
    EXPECT_TRUE(contains(link.desc, "socket")) << link.desc;
}

TEST_F(ProxyHealthTest, LinkFaultNamesRecentVersionMismatches) {
    health_.versionMismatch(at(103.0));
    health_.versionMismatch(at(103.2));

    const ProxyHealth::Check link = eval(104.0).link;
    EXPECT_FALSE(link.ok);
    EXPECT_TRUE(contains(link.desc, "2 packets dropped for a protocol_version mismatch")) << link.desc;
}

TEST_F(ProxyHealthTest, NotSyncedBeforeAnySample) {
    const ProxyHealth::Check sync = eval(100.1).sync;
    EXPECT_FALSE(sync.ok);
    EXPECT_TRUE(contains(sync.desc, "yet")) << sync.desc;
}

TEST_F(ProxyHealthTest, NotSyncedWhileLocking) {
    servo_.addSample(100.0, 110.0005, 100.001);  // first sample steps, servo is LOCKING
    health_.syncSampleAccepted(at(100.0));
    eval(100.1);

    const ProxyHealth::Check sync = eval(100.2).sync;
    EXPECT_FALSE(sync.ok);
    EXPECT_TRUE(contains(sync.desc, "not locked")) << sync.desc;
}

TEST_F(ProxyHealthTest, SyncedOnceLocked) { lockAndSettle(); }

TEST_F(ProxyHealthTest, BriefLossOfLockIsNotAFault) {
    lockAndSettle();

    knockOutOfLock(servo_, 103.5);
    health_.syncSampleAccepted(at(103.5));
    ASSERT_NE(servo_.state(), ClockServo::State::LOCKED);
    EXPECT_TRUE(eval(103.6).sync.ok);

    // Relocks within the settle window
    double t = 104.0;
    for (; servo_.state() != ClockServo::State::LOCKED && t < 106.0; t += 0.5) {
        EXPECT_TRUE(eval(t).sync.ok);
        agreeWithServo(servo_, t);
        health_.syncSampleAccepted(at(t));
    }
    ASSERT_EQ(servo_.state(), ClockServo::State::LOCKED);
    EXPECT_TRUE(eval(t).sync.ok);
}

TEST_F(ProxyHealthTest, SustainedLossOfLockIsAFault) {
    lockAndSettle();

    knockOutOfLock(servo_, 103.5);
    eval(103.6);
    health_.syncSampleAccepted(at(106.0));  // samples still arriving, just not locking

    const ProxyHealth::Check sync = eval(106.7).sync;
    EXPECT_FALSE(sync.ok);
    EXPECT_TRUE(contains(sync.desc, "not locked")) << sync.desc;
}

TEST_F(ProxyHealthTest, StaleSamplesAreAFault) {
    lockAndSettle();

    EXPECT_TRUE(eval(105.9).sync.ok);
    const ProxyHealth::Check sync = eval(106.5).sync;
    EXPECT_FALSE(sync.ok);
    EXPECT_TRUE(contains(sync.desc, "3.5 s ago")) << sync.desc;
}

TEST(FailureLatch, StartsClear) {
    FailureLatch latch;
    EXPECT_FALSE(latch.failed());
    EXPECT_EQ(latch.desc(), "");
}

TEST(FailureLatch, HoldsUntilSuccessAndCounts) {
    FailureLatch latch;
    latch.fail("first");
    EXPECT_TRUE(latch.failed());
    EXPECT_EQ(latch.desc(), "first");

    latch.fail("second");
    EXPECT_EQ(latch.failures(), 2);
    EXPECT_EQ(latch.desc(), "second (2 failures since the last success)");

    latch.succeed();
    EXPECT_FALSE(latch.failed());
    EXPECT_EQ(latch.desc(), "");
}

TEST_F(ProxyHealthTest, LatchedChecksReportUntilSuccessRegardlessOfTime) {
    EXPECT_TRUE(eval(100.1).transform.ok);
    EXPECT_TRUE(eval(100.1).snapshot.ok);

    health_.transform().fail("No transform from base_frame to cam0");
    health_.snapshot().fail("Logging service rejected snapshot autosnap_x");

    // Still failing long after: these only clear on a success
    const ProxyHealth::Status status = eval(500.0);
    EXPECT_FALSE(status.transform.ok);
    EXPECT_FALSE(status.snapshot.ok);

    health_.transform().succeed();
    health_.snapshot().succeed();
    const ProxyHealth::Status cleared = eval(500.1);
    EXPECT_TRUE(cleared.transform.ok);
    EXPECT_TRUE(cleared.snapshot.ok);
}

/// Reports a send every 0.1 s from start to before end, all with the same result
void sends(ProxyHealth& health, double start, double end, bool ok) {
    for (double t = start; t < end - 1e-9; t += 0.1) {
        health.sendResult(at(t), ok, ok ? "" : "Failed to send to the robot controller: Network is unreachable");
    }
}

TEST_F(ProxyHealthTest, OneFailedSendDoesNotRaise) {
    sends(health_, 100.0, 101.0, true);
    health_.sendResult(at(101.0), false, "Failed to send to the robot controller: Network is unreachable");
    sends(health_, 101.1, 103.0, true);

    EXPECT_TRUE(eval(103.0).send.ok);
}

TEST_F(ProxyHealthTest, SustainedSendFailuresRaise) {
    sends(health_, 100.0, 100.5, false);
    EXPECT_TRUE(eval(100.45).send.ok);  // not failing for the settle time yet

    sends(health_, 100.5, 100.7, false);
    const ProxyHealth::Check send = eval(100.7).send;
    EXPECT_FALSE(send.ok);
    EXPECT_TRUE(contains(send.desc, "unreachable")) << send.desc;
    EXPECT_TRUE(contains(send.desc, "7 failed sends")) << send.desc;
}

TEST_F(ProxyHealthTest, IntermittentSuccessRestartsTheRaise) {
    sends(health_, 100.0, 100.4, false);
    health_.sendResult(at(100.4), true);
    sends(health_, 100.5, 100.9, false);

    EXPECT_TRUE(eval(100.9).send.ok);
}

TEST_F(ProxyHealthTest, OneGoodSendDoesNotClear) {
    sends(health_, 100.0, 101.0, false);
    ASSERT_FALSE(eval(101.0).send.ok);

    health_.sendResult(at(101.0), true);
    sends(health_, 101.1, 102.0, false);
    EXPECT_FALSE(eval(102.0).send.ok);
}

TEST_F(ProxyHealthTest, SustainedGoodSendsClear) {
    sends(health_, 100.0, 101.0, false);
    ASSERT_FALSE(eval(101.0).send.ok);

    sends(health_, 101.0, 101.9, true);
    EXPECT_FALSE(eval(101.9).send.ok);  // not succeeding for the settle time yet

    sends(health_, 101.9, 102.2, true);
    EXPECT_TRUE(eval(102.2).send.ok);

    // The next fault counts its failures from zero
    sends(health_, 102.2, 102.9, false);
    const ProxyHealth::Check send = eval(102.9).send;
    EXPECT_FALSE(send.ok);
    EXPECT_TRUE(contains(send.desc, "(7 failed sends)")) << send.desc;
}

}  // namespace
}  // namespace proxy_client
