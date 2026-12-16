#include "chassis_proxy_client/proxy_client.hpp"

#include <tf2/LinearMath/Matrix3x3.hpp>
#include <tf2/LinearMath/Transform.hpp>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <tf2_geometry_msgs/tf2_geometry_msgs.hpp>

#include "chassis_proxy_client/time_util.hpp"

using namespace std::placeholders;
using namespace std::chrono_literals;

namespace proxy_client {

namespace {
constexpr const char* FAULT_SYSTEM = "chassis_proxy_client";
constexpr const char* FAULT_ROBOT_LINK_LOST = "robot_link_lost";
constexpr const char* FAULT_TIMESYNC_NOT_SYNCED = "timesync_not_synced";
constexpr const char* FAULT_SEND_FAILED = "send_failed";
constexpr const char* FAULT_CAMERA_TRANSFORM_MISSING = "camera_transform_missing";
constexpr const char* FAULT_SNAPSHOT_REQUEST_FAILED = "snapshot_request_failed";
constexpr std::chrono::duration<double> FAULT_TOV{ 1.0 };
/// How often to retry opening the UDP socket after it failed
constexpr double RECONNECT_PERIOD_SEC = 1.0;
}  // namespace

ProxyClientNode::ProxyClientNode() : basin::node_core::NodeCore("proxy_client") {
    params_ = std::make_unique<ProxyClientNodeParams>(this);

    // Always force an Unknown ID to the end of the class list
    params_->class_names.push_back("Unknown");

    // Initialize TF2 buffer and listener
    tf_buffer_ = std::make_unique<tf2_ros::Buffer>(get_clock());
    tf_listener_ = std::make_shared<tf2_ros::TransformListener>(*tf_buffer_);

    detections_sub_ = create_subscription<vision_msgs::msg::Detection2DArray>(
        params_->detections_topic, rclcpp::SensorDataQoS(), std::bind(&ProxyClientNode::detectionsCb, this, _1));
    cam_info_sub_ = create_subscription<sensor_msgs::msg::CameraInfo>(
        params_->camera_info_topic, rclcpp::SystemDefaultsQoS(), std::bind(&ProxyClientNode::camInfoCb, this, _1));

    tag_solution_sub_ = create_subscription<localization_msgs::msg::TagSolution>(
        params_->tag_solution_topic, rclcpp::SystemDefaultsQoS(), std::bind(&ProxyClientNode::tagSolutionCb, this, _1));

    log_metadata_pub_ = create_publisher<logging_msgs::msg::LogMetadata>("/log/metadata", rclcpp::SystemDefaultsQoS());

    tag_pose_pub_ = create_publisher<geometry_msgs::msg::PoseStamped>("/vision/tag_pose", rclcpp::SystemDefaultsQoS());

    snapshot_client_ = create_client<logging_msgs::srv::SnapshotRequest>("/log/snapshot_request");

    clock_servo_ = std::make_unique<ClockServo>(params_->servo);
    last_servo_state_ = clock_servo_->state();

    health_ = std::make_unique<ProxyHealth>(params_->health, get_clock()->now());

    tryConnectUdpServer();

    // initialize times. The first sync request goes out after sync.fast_period_sec.
    last_sync_time_ = get_clock()->now();

    RCLCPP_INFO(get_logger(), "Proxy client startup complete");
}

void ProxyClientNode::onTick() {
    // Called periodically by the base class tick timer
    const rclcpp::Time now = get_clock()->now();

    // A failed (re)bind leaves no socket; keep retrying, the link fault reports it meanwhile
    if (!udp_server_ && (now - last_connect_attempt_).seconds() >= RECONNECT_PERIOD_SEC) {
        tryConnectUdpServer();
    }

    try {
        switch (udp_server_ ? udp_server_->processPackets() : UdpServer::ReceiveResult::NO_PACKET) {
            case UdpServer::ReceiveResult::DISPATCHED:
                health_->packetReceived(now);
                break;
            case UdpServer::ReceiveResult::UNHANDLED:
                // Still proof the robot controller is talking to us
                health_->packetReceived(now);
                RCLCPP_DEBUG(get_logger(), "Ignored a proxy packet with no registered handler");
                break;
            case UdpServer::ReceiveResult::MALFORMED:
                RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000,
                                     "Dropped a proxy packet that is not a valid Envelope");
                break;
            case UdpServer::ReceiveResult::VERSION_MISMATCH:
                health_->versionMismatch(now);
                RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000,
                                     "Dropped a proxy packet with an unsupported protocol_version (expected %d); "
                                     "is the robot running the same MW-Lib release this build pins?",
                                     v1::PROTOCOL_VERSION_CURRENT);
                break;
            case UdpServer::ReceiveResult::NO_PACKET:
                break;
        }
    } catch (const std::runtime_error& e) {
        RCLCPP_WARN_STREAM(get_logger(), "Failed to handle proxy packet with error: " << e.what());

        // try to recover by reconnecting the server
        tryConnectUdpServer();
    }

    // Periodically send clock sync requests to keep the servo fed. Poll faster until it locks.
    const double sync_period = clock_servo_->state() == ClockServo::State::LOCKED ? params_->sync_period_sec
                                                                                    : params_->sync_fast_period_sec;
    if (udp_server_ && (now - last_sync_time_).seconds() >= sync_period) {
        sendSyncRequest();
        last_sync_time_ = now;
    }

    checkSnapshotResponse(now);

    reportHealth(now);
}

