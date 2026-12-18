#pragma once

#include <Eigen/Geometry>
#include <opencv2/core.hpp>
#include <optional>
#include <vector>

namespace landmark_detector {

using PoseCovariance = Eigen::Matrix<double, 6, 6>;

/// @brief First-order covariance of a camera pose solved from point correspondences
/// @details sigma^2 (J^T J)^-1, where sigma is the larger of corner_noise_px and the noise implied by the fit's
///          residuals. It assumes the pose is at the least-squares minimum, and leaves out tag map, calibration and
///          timing errors, so expect it to be optimistic.
/// @param world_to_cam the solved transform taking world points into the camera optical frame
/// @param object_points the points in the world frame
/// @param image_points the matching detected points in pixels
/// @param intrinsics the 3x3 camera matrix
/// @param dist_coeffs the distortion coefficients
/// @param corner_noise_px floor on the standard deviation of a detected point, in pixels
/// @return covariance of the camera's pose in the world frame, ordered x, y, z then rotation about the world's fixed
///         X, Y and Z axes (the ROS convention), or nullopt if the points don't constrain all six
std::optional<PoseCovariance> cameraPoseCovariance(const Eigen::Isometry3d &world_to_cam,
                                                   const std::vector<cv::Point3d> &object_points,
                                                   const std::vector<cv::Point2d> &image_points,
                                                   const cv::Mat &intrinsics, const cv::Mat &dist_coeffs,
                                                   double corner_noise_px);

}  // namespace landmark_detector
