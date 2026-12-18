#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <rclcpp/rclcpp.hpp>
#include <string>
#include <vector>

#include "basin/node_core/node_params.hpp"

using basin::node_core::NodeParams;

namespace {

class NodeParamsTest : public ::testing::Test {
   protected:
    static void SetUpTestSuite() {
        if (!rclcpp::ok()) {
            rclcpp::init(0, nullptr);
        }
    }

    static void TearDownTestSuite() { rclcpp::shutdown(); }

    /// Makes a node with the given parameter overrides, as a parameter file would set them
    void makeNode(const std::vector<rclcpp::Parameter>& overrides = {}) {
        node_ = std::make_shared<rclcpp::Node>("node_params_test", rclcpp::NodeOptions().parameter_overrides(overrides));
        params_ = std::make_unique<NodeParams>(node_.get());
    }

    rclcpp::Node::SharedPtr node_;
    std::unique_ptr<NodeParams> params_;
};

TEST_F(NodeParamsTest, SizeTDefaultIsDeclaredAsNonNegativeInteger) {
    makeNode();
    std::size_t window = 16;
    params_->createParam("window", window);

    EXPECT_EQ(window, 16u);
    EXPECT_EQ(node_->get_parameter("window").get_type(), rclcpp::ParameterType::PARAMETER_INTEGER);
    const auto descriptor = node_->describe_parameter("window");
    ASSERT_EQ(descriptor.integer_range.size(), 1u);
    EXPECT_EQ(descriptor.integer_range[0].from_value, 0);
}

TEST_F(NodeParamsTest, SizeTReadsOverride) {
    makeNode({ rclcpp::Parameter("window", 32) });
    std::size_t window = 16;
    params_->createParam("window", window);

    EXPECT_EQ(window, 32u);
}

TEST_F(NodeParamsTest, SizeTRejectsNegativeOverride) {
    makeNode({ rclcpp::Parameter("window", -1) });
    std::size_t window = 16;

    EXPECT_THROW(params_->createParam("window", window), rclcpp::exceptions::InvalidParameterValueException);
    EXPECT_EQ(window, 16u);
}

TEST_F(NodeParamsTest, SizeTRejectsNegativeSet) {
    makeNode();
    std::size_t window = 16;
    params_->createDynParam("window", window);

    EXPECT_FALSE(node_->set_parameter(rclcpp::Parameter("window", -5)).successful);
    EXPECT_EQ(node_->get_parameter("window").as_int(), 16);
    EXPECT_TRUE(node_->set_parameter(rclcpp::Parameter("window", 8)).successful);
}

TEST_F(NodeParamsTest, NarrowUnsignedRangeStopsAtTypeMax) {
    makeNode({ rclcpp::Parameter("small", 300) });
    uint8_t small = 4;

    EXPECT_THROW(params_->createParam("small", small), rclcpp::exceptions::InvalidParameterValueException);
}

TEST_F(NodeParamsTest, OtherTypesAreUnchanged) {
    makeNode({ rclcpp::Parameter("count", -3), rclcpp::Parameter("gain", 0.5) });
    int count = 1;
    double gain = 1.0;
    bool enabled = true;
    std::string name = "default";
    params_->createParam("count", count);
    params_->createParam("gain", gain);
    params_->createParam("enabled", enabled);
    params_->createParam("name", name);

    EXPECT_EQ(count, -3);
    EXPECT_DOUBLE_EQ(gain, 0.5);
    EXPECT_TRUE(enabled);
    EXPECT_EQ(name, "default");
    EXPECT_TRUE(node_->describe_parameter("count").integer_range.empty());
}

}  // namespace
