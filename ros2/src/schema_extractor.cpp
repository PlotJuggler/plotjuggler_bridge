/*
 * Copyright (C) 2026 Davide Faconti
 *
 * This file is part of pj_bridge.
 *
 * pj_bridge is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * pj_bridge is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with pj_bridge. If not, see <https://www.gnu.org/licenses/>.
 */

#include "pj_bridge_ros2/schema_extractor.hpp"

#include <rclcpp/version.h>

#include <ament_index_cpp/get_package_share_directory.hpp>
#include <fstream>
#include <mutex>
#include <rclcpp/typesupport_helpers.hpp>
#include <rosidl_typesupport_introspection_cpp/field_types.hpp>
#include <rosidl_typesupport_introspection_cpp/message_introspection.hpp>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace pj_bridge {

namespace {
namespace introspection = rosidl_typesupport_introspection_cpp;

constexpr const char* kDefinitionSeparator =
    "================================================================================";
constexpr const char* kIntrospectionTypesupport = "rosidl_typesupport_introspection_cpp";

std::string builtin_type_name(uint8_t type_id) {
  switch (type_id) {
    case introspection::ROS_TYPE_BOOLEAN:
      return "bool";
    case introspection::ROS_TYPE_OCTET:
      return "byte";
    case introspection::ROS_TYPE_CHAR:
      return "char";
    case introspection::ROS_TYPE_FLOAT:
      return "float32";
    case introspection::ROS_TYPE_DOUBLE:
      return "float64";
    case introspection::ROS_TYPE_INT8:
      return "int8";
    case introspection::ROS_TYPE_UINT8:
      return "uint8";
    case introspection::ROS_TYPE_INT16:
      return "int16";
    case introspection::ROS_TYPE_UINT16:
      return "uint16";
    case introspection::ROS_TYPE_INT32:
      return "int32";
    case introspection::ROS_TYPE_UINT32:
      return "uint32";
    case introspection::ROS_TYPE_INT64:
      return "int64";
    case introspection::ROS_TYPE_UINT64:
      return "uint64";
    case introspection::ROS_TYPE_STRING:
      return "string";
    case introspection::ROS_TYPE_WSTRING:
      return "wstring";
    default:
      throw std::runtime_error("field type " + std::to_string(type_id) + " has no .msg equivalent");
  }
}

// "package/Type", the form .msg definitions use for nested types.
std::string definition_type_name(const introspection::MessageMembers& message) {
  const std::string message_namespace = message.message_namespace_;  // "package::action"
  return message_namespace.substr(0, message_namespace.find("::")) + "/" + message.message_name_;
}

// A bounded sequence has a length prefix on the wire and a fixed array does
// not, so "[<=N]" must not degrade to "[N]".
std::string array_suffix(const introspection::MessageMember& field) {
  if (!field.is_array_) {
    return "";
  }
  if (field.array_size_ == 0) {
    return "[]";
  }
  return (field.is_upper_bound_ ? "[<=" : "[") + std::to_string(field.array_size_) + "]";
}

// Definition rebuilt from the compiled type. Unlike the .msg file it has no
// comments or constants. Throws if the type or its typesupport is missing.
std::string definition_from_typesupport(const std::string& message_type) {
  auto library = rclcpp::get_typesupport_library(message_type, kIntrospectionTypesupport);
#if RCLCPP_VERSION_MAJOR >= 28  // Jazzy+
  const auto* root = rclcpp::get_message_typesupport_handle(message_type, kIntrospectionTypesupport, *library);
#else
  const auto* root = rclcpp::get_typesupport_handle(message_type, kIntrospectionTypesupport, *library);
#endif

  std::ostringstream output;
  std::vector<const introspection::MessageMembers*> messages = {
      static_cast<const introspection::MessageMembers*>(root->data)};
  std::unordered_set<std::string> seen;

  for (size_t i = 0; i < messages.size(); ++i) {  // grows as nested types are found
    const auto& message = *messages[i];
    if (i > 0) {
      output << "\n" << kDefinitionSeparator << "\nMSG: " << definition_type_name(message) << "\n";
    }
    for (uint32_t f = 0; f < message.member_count_; ++f) {
      const auto& field = message.members_[f];
      std::string type_name;
      if (field.type_id_ == introspection::ROS_TYPE_MESSAGE) {
        const auto* nested = static_cast<const introspection::MessageMembers*>(field.members_->data);
        type_name = definition_type_name(*nested);
        if (seen.insert(type_name).second) {
          messages.push_back(nested);
        }
      } else {
        type_name = builtin_type_name(field.type_id_);
      }
      output << type_name << array_suffix(field) << " " << field.name_ << "\n";
    }
  }
  return output.str();
}
}  // namespace

std::string SchemaExtractor::get_message_definition(const std::string& message_type) {
  auto result = try_get_message_definition(message_type);
  return result.has_value() ? *result : "";
}

tl::expected<std::string, std::string> SchemaExtractor::try_get_message_definition(const std::string& message_type) {
  {
    std::shared_lock<std::shared_mutex> lock(cache_mutex_);
    auto it = definition_cache_.find(message_type);
    if (it != definition_cache_.end()) {
      return it->second;
    }
  }

  std::string package_name;
  std::string type_name;

  if (!parse_message_type(message_type, package_name, type_name)) {
    return tl::unexpected<std::string>("invalid message type format: '" + message_type + "'");
  }

  std::ostringstream result;
  std::unordered_set<std::string> processed_types;

  // Only pkg/msg/Type has a .msg file: action feedback and service event types
  // are generated from .action and .srv files.
  if (message_type != package_name + "/msg/" + type_name ||
      !build_message_definition_recursive(package_name, type_name, result, processed_types, true)) {
    try {
      result.str(definition_from_typesupport(message_type));
    } catch (const std::exception& e) {
      return tl::unexpected<std::string>(
          "failed to resolve message definition for '" + message_type + "': " + e.what());
    }
  }

  std::string definition = result.str();

  {
    std::unique_lock<std::shared_mutex> lock(cache_mutex_);
    definition_cache_[message_type] = definition;
  }

  return definition;
}

