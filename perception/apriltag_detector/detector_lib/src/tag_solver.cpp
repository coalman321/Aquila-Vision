#include "detector_lib/tag_solver.hpp"

#include <Eigen/Core>
#include <Eigen/Dense>
#include <cmath>
#include <opencv2/calib3d.hpp>
#include <opencv2/core/eigen.hpp>
#include <optional>

namespace landmark_detector {

std::optional<DetectorMode> parseDetectorMode(const std::string &text) {
    if (text == "SINGLE_TAG") {
        return DetectorMode::SINGLE_TAG;
    }
    if (text == "MULTI_TAG") {
        return DetectorMode::MULTI_TAG;
    }
    if (text == "FUSED") {
        return DetectorMode::FUSED;
    }
    return std::nullopt;
}

double ambiguityScore(double best_error_px, double alternate_error_px, size_t num_points, double corner_noise_px) {
    if (corner_noise_px <= 0.0) {
        return best_error_px < alternate_error_px ? 1.0 : 0.5;
    }
    // log likelihood ratio of the best solution over the alternate, from their sums of squared errors
    const double n = static_cast<double>(num_points);
    const double log_ratio = n * (alternate_error_px * alternate_error_px - best_error_px * best_error_px) /
                             (2.0 * corner_noise_px * corner_noise_px);
    return 1.0 / (1.0 + std::exp(-log_ratio));
}

Corners3d::Corners3d(Eigen::Isometry3d pose, double tag_size) {
    const double half_size = tag_size / 2.0;

    // order the algorithm expects the corners in: bottom left, bottom right, top right, top left
    const std::vector<Eigen::Vector3d> corners = { Eigen::Vector3d(0.0, -half_size, -half_size),
                                                   Eigen::Vector3d(0.0, half_size, -half_size),
                                                   Eigen::Vector3d(0.0, half_size, half_size),
                                                   Eigen::Vector3d(0.0, -half_size, half_size) };

    corners_.reserve(corners.size());
    for (const auto &corner : corners) {
        const Eigen::Vector3d transformed_corner = pose * corner;
        corners_.emplace_back(transformed_corner.x(), transformed_corner.y(), transformed_corner.z());
    }
}

std::vector<cv::Point3d> Corners3d::getCorners() { return corners_; }

namespace {

Eigen::Isometry3d toIsometry(const cv::Mat &r_vec, const cv::Mat &t_vec) {
    cv::Mat rot_mat;
    cv::Rodrigues(r_vec, rot_mat);
    Eigen::Matrix3d rotation;
    Eigen::Vector3d translation;
    cv::cv2eigen(rot_mat, rotation);
    cv::cv2eigen(t_vec, translation);

    Eigen::Isometry3d transform = Eigen::Isometry3d::Identity();
    transform.linear() = rotation;
    transform.translation() = translation;
    return transform;
}

}  // namespace

TagSolver::TagSolver(cv::Mat intrinsics, cv::Mat dist_coeffs, double tag_size, double corner_noise_px)
    : intrinsics_(std::move(intrinsics)),
      dist_coeffs_(std::move(dist_coeffs)),
      tag_size_(tag_size),
      corner_noise_px_(corner_noise_px) {}

std::vector<TagSolution> TagSolver::solve(DetectorMode mode, const std::vector<DetectedTag> &tags) {
    std::vector<TagSolution> solutions;

    if (mode != DetectorMode::MULTI_TAG) {
        solutions.reserve(tags.size() + 1);
        for (const DetectedTag &tag : tags) {
            if (tag.corners.size() != 4) {
                RCLCPP_ERROR(logger_, "Tag %d has %lu corners, expected 4. Skipping.", tag.id, tag.corners.size());
                continue;
            }
            if (std::optional<TagSolution> solution = solveSingle(tag)) {
                solutions.push_back(std::move(*solution));
            }
        }
    }

    if (mode != DetectorMode::SINGLE_TAG) {
        if (std::optional<TagSolution> solution = solveMulti(tags)) {
            solutions.push_back(std::move(*solution));
        }
    }

    return solutions;
}

std::optional<TagSolution> TagSolver::solveSingle(const DetectedTag &tag) {
    const double h = tag_size_ / 2.0;
    // IPPE_SQUARE requires exactly these points in this order
    const std::vector<cv::Point3d> square = { { -h, h, 0 }, { h, h, 0 }, { h, -h, 0 }, { -h, -h, 0 } };

    std::vector<cv::Mat> r_vecs, t_vecs;
    std::vector<double> errors;
    try {
        cv::solvePnPGeneric(square, tag.corners, intrinsics_, dist_coeffs_, r_vecs, t_vecs, false,
                            cv::SOLVEPNP_IPPE_SQUARE, cv::noArray(), cv::noArray(), errors);
    } catch (const cv::Exception &e) {
        RCLCPP_WARN(logger_, "PnP failed for tag %d, skipping: %s", tag.id, e.what());
        return std::nullopt;
    }
    if (r_vecs.empty() || errors.size() != r_vecs.size()) {
        return std::nullopt;
    }

    // rows are the square's x, y and z axes in the tag frame (see Corners3d)
    Eigen::Matrix3d tag_to_square;
    tag_to_square << 0, 1, 0, 0, 0, -1, -1, 0, 0;

    TagSolution solution;
    solution.kind = SolutionKind::SINGLE_TAG;
    solution.tag_corners.emplace(tag.id, tag.corners);

    // solutions come back sorted, lowest reprojection error first
    for (size_t i = 0; i < r_vecs.size(); i++) {
        PoseHypothesis hypothesis;
        hypothesis.pose = toIsometry(r_vecs[i], t_vecs[i]);
        hypothesis.pose.linear() = hypothesis.pose.linear() * tag_to_square;
        hypothesis.reprojection_error_px = errors[i];
        solution.hypotheses.push_back(hypothesis);
    }

    if (solution.hypotheses.size() > 1) {
        const double best = errors[0], alternate = errors[1];
        solution.ambiguity = alternate > 0.0 ? best / alternate : 0.0;
        const double score = ambiguityScore(best, alternate, tag.corners.size(), corner_noise_px_);
        solution.hypotheses[0].score = score;
        solution.hypotheses[1].score = 1.0 - score;
        solution.hypotheses.resize(2);
    }

    RCLCPP_DEBUG(logger_, "Tag %d range %.2f, ambiguity %.2f", tag.id, solution.pose().translation().norm(),
                 solution.ambiguity);
    return std::make_optional(solution);
}

std::optional<TagSolution> TagSolver::solveMulti(const std::vector<DetectedTag> &tags) {
    TagSolution solution;
    solution.kind = SolutionKind::MULTI_TAG;

    std::vector<cv::Point2d> image_points;
    std::vector<cv::Point3d> tag_points;
    image_points.reserve(tags.size() * 4);
    tag_points.reserve(tags.size() * 4);

    // The map has one pose per ID, so a repeated ID is a misread and we can't tell which copy is the real tag
    std::map<int, int> id_counts;
    for (const DetectedTag &tag : tags) {
        id_counts[tag.id]++;
    }

    for (const DetectedTag &tag : tags) {
        if (id_counts.at(tag.id) > 1) {
            RCLCPP_DEBUG(logger_, "Tag ID %d detected %d times, skipping all of them", tag.id, id_counts.at(tag.id));
            continue;
        }
        auto cached = tag_corners_cache_.find(tag.id);
        if (cached == tag_corners_cache_.end()) {
            RCLCPP_DEBUG(logger_, "Tag ID %d not found in corner cache, skipping", tag.id);
            continue;
        }
        if (tag.corners.size() != 4) {
            RCLCPP_ERROR(logger_, "Tag %d has %lu corners, expected 4. Skipping.", tag.id, tag.corners.size());
            continue;
        }

        solution.tag_corners.emplace(tag.id, tag.corners);
        const std::vector<cv::Point3d> cached_corners = cached->second.getCorners();
        tag_points.insert(tag_points.end(), cached_corners.begin(), cached_corners.end());
        image_points.insert(image_points.end(), tag.corners.begin(), tag.corners.end());
    }

    // nothing to solve from, report it the same as seeing no cached tags
    if (tag_points.empty()) {
        return std::nullopt;
    }

    RCLCPP_DEBUG(logger_, "Solving for multitag pose with %lu points", tag_points.size());
    cv::Mat r_vec(3, 1, CV_64F, 0.0);
    cv::Mat t_vec(3, 1, CV_64F, 0.0);
    try {
        cv::solvePnP(tag_points, image_points, intrinsics_, dist_coeffs_, r_vec, t_vec, false, cv::SOLVEPNP_SQPNP);
        // the covariance assumes the pose is at the reprojection error's minimum
        cv::solvePnPRefineLM(tag_points, image_points, intrinsics_, dist_coeffs_, r_vec, t_vec);
    } catch (const cv::Exception &e) {
        // SQPnP asserts on degenerate input, e.g. a tag only a few pixels across
        RCLCPP_WARN(logger_, "PnP failed for %lu points, skipping: %s", image_points.size(), e.what());
        return std::nullopt;
    }

    // https://docs.opencv.org/4.x/d5/d1f/calib3d_solvePnP.html
    const Eigen::Isometry3d map_to_cam = toIsometry(r_vec, t_vec);

    std::vector<cv::Point2d> reprojected;
    cv::projectPoints(tag_points, r_vec, t_vec, intrinsics_, dist_coeffs_, reprojected);

    PoseHypothesis hypothesis;
    hypothesis.pose = map_to_cam.inverse();
    hypothesis.reprojection_error_px = std::sqrt(cv::norm(reprojected, image_points, cv::NORM_L2SQR) /
                                                 static_cast<double>(image_points.size()));
    solution.hypotheses.push_back(hypothesis);

    solution.pose_covariance =
        cameraPoseCovariance(map_to_cam, tag_points, image_points, intrinsics_, dist_coeffs_, corner_noise_px_);
    return solution;
}

void TagSolver::addTagToCache(int tag_id, Eigen::Isometry3d pose, double tag_size) {
    RCLCPP_DEBUG(logger_, "Adding tag ID %d to corner cache", tag_id);
    tag_corners_cache_.insert_or_assign(tag_id, Corners3d(pose, tag_size));
}

void TagSolver::removeTagFromCache(int tag_id) { tag_corners_cache_.erase(tag_id); }

std::vector<int> TagSolver::getCachedTagIds() const {
    std::vector<int> tag_ids;
    for (const auto &entry : tag_corners_cache_) {
        tag_ids.push_back(entry.first);
    }
    return tag_ids;
}

}  // namespace landmark_detector
