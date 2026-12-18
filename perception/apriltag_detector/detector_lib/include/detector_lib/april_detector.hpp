#pragma once

#include <apriltag/apriltag.h>
#include <opencv2/core.hpp>
#include <memory>
#include <vector>

#include <rclcpp/logging.hpp>

#include "detector_lib/detector_common.hpp"
#include "detector_lib/detected_tag.hpp"

namespace frc971::apriltag {
class GpuDetector;
}  // namespace frc971::apriltag

namespace landmark_detector {

struct CameraConfig {
    unsigned int width;
    unsigned int height;
    frc971::apriltag::CameraMatrix intrinsics;
    frc971::apriltag::DistCoeffs distortion;
};

class AprilDetect {
   public:
    explicit AprilDetect(CameraConfig cfg);

    /// @brief Gets a list of tag detections in a given image
    /// @param image_ptr the image to detect on. should already be in GPU memory as a single channel gray image
    /// @return the tags found in the image
    std::vector<DetectedTag> detectGray(void *image_ptr);

    /// @brief Gets a list of tag detections in a given image
    /// @param image_ptr the image to detect on
    /// @return the tags found in the image
    std::vector<DetectedTag> detectGrayHost(void *image_ptr);

    /// @brief Gets a list of tag detections in a given image
    /// @param image_ptr the image to detect on. should already be in GPU memory as a RGB image
    /// @return the tags found in the image
    std::vector<DetectedTag> detectColor(void *image_ptr);

   private:
    /// @brief Common detection processing
    /// @details The detector instance must have already been called to detect on an image before invoking detectCommon
    std::vector<DetectedTag> detectCommon();

    std::vector<cv::Point2d> getImagePoints(const apriltag_detection_t *detection);

    std::shared_ptr<frc971::apriltag::GpuDetector> detector_;  ///< Handle used to interface with the detector library.

    CameraConfig cfg_;  ///< Camera configuration during construction

    rclcpp::Logger logger_ = rclcpp::get_logger("april_detector.AprilDetect");
};
}  // namespace landmark_detector
