#pragma once

#include <tf2_ros/buffer.hpp>
#include <tf2_ros/transform_listener.hpp>

#include <basin/node_core/node_core.hpp>
#include <algorithm>
#include <deque>
#include <basin/node_core/node_params.hpp>
#include <future>
#include <geometry_msgs/msg/pose_stamped.hpp>
#include <localization_msgs/msg/tag_solution.hpp>
#include <logging_msgs/msg/log_metadata.hpp>
#include <logging_msgs/srv/snapshot_request.hpp>
#include <memory>
#include <nav_msgs/msg/odometry.hpp>
#include <rclcpp/rclcpp.hpp>
#include <sensor_msgs/msg/camera_info.hpp>
#include <tf2_ros/buffer.hpp>
#include <tf2_ros/transform_listener.hpp>
#include <vision_msgs/msg/detection2_d_array.hpp>

#include "chassis_proxy_client/clock_servo.hpp"
#include "chassis_proxy_client/udp_server.hpp"
#include "logging_msgs/srv/snapshot_request.hpp"

namespace proxy_client {

struct ProxyClientNodeParams : public basin::node_core::NodeParams {
    int server_port{ 5809 };                 ///< Server port running on the roborio to connect to
    int client_port{ 5809 };                 ///< Server port running on the local device for the roborio to send data
    std::string server_addr{ "127.0.0.1" };  ///< Server address for the roborio

    std::string detections_topic{ "/vision/detections" };      ///< vision detections topic
    std::string camera_info_topic{ "/vision/camera_info" };    ///< vision detections topic
    std::string tag_solution_topic{ "/vision/tag_solution" };  ///< tag solution topic

    ///< TF frame of the robot base, used for transforming tag solutions to the correct frame
    std::string robot_base_frame{ "base_frame" };
    ///< TF frame of the field, used for transforming tag solutions to the correct frame
    std::string field_frame{ "field" };

    std::vector<std::string> class_names{};

    double sync_period_sec{ 5.0 };       ///< Time between clock sync requests once locked
    double sync_fast_period_sec{ 0.5 };  ///< Time between clock sync requests while acquiring lock
    ///< Warn if no sync sample has been accepted for this long (the servo keeps extrapolating its drift)
    double sync_holdover_warn_sec{ 30.0 };
    ClockServoConfig servo{};  ///< PI servo and sample filter tuning, see ClockServoConfig

    ProxyClientNodeParams(rclcpp::Node* node) : basin::node_core::NodeParams(node) {
        createParam("server_addr", server_addr);
        createParam("server_port", server_port);
        createParam("client_port", client_port);

        createParam("detections_topic", detections_topic);
        createParam("camera_info_topic", camera_info_topic);
        createParam("tag_solution_topic", tag_solution_topic);

        createParam("robot_base_frame", robot_base_frame);
        createParam("field_frame", field_frame);

        createParam("sync_period_sec", sync_period_sec);
        createParam("sync_fast_period_sec", sync_fast_period_sec);
        createParam("sync_holdover_warn_sec", sync_holdover_warn_sec);
        createParam("sync_servo_kp", servo.kp);
        createParam("sync_servo_ki", servo.ki);
        createParam("sync_servo_max_drift", servo.max_drift);
        createParam("sync_max_rtt_sec", servo.max_rtt_sec);
        createParam("sync_rtt_outlier_margin_sec", servo.rtt_outlier_margin_sec);
        int rtt_window = static_cast<int>(servo.rtt_window);
        createParam("sync_rtt_window", rtt_window);
        servo.rtt_window = static_cast<std::size_t>(std::max(rtt_window, 1));
        createParam("sync_step_threshold_sec", servo.step_threshold_sec);
        createParam("sync_step_confirm_count", servo.step_confirm_count);
        createParam("sync_lock_threshold_sec", servo.lock_threshold_sec);
        createParam("sync_lock_count", servo.lock_count);
    }
};

class ProxyClientNode : public basin::node_core::NodeCore {
   public:
    ProxyClientNode();

    void onTick() override;

    void shutdown() override;

    void tryConnectUdpServer();

    void processRecievedPackets();

    void detectionsCb(vision_msgs::msg::Detection2DArray::ConstSharedPtr msg);

    void camInfoCb(sensor_msgs::msg::CameraInfo::ConstSharedPtr msg);

    void tagSolutionCb(localization_msgs::msg::TagSolution::ConstSharedPtr msg);

    void matchInfoCb(const v1::MatchInfo& msg);

    void autosnapCb(const v1::AutoSnapshot& msg);

    void syncResponseCb(const v1::TimesyncResponse& msg);

    void sendSyncRequest();

   private:
    std::unique_ptr<ProxyClientNodeParams> params_;

    std::unique_ptr<UdpServer> udp_server_;

    sensor_msgs::msg::CameraInfo::ConstSharedPtr cam_info_;  ///< Camera info message received last

    rclcpp::Subscription<vision_msgs::msg::Detection2DArray>::SharedPtr detections_sub_;
    rclcpp::Subscription<sensor_msgs::msg::CameraInfo>::SharedPtr cam_info_sub_;
    rclcpp::Subscription<localization_msgs::msg::TagSolution>::SharedPtr tag_solution_sub_;

    ///< Client for requesting snapshots from the logging system
    rclcpp::Client<logging_msgs::srv::SnapshotRequest>::SharedPtr snapshot_client_;
    ///< Future for the snapshot response, set when a request is sent and waited on in the main loop
    std::shared_future<logging_msgs::srv::SnapshotRequest::Response::SharedPtr> snapshot_resp_;

    ///< Publisher for sending log metadata to the logging system
    rclcpp::Publisher<logging_msgs::msg::LogMetadata>::SharedPtr log_metadata_pub_;

    ///< Publisher for sending tag pose in base frame
    rclcpp::Publisher<geometry_msgs::msg::PoseStamped>::SharedPtr tag_pose_pub_;

    /// Shifts a local stamp onto the server clock using the servo's offset at that stamp
    v1::Timestamp toServerTime(const builtin_interfaces::msg::Time& local_stamp) const;

    struct PendingSync {
        int32_t req_id;
        double client_send_sec;
    };

    std::unique_ptr<ClockServo> clock_servo_;  ///< Tracks the offset from the local clock to the server clock
    std::deque<PendingSync> pending_syncs_;    ///< Recently sent sync requests awaiting a response
    int32_t next_sync_req_id_{ 1 };            ///< req_id for the next sync request

    rclcpp::Time last_sync_time_;           ///< Last time a sync request was sent
    rclcpp::Time last_good_sync_time_;      ///< Last time a sync sample was accepted by the servo
    ClockServo::State last_servo_state_{};  ///< For logging state changes

    ///< TF2 buffer for caching transforms
    std::unique_ptr<tf2_ros::Buffer> tf_buffer_;
    ///< TF2 listener for receiving transforms
    std::shared_ptr<tf2_ros::TransformListener> tf_listener_;
};
}  // namespace proxy_client
