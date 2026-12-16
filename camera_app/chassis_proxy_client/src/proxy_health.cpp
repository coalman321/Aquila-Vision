#include "chassis_proxy_client/proxy_health.hpp"

#include <cstdio>

namespace proxy_client {

namespace {
std::string format(const char* fmt, double a, double b = 0.0) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), fmt, a, b);
    return buf;
}
}  // namespace

void FailureLatch::fail(const std::string& desc) {
    ++failures_;
    last_desc_ = desc;
}

void FailureLatch::succeed() {
    failures_ = 0;
    last_desc_.clear();
}

std::string FailureLatch::desc() const {
    if (failures_ <= 1) {
        return last_desc_;
    }
    return last_desc_ + " (" + std::to_string(failures_) + " failures since the last success)";
}

namespace {
ProxyHealth::Check toCheck(const FailureLatch& latch) { return { !latch.failed(), latch.desc() }; }
}  // namespace

ProxyHealth::ProxyHealth(const ProxyHealthConfig& config, const rclcpp::Time& start) :
    config_(config),
    last_packet_(start),
    locked_(false, rclcpp::Duration::from_seconds(0.0), rclcpp::Duration::from_seconds(config.sync_unlock_settle_sec)),
    send_failing_(false, rclcpp::Duration::from_seconds(config.send_raise_settle_sec),
                  rclcpp::Duration::from_seconds(config.send_clear_settle_sec)) {}

void ProxyHealth::sendResult(const rclcpp::Time& now, bool ok, const std::string& error) {
    if (!ok) {
        ++send_failures_;
        send_error_ = error;
    }
    send_failing_.update(!ok, now);
    // Once clear with no failure pending, forget earlier blips so the next fault counts from zero
    if (!send_failing_.value() && !send_failing_.pending()) {
        send_failures_ = 0;
    }
}

void ProxyHealth::packetReceived(const rclcpp::Time& now) {
    last_packet_ = now;
    any_packet_ = true;
    version_mismatches_ = 0;
}

void ProxyHealth::versionMismatch(const rclcpp::Time& now) {
    last_version_mismatch_ = now;
    ++version_mismatches_;
}

void ProxyHealth::syncSampleAccepted(const rclcpp::Time& now) { last_sync_sample_ = now; }

ProxyHealth::Status ProxyHealth::evaluate(const rclcpp::Time& now, bool socket_open, const ClockServo& servo) {
    Check send{ true, "" };
    if (send_failing_.value()) {
        send = { false, send_error_ + " (" + std::to_string(send_failures_) + " failed sends)" };
    }
    return { evaluateLink(now, socket_open), evaluateSync(now, servo), send, toCheck(transform_), toCheck(snapshot_) };
}

ProxyHealth::Check ProxyHealth::evaluateLink(const rclcpp::Time& now, bool socket_open) const {
    if (!socket_open) {
        return { false, "Proxy UDP socket is not open" };
    }

    const double silent_sec = (now - last_packet_).seconds();
    if (silent_sec <= config_.link_timeout_sec) {
        return { true, "" };
    }

    std::string desc = any_packet_ ? format("No messages from the robot controller for %.1f s", silent_sec)
                                   : format("No messages from the robot controller since startup (%.1f s)", silent_sec);
    // Packets that arrive but are dropped are the likely cause, and the fix is different
    if (last_version_mismatch_ && (now - *last_version_mismatch_).seconds() <= config_.link_timeout_sec) {
        desc += format("; %.0f packets dropped for a protocol_version mismatch (robot built against another MW-Lib?)",
                       version_mismatches_);
    }
    return { false, desc };
}

ProxyHealth::Check ProxyHealth::evaluateSync(const rclcpp::Time& now, const ClockServo& servo) {
    const ClockServo::State state = servo.state();
    locked_.update(state == ClockServo::State::LOCKED, now);

    if (state == ClockServo::State::UNSYNCED || !last_sync_sample_) {
        return { false, "No clock sync sample accepted from the robot controller yet" };
    }

    const double age_sec = (now - *last_sync_sample_).seconds();
    if (age_sec > config_.sync_max_sample_age_sec) {
        return { false, format("Last clock sync sample accepted %.1f s ago", age_sec) };
    }

    if (!locked_.value()) {
        return { false, format("Clock sync not locked to the robot controller (last error %.3f ms, drift %.1f ppm)",
                               servo.lastError() * 1e3, servo.drift() * 1e6) };
    }

    return { true, "" };
}

}  // namespace proxy_client
