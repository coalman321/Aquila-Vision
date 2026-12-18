#pragma once

#include <Eigen/Geometry>
#include <map>
#include <opencv2/core.hpp>
#include <optional>
#include <string>
#include <vector>

#include <rclcpp/logging.hpp>

#include "detector_lib/detected_tag.hpp"
#include "detector_lib/pose_covariance.hpp"

namespace landmark_detector {

/// Which solutions to produce from each frame's detected corners
enum class DetectorMode {
    SINGLE_TAG,  ///< each detected tag's own pose
    MULTI_TAG,   ///< one camera pose in the map from every detected tag that has a known map pose
    FUSED,       ///< both of the above, from the same corners
};

/// @return the mode named by text (SINGLE_TAG, MULTI_TAG or FUSED), or nullopt if it names none
std::optional<DetectorMode> parseDetectorMode(const std::string &text);

enum class SolutionKind {
    SINGLE_TAG,  ///< the pose is the tag's transform in the camera frame
    MULTI_TAG,   ///< the pose is the camera's transform in the map frame
};

/// One candidate pose for a detection
struct PoseHypothesis {
    Eigen::Isometry3d pose = Eigen::Isometry3d::Identity();
    double reprojection_error_px = 0.0;  ///< RMS distance between the detected and reprojected corners
    double score = 1.0;                  ///< Probability that this is the correct pose, see ambiguityScore
};

/// The result of solving one tag, or all of the mapped tags together
struct TagSolution {
    SolutionKind kind = SolutionKind::SINGLE_TAG;
    /// Image corners of every tag the solution came from: one for a single tag, all the mapped ones for multitag
    std::map<int, std::vector<cv::Point2d>> tag_corners;
    /// Candidate poses, best first. A single tag has both IPPE_SQUARE solutions, multitag only one.
    std::vector<PoseHypothesis> hypotheses;
    /// Single tag only: best reprojection error over the alternate's. Near 0 is unambiguous, near 1 is a coin flip.
    double ambiguity = 0.0;
    /// Multitag only: covariance of the camera's pose in the map, see cameraPoseCovariance
    std::optional<PoseCovariance> pose_covariance;

    const Eigen::Isometry3d &pose() const { return hypotheses.front().pose; }
};

/// @brief Probability that the better of two IPPE solutions is the correct one
/// @details Treats each corner's error as Gaussian with deviation corner_noise_px and the two solutions as equally
///          likely beforehand. Errors well under the noise give a score near 0.5 whatever their ratio.
/// @param best_error_px RMS reprojection error of the better solution
/// @param alternate_error_px RMS reprojection error of the other solution
/// @param num_points the number of corners the errors were taken over
/// @param corner_noise_px standard deviation of a detected corner, in pixels
double ambiguityScore(double best_error_px, double alternate_error_px, size_t num_points, double corner_noise_px);

/// The 3d corners of a tag, in the order the detector reports them
class Corners3d {
   public:
    Corners3d(Eigen::Isometry3d pose, double tag_size);

    std::vector<cv::Point3d> getCorners();

   private:
    std::vector<cv::Point3d> corners_;
};

/// @brief Turns detected tag corners into poses. CPU only, so it can be tested without a camera or GPU.
class TagSolver {
   public:
    /// @param intrinsics the 3x3 camera matrix
    /// @param dist_coeffs the distortion coefficients
    /// @param tag_size edge length of the tags, used for single tag solves
    /// @param corner_noise_px standard deviation of a detected corner, floors the covariance and sets the scores
    TagSolver(cv::Mat intrinsics, cv::Mat dist_coeffs, double tag_size, double corner_noise_px);

    /// @brief Solves one frame
    /// @param mode which solutions to produce
    /// @param tags the tags found in the frame
    /// @return a SINGLE_TAG detection for every tag the mode asks for and that solved, in input order, then at most
    ///         one MULTI_TAG detection. Multitag only uses tags that are in the cache.
    std::vector<TagSolution> solve(DetectorMode mode, const std::vector<DetectedTag> &tags);

    /// @brief Adds a tag with a known pose in the map, replacing any earlier pose for the same ID
    /// @param tag_id the ID of the tag
    /// @param pose the 3d pose of the tag in the map
    /// @param tag_size the size of the tag edge length
    void addTagToCache(int tag_id, Eigen::Isometry3d pose, double tag_size);

    void removeTagFromCache(int tag_id);

    std::vector<int> getCachedTagIds() const;

   private:
    std::optional<TagSolution> solveSingle(const DetectedTag &tag);
    std::optional<TagSolution> solveMulti(const std::vector<DetectedTag> &tags);

    cv::Mat intrinsics_;
    cv::Mat dist_coeffs_;
    double tag_size_;
    double corner_noise_px_;

    std::map<int, Corners3d> tag_corners_cache_;  ///< 3d tag corners in the map, by tag ID

    rclcpp::Logger logger_ = rclcpp::get_logger("april_detector.TagSolver");
};

}  // namespace landmark_detector
