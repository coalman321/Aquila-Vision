#include "detector_lib/april_detector.hpp"

#include <apriltag/apriltag.h>
#include <apriltag/tag36h11.h>

#include <vector>

#include "detector_lib/971apriltag.hpp"

namespace landmark_detector {

// Forward function declarations

AprilDetect::AprilDetect(CameraConfig cfg) : cfg_(cfg) {
    // Explicitly set CUDA device to avoid "invalid device ordinal" errors
    // This is critical for containerized environments and multi-GPU systems
    cudaSetDevice(0);
    cudaDeviceSynchronize();

    // Configure the detector settings
    apriltag_detector_t *tag_detector = apriltag_detector_create();
    apriltag_detector_add_family_bits(tag_detector, tag36h11_create(), 1);
    tag_detector->nthreads = 6;
    tag_detector->wp = workerpool_create(tag_detector->nthreads);
    tag_detector->qtp.min_white_black_diff = 5;
    tag_detector->quad_decimate = 2.0;
    tag_detector->debug = false;

    RCLCPP_DEBUG(logger_, "AprilTag detector created with image size %ux%u", cfg_.width, cfg_.height);

    // Now create the detector pipeline for the tags
    detector_ = std::make_shared<frc971::apriltag::GpuDetector>(cfg_.width, cfg_.height, tag_detector, cfg_.intrinsics,
                                                                cfg_.distortion);
}

std::vector<DetectedTag> AprilDetect::detectColor(void *image_ptr) {
    // Attempt tag detection
    detector_->DetectColor((unsigned char *)image_ptr);

    return detectCommon();
}

std::vector<DetectedTag> AprilDetect::detectGray(void *image_ptr) {
    // Attempt tag detection
    detector_->DetectGray2((unsigned char *)image_ptr);

    return detectCommon();
}

std::vector<DetectedTag> AprilDetect::detectGrayHost(void *image_ptr) {
    // Attempt tag detection
    detector_->DetectGrayHost((unsigned char *)image_ptr);

    return detectCommon();
}

std::vector<cv::Point2d> AprilDetect::getImagePoints(const apriltag_detection_t *detection) {
    RCLCPP_DEBUG(logger_, "Getting image points for tag ID %d", detection->id);
    std::vector<cv::Point2d> image_points;
    for (unsigned int corner_idx = 0; corner_idx < 4; corner_idx++) {
        image_points.emplace_back(cv::Point2d{ detection->p[corner_idx][0], detection->p[corner_idx][1] });
    }
    return image_points;
}

std::vector<DetectedTag> AprilDetect::detectCommon() {
    // Get the tag detections array
    const zarray_t *raw_detections = detector_->Detections();
    const long unsigned int num_detections = zarray_size(raw_detections);

    // Sanity check to prevent memory corruption issues
    if (num_detections > 10000) {
        RCLCPP_ERROR(logger_, "Suspicious detection count %lu, possible memory corruption. Aborting.", num_detections);
        return {};
    }

    RCLCPP_DEBUG(logger_, "Detected %lu tags", num_detections);
    std::vector<DetectedTag> tags;
    tags.reserve(num_detections);
    for (long unsigned int i = 0; i < num_detections; ++i) {
        apriltag_detection_t *gpu_detection;
        zarray_get(raw_detections, i, &gpu_detection);

        // If we want optionally we can filter on hamming error here
        tags.push_back({ gpu_detection->id, getImagePoints(gpu_detection) });
    }

    return tags;
}

}  // namespace landmark_detector