void ProxyClientNode::tagSolutionCb(localization_msgs::msg::TagSolution::ConstSharedPtr msg) {
    RCLCPP_DEBUG_STREAM(get_logger(), "Received Tag Solution with " << msg->detected_tags.size() << " detections");

    // msg->pose is the camera pose in the field frame
    // We need to transform it to get the base pose in the field frame

    // Convert poses to tf2::Transform for proper transform math
    tf2::Transform camera_pose_in_field;
    tf2::fromMsg(msg->pose, camera_pose_in_field);

    // Look up the transform from base to camera (static transform describing camera mounting)
    tf2::Transform camera_to_base_tf;

    try {
        geometry_msgs::msg::TransformStamped cam_to_base;
        cam_to_base = tf_buffer_->lookupTransform(msg->header.frame_id, params_->robot_base_frame, rclcpp::Time(0),
                                                  rclcpp::Duration(10ms));
        tf2::fromMsg(cam_to_base.transform, camera_to_base_tf);
        health_->transform().succeed();
    } catch (const tf2::TransformException& e) {
        const std::string desc = "No transform from " + params_->robot_base_frame + " to " + msg->header.frame_id +
                                 "; dropping tag solutions: " + e.what();
        health_->transform().fail(desc);
        RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000, "%s", desc.c_str());
        return;
    }
    // Calculate base pose in field: base_in_field = camera_in_field * camera_in_base
    tf2::Transform base_pose_in_field = camera_pose_in_field * camera_to_base_tf;

    // Convert back to geometry_msgs
    geometry_msgs::msg::Pose base_pose;
    tf2::toMsg(base_pose_in_field, base_pose);

    // Publish the base pose as a PoseStamped message
    geometry_msgs::msg::PoseStamped pose_msg;
    pose_msg.header.stamp = msg->header.stamp;
    pose_msg.header.frame_id = params_->field_frame;
    pose_msg.pose = base_pose;
    tag_pose_pub_->publish(pose_msg);

    // now send it to the server
    v1::Envelope envelope;
    v1::TagSolution* proxy_msg = envelope.mutable_tag_solution();
    *proxy_msg->mutable_stamp() = toServerTime(msg->header.stamp);
    proxy_msg->set_camera_serial(msg->header.frame_id);
    proxy_msg->mutable_tag_ids()->Add(msg->detected_tags.begin(), msg->detected_tags.end());

    double roll, pitch, yaw;
    tf2::Matrix3x3(base_pose_in_field.getRotation()).getRPY(roll, pitch, yaw);
    v1::Pose2d* robot_pose = proxy_msg->mutable_robot_pose();
    robot_pose->set_x_m(base_pose.position.x);
    robot_pose->set_y_m(base_pose.position.y);
    robot_pose->set_theta_rad(yaw);

    sendToRobot(envelope);
}

