#pragma once

#include <cstdint>
#include <algorithm>
#include <functional>
#include <limits>
#include <rclcpp/node.hpp>
#include <rclcpp/parameter.hpp>
#include <rclcpp/parameter_event_handler.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace basin::node_core {

/// True for unsigned integer parameter types (size_t, uint32_t, ...). ROS stores integer parameters as
/// int64, so these are declared as int64 limited to [0, max of T] and converted back when read.
template <typename T>
inline constexpr bool IS_UNSIGNED_PARAM = std::is_integral_v<T> && std::is_unsigned_v<T> && !std::is_same_v<T, bool>;

class NodeParams {
   public:
    NodeParams(rclcpp::Node* node);

    /// @brief Declare and read a parameter with the given name and default value.
    /// @param name The name of the parameter. including path syntax
    /// @param var The variable to store the parameter value in
    template <typename T>
    void createParam(const std::string& name, T& var) {
        declareParam(name, var);
        var = readParam<T>(node_->get_parameter(name));
    }

    /// @brief Declare, read, and subscribe to updates for a parameter with the given name and default value.
    /// @param name The name of the parameter. including path syntax
    /// @param var The variable to store the parameter value in. Will be updated on parameter changes.
    template <typename T>
    void createDynParam(const std::string& name, T& var) {
        declareParam(name, var);
        var = readParam<T>(node_->get_parameter(name));
        auto cb = [&var, name, this](const rclcpp::Parameter& p) {
            var = readParam<T>(p);
            RCLCPP_DEBUG(node_->get_logger(), "param update for %s", name.c_str());
        };
        param_callbacks_.push_back(update_handler_->add_parameter_callback(name, cb));
    }

    /// @brief A version of dyn_param that takes a callback to be called on parameter updates
    /// @param name The name of the parameter. including path syntax
    /// @param var The variable to store the parameter value in. Will be updated on parameter changes.
    /// @param callback The callback to be called on parameter updates
    template <typename T>
    void createDynParamCb(const std::string& name, T& var, std::function<void()> callback) {
        declareParam(name, var);
        var = readParam<T>(node_->get_parameter(name));
        auto cb = [&var, callback](const rclcpp::Parameter& p) {
            var = readParam<T>(p);
            callback();
        };
        param_callbacks_.push_back(update_handler_->add_parameter_callback(name, cb));
    }

    /// @brief function to get unique immediate subkeys from a master key in the params file
    /// @param node the node to get the parameters from
    /// @param prefix the master key to search under
    /// @return a vector of unique immediate subkeys under the master key
    inline std::vector<std::string> getSubkeys(const std::string& prefix) {
        const auto& overrides = node_->get_node_parameters_interface()->get_parameter_overrides();
        std::set<std::string> keys;
        const std::string search = prefix + ".";
        for (const auto& [param_name, value] : overrides) {
            if (param_name.rfind(search, 0) == 0) {
                std::string remainder = param_name.substr(search.size());
                auto dot_pos = remainder.find('.');
                keys.insert(dot_pos != std::string::npos ? remainder.substr(0, dot_pos) : remainder);
            }
        }
        return { keys.begin(), keys.end() };
    }

   protected:
    /// Declares name with var as its default, unless it is already declared
    template <typename T>
    void declareParam(const std::string& name, const T& var) {
        if (node_->has_parameter(name)) {
            return;
        }
        if constexpr (IS_UNSIGNED_PARAM<T>) {
            constexpr uint64_t max_value = std::min<uint64_t>(std::numeric_limits<T>::max(),
                                                              std::numeric_limits<int64_t>::max());
            if (static_cast<uint64_t>(var) > max_value) {
                throw std::invalid_argument("Default for parameter " + name + " does not fit in an int64");
            }

            // The range makes ROS reject negative values from parameter files and later sets
            rcl_interfaces::msg::IntegerRange range;
            range.from_value = 0;
            range.to_value = static_cast<int64_t>(max_value);
            range.step = 0;
            rcl_interfaces::msg::ParameterDescriptor descriptor;
            descriptor.integer_range.push_back(range);
            node_->declare_parameter(name, rclcpp::ParameterValue(static_cast<int64_t>(var)), descriptor);
        } else {
            node_->declare_parameter(name, var);
        }
    }

    /// Reads a parameter as T, converting from the int64 ROS stores for unsigned types
    template <typename T>
    static T readParam(const rclcpp::Parameter& param) {
        if constexpr (IS_UNSIGNED_PARAM<T>) {
            const int64_t value = param.get_value<int64_t>();
            if (value < 0 || static_cast<uint64_t>(value) > std::numeric_limits<T>::max()) {
                throw std::out_of_range("Parameter " + param.get_name() + " value " + std::to_string(value) +
                                        " is out of range for its unsigned type");
            }
            return static_cast<T>(value);
        } else {
            return param.get_value<T>();
        }
    }

    rclcpp::Node* node_;
    std::shared_ptr<rclcpp::ParameterEventHandler> update_handler_;
    std::vector<rclcpp::ParameterCallbackHandle::SharedPtr> param_callbacks_;
};
}  // namespace basin::node_core
