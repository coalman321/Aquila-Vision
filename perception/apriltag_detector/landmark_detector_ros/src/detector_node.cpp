#include "landmark_detector_ros/detector_node.hpp"

#include <tf2/exceptions.hpp>

#include <chrono>
#include <cv_bridge/cv_bridge.hpp>
#include <detector_lib/april_detector.hpp>
#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <rclcpp/rclcpp.hpp>
#include <set>

#include "basin/node_core/node_monitor.hpp"

using namespace std::placeholders;

namespace landmark_detector {

DetectorNode::DetectorNode() : basin::node_core::NodeCore("detector_node") {
    RCLCPP_DEBUG(get_logger(), "Loading parameters");
    params_ = std::make_unique<DetectorNodeParams>(this);
    RCLCPP_INFO(get_logger(), "Parameters loaded: camera_topic=%s enabled=%d detector_mode=%s tag_edge_length=%f",
                params_->camera_topic.c_str(), params_->enabled, params_->detector_mode.c_str(),
                params_->tag_edge_length);

    // Reject a bad mode up front, there's nothing sensible to fall back to
    std::optional<landmark_detector::DetectorMode> mode = landmark_detector::parseDetectorMode(params_->detector_mode);
    if (!mode) {
        RCLCPP_FATAL(get_logger(), "detector_mode must be SINGLE_TAG, MULTI_TAG or FUSED, got '%s'",
                     params_->detector_mode.c_str());
        throw std::runtime_error("Invalid detector_mode");
    }
    mode_ = *mode;
    params_->mode_changed = false;

    // Initialize TF2 listener
    RCLCPP_DEBUG(get_logger(), "Creating TF listener");
    tf_buffer_ = std::make_shared<tf2_ros::Buffer>(this->get_clock());
    tf_listener_ = std::make_shared<tf2_ros::TransformListener>(*tf_buffer_);

    // Verify the detection covariance
    try {
        std::copy(params_->detect_covar.begin(), params_->detect_covar.end(), detection_covar_.begin());
    } catch (const std::out_of_range &e) {
        RCLCPP_FATAL(get_logger(), "Detection covariance must not exceed length 36");
        throw std::runtime_error("Detection covariance must not exceed length 36");
    }

    std::string node_name = get_name();

    // Setup the detection publisher
    RCLCPP_DEBUG(get_logger(), "Creating publishers");
    detection_pub_ =
        create_publisher<vision_msgs::msg::Detection3DArray>(node_name + "/detections", rclcpp::SensorDataQoS());

    tag_solution_pub_ =
        create_publisher<localization_msgs::msg::TagSolution>(node_name + "/tag_solution", rclcpp::SensorDataQoS());

    // Publisher for multitag pose
    multitag_pose_pub_ = create_publisher<geometry_msgs::msg::PoseWithCovarianceStamped>(
        node_name + "/multitag_pose", rclcpp::SensorDataQoS());

    // Setup the camera subscription
    // QoS(10) is the reliable, keep-last-10 rmw_qos_profile_default the node-pointer overloads used.
    image_transport::TransportHints hints(*this);
    RCLCPP_DEBUG(get_logger(), "Subscribing to camera %s with transport %s", params_->camera_topic.c_str(),
                 hints.getTransport().c_str());
    camera_subscriber_ = image_transport::create_camera_subscription(
        *this, params_->camera_topic, std::bind(&DetectorNode::detectTags, this, _1, _2), hints.getTransport(),
        rclcpp::QoS(10));
    RCLCPP_DEBUG(get_logger(), "Camera subscription created on %s", camera_subscriber_.getTopic().c_str());

    // Setup the debug publisher
    RCLCPP_DEBUG(get_logger(), "Creating debug image publisher");
    debug_image_pub_ = image_transport::create_publisher(*this, node_name + "/debug_image", rclcpp::QoS(10));

    RCLCPP_INFO(get_logger(), "Detector loaded, waiting for image data");
}

void DetectorNode::initDetector(sensor_msgs::msg::CameraInfo::ConstSharedPtr info) {
    landmark_detector::CameraConfig intrinsics_cfg;
    intrinsics_cfg.width = info->width;
    intrinsics_cfg.height = info->height;
    intrinsics_cfg.distortion = { info->d.at(0), info->d.at(1), info->d.at(2), info->d.at(3), info->d.at(4) };
    intrinsics_cfg.intrinsics = { info->k.at(0), info->k.at(2), info->k.at(4), info->k.at(5) };
    detector_ = std::make_unique<landmark_detector::AprilDetect>(intrinsics_cfg);

    const cv::Mat intrinsics = (cv::Mat_<double>(3, 3) << intrinsics_cfg.intrinsics.fx, 0, intrinsics_cfg.intrinsics.cx,
                                0, intrinsics_cfg.intrinsics.fy, intrinsics_cfg.intrinsics.cy, 0, 0, 1);
    const cv::Mat distortion =
        (cv::Mat_<double>(5, 1) << intrinsics_cfg.distortion.k1, intrinsics_cfg.distortion.k2,
         intrinsics_cfg.distortion.p1, intrinsics_cfg.distortion.p2, intrinsics_cfg.distortion.k3);
    solver_ = std::make_unique<landmark_detector::TagSolver>(intrinsics, distortion, params_->tag_edge_length,
                                                             params_->corner_noise_px);
    RCLCPP_INFO(get_logger(), "Initializing %s detector with edge length: %f", params_->detector_mode.c_str(),
                params_->tag_edge_length);

    RCLCPP_INFO(get_logger(), "Initialized GPU Apriltag detector");
}

void DetectorNode::detectTags(sensor_msgs::msg::Image::ConstSharedPtr image,
                              sensor_msgs::msg::CameraInfo::ConstSharedPtr info) {
    images_received_++;
    if (images_received_ == 1) {
        RCLCPP_INFO(get_logger(), "Received first image: %ux%u %s", image->width, image->height,
                    image->encoding.c_str());
    }

    // Check if detector is enabled
    if (!params_->enabled) {
        RCLCPP_DEBUG_THROTTLE(get_logger(), *get_clock(), 5000, "Detector disabled, dropping images");
        return;
    }

    if (params_->mode_changed) {
        updateMode();
    }

    // init the detector if we havent already
    if (!detector_ || params_->reload_needed) {
        // have to temp go back to starting here
        heartbeat_->sendBeat(basin::monitor_core::ProcessState::STARTING);

        RCLCPP_INFO(get_logger(), "Detector parameters changed, reinitializing");

        RCLCPP_DEBUG(get_logger(), "Camera info: %ux%u, d size %zu, k size %zu", info->width, info->height,
                     info->d.size(), info->k.size());
        initDetector(info);

        RCLCPP_INFO(get_logger(), "Detector reinitialized");

        params_->reload_needed = false;
    }

    RCLCPP_DEBUG(get_logger(), "Received image for tag detection");

    // Convert the image to an opencv mat and run the detector
    cv::Mat opencv_image = cv_bridge::toCvShare(image, "mono8")->image;
    std::vector<landmark_detector::DetectedTag> tags = detector_->detectGrayHost(opencv_image.ptr());
    std::vector<landmark_detector::TagSolution> detections = solver_->solve(mode_, tags);

    if (mode_ != landmark_detector::DetectorMode::MULTI_TAG) {
        publishSingletagDetections(detections, image->header);
    }
    if (mode_ != landmark_detector::DetectorMode::SINGLE_TAG) {
        publishMultitagDetections(detections, image->header);
    }

    // Publish debug image if there are subscribers
    if (debug_image_pub_.getNumSubscribers() > 0) {
        publishDebugImage(opencv_image, detections, image->header);
    }
}

void DetectorNode::publishDebugImage(const cv::Mat &image, const std::vector<landmark_detector::TagSolution> &detections,
                                     const std_msgs::msg::Header &header) {
    cv::Mat color_debug_img;
    cv::cvtColor(image, color_debug_img, cv::COLOR_GRAY2BGR);

    // put a red dot near 0x 0 y in the image
    cv::circle(color_debug_img, cv::Point(10, 10), 5, cv::Scalar(0, 0, 255), -1);
    // put a green line across the top of the image
    cv::line(color_debug_img, cv::Point(0, 0), cv::Point(color_debug_img.cols, 0), cv::Scalar(0, 255, 0), 2);
    //put a blue line across the left edge of the image
    cv::line(color_debug_img, cv::Point(0, 0), cv::Point(0, color_debug_img.rows), cv::Scalar(255, 0, 0), 2);

    // fused mode finds the same tag in more than one detection, so draw each once
    std::map<int, std::vector<cv::Point2d>> drawn_tags;
    for (const landmark_detector::TagSolution &tag_det : detections) {
        drawn_tags.insert(tag_det.tag_corners.begin(), tag_det.tag_corners.end());
    }

    for (const auto &tag : drawn_tags) {
        RCLCPP_DEBUG(get_logger(), "Detected Tag ID %d", tag.first);

        // border the tag in the debug image in cyan
        for (size_t i = 0; i < tag.second.size(); i++) {
            cv::Point p1(tag.second.at(i).x, tag.second.at(i).y);
            cv::Point p2(tag.second.at((i + 1) % 4).x, tag.second.at((i + 1) % 4).y);
            cv::line(color_debug_img, p1, p2, cv::Scalar(255, 255, 0), 2);
        }

        // dots on the corners of the tag in red, blue, green, yellow order starting at the first corner
        cv::circle(color_debug_img, cv::Point(tag.second.at(0).x, tag.second.at(0).y), 5, cv::Scalar(0, 0, 255), -1);
        cv::circle(color_debug_img, cv::Point(tag.second.at(1).x, tag.second.at(1).y), 5, cv::Scalar(255, 0, 0), -1);
        cv::circle(color_debug_img, cv::Point(tag.second.at(2).x, tag.second.at(2).y), 5, cv::Scalar(0, 255, 0), -1);
        cv::circle(color_debug_img, cv::Point(tag.second.at(3).x, tag.second.at(3).y), 5, cv::Scalar(0, 255, 255), -1);

        // label the tag
        cv::putText(color_debug_img, std::to_string(tag.first), tag.second.at(0), cv::FONT_HERSHEY_DUPLEX, 5.0,
                    cv::Scalar(0, 0, 255), 4);
    }

    sensor_msgs::msg::Image::SharedPtr image_msg =
        cv_bridge::CvImage(header, "bgr8", color_debug_img).toImageMsg();
    debug_image_pub_.publish(image_msg);
}

void DetectorNode::publishSingletagDetections(const std::vector<landmark_detector::TagSolution> &detections,
                                              std_msgs::msg::Header header) {
    // Start building the message
    vision_msgs::msg::Detection3DArray msg;
    msg.header = header;

    // Process each detections
    for (const landmark_detector::TagSolution &detection : detections) {
        if (detection.kind != landmark_detector::SolutionKind::SINGLE_TAG) {
            continue;
        }

        // Make a scaled covar for distance
        double detection_distance = detection.pose().translation().norm();
        // sclar = C + Ld + Qddd
        double cov_scalar = params_->const_cov_gain + params_->linear_cov_gain * detection_distance +
                            params_->cubic_cov_gain * detection_distance * detection_distance * detection_distance;
        std::array<double, 36U> scaled_covar;
        for (size_t i = 0; i < detection_covar_.size(); i++) {
            scaled_covar[i] = detection_covar_[i] * cov_scalar;
        }

        const int id = detection.tag_corners.begin()->first;
        const std::string tag_frame_id = "tag_" + std::to_string(id);

        // Make a hypothesis for each solution, best first
        vision_msgs::msg::Detection3D detection_msg;
        for (const landmark_detector::PoseHypothesis &candidate : detection.hypotheses) {
            vision_msgs::msg::ObjectHypothesisWithPose hypothesis_msg;
            hypothesis_msg.pose.pose = convertTagPose(candidate.pose);
            hypothesis_msg.pose.covariance = scaled_covar;
            hypothesis_msg.hypothesis.class_id = tag_frame_id;
            hypothesis_msg.hypothesis.score = candidate.score;
            detection_msg.results.push_back(hypothesis_msg);
        }

        // Make the detection message to send out
        detection_msg.header = msg.header;
        detection_msg.bbox.center = detection_msg.results.front().pose.pose;
        detection_msg.bbox.size.x = params_->tag_edge_length;
        detection_msg.bbox.size.y = params_->tag_edge_length;
        detection_msg.bbox.size.z = params_->tag_edge_length;
        detection_msg.id = tag_frame_id;
        msg.detections.push_back(detection_msg);
    }

    RCLCPP_DEBUG(get_logger(), "Detected %lu tags", msg.detections.size());
    detection_pub_->publish(msg);
}

void DetectorNode::publishMultitagDetections(const std::vector<landmark_detector::TagSolution> &detections,
                                             std_msgs::msg::Header header) {
    localization_msgs::msg::TagSolution tag_solution_msg;
    tag_solution_msg.header = header;
    tag_solution_msg.parent_frame_id = params_->parent_frame;
    tag_solution_msg.covariance[0] = -1.0;  // unknown until there is a covariance to report

    // there is at most one multitag detection per frame
    const auto multitag = std::find_if(detections.begin(), detections.end(), [](const TagSolution &detection) {
        return detection.kind == SolutionKind::MULTI_TAG;
    });

    if (multitag == detections.end()) {
        RCLCPP_DEBUG(get_logger(), "No multitag solution");
    } else {
        for (const auto &tag : multitag->tag_corners) {
            tag_solution_msg.detected_tags.push_back(tag.first);
        }

        // CAM_TO_X_FWD only turns the camera's own axes, so the covariance in the field frame is unchanged
        if (multitag->pose_covariance) {
            for (size_t row = 0; row < 6; row++) {
                for (size_t col = 0; col < 6; col++) {
                    tag_solution_msg.covariance[row * 6 + col] = (*multitag->pose_covariance)(row, col);
                }
            }
        }

        tag_solution_msg.pose = convertTagPose(multitag->pose() * CAM_TO_X_FWD);
    }

    RCLCPP_DEBUG(get_logger(), "Detected %lu tags", tag_solution_msg.detected_tags.size());
    tag_solution_pub_->publish(tag_solution_msg);

    // Publish PoseStamped for multitag consumers when we have a valid solution
    if (!tag_solution_msg.detected_tags.empty()) {
        geometry_msgs::msg::PoseWithCovarianceStamped pose_msg;
        pose_msg.header.stamp = tag_solution_msg.header.stamp;
        pose_msg.header.frame_id = "field";
        pose_msg.pose.pose = tag_solution_msg.pose;
        // covariance[0] is -1 when unknown, which is also the convention PoseWithCovariance uses
        pose_msg.pose.covariance = tag_solution_msg.covariance;
        multitag_pose_pub_->publish(pose_msg);
    }
}

void DetectorNode::updateMode() {
    params_->mode_changed = false;
    std::optional<landmark_detector::DetectorMode> mode = landmark_detector::parseDetectorMode(params_->detector_mode);
    if (!mode) {
        RCLCPP_ERROR(get_logger(), "detector_mode must be SINGLE_TAG, MULTI_TAG or FUSED, got '%s', keeping the old mode",
                     params_->detector_mode.c_str());
        return;
    }
    mode_ = *mode;
    RCLCPP_INFO(get_logger(), "Detector mode is now %s", params_->detector_mode.c_str());
}

geometry_msgs::msg::Pose DetectorNode::convertTagPose(const Eigen::Isometry3d &cam_to_tag) {
    // Translate to ROS message
    geometry_msgs::msg::Pose tag_pose;
    tag_pose.position.x = cam_to_tag.translation().x();
    tag_pose.position.y = cam_to_tag.translation().y();
    tag_pose.position.z = cam_to_tag.translation().z();
    Eigen::Quaterniond cam_to_tag_rot(cam_to_tag.rotation());
    tag_pose.orientation.w = cam_to_tag_rot.w();
    tag_pose.orientation.x = cam_to_tag_rot.x();
    tag_pose.orientation.y = cam_to_tag_rot.y();
    tag_pose.orientation.z = cam_to_tag_rot.z();
    return tag_pose;
}

void DetectorNode::onTick() {
    // hot load detector if needed
    RCLCPP_DEBUG_THROTTLE(get_logger(), *get_clock(), 1000,
                          "Tick: enabled=%d detector_initialized=%d images_received=%lu camera_publishers=%zu",
                          params_->enabled, detector_ != nullptr, images_received_,
                          camera_subscriber_.getNumPublishers());

    // Update tracked frames on each tick
    if (mode_ != landmark_detector::DetectorMode::SINGLE_TAG && solver_ != nullptr) {
        updateTrackedFrames();
    }
}

void DetectorNode::updateTrackedFrames() {
    // Get all available frames from the TF buffer
    std::vector<std::string> frame_names;
    tf_buffer_->_getFrameStrings(frame_names);

    // Track which tag IDs we find in this update
    std::set<int> found_tag_ids;

    // Search for frames with the tracked prefix
    for (const std::string &frame_name : frame_names) {
        // Check if this frame has the tracked prefix
        if (frame_name.find(params_->tracked_frame_prefix) == 0) {
            try {
                // Try to get the transform from parent to this frame
                geometry_msgs::msg::TransformStamped transform =
                    tf_buffer_->lookupTransform(params_->parent_frame, frame_name, tf2::TimePointZero);

                // Convert the transform to an Eigen isometry
                Eigen::Isometry3d tag_pose = Eigen::Isometry3d::Identity();
                tag_pose.translate(Eigen::Vector3d(transform.transform.translation.x, transform.transform.translation.y,
                                                   transform.transform.translation.z));
                Eigen::Quaterniond tag_rot(transform.transform.rotation.w, transform.transform.rotation.x,
                                           transform.transform.rotation.y, transform.transform.rotation.z);
                tag_pose.rotate(tag_rot);

                // log the final pose of the tag and report in RPY
                Eigen::Vector3d rpy = tag_pose.rotation().canonicalEulerAngles(0, 1, 2);
                RCLCPP_DEBUG(
                    get_logger(),
                    "Found tracked tag frame: %s with pose: position (%.2f, %.2f, %.2f) orientation (%.2f, %.2f, %.2f)",
                    frame_name.c_str(), tag_pose.translation().x(), tag_pose.translation().y(),
                    tag_pose.translation().z(), rpy.x(), rpy.y(), rpy.z());

                // Extract the tag ID from the frame name
                std::string tag_id_str = frame_name.substr(params_->tracked_frame_prefix.size());
                int tag_id = std::stoi(tag_id_str);

                // Track that we found this tag ID
                found_tag_ids.insert(tag_id);

                RCLCPP_DEBUG(get_logger(), "Found tracked tag frame: %s with ID %d", frame_name.c_str(), tag_id);

                // Add the tag to the detector cache
                solver_->addTagToCache(tag_id, tag_pose, params_->tag_edge_length);

            } catch (const tf2::TransformException &ex) {
                // Transform not available yet, skip this frame
                RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 5000, "Could not get transform for %s: %s",
                                     frame_name.c_str(), ex.what());
            }
        }
    }

