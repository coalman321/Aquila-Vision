#include "detector_lib/pose_covariance.hpp"

#include <Eigen/Dense>
#include <algorithm>
#include <opencv2/calib3d.hpp>
#include <opencv2/core/eigen.hpp>

namespace landmark_detector {

std::optional<PoseCovariance> cameraPoseCovariance(const Eigen::Isometry3d &world_to_cam,
                                                   const std::vector<cv::Point3d> &object_points,
                                                   const std::vector<cv::Point2d> &image_points,
                                                   const cv::Mat &intrinsics, const cv::Mat &dist_coeffs,
                                                   double corner_noise_px) {
    if (object_points.size() < 4 || object_points.size() != image_points.size()) {
        return std::nullopt;
    }
    const Eigen::Isometry3d cam_in_world = world_to_cam.inverse();

    // projects the points with the camera's world pose nudged by delta
    auto project = [&](const Eigen::Matrix<double, 6, 1> &delta) {
        const Eigen::Vector3d rotation = delta.tail<3>();
        Eigen::Matrix3d cam_rotation = cam_in_world.rotation();
        if (rotation.norm() > 0.0) {
            cam_rotation = Eigen::AngleAxisd(rotation.norm(), rotation.normalized()) * cam_rotation;
        }
        const Eigen::Matrix3d world_to_cam_rotation = cam_rotation.transpose();
        const Eigen::Vector3d translation =
            -world_to_cam_rotation * (cam_in_world.translation() + delta.head<3>());

        cv::Mat rot_mat, r_vec, t_vec;
        cv::eigen2cv(world_to_cam_rotation, rot_mat);
        cv::eigen2cv(translation, t_vec);
        cv::Rodrigues(rot_mat, r_vec);
        std::vector<cv::Point2d> pixels;
        cv::projectPoints(object_points, r_vec, t_vec, intrinsics, dist_coeffs, pixels);
        return pixels;
    };

    const size_t count = object_points.size();
    Eigen::MatrixXd jacobian(2 * count, 6);
    constexpr double step = 1e-6;
    for (int axis = 0; axis < 6; ++axis) {
        Eigen::Matrix<double, 6, 1> delta = Eigen::Matrix<double, 6, 1>::Zero();
        delta(axis) = step;
        const std::vector<cv::Point2d> plus = project(delta);
        const std::vector<cv::Point2d> minus = project(-delta);
        for (size_t i = 0; i < count; ++i) {
            jacobian(2 * i, axis) = (plus[i].x - minus[i].x) / (2.0 * step);
            jacobian(2 * i + 1, axis) = (plus[i].y - minus[i].y) / (2.0 * step);
        }
    }

    double squared_residuals = 0.0;
    const std::vector<cv::Point2d> solved = project(Eigen::Matrix<double, 6, 1>::Zero());
    for (size_t i = 0; i < count; ++i) {
        const cv::Point2d residual = image_points[i] - solved[i];
        squared_residuals += residual.dot(residual);
    }
    const double variance = std::max(corner_noise_px * corner_noise_px,
                                     squared_residuals / static_cast<double>(2 * count - 6));

    const PoseCovariance information = jacobian.transpose() * jacobian;
    const Eigen::SelfAdjointEigenSolver<PoseCovariance> solver(information);
    const auto &values = solver.eigenvalues();  // ascending
    if (solver.info() != Eigen::Success || !(values(0) > values(5) * 1e-12)) {
        return std::nullopt;
    }
    return PoseCovariance(variance * solver.eigenvectors() * values.cwiseInverse().asDiagonal() *
                          solver.eigenvectors().transpose());
}

}  // namespace landmark_detector
