// Checks cameraPoseCovariance against the scatter of many solves on noisy corners. CPU only.
#include <gtest/gtest.h>

#include <Eigen/Dense>
#include <cmath>
#include <opencv2/calib3d.hpp>
#include <opencv2/core/eigen.hpp>
#include <random>
#include <vector>

#include "detector_lib/pose_covariance.hpp"

namespace {

// Two 0.16 m tags on the plane x = 3 of the world, the second set back so the points aren't coplanar.
std::vector<cv::Point3d> Tags() {
    std::vector<cv::Point3d> points;
    for (const auto &[x, y] : { std::pair{ 3.0, -0.5 }, std::pair{ 3.3, 0.5 } }) {
        for (const auto &[dy, dz] : { std::pair{ -0.08, -0.08 }, std::pair{ 0.08, -0.08 }, std::pair{ 0.08, 0.08 },
                                      std::pair{ -0.08, 0.08 } }) {
            points.emplace_back(x, y + dy, dz);
        }
    }
    return points;
}

TEST(PoseCovarianceTest, MatchesScatterOfNoisySolves) {
    const std::vector<cv::Point3d> points = Tags();
    const cv::Mat intrinsics = (cv::Mat_<double>(3, 3) << 600, 0, 320, 0, 600, 240, 0, 0, 1);
    const cv::Mat distortion = cv::Mat::zeros(5, 1, CV_64F);
    constexpr double kNoise = 0.3;

    // camera optical axes (right, down, forward) in a world with x forward and z up
    Eigen::Matrix3d cam_axes;
    cam_axes << 0, 0, 1, -1, 0, 0, 0, -1, 0;
    Eigen::Isometry3d cam_in_world = Eigen::Isometry3d::Identity();
    cam_in_world.linear() = Eigen::AngleAxisd(0.2, Eigen::Vector3d::UnitZ()) * cam_axes;
    cam_in_world.translation() = Eigen::Vector3d(0.5, -0.6, 0.3);
    const Eigen::Isometry3d world_to_cam = cam_in_world.inverse();

    cv::Mat rot_mat, r_vec, t_vec;
    cv::eigen2cv(Eigen::Matrix3d(world_to_cam.rotation()), rot_mat);
    cv::eigen2cv(Eigen::Vector3d(world_to_cam.translation()), t_vec);
    cv::Rodrigues(rot_mat, r_vec);
    std::vector<cv::Point2d> exact;
    cv::projectPoints(points, r_vec, t_vec, intrinsics, distortion, exact);

    const auto covariance = landmark_detector::cameraPoseCovariance(world_to_cam, points, exact, intrinsics,
                                                                    distortion, kNoise);
    ASSERT_TRUE(covariance.has_value());

    std::mt19937 rng(971);
    std::normal_distribution<double> noise(0.0, kNoise);
    Eigen::Matrix<double, 6, 1> sum_squares = Eigen::Matrix<double, 6, 1>::Zero();
    constexpr int kTrials = 2000;
    for (int trial = 0; trial < kTrials; trial++) {
        std::vector<cv::Point2d> noisy = exact;
        for (cv::Point2d &p : noisy) {
            p.x += noise(rng);
            p.y += noise(rng);
        }
        cv::Mat r = r_vec.clone(), t = t_vec.clone();
        cv::solvePnPRefineLM(points, noisy, intrinsics, distortion, r, t);
        cv::Mat solved_rot;
        cv::Rodrigues(r, solved_rot);
        Eigen::Matrix3d rotation;
        Eigen::Vector3d translation;
        cv::cv2eigen(solved_rot, rotation);
        cv::cv2eigen(t, translation);

        const Eigen::Matrix3d solved_cam_rotation = rotation.transpose();
        const Eigen::AngleAxisd turn(solved_cam_rotation * cam_in_world.rotation().transpose());
        Eigen::Matrix<double, 6, 1> error;
        error << -solved_cam_rotation * translation - cam_in_world.translation(), turn.angle() * turn.axis();
        sum_squares += error.cwiseProduct(error);
    }

    for (int axis = 0; axis < 6; axis++) {
        const double measured = std::sqrt(sum_squares(axis) / kTrials);
        const double predicted = std::sqrt((*covariance)(axis, axis));
        EXPECT_NEAR(predicted / measured, 1.0, 0.15) << "axis " << axis;
    }
}

TEST(PoseCovarianceTest, TooFewPointsHasNoCovariance) {
    const cv::Mat intrinsics = (cv::Mat_<double>(3, 3) << 600, 0, 320, 0, 600, 240, 0, 0, 1);
    const cv::Mat distortion = cv::Mat::zeros(5, 1, CV_64F);
    EXPECT_FALSE(landmark_detector::cameraPoseCovariance(Eigen::Isometry3d::Identity(), {}, {}, intrinsics,
                                                         distortion, 0.5)
                     .has_value());
}

}  // namespace