void ProxyClientNode::matchInfoCb(const v1::MatchInfo& msg) {
    RCLCPP_INFO_STREAM(get_logger(), "Received Match Info for event: " << msg.event_name());

    YAML::Emitter emitter;
    emitter << YAML::BeginMap;
    emitter << YAML::Key << "event_name" << YAML::Value << msg.event_name();
    emitter << YAML::Key << "match_num" << YAML::Value << msg.match_num();
    emitter << YAML::Key << "match_type" << YAML::Value << v1::MatchType_Name(msg.match_type());
    emitter << YAML::Key << "station" << YAML::Value << v1::AllianceStation_Name(msg.station());
    emitter << YAML::EndMap;

    logging_msgs::msg::LogMetadata meta_msg;
    meta_msg.key_name = "match_info";
    meta_msg.timed_event = false;
    meta_msg.yaml_metadata = emitter.c_str();

    log_metadata_pub_->publish(meta_msg);

    // The roboRIO sends MatchInfo once, at match start, so it also marks the start of the match: a timed event,
    // which triggers the continuous logger's `match_start` event snapshot (see daemon.prod.py)
    logging_msgs::msg::LogMetadata start_msg;
    start_msg.header.stamp = get_clock()->now();
    start_msg.key_name = "match_start";
    start_msg.timed_event = true;
    start_msg.yaml_metadata = emitter.c_str();

    log_metadata_pub_->publish(start_msg);
}

void ProxyClientNode::autosnapCb(const v1::AutoSnapshot& msg) {
    RCLCPP_INFO_STREAM(get_logger(), "Received Snapshot Request: " << msg.event_name());

    const rclcpp::Time now = get_clock()->now();

    logging_msgs::srv::SnapshotRequest::Request::SharedPtr request =
        std::make_shared<logging_msgs::srv::SnapshotRequest::Request>();
    request->description = msg.event_name();
    if (msg.start()) {
        request->request_id = request->REQUEST_START;
        request->snapshot_name = "autosnap_" + msg.event_name() + "_" + std::to_string(now.seconds());
        active_autosnaps_[msg.event_name()] = request->snapshot_name;
    } else {
        // Stop the snapshot this event started; the logger only stops a running snapshot by its name
        auto active = active_autosnaps_.find(msg.event_name());
        if (active == active_autosnaps_.end()) {
            health_->snapshot().fail("Auto-snapshot stop for event '" + msg.event_name() +
                                     "' with no matching start");
            RCLCPP_WARN(get_logger(), "Ignoring auto-snapshot stop for event '%s' with no matching start",
                        msg.event_name().c_str());
            return;
        }
        request->request_id = request->REQUEST_STOP;
        request->snapshot_name = active->second;
        active_autosnaps_.erase(active);
    }

    if (snapshot_resp_.valid()) {
        health_->snapshot().fail("Snapshot request for " + snapshot_req_name_ +
                                 " got no reply before the next request");
    }
    if (!snapshot_client_->service_is_ready()) {
        // Still send it: the logger may come up and answer before the timeout
        health_->snapshot().fail("Logging service " + std::string(snapshot_client_->get_service_name()) +
                                 " is not available for snapshot " + request->snapshot_name);
    }

    snapshot_req_time_ = now;
    snapshot_req_name_ = request->snapshot_name;
    snapshot_resp_ = snapshot_client_->async_send_request(request).share();
}