    // Remove any tags from the cache that we didn't find in this update
    std::vector<int> cached_tag_ids = solver_->getCachedTagIds();
    for (int cached_id : cached_tag_ids) {
        if (found_tag_ids.find(cached_id) == found_tag_ids.end()) {
            // This tag is cached but was not found in TF, remove it
            solver_->removeTagFromCache(cached_id);
            RCLCPP_INFO(get_logger(), "Removed tag %d from cache (no longer in TF tree)", cached_id);
        }
    }
}

void DetectorNode::shutdown() {
    RCLCPP_INFO(get_logger(), "Shutting down detector node");
    detector_.reset();
    solver_.reset();
}

}  // namespace landmark_detector

int main(int argc, char *argv[]) {
    rclcpp::init(argc, argv);
    rclcpp::Logger logger = rclcpp::get_logger("detector_main");

    RCLCPP_INFO(logger, "Constructing detector node");
    auto node = std::make_shared<landmark_detector::DetectorNode>();

    RCLCPP_INFO(logger, "Spinning detector node");
    rclcpp::spin(node);

    RCLCPP_INFO(logger, "Spin returned (rclcpp::ok=%d), destroying detector node", rclcpp::ok());
    node.reset();

    RCLCPP_INFO(logger, "Shutting down rclcpp");
    rclcpp::shutdown();

    RCLCPP_INFO(logger, "Exiting");
    return 0;
}
