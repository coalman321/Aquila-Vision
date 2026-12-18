#pragma once

#include <opencv2/core.hpp>
#include <vector>

namespace landmark_detector {

/// A tag the detector found in the image
struct DetectedTag {
    int id;
    std::vector<cv::Point2d> corners;  ///< the four corners, in detector order
};

}  // namespace landmark_detector