void ProxyClientNode::checkSnapshotResponse(const rclcpp::Time& now) {
    if (!snapshot_resp_.valid()) {
        return;
    }

    if (snapshot_resp_.wait_for(0s) != std::future_status::ready) {
        if ((now - snapshot_req_time_).seconds() > params_->snapshot_timeout_sec) {
            health_->snapshot().fail("No reply from the logging service within " +
                                     std::to_string(static_cast<int>(params_->snapshot_timeout_sec)) +
                                     " s for snapshot " + snapshot_req_name_);
            RCLCPP_ERROR(get_logger(), "Snapshot request for %s timed out", snapshot_req_name_.c_str());
            snapshot_resp_ = {};
        }
        return;
    }

    const auto response = snapshot_resp_.get();
    snapshot_resp_ = {};
    if (!response) {
        health_->snapshot().fail("Snapshot request for " + snapshot_req_name_ + " failed with no response");
        RCLCPP_ERROR(get_logger(), "Snapshot request for %s failed", snapshot_req_name_.c_str());
    } else if (response->resp_code != response->RESPONSE_OK) {
        health_->snapshot().fail("Logging service rejected snapshot " + snapshot_req_name_ + " (code " +
                                 std::to_string(response->resp_code) + "): " + response->response_msg);
        RCLCPP_ERROR(get_logger(), "Snapshot request rejected: %s", response->response_msg.c_str());
    } else {
        health_->snapshot().succeed();
        RCLCPP_INFO_STREAM(get_logger(), "Snapshot response received: " << response->response_msg);
    }
}

bool ProxyClientNode::sendToRobot(const v1::Envelope& envelope) {
    if (!udp_server_) {
        return false;  // robot_link_lost already reports the missing socket
    }
    try {
        udp_server_->send(envelope);
    } catch (const std::system_error& e) {
        health_->sendResult(get_clock()->now(), false, std::string("Failed to send to the robot controller: ") + e.what());
        RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000, "Failed to send to the robot controller: %s", e.what());
        return false;
    }
    health_->sendResult(get_clock()->now(), true);
    return true;
}

void ProxyClientNode::sendSyncRequest() {
    v1::Envelope envelope;
    v1::TimesyncRequest* sync_req = envelope.mutable_timesync_request();

    const rclcpp::Time send_time = get_clock()->now();
    const int32_t req_id = next_sync_req_id_;
    next_sync_req_id_ = next_sync_req_id_ == std::numeric_limits<int32_t>::max() ? 1 : next_sync_req_id_ + 1;

    sync_req->set_req_id(req_id);
    *sync_req->mutable_client_send() = toProto(send_time);
    if (!sendToRobot(envelope)) {
        return;
    }

    // Remember the request so the response can be matched to it. Anything older than the last few
    // requests would fail the round trip check anyway.
    pending_syncs_.push_back({ req_id, toSec(sync_req->client_send()) });
    while (pending_syncs_.size() > 8) {
        pending_syncs_.pop_front();
    }

    RCLCPP_DEBUG(get_logger(), "Sent clock sync request %d", req_id);
}

