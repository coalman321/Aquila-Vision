// Checks TagSolver in each detector mode on corners projected from known poses. CPU only.
#include <gtest/gtest.h>

#include <Eigen/Core>
#include <Eigen/Geometry>
#include <cmath>
#include <opencv2/calib3d.hpp>
#include <opencv2/core/eigen.hpp>
#include <vector>

#include "detector_lib/tag_solver.hpp"

namespace {

using landmark_detector::DetectedTag;
using landmark_detector::SolutionKind;
using landmark_detector::DetectorMode;
using landmark_detector::TagSolution;

constexpr double kTagSize = 0.16;
constexpr double kNoise = 0.5;

cv::Mat Intrinsics() { return (cv::Mat_<double>(3, 3) << 600, 0, 320, 0, 600, 240, 0, 0, 1); }
cv::Mat NoDistortion() { return cv::Mat::zeros(5, 1, CV_64F); }

// A tag whose plane faces roughly along +z, turned about the vertical by yaw
Eigen::Isometry3d TagPose(double x, double y, double z, double yaw) {
    Eigen::Isometry3d pose = Eigen::Isometry3d::Identity();
    pose.translation() = Eigen::Vector3d(x, y, z);
    pose.linear() = (Eigen::AngleAxisd(-M_PI / 2.0 + yaw, Eigen::Vector3d::UnitY())).toRotationMatrix();
    return pose;
}

// Projects a tag's corners into the camera, where object_to_cam takes the corners' frame into the camera's
std::vector<cv::Point2d> Project(const Eigen::Isometry3d &tag_in_object, const Eigen::Isometry3d &object_to_cam) {
    cv::Mat rot_mat, r_vec, t_vec;
    cv::eigen2cv(Eigen::Matrix3d(object_to_cam.rotation()), rot_mat);
    cv::eigen2cv(Eigen::Vector3d(object_to_cam.translation()), t_vec);
    cv::Rodrigues(rot_mat, r_vec);
    std::vector<cv::Point2d> corners;
    cv::projectPoints(landmark_detector::Corners3d(tag_in_object, kTagSize).getCorners(), r_vec, t_vec, Intrinsics(),
                      NoDistortion(), corners);
    return corners;
}

double AngleBetween(const Eigen::Isometry3d &a, const Eigen::Isometry3d &b) {
    return Eigen::AngleAxisd(a.rotation().transpose() * b.rotation()).angle();
}

class TagSolverTest : public ::testing::Test {
   protected:
    TagSolverTest() : solver_(Intrinsics(), NoDistortion(), kTagSize, kNoise) {
        // tags 1 and 2 are mapped, 3 is not
        map_tags_[1] = TagPose(-0.4, 0.0, 2.0, 0.3);
        map_tags_[2] = TagPose(0.5, 0.1, 2.3, -0.2);
        map_tags_[3] = TagPose(0.0, -0.3, 1.8, 0.1);
        solver_.addTagToCache(1, map_tags_[1], kTagSize);
        solver_.addTagToCache(2, map_tags_[2], kTagSize);

        camera_in_map_ = Eigen::Isometry3d::Identity();
        camera_in_map_.translation() = Eigen::Vector3d(0.1, -0.05, 0.0);
        camera_in_map_.linear() = Eigen::AngleAxisd(0.05, Eigen::Vector3d::UnitY()).toRotationMatrix();

        for (const auto &[id, pose] : map_tags_) {
            tags_.push_back({ id, Project(pose, camera_in_map_.inverse()) });
        }
    }

