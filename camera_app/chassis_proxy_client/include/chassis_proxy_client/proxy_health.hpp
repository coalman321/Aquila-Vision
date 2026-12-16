#pragma once

#include <basin/node_core/debouncer.hpp>
#include <optional>
#include <rclcpp/time.hpp>
#include <string>

#include "chassis_proxy_client/clock_servo.hpp"

namespace proxy_client {

struct ProxyHealthConfig {
    /// The robot link is lost once no valid envelope has arrived for this long. The roboRIO's only
    /// regular traffic is timesync responses, so keep this a few times sync.period_sec.
    double link_timeout_sec{ 3.0 };
    /// Not in sync once the newest accepted timesync sample is older than this
    double sync_max_sample_age_sec{ 3.0 };
    /// How long the servo must stay out of lock before that counts as out of sync, so one noisy sample
    /// that briefly knocks it to LOCKING does not raise a fault
    double sync_unlock_settle_sec{ 3.0 };
    /// Sends must keep failing for this long before send_failed is raised, so one dropped send does not
    double send_raise_settle_sec{ 0.5 };
    /// Sends must keep succeeding for this long before send_failed clears, so one good send does not
    double send_clear_settle_sec{ 1.0 };
};

/// Holds a failure from the first time it happens until the next success. For operations that run
/// irregularly (tag solutions, snapshot requests), where clearing on a timer would hide a fault that
/// is still there. Frequent operations (sends) are debounced instead, see ProxyHealth::sendResult.
class FailureLatch {
   public:
    /// Records a failure; desc says what went wrong this time
    void fail(const std::string& desc);
    /// Clears the latch
    void succeed();

    bool failed() const { return failures_ > 0; }
    /// Failures since the last success
    int failures() const { return failures_; }
    /// Description of the latest failure, with the count when there were several
    std::string desc() const;

   private:
    int failures_{ 0 };
    std::string last_desc_;
};

/// Decides from what the proxy client has seen whether the link to the roboRIO is up and whether the
/// clock is in sync with it. The node raises a fault for each check that fails.
///
/// Times come from the caller (the node's clock), so it has no node dependency and is testable.
class ProxyHealth {
   public:
    struct Check {
        bool ok{ false };
        std::string desc;  ///< Why it failed, for the fault report; empty when ok
    };

    struct Status {
        Check link;
        Check sync;
        Check send;       ///< Sends to the roboRIO
        Check transform;  ///< Camera to robot base TF lookup for tag solutions
        Check snapshot;   ///< Auto-snapshot requests to the logging service
    };

    ProxyHealth(const ProxyHealthConfig& config, const rclcpp::Time& start);

    /// A valid envelope (any payload, handled or not) arrived from the roboRIO
    void packetReceived(const rclcpp::Time& now);

    /// An envelope arrived but was dropped for a protocol_version mismatch
    void versionMismatch(const rclcpp::Time& now);

    /// The clock servo accepted (or stepped to) a timesync sample
    void syncSampleAccepted(const rclcpp::Time& now);

    /// Outcome of sending a message to the roboRIO; error says why when it failed. Debounced both ways:
    /// see send_raise_settle_sec and send_clear_settle_sec.
    void sendResult(const rclcpp::Time& now, bool ok, const std::string& error = "");
    /// Outcome of the camera to robot base TF lookup for a tag solution
    FailureLatch& transform() { return transform_; }
    /// Outcome of an auto-snapshot request to the logging service
    FailureLatch& snapshot() { return snapshot_; }

    /// Evaluates every check. Call it every tick: it also advances the unlock debounce.
    Status evaluate(const rclcpp::Time& now, bool socket_open, const ClockServo& servo);

   private:
    Check evaluateLink(const rclcpp::Time& now, bool socket_open) const;
    Check evaluateSync(const rclcpp::Time& now, const ClockServo& servo);

    ProxyHealthConfig config_;

    rclcpp::Time last_packet_;  ///< Last valid envelope, or start if none yet
    bool any_packet_{ false };
    std::optional<rclcpp::Time> last_version_mismatch_;
    int version_mismatches_{ 0 };  ///< Mismatched envelopes since the last valid one

    std::optional<rclcpp::Time> last_sync_sample_;
    basin::node_core::Debouncer<bool> locked_;  ///< Servo LOCKED, debounced on the falling edge

    basin::node_core::Debouncer<bool> send_failing_;  ///< Sends failing, debounced both ways
    int send_failures_{ 0 };                           ///< Failed sends since the fault was last clear
    std::string send_error_;                           ///< Latest send error
    FailureLatch transform_;
    FailureLatch snapshot_;
};

}  // namespace proxy_client