void ProxyClientNode::syncResponseCb(const v1::TimesyncResponse& msg) {
    // Use when the kernel received the response, not now: it may have waited in the socket buffer until
    // this tick, and counting that wait as network delay would skew the midpoint by up to a tick. The
    // stamp is on the system clock, so carry it over to the node clock by its age.
    const std::chrono::duration<double> rx_age = std::chrono::system_clock::now() - udp_server_->lastReceiveTime();
    const double client_recv = get_clock()->now().seconds() - std::max(rx_age.count(), 0.0);

    // Only trust responses to requests we sent recently, and only once each
    auto pending = std::find_if(pending_syncs_.begin(), pending_syncs_.end(),
                                [&msg](const PendingSync& p) { return p.req_id == msg.req_id(); });
    if (pending == pending_syncs_.end()) {
        RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000,
                             "Dropped clock sync response %d with no matching request (stale or duplicate)",
                             msg.req_id());
        return;
    }
    const double client_send = pending->client_send_sec;
    pending_syncs_.erase(pending);

    if (std::abs(toSec(msg.client_send()) - client_send) > 1e-6) {
        RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000,
                             "Dropped clock sync response %d whose echoed send time does not match the request",
                             msg.req_id());
        return;
    }

    const double server_recv = toSec(msg.server_recv());
    const ClockServo::SampleResult result = clock_servo_->addSample(client_send, server_recv, client_recv);

    switch (result) {
        case ClockServo::SampleResult::ACCEPTED:
        case ClockServo::SampleResult::STEPPED:
            health_->syncSampleAccepted(get_clock()->now());
            break;
        default:
            break;
    }

    if (result == ClockServo::SampleResult::STEPPED) {
        RCLCPP_INFO_STREAM(get_logger(), std::setprecision(std::numeric_limits<double>::max_digits10)
                                             << "Clock sync stepped offset to " << clock_servo_->offsetAt(client_recv)
                                             << " s (rtt " << clock_servo_->lastRtt() * 1e3 << " ms)");
    } else {
        RCLCPP_DEBUG(get_logger(), "Clock sync sample %d %s: rtt %.3f ms, error %.3f ms, drift %.2f ppm",
                     msg.req_id(), toString(result), clock_servo_->lastRtt() * 1e3, clock_servo_->lastError() * 1e3,
                     clock_servo_->drift() * 1e6);
    }
    if (result == ClockServo::SampleResult::BAD_RTT || result == ClockServo::SampleResult::RTT_OUTLIER ||
        result == ClockServo::SampleResult::STEP_PENDING) {
        RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000, "Rejected clock sync sample: %s (rtt %.3f ms)",
                             toString(result), clock_servo_->lastRtt() * 1e3);
    }

    if (clock_servo_->state() != last_servo_state_) {
        RCLCPP_INFO(get_logger(), "Clock sync %s -> %s (drift %.2f ppm)", toString(last_servo_state_),
                    toString(clock_servo_->state()), clock_servo_->drift() * 1e6);
        last_servo_state_ = clock_servo_->state();
    }
}

void ProxyClientNode::reportHealth(const rclcpp::Time& now) {
    const ProxyHealth::Status status = health_->evaluate(now, udp_server_ != nullptr, *clock_servo_);

    // Each failing check is re-sent every tick; a report is valid for FAULT_TOV, so a fault clears on its
    // own shortly after its check passes again
    const std::pair<const char*, const ProxyHealth::Check*> checks[] = {
        { FAULT_ROBOT_LINK_LOST, &status.link },
        { FAULT_TIMESYNC_NOT_SYNCED, &status.sync },
        { FAULT_SEND_FAILED, &status.send },
        { FAULT_CAMERA_TRANSFORM_MISSING, &status.transform },
        { FAULT_SNAPSHOT_REQUEST_FAILED, &status.snapshot },
    };
    for (const auto& [fault, check] : checks) {
        if (!check->ok) {
            sendFaultReport(FAULT_SYSTEM, fault, FAULT_TOV, check->desc);
        }

        // Log raises and clears once rather than every tick
        auto [last, inserted] = check_ok_.try_emplace(fault, true);
        if (check->ok != last->second) {
            if (check->ok) {
                RCLCPP_INFO(get_logger(), "Fault %s cleared", fault);
            } else {
                RCLCPP_WARN(get_logger(), "Fault %s raised: %s", fault, check->desc.c_str());
            }
            last->second = check->ok;
        }
    }
}

v1::Timestamp ProxyClientNode::toServerTime(const builtin_interfaces::msg::Time& local_stamp) const {
    const v1::Timestamp stamp = toProto(local_stamp);
    return offsetBy(stamp, clock_servo_->offsetAt(toSec(stamp)));
}