    landmark_detector::TagSolver solver_;
    std::map<int, Eigen::Isometry3d> map_tags_;
    Eigen::Isometry3d camera_in_map_;
    std::vector<DetectedTag> tags_;
};

const TagSolution *Multi(const std::vector<TagSolution> &detections) {
    const TagSolution *found = nullptr;
    for (const TagSolution &detection : detections) {
        if (detection.kind == SolutionKind::MULTI_TAG) {
            EXPECT_EQ(found, nullptr) << "more than one multitag detection";
            found = &detection;
        }
    }
    return found;
}

std::vector<const TagSolution *> Singles(const std::vector<TagSolution> &detections) {
    std::vector<const TagSolution *> found;
    for (const TagSolution &detection : detections) {
        if (detection.kind == SolutionKind::SINGLE_TAG) {
            found.push_back(&detection);
        }
    }
    return found;
}

void ExpectSinglePoses(const std::vector<const TagSolution *> &singles, const std::map<int, Eigen::Isometry3d> &map_tags,
                       const Eigen::Isometry3d &camera_in_map) {
    for (const TagSolution *single : singles) {
        ASSERT_EQ(single->tag_corners.size(), 1u);
        const int id = single->tag_corners.begin()->first;
        const Eigen::Isometry3d truth = camera_in_map.inverse() * map_tags.at(id);

        ASSERT_FALSE(single->hypotheses.empty());
        EXPECT_LT((single->pose().translation() - truth.translation()).norm(), 1e-3) << "tag " << id;
        EXPECT_LT(AngleBetween(single->pose(), truth), 1e-3) << "tag " << id;
    }
}

TEST_F(TagSolverTest, SingleTagModeSolvesEveryTagAndNoMultitag) {
    const std::vector<TagSolution> detections = solver_.solve(DetectorMode::SINGLE_TAG, tags_);

    EXPECT_EQ(Multi(detections), nullptr);
    const auto singles = Singles(detections);
    ASSERT_EQ(singles.size(), 3u);  // the unmapped tag too
    ExpectSinglePoses(singles, map_tags_, camera_in_map_);
}

TEST_F(TagSolverTest, SingleTagHypothesesAreScored) {
    const std::vector<TagSolution> detections = solver_.solve(DetectorMode::SINGLE_TAG, tags_);
    const TagSolution *single = Singles(detections).front();

    ASSERT_EQ(single->hypotheses.size(), 2u);
    EXPECT_NEAR(single->hypotheses[0].score + single->hypotheses[1].score, 1.0, 1e-12);
    EXPECT_GE(single->hypotheses[0].score, 0.5);
    EXPECT_LE(single->hypotheses[0].reprojection_error_px, single->hypotheses[1].reprojection_error_px);
    EXPECT_GE(single->ambiguity, 0.0);
    EXPECT_LE(single->ambiguity, 1.0);
    EXPECT_FALSE(single->pose_covariance.has_value());
}

TEST_F(TagSolverTest, MultiTagModeSolvesTheCameraFromMappedTagsOnly) {
    const std::vector<TagSolution> detections = solver_.solve(DetectorMode::MULTI_TAG, tags_);

    EXPECT_TRUE(Singles(detections).empty());
    const TagSolution *multi = Multi(detections);
    ASSERT_NE(multi, nullptr);

    EXPECT_EQ(multi->tag_corners.size(), 2u);
    EXPECT_EQ(multi->tag_corners.count(1), 1u);
    EXPECT_EQ(multi->tag_corners.count(2), 1u);

    ASSERT_EQ(multi->hypotheses.size(), 1u);
    EXPECT_LT((multi->pose().translation() - camera_in_map_.translation()).norm(), 1e-3);
    EXPECT_LT(AngleBetween(multi->pose(), camera_in_map_), 1e-3);
    EXPECT_LT(multi->hypotheses[0].reprojection_error_px, 1e-3);
    EXPECT_DOUBLE_EQ(multi->hypotheses[0].score, 1.0);

    ASSERT_TRUE(multi->pose_covariance.has_value());
    for (int i = 0; i < 6; i++) {
        EXPECT_GT((*multi->pose_covariance)(i, i), 0.0);
    }
}

TEST_F(TagSolverTest, FusedModeReportsAllSinglesAndTheMultitagSolution) {
    const std::vector<TagSolution> detections = solver_.solve(DetectorMode::FUSED, tags_);

    const auto singles = Singles(detections);
    ASSERT_EQ(singles.size(), 3u);
    ExpectSinglePoses(singles, map_tags_, camera_in_map_);

    const TagSolution *multi = Multi(detections);
    ASSERT_NE(multi, nullptr);
    EXPECT_EQ(multi->tag_corners.size(), 2u);
    EXPECT_LT((multi->pose().translation() - camera_in_map_.translation()).norm(), 1e-3);
}

TEST_F(TagSolverTest, FusedModeMatchesTheSeparateModes) {
    const auto fused = solver_.solve(DetectorMode::FUSED, tags_);
    const auto single_only = solver_.solve(DetectorMode::SINGLE_TAG, tags_);
    const auto multi_only = solver_.solve(DetectorMode::MULTI_TAG, tags_);

    ASSERT_EQ(Singles(fused).size(), Singles(single_only).size());
    for (size_t i = 0; i < single_only.size(); i++) {
        EXPECT_EQ(Singles(fused)[i]->pose().matrix(), single_only[i].pose().matrix());
    }
    EXPECT_EQ(Multi(fused)->pose().matrix(), Multi(multi_only)->pose().matrix());
}

TEST_F(TagSolverTest, NoMappedTagsMeansNoMultitagButStillSingles) {
    solver_.removeTagFromCache(1);
    solver_.removeTagFromCache(2);

    EXPECT_TRUE(solver_.solve(DetectorMode::MULTI_TAG, tags_).empty());

    const std::vector<TagSolution> fused = solver_.solve(DetectorMode::FUSED, tags_);
    EXPECT_EQ(Multi(fused), nullptr);
    EXPECT_EQ(Singles(fused).size(), 3u);
}

TEST_F(TagSolverTest, EmptyFrameHasNoDetections) {
    for (DetectorMode mode : { DetectorMode::SINGLE_TAG, DetectorMode::MULTI_TAG, DetectorMode::FUSED }) {
        EXPECT_TRUE(solver_.solve(mode, {}).empty());
    }
}

TEST_F(TagSolverTest, RepeatedIdsAreLeftOutOfTheMultitagSolve) {
    // a second, wrong detection of tag 1, well away from the real one
    std::vector<DetectedTag> tags = tags_;
    tags.push_back({ 1, Project(TagPose(0.8, 0.4, 1.5, 0.0), camera_in_map_.inverse()) });

    const std::vector<TagSolution> solutions = solver_.solve(DetectorMode::FUSED, tags);

    // only tag 2 is left to solve from, and it still gives the right camera
    const TagSolution *multi = Multi(solutions);
    ASSERT_NE(multi, nullptr);
    EXPECT_EQ(multi->tag_corners.size(), 1u);
    EXPECT_EQ(multi->tag_corners.count(2), 1u);
    EXPECT_LT((multi->pose().translation() - camera_in_map_.translation()).norm(), 1e-3);

    // single tag solves are per detection, so both copies of tag 1 are still reported
    int tag_one_count = 0;
    for (const TagSolution *single : Singles(solutions)) {
        tag_one_count += single->tag_corners.count(1);
    }
    EXPECT_EQ(tag_one_count, 2);
}

TEST_F(TagSolverTest, CacheUpdatesReplaceThePose) {
    solver_.addTagToCache(1, Eigen::Isometry3d::Identity(), kTagSize);
    EXPECT_EQ(solver_.getCachedTagIds(), (std::vector<int>{ 1, 2 }));

    // tag 1 is no longer where the corners were projected from, so the camera is no longer recovered
    const std::vector<TagSolution> detections = solver_.solve(DetectorMode::MULTI_TAG, tags_);
    const TagSolution *multi = Multi(detections);
    ASSERT_NE(multi, nullptr);
    EXPECT_GT((multi->pose().translation() - camera_in_map_.translation()).norm(), 1e-2);
}

TEST(AmbiguityScoreTest, ReflectsTheErrorsAgainstTheNoise) {
    // clear winner against 0.5 px of noise
    EXPECT_NEAR(landmark_detector::ambiguityScore(0.3, 0.6, 4, 0.5), 0.8966, 1e-3);
    // both errors well under the noise, so the flip can't be told apart
    EXPECT_NEAR(landmark_detector::ambiguityScore(0.1, 0.2, 4, 0.5), 0.5597, 1e-3);
    // equal errors are a coin flip
    EXPECT_DOUBLE_EQ(landmark_detector::ambiguityScore(0.4, 0.4, 4, 0.5), 0.5);
    // huge gaps saturate rather than overflow
    EXPECT_DOUBLE_EQ(landmark_detector::ambiguityScore(0.0, 1e3, 4, 0.01), 1.0);
}

TEST(DetectorModeTest, ParsesNamesAndRejectsOthers) {
    EXPECT_EQ(landmark_detector::parseDetectorMode("SINGLE_TAG"), DetectorMode::SINGLE_TAG);
    EXPECT_EQ(landmark_detector::parseDetectorMode("MULTI_TAG"), DetectorMode::MULTI_TAG);
    EXPECT_EQ(landmark_detector::parseDetectorMode("FUSED"), DetectorMode::FUSED);
    EXPECT_FALSE(landmark_detector::parseDetectorMode("fused").has_value());
    EXPECT_FALSE(landmark_detector::parseDetectorMode("").has_value());
}

}  // namespace
