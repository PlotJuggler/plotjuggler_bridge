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

#include <gtest/gtest.h>
#include <rclcpp/version.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "data_path.hpp"
#include "pj_bridge_ros2/schema_extractor.hpp"

using namespace pj_bridge;

// Helper function to read expected schema from file
std::string read_expected_schema(const std::string& filename) {
  std::string filepath = Test::DATA_PATH + filename;
  std::ifstream file(filepath);
  if (!file.is_open()) {
    return "";
  }
  std::stringstream buffer;
  buffer << file.rdbuf();
  return buffer.str();
}

class SchemaExtractorTest : public ::testing::Test {
 protected:
  void SetUp() override {
    extractor_ = std::make_unique<SchemaExtractor>();
  }

  void TearDown() override {
    extractor_.reset();
  }

  std::unique_ptr<SchemaExtractor> extractor_;
};

TEST_F(SchemaExtractorTest, PointCloud2SchemaContainsExpectedFields) {
  // Extract actual schema
  std::string actual = extractor_->get_message_definition("sensor_msgs/msg/PointCloud2");
  ASSERT_FALSE(actual.empty()) << "Failed to extract schema for sensor_msgs/msg/PointCloud2";

  // Remove comments from schema for checking
  std::string actual_no_comments = remove_comments_from_schema(actual);

  // Check that all expected fields are present (newer ROS versions may add more)
  EXPECT_NE(actual_no_comments.find("std_msgs/Header header"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("uint32 height"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("uint32 width"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("PointField[] fields"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("bool    is_bigendian"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("uint32  point_step"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("uint32  row_step"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("uint8[] data"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("bool is_dense"), std::string::npos);

  // Check nested PointField has core constants (INT8 through FLOAT64)
  EXPECT_NE(actual_no_comments.find("uint8 INT8    = 1"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("uint8 FLOAT64 = 8"), std::string::npos);

  // Check nested Header and Time are included
  EXPECT_NE(actual_no_comments.find("MSG: std_msgs/Header"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("MSG: builtin_interfaces/Time"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("string frame_id"), std::string::npos);
}

TEST_F(SchemaExtractorTest, ImuSchemaMatchesExpected) {
  // Read expected schema from file
  std::string expected = read_expected_schema("sensor_msgs-imu.txt");
  ASSERT_FALSE(expected.empty()) << "Failed to read expected schema file";

  // Extract actual schema
  std::string actual = extractor_->get_message_definition("sensor_msgs/msg/Imu");
  ASSERT_FALSE(actual.empty()) << "Failed to extract schema for sensor_msgs/msg/Imu";

  // Remove comments from both schemas for comparison
  std::string expected_no_comments = remove_comments_from_schema(expected);
  std::string actual_no_comments = remove_comments_from_schema(actual);

  // Compare schemas without comments
  EXPECT_EQ(actual_no_comments, expected_no_comments) << "Schema mismatch for sensor_msgs/msg/Imu";

  if (actual_no_comments != expected_no_comments) {
    // For debugging, print both schemas without comments
    std::cout << "Expected Schema (no comments):\n" << expected_no_comments << std::endl;
    std::cout << "Actual Schema (no comments):\n" << actual_no_comments << std::endl;
  }
}

TEST_F(SchemaExtractorTest, PoseWithCovarianceStampedSchemaMatchesExpected) {
  // Read expected schema from file
  std::string expected = read_expected_schema("pose_with_covariance_stamped.txt");
  ASSERT_FALSE(expected.empty()) << "Failed to read expected schema file";

  // Extract actual schema
  std::string actual = extractor_->get_message_definition("geometry_msgs/msg/PoseWithCovarianceStamped");
  ASSERT_FALSE(actual.empty()) << "Failed to extract schema for geometry_msgs/msg/PoseWithCovarianceStamped";

  // Remove comments from both schemas for comparison
  std::string expected_no_comments = remove_comments_from_schema(expected);
  std::string actual_no_comments = remove_comments_from_schema(actual);

  // Compare schemas without comments
  EXPECT_EQ(actual_no_comments, expected_no_comments)
      << "Schema mismatch for geometry_msgs/msg/PoseWithCovarianceStamped";

  if (actual_no_comments != expected_no_comments) {
    // For debugging, print both schemas without comments
    std::cout << "Expected Schema (no comments):\n" << expected_no_comments << std::endl;
    std::cout << "Actual Schema (no comments):\n" << actual_no_comments << std::endl;
  }
}

TEST_F(SchemaExtractorTest, CachingReturnsSameResult) {
  const std::string message_type = "sensor_msgs/msg/PointCloud2";

  // First call - cache miss
  std::string first_result = extractor_->get_message_definition(message_type);
  ASSERT_FALSE(first_result.empty()) << "First call failed to extract schema";

  // Second call - should use cache
  std::string second_result = extractor_->get_message_definition(message_type);
  ASSERT_FALSE(second_result.empty()) << "Second call failed to extract schema";

  // Results should be identical
  EXPECT_EQ(first_result, second_result) << "Cached result differs from original";
}

TEST_F(SchemaExtractorTest, CachingWorksForMultipleTypes) {
  const std::string type1 = "sensor_msgs/msg/PointCloud2";
  const std::string type2 = "sensor_msgs/msg/Imu";

  // Get both schemas twice
  std::string result1a = extractor_->get_message_definition(type1);
  std::string result2a = extractor_->get_message_definition(type2);
  std::string result1b = extractor_->get_message_definition(type1);
  std::string result2b = extractor_->get_message_definition(type2);

  ASSERT_FALSE(result1a.empty());
  ASSERT_FALSE(result2a.empty());
  ASSERT_FALSE(result1b.empty());
  ASSERT_FALSE(result2b.empty());

  // Cached results should match originals
  EXPECT_EQ(result1a, result1b) << "Cached PointCloud2 differs from original";
  EXPECT_EQ(result2a, result2b) << "Cached Imu differs from original";
}

TEST_F(SchemaExtractorTest, InvalidMessageTypeFormat) {
  // The parser requires "package/msg/Type" format; a string without slashes should
  // return an empty definition.
  std::string result = extractor_->get_message_definition("no_slashes");
  EXPECT_TRUE(result.empty()) << "Expected empty string for invalid message type format";
}

TEST_F(SchemaExtractorTest, NonExistentPackage) {
  // A completely fabricated package should return an empty definition.
  std::string result = extractor_->get_message_definition("fake_nonexistent_package/msg/FakeType");
  EXPECT_TRUE(result.empty()) << "Expected empty string for non-existent package";
}

TEST_F(SchemaExtractorTest, RemoveCommentsEmpty) {
  // Removing comments from an empty string should return an empty string.
  std::string result = remove_comments_from_schema("");
  EXPECT_TRUE(result.empty()) << "Expected empty string when removing comments from empty input";
}

TEST_F(SchemaExtractorTest, RemoveCommentsOnlyComments) {
  // A schema that contains only comment lines should produce no '#' characters
  // and be effectively empty or whitespace-only after comment removal.
  std::string input = "# comment line\n# another comment\n";
  std::string result = remove_comments_from_schema(input);

  // Verify no '#' characters remain
  EXPECT_EQ(result.find('#'), std::string::npos) << "Result should contain no '#' characters";

  // Verify the result is empty or whitespace-only
  bool is_empty_or_whitespace = true;
  for (char c : result) {
    if (!std::isspace(static_cast<unsigned char>(c))) {
      is_empty_or_whitespace = false;
      break;
    }
  }
  EXPECT_TRUE(is_empty_or_whitespace) << "Result should be empty or whitespace-only, got: '" << result << "'";
}

// ---------------------------------------------------------------------------
// Regression: Builtin types with array brackets (e.g., float64[9]) must be
// recognised as builtins, not treated as nested message types.
// ---------------------------------------------------------------------------
TEST_F(SchemaExtractorTest, BuiltinArrayTypeNotMistakenForNestedType) {
  // sensor_msgs/msg/Imu contains "float64[9] orientation_covariance".
  // Before the fix, float64[9] was not recognized as builtin because
  // brackets were stripped after the builtin check, causing the schema
  // extraction to try to find "sensor_msgs/msg/float64.msg" which fails.
  std::string schema = extractor_->get_message_definition("sensor_msgs/msg/Imu");
  ASSERT_FALSE(schema.empty()) << "Imu schema should not be empty (float64[9] must be recognised as builtin)";

  // Verify the covariance fields are present in the output
  EXPECT_NE(schema.find("orientation_covariance"), std::string::npos);
  EXPECT_NE(schema.find("angular_velocity_covariance"), std::string::npos);
  EXPECT_NE(schema.find("linear_acceleration_covariance"), std::string::npos);
}

// ---------------------------------------------------------------------------
// Non-existent nested type should cause the whole schema to fail
// (not silently omit the nested type).
// ---------------------------------------------------------------------------
TEST_F(SchemaExtractorTest, NonExistentNestedTypeReturnsEmpty) {
  // We can't easily create a message type with a fake nested type,
  // but we can verify that a completely fabricated package returns empty.
  std::string schema = extractor_->get_message_definition("fake_nonexistent_pkg/msg/FakeType");
  EXPECT_TRUE(schema.empty()) << "Fabricated nested type should produce empty schema";
}

// ---------------------------------------------------------------------------
// Verify ImuSchemaContainsExpectedFields - specifically tests that the
// schema correctly handles builtin types with fixed-size arrays.
// ---------------------------------------------------------------------------
TEST_F(SchemaExtractorTest, ImuSchemaContainsExpectedFields) {
  std::string actual = extractor_->get_message_definition("sensor_msgs/msg/Imu");
  ASSERT_FALSE(actual.empty()) << "Failed to extract schema for sensor_msgs/msg/Imu";

  std::string actual_no_comments = remove_comments_from_schema(actual);

  // Core fields
  EXPECT_NE(actual_no_comments.find("std_msgs/Header header"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("geometry_msgs/Quaternion orientation"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("geometry_msgs/Vector3 angular_velocity"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("geometry_msgs/Vector3 linear_acceleration"), std::string::npos);

  // Fixed-size array builtins (the regression case)
  EXPECT_NE(actual_no_comments.find("float64[9] orientation_covariance"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("float64[9] angular_velocity_covariance"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("float64[9] linear_acceleration_covariance"), std::string::npos);

  // Nested types should be present
  EXPECT_NE(actual_no_comments.find("MSG: geometry_msgs/Quaternion"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("MSG: geometry_msgs/Vector3"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("MSG: std_msgs/Header"), std::string::npos);
  EXPECT_NE(actual_no_comments.find("MSG: builtin_interfaces/Time"), std::string::npos);
}

// ---------------------------------------------------------------------------
// Bounded-string handling
//
// "string<=256 name" is a bounded string — a builtin type with a bound
// suffix. It must not be mistaken for a nested message type (which makes the
// whole schema extraction fail and returns ""). Uses a fixture package
// registered via AMENT_PREFIX_PATH.
// ---------------------------------------------------------------------------
class SchemaExtractorFixturePackageTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const char* old_path = getenv("AMENT_PREFIX_PATH");
    old_ament_prefix_path_ = old_path ? old_path : "";

    fixture_prefix_ = std::filesystem::temp_directory_path() / "pj_bridge_schema_fixture";
    std::filesystem::remove_all(fixture_prefix_);

    // Minimal ament index entry: marker file + share/<pkg>/msg/<Type>.msg
    std::filesystem::create_directories(fixture_prefix_ / "share/ament_index/resource_index/packages");
    std::ofstream(fixture_prefix_ / "share/ament_index/resource_index/packages/pj_fixture_msgs").close();
    std::filesystem::create_directories(fixture_prefix_ / "share/pj_fixture_msgs/msg");
    std::ofstream msg(fixture_prefix_ / "share/pj_fixture_msgs/msg/BoundedField.msg");
    msg << "string<=256 name\n";
    msg << "string<=10[<=5] tags\n";
    msg << "uint32 id\n";
    msg.close();

    std::string new_path = fixture_prefix_.string();
    if (!old_ament_prefix_path_.empty()) {
      new_path += ":" + old_ament_prefix_path_;
    }
    setenv("AMENT_PREFIX_PATH", new_path.c_str(), 1);

    extractor_ = std::make_unique<SchemaExtractor>();
  }

  void TearDown() override {
    setenv("AMENT_PREFIX_PATH", old_ament_prefix_path_.c_str(), 1);
    std::filesystem::remove_all(fixture_prefix_);
    extractor_.reset();
  }

  std::filesystem::path fixture_prefix_;
  std::string old_ament_prefix_path_;
  std::unique_ptr<SchemaExtractor> extractor_;
};

TEST_F(SchemaExtractorFixturePackageTest, BoundedStringFieldDoesNotEmptySchema) {
  std::string schema = extractor_->get_message_definition("pj_fixture_msgs/msg/BoundedField");

  ASSERT_FALSE(schema.empty()) << "bounded string field made the whole schema extraction fail";
  EXPECT_NE(schema.find("string<=256 name"), std::string::npos);
  EXPECT_NE(schema.find("uint32 id"), std::string::npos);
  // The bounded string must NOT have been expanded as a nested type
  EXPECT_EQ(schema.find("MSG: pj_fixture_msgs/string<=256"), std::string::npos);
}

// ---------------------------------------------------------------------------
// Empty definition vs extraction failure
//
// std_msgs/msg/Empty has a legitimately empty definition (0-byte .msg file).
// The extractor must distinguish that from a failed extraction so that
// callers can accept the topic instead of rejecting it as an error.
// ---------------------------------------------------------------------------
TEST_F(SchemaExtractorTest, EmptyMessageDefinitionDistinguishedFromFailure) {
  auto ok = extractor_->try_get_message_definition("std_msgs/msg/Empty");
  ASSERT_TRUE(ok.has_value()) << "std_msgs/msg/Empty is a valid type: " << ok.error();
  EXPECT_TRUE(ok->empty());

  auto bad = extractor_->try_get_message_definition("definitely_not_a_pkg/msg/Nope");
  EXPECT_FALSE(bad.has_value());

  auto malformed = extractor_->try_get_message_definition("not-a-type");
  EXPECT_FALSE(malformed.has_value());
}

// ---------------------------------------------------------------------------
// Types without a .msg file, rebuilt from the introspection typesupport
// ---------------------------------------------------------------------------
TEST_F(SchemaExtractorTest, ActionFeedbackMessage) {
  auto schema = extractor_->try_get_message_definition("example_interfaces/action/Fibonacci_FeedbackMessage");

  ASSERT_TRUE(schema.has_value()) << schema.error();
  const std::string separator = "\n" + std::string(80, '=') + "\n";
  EXPECT_EQ(
      *schema,
      "unique_identifier_msgs/UUID goal_id\n"
      "example_interfaces/Fibonacci_Feedback feedback\n" +
          separator + "MSG: unique_identifier_msgs/UUID\nuint8[16] uuid\n" + separator +
          "MSG: example_interfaces/Fibonacci_Feedback\nint32[] sequence\n");
}

TEST_F(SchemaExtractorTest, ServiceEventKeepsBoundedSequences) {
#if RCLCPP_VERSION_MAJOR < 21
  GTEST_SKIP() << "Service introspection was added in ROS 2 Iron";
#endif
  auto schema = extractor_->try_get_message_definition("example_interfaces/srv/AddTwoInts_Event");

  ASSERT_TRUE(schema.has_value()) << schema.error();
  EXPECT_NE(schema->find("example_interfaces/AddTwoInts_Request[<=1] request\n"), std::string::npos) << *schema;
  EXPECT_NE(schema->find("MSG: example_interfaces/AddTwoInts_Request\nint64 a\nint64 b\n"), std::string::npos);
}

TEST_F(SchemaExtractorTest, UnknownActionTypeFails) {
  EXPECT_FALSE(extractor_->try_get_message_definition("example_interfaces/action/Nope_FeedbackMessage").has_value());
}