void ProxyClientNode::camInfoCb(sensor_msgs::msg::CameraInfo::ConstSharedPtr msg) { cam_info_ = msg; }

void ProxyClientNode::detectionsCb(vision_msgs::msg::Detection2DArray::ConstSharedPtr msg) {
    if (!cam_info_) {
        RCLCPP_WARN(get_logger(), "Unable to process detections. Waiting for camera info");
        return;
    }

    v1::Envelope envelope;
    v1::PieceDetections* proxy_msg = envelope.mutable_piece_detections();
    *proxy_msg->mutable_stamp() = toServerTime(msg->header.stamp);
    proxy_msg->set_camera_serial(msg->header.frame_id);

    if (!msg->detections.empty()) {
        // filter for greatest bbox area
        const vision_msgs::msg::Detection2D* best = &msg->detections.front();
        double best_area = best->bbox.size_x * best->bbox.size_y;
        for (const vision_msgs::msg::Detection2D& detection : msg->detections) {
            double area = detection.bbox.size_x * detection.bbox.size_y;

            if (area > best_area) {
                best = &detection;
                best_area = area;
            }
        }

        // Try to find a class id match and force to unknown if unknown
        std::vector<std::string>::iterator it =
            std::find(params_->class_names.begin(), params_->class_names.end(), best->id);
        if (it == params_->class_names.end()) {
            it = (params_->class_names.end() - 1);
        }

        // now convert it to the packet
        v1::Detection* detection = proxy_msg->add_detections();
        detection->set_class_id(std::distance(params_->class_names.begin(), it));

        // theta = atan((x - cx) / fx)
        detection->set_theta_x_rad(atan((best->bbox.center.position.x - cam_info_->k.at(2)) / cam_info_->k.at(0)));
        detection->set_theta_y_rad(atan((best->bbox.center.position.y - cam_info_->k.at(5)) / cam_info_->k.at(4)));
    }

    sendToRobot(envelope);
}

void ProxyClientNode::tryConnectUdpServer() {
    // reset existing client and server if they exist
    udp_server_.reset();
    last_connect_attempt_ = get_clock()->now();

    try {
        RCLCPP_INFO(get_logger(), "Binding local UDP port %d for proxy communication", params_->client_port);
        RCLCPP_INFO(get_logger(), "Connecting to %s:%d", params_->server_addr.c_str(), params_->server_port);

        // Now setup the server to listen for incoming packets from the proxy server
        udp_server_ = std::make_unique<UdpServer>(params_->client_port, params_->server_addr, params_->server_port);
        udp_server_->registerHandler(v1::Envelope::kMatchInfo,
                                     [this](const v1::Envelope& envelope) { matchInfoCb(envelope.match_info()); });
        udp_server_->registerHandler(v1::Envelope::kAutoSnapshot,
                                     [this](const v1::Envelope& envelope) { autosnapCb(envelope.auto_snapshot()); });
        udp_server_->registerHandler(v1::Envelope::kTimesyncResponse, [this](const v1::Envelope& envelope) {
            syncResponseCb(envelope.timesync_response());
        });
    } catch (const std::system_error& e) {
        RCLCPP_ERROR_STREAM(get_logger(),
                            "Failed to connect to " << params_->server_addr << ":" << params_->server_port);
        RCLCPP_ERROR_STREAM(get_logger(), "Error: " << e.what());
    }
}

void ProxyClientNode::shutdown() {
    RCLCPP_INFO(get_logger(), "Proxy client shutting down");
    // Cleanup resources if needed
    udp_server_.reset();
}

}  // namespace proxy_client

int main(int argc, char** argv) {
    rclcpp::init(argc, argv);

    std::shared_ptr<proxy_client::ProxyClientNode> node = std::make_shared<proxy_client::ProxyClientNode>();
    rclcpp::spin(node);

    rclcpp::shutdown();
}