bool SchemaExtractor::build_message_definition_recursive(
    const std::string& package_name, const std::string& type_name, std::ostringstream& output,
    std::unordered_set<std::string>& processed_types, bool is_root) const {
  const std::string full_type = package_name + "/" + type_name;

  std::string msg_content;
  {
    std::shared_lock<std::shared_mutex> lock(cache_mutex_);
    auto it = msg_file_cache_.find(full_type);
    if (it != msg_file_cache_.end()) {
      msg_content = it->second;
    }
  }

  if (msg_content.empty()) {
    std::string package_share_dir;
    try {
      package_share_dir = ament_index_cpp::get_package_share_directory(package_name);
    } catch (const std::exception& e) {
      return false;
    }

    std::string msg_file_path = package_share_dir + "/msg/" + type_name + ".msg";

    std::ifstream msg_file(msg_file_path);
    if (!msg_file.is_open()) {
      return false;
    }

    std::ostringstream content_stream;
    std::string line;
    while (std::getline(msg_file, line)) {
      content_stream << line << "\n";
    }
    msg_content = content_stream.str();

    {
      std::unique_lock<std::shared_mutex> lock(cache_mutex_);
      msg_file_cache_[full_type] = msg_content;
    }
  }

  if (!is_root) {
    output << "\n" << kDefinitionSeparator << "\n";
    output << "MSG: " << full_type << "\n";
  }

  std::istringstream msg_stream(msg_content);
  std::string line;
  std::vector<std::string> nested_types;

  while (std::getline(msg_stream, line)) {
    output << line << "\n";

    std::istringstream line_stream(line);
    std::string first_word;
    line_stream >> first_word;

    if (first_word.empty() || first_word[0] == '#') {
      continue;
    }

    std::string nested_package;
    std::string nested_type;

    if (first_word.find('/') != std::string::npos) {
      size_t slash_pos = first_word.find('/');
      nested_package = first_word.substr(0, slash_pos);
      nested_type = first_word.substr(slash_pos + 1);

      size_t bracket_pos = nested_type.find('[');
      if (bracket_pos != std::string::npos) {
        nested_type = nested_type.substr(0, bracket_pos);
      }
    } else {
      std::string base_type = first_word;
      size_t bracket_pos = base_type.find('[');
      if (bracket_pos != std::string::npos) {
        base_type = base_type.substr(0, bracket_pos);
      }

      // Strip a bound suffix ("string<=256" is a bounded builtin string,
      // not a nested message type)
      size_t bound_pos = base_type.find('<');
      if (bound_pos != std::string::npos) {
        base_type = base_type.substr(0, bound_pos);
      }

      static const std::unordered_set<std::string> kBuiltinTypes = {"bool",   "byte",  "char",   "float32", "float64",
                                                                    "int8",   "uint8", "int16",  "uint16",  "int32",
                                                                    "uint32", "int64", "uint64", "string",  "wstring"};
      bool is_builtin = kBuiltinTypes.count(base_type) > 0;

      if (!is_builtin) {
        nested_package = package_name;
        nested_type = base_type;
      }
    }

    if (!nested_type.empty()) {
      std::string full_nested_type = nested_package + "/" + nested_type;
      if (processed_types.find(full_nested_type) == processed_types.end()) {
        processed_types.insert(full_nested_type);
        nested_types.push_back(full_nested_type);
      }
    }
  }

  if (nested_types.size() >= 2) {
    if (nested_types.at(0) == "std_msgs/Header") {
      nested_types.push_back(nested_types.at(0));
      nested_types.erase(nested_types.begin());
    }
  }

  for (const auto& nested_full_type : nested_types) {
    size_t slash_pos = nested_full_type.find('/');
    std::string nested_pkg = nested_full_type.substr(0, slash_pos);
    std::string nested_typ = nested_full_type.substr(slash_pos + 1);

    if (!build_message_definition_recursive(nested_pkg, nested_typ, output, processed_types, false)) {
      return false;
    }
  }

  return true;
}

bool SchemaExtractor::parse_message_type(
    const std::string& message_type, std::string& library_name, std::string& type_name) const {
  size_t first_slash = message_type.find('/');
  if (first_slash == std::string::npos) {
    return false;
  }

  size_t second_slash = message_type.find('/', first_slash + 1);
  if (second_slash == std::string::npos) {
    return false;
  }

  library_name = message_type.substr(0, first_slash);
  type_name = message_type.substr(second_slash + 1);

  return true;
}

std::string remove_comments_from_schema(const std::string& schema) {
  std::istringstream input(schema);
  std::ostringstream output;
  std::string line;

  while (std::getline(input, line)) {
    size_t comment_pos = line.find('#');

    if (comment_pos != std::string::npos) {
      std::string before_comment = line.substr(0, comment_pos);

      size_t end = before_comment.find_last_not_of(" \t\r\n");
      if (end != std::string::npos) {
        before_comment = before_comment.substr(0, end + 1);
      } else {
        before_comment = "";
      }

      if (!before_comment.empty()) {
        output << before_comment << "\n";
      }
    } else {
      output << line << "\n";
    }
  }

  return output.str();
}

}  // namespace pj_bridge
