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

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <rclcpp/rclcpp.hpp>
#include <sensor_msgs/msg/imu.hpp>
#include <std_msgs/msg/string.hpp>
#include <thread>

#include "pj_bridge_ros2/generic_subscription_manager.hpp"

using namespace pj_bridge;

namespace {
// History depth is a purely local resource policy, not one of the
// requested/offered QoS policies DDS discovery is required to propagate
// (unlike reliability/durability, which affect wire compatibility). This
// workspace's default RMW (rmw_fastrtps_cpp) does not report it — publishers
// discovered via get_publishers_info_by_topic() always come back with depth
// 0 / history UNKNOWN — whereas CycloneDDS does propagate it. The QoS depth
// aggregation tests below need a real (non-mocked) discovered depth to
// exercise adapt_qos(), so force CycloneDDS for this test binary.
//
// The RMW implementation is selected once per process and cached on first
// use, so this must happen before any rclcpp::init() call anywhere in the
// binary. Static objects across all translation units are guaranteed to be
// constructed before main() runs (and therefore before any TEST_F body),
// so a file-scope static works regardless of test execution order. An
// operator's own explicit RMW_IMPLEMENTATION is still respected.
struct ForceCycloneDdsForQosDepthTests {
  ForceCycloneDdsForQosDepthTests() {
    if (std::getenv("RMW_IMPLEMENTATION") == nullptr) {
      setenv("RMW_IMPLEMENTATION", "rmw_cyclonedds_cpp", 1);
    }
  }
};
const ForceCycloneDdsForQosDepthTests force_cyclonedds_for_qos_depth_tests;
}  // namespace

namespace {
// Publisher discovery is asynchronous even within a single process, so tests
// must poll the graph rather than assume a freshly created publisher is
// immediately visible via get_publishers_info_by_topic().
void wait_for_publisher_count(
    const rclcpp::Node::SharedPtr& node, const std::string& topic_name, size_t expected_count) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (node->get_publishers_info_by_topic(topic_name).size() < expected_count &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

// Publishes until `received` (incremented by the test's callback) moves, or 5 s.
bool publish_until_received(
    const rclcpp::Node::SharedPtr& node, rclcpp::Publisher<sensor_msgs::msg::Imu>& publisher,
    std::atomic<int>& received) {
  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(node);
  received = 0;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (received.load() == 0 && std::chrono::steady_clock::now() < deadline) {
    publisher.publish(sensor_msgs::msg::Imu());
    executor.spin_some();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return received.load() > 0;
}
}  // namespace

class GenericSubscriptionManagerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    rclcpp::init(0, nullptr);
    node_ = std::make_shared<rclcpp::Node>("test_subscription_manager");
    manager_ = std::make_unique<GenericSubscriptionManager>(node_);
  }

  void TearDown() override {
    manager_.reset();
    node_.reset();
    rclcpp::shutdown();
  }

  // Runtime probe: returns true if the active RMW propagates publisher
  // history depth through discovery. The static initializer above forces
  // CycloneDDS (which does), but a harness exporting its own
  // RMW_IMPLEMENTATION overrides it — in that case the depth-assertion
  // tests must be skipped rather than fail on discovery values the RMW
  // simply never reports.
  bool rmw_propagates_depth() {
    auto probe = node_->create_publisher<sensor_msgs::msg::Imu>("/qos_depth_probe_topic", rclcpp::QoS(7));
    wait_for_publisher_count(node_, "/qos_depth_probe_topic", 1);
    auto infos = node_->get_publishers_info_by_topic("/qos_depth_probe_topic");
    return !infos.empty() && infos[0].qos_profile().depth() == 7;
  }

  rclcpp::Node::SharedPtr node_;
  std::unique_ptr<GenericSubscriptionManager> manager_;
};

TEST_F(GenericSubscriptionManagerTest, Subscribe) {
  bool callback_called = false;
  auto callback = [&callback_called](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {
    callback_called = true;
  };

  bool result = manager_->subscribe("/test_topic", "std_msgs/msg/String", callback);

  EXPECT_TRUE(result);
  EXPECT_TRUE(manager_->is_subscribed("/test_topic"));
  EXPECT_EQ(manager_->get_reference_count("/test_topic"), 1);
}

TEST_F(GenericSubscriptionManagerTest, SubscribeTwiceIncreasesReferenceCount) {
  auto callback1 = [](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {};
  auto callback2 = [](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {};

  manager_->subscribe("/test_topic", "std_msgs/msg/String", callback1);
  manager_->subscribe("/test_topic", "std_msgs/msg/String", callback2);

  EXPECT_EQ(manager_->get_reference_count("/test_topic"), 2);
}

TEST_F(GenericSubscriptionManagerTest, Unsubscribe) {
  auto callback = [](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {};

  manager_->subscribe("/test_topic", "std_msgs/msg/String", callback);
  EXPECT_TRUE(manager_->is_subscribed("/test_topic"));

  bool result = manager_->unsubscribe("/test_topic");

  EXPECT_TRUE(result);
  EXPECT_FALSE(manager_->is_subscribed("/test_topic"));
}

TEST_F(GenericSubscriptionManagerTest, UnsubscribeDecrementsReferenceCount) {
  auto callback = [](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {};

  manager_->subscribe("/test_topic", "std_msgs/msg/String", callback);
  manager_->subscribe("/test_topic", "std_msgs/msg/String", callback);

  EXPECT_EQ(manager_->get_reference_count("/test_topic"), 2);

  manager_->unsubscribe("/test_topic");

  EXPECT_EQ(manager_->get_reference_count("/test_topic"), 1);
  EXPECT_TRUE(manager_->is_subscribed("/test_topic"));

  manager_->unsubscribe("/test_topic");

  EXPECT_EQ(manager_->get_reference_count("/test_topic"), 0);
  EXPECT_FALSE(manager_->is_subscribed("/test_topic"));
}

TEST_F(GenericSubscriptionManagerTest, UnsubscribeNonExistentTopic) {
  bool result = manager_->unsubscribe("/non_existent_topic");

  EXPECT_FALSE(result);
}

TEST_F(GenericSubscriptionManagerTest, IsSubscribed) {
  auto callback = [](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {};

  EXPECT_FALSE(manager_->is_subscribed("/test_topic"));

  manager_->subscribe("/test_topic", "std_msgs/msg/String", callback);

  EXPECT_TRUE(manager_->is_subscribed("/test_topic"));
}

TEST_F(GenericSubscriptionManagerTest, GetReferenceCountForNonExistentTopic) {
  EXPECT_EQ(manager_->get_reference_count("/non_existent_topic"), 0);
}

TEST_F(GenericSubscriptionManagerTest, UnsubscribeAll) {
  auto callback = [](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {};

  manager_->subscribe("/topic1", "std_msgs/msg/String", callback);
  manager_->subscribe("/topic2", "std_msgs/msg/Int32", callback);
  manager_->subscribe("/topic3", "std_msgs/msg/Float64", callback);

  EXPECT_TRUE(manager_->is_subscribed("/topic1"));
  EXPECT_TRUE(manager_->is_subscribed("/topic2"));
  EXPECT_TRUE(manager_->is_subscribed("/topic3"));

  manager_->unsubscribe_all();

  EXPECT_FALSE(manager_->is_subscribed("/topic1"));
  EXPECT_FALSE(manager_->is_subscribed("/topic2"));
  EXPECT_FALSE(manager_->is_subscribed("/topic3"));
}

TEST_F(GenericSubscriptionManagerTest, SubscribeWithInvalidType) {
  auto callback = [](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {};

  // Try to subscribe with an invalid message type
  bool result = manager_->subscribe("/test_topic", "invalid/msg/Type", callback);

  EXPECT_FALSE(result);
  EXPECT_FALSE(manager_->is_subscribed("/test_topic"));
}

TEST_F(GenericSubscriptionManagerTest, DoubleUnsubscribeDoesNotUnderflow) {
  auto callback = [](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {};

  // Subscribe once
  manager_->subscribe("/test_topic", "std_msgs/msg/String", callback);
  EXPECT_EQ(manager_->get_reference_count("/test_topic"), 1);

  // First unsubscribe succeeds and removes the subscription
  EXPECT_TRUE(manager_->unsubscribe("/test_topic"));
  EXPECT_EQ(manager_->get_reference_count("/test_topic"), 0);
  EXPECT_FALSE(manager_->is_subscribed("/test_topic"));

  // Second unsubscribe returns false (topic gone), no crash or underflow
  EXPECT_FALSE(manager_->unsubscribe("/test_topic"));
  EXPECT_EQ(manager_->get_reference_count("/test_topic"), 0);
}

// Regression test for ref count corruption bug:
// The old code in handle_subscribe() called subscribe() BEFORE extracting the
// schema. If schema extraction failed, it would call unsubscribe() to undo the
// subscription. But if another client had already subscribed to the same topic,
// unsubscribe() would decrement the shared reference count, potentially causing
// message loss for the existing client.
//
// The fix moved schema extraction BEFORE subscribe(). This test verifies that
// the underlying mechanism is safe: subscribing twice (2 clients) then
// unsubscribing once (simulating the old error path) leaves the first client's
// subscription intact.
TEST_F(GenericSubscriptionManagerTest, SpuriousUnsubscribeDoesNotCorruptSharedRef) {
  auto callback = [](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {};

  // Client A subscribes
  ASSERT_TRUE(manager_->subscribe("/shared_topic", "std_msgs/msg/String", callback));
  EXPECT_EQ(manager_->get_reference_count("/shared_topic"), 1);

  // Client B subscribes to the same topic (ref_count = 2)
  ASSERT_TRUE(manager_->subscribe("/shared_topic", "std_msgs/msg/String", callback));
  EXPECT_EQ(manager_->get_reference_count("/shared_topic"), 2);

  // Simulate the old bug: client B's schema extraction fails, triggering unsubscribe
  EXPECT_TRUE(manager_->unsubscribe("/shared_topic"));

  // Client A's subscription must still be alive
  EXPECT_TRUE(manager_->is_subscribed("/shared_topic"));
  EXPECT_EQ(manager_->get_reference_count("/shared_topic"), 1);

  // Client A cleanly unsubscribes — subscription fully removed
  EXPECT_TRUE(manager_->unsubscribe("/shared_topic"));
  EXPECT_FALSE(manager_->is_subscribed("/shared_topic"));
  EXPECT_EQ(manager_->get_reference_count("/shared_topic"), 0);
}

TEST_F(GenericSubscriptionManagerTest, MultipleTopicsIndependent) {
  auto callback = [](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {};

  manager_->subscribe("/topic1", "std_msgs/msg/String", callback);
  manager_->subscribe("/topic2", "std_msgs/msg/String", callback);

  EXPECT_EQ(manager_->get_reference_count("/topic1"), 1);
  EXPECT_EQ(manager_->get_reference_count("/topic2"), 1);

  manager_->unsubscribe("/topic1");

  EXPECT_FALSE(manager_->is_subscribed("/topic1"));
  EXPECT_TRUE(manager_->is_subscribed("/topic2"));
}

// ---------------------------------------------------------------------------
// QoS adaptation
//
// Sensor publishers (cameras, lidars, IMUs) typically offer BEST_EFFORT
// reliability. A RELIABLE subscription is QoS-incompatible with them in
// ROS2 — it matches nothing and silently receives zero messages — so the
// manager must adapt its subscription QoS to what publishers actually offer.
// ---------------------------------------------------------------------------
TEST_F(GenericSubscriptionManagerTest, AdaptsQosToBestEffortPublisher) {
  auto publisher = node_->create_publisher<sensor_msgs::msg::Imu>("/qos_be_topic", rclcpp::SensorDataQoS());
  // Wait for discovery before subscribing so adapt_qos() sees the publisher
  // (discovery is asynchronous and its latency varies by RMW implementation).
  wait_for_publisher_count(node_, "/qos_be_topic", 1);

  std::atomic<int> received{0};
  auto callback = [&received](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {
    received++;
  };

  ASSERT_TRUE(manager_->subscribe("/qos_be_topic", "sensor_msgs/msg/Imu", callback));

  EXPECT_TRUE(publish_until_received(node_, *publisher, received))
      << "RELIABLE subscription never matches a BEST_EFFORT publisher";
}

TEST_F(GenericSubscriptionManagerTest, BestEffortPublisherStartedAfterSubscribeIsReceived) {
  std::atomic<int> received{0};
  auto callback = [&received](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {
    received++;
  };

  ASSERT_TRUE(manager_->subscribe("/qos_late_be_topic", "sensor_msgs/msg/Imu", callback));
  auto publisher = node_->create_publisher<sensor_msgs::msg::Imu>("/qos_late_be_topic", rclcpp::SensorDataQoS());

  EXPECT_TRUE(publish_until_received(node_, *publisher, received));
}

TEST_F(GenericSubscriptionManagerTest, AdaptQosStaysReliableWhenAllPublishersAreReliable) {
  auto publisher = node_->create_publisher<sensor_msgs::msg::Imu>("/qos_reliable_topic", rclcpp::QoS(10).reliable());
  wait_for_publisher_count(node_, "/qos_reliable_topic", 1);

  EXPECT_EQ(manager_->adapt_qos("/qos_reliable_topic").reliability(), rclcpp::ReliabilityPolicy::Reliable);
}

TEST_F(GenericSubscriptionManagerTest, SwitchesToBestEffortWhenReliablePublisherIsReplaced) {
  const std::string topic = "/qos_replaced_topic";
  std::atomic<int> received{0};
  auto callback = [&received](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {
    received++;
  };

  auto publisher = node_->create_publisher<sensor_msgs::msg::Imu>(topic, rclcpp::QoS(10).reliable());
  wait_for_publisher_count(node_, topic, 1);
  ASSERT_TRUE(manager_->subscribe(topic, "sensor_msgs/msg/Imu", callback));
  ASSERT_TRUE(manager_->subscribe(topic, "sensor_msgs/msg/Imu", callback));

  ASSERT_TRUE(publish_until_received(node_, *publisher, received));

  publisher = node_->create_publisher<sensor_msgs::msg::Imu>(topic, rclcpp::SensorDataQoS());

  EXPECT_TRUE(publish_until_received(node_, *publisher, received));
  EXPECT_EQ(manager_->get_reference_count(topic), 2u);
}

TEST_F(GenericSubscriptionManagerTest, SwitchToBestEffortKeepsTransientLocal) {
  const std::string topic = "/qos_latched_replaced_topic";
  std::atomic<int> received{0};
  auto callback = [&received](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {
    received++;
  };

  auto latched = node_->create_publisher<sensor_msgs::msg::Imu>(topic, rclcpp::QoS(1).reliable().transient_local());
  wait_for_publisher_count(node_, topic, 1);
  ASSERT_TRUE(manager_->subscribe(topic, "sensor_msgs/msg/Imu", callback));

  auto best_effort =
      node_->create_publisher<sensor_msgs::msg::Imu>(topic, rclcpp::QoS(1).best_effort().transient_local());

  EXPECT_TRUE(publish_until_received(node_, *best_effort, received));
  EXPECT_TRUE(manager_->is_transient_local(topic));
}

// ---------------------------------------------------------------------------
// QoS depth aggregation
//
// Depth aggregation adapted from foxglove_bridge (MIT License, Copyright (c)
// Foxglove Technologies Inc): each publisher contributes its history depth
// (or the fallback of 100 when it reports 0 — unknown/KEEP_ALL), the sum is
// saturating (each contribution capped at max_qos_depth, running total
// clamped to max_qos_depth), and the result is clamped to
// [min_qos_depth, max_qos_depth].
//
// The size_t-overflow case is not practically constructible with real
// publishers; it is covered by the saturation logic itself (the
// per-contribution cap makes wrap impossible), so no test exists for it.
//
// (See the ForceCycloneDdsForQosDepthTests note above for why this test
// binary forces CycloneDDS. Each depth-assertion test additionally probes
// the active RMW at runtime and skips if it doesn't propagate depths.)
// ---------------------------------------------------------------------------

#define SKIP_IF_RMW_HIDES_DEPTH()                                                        \
  if (!rmw_propagates_depth()) {                                                         \
    GTEST_SKIP() << "Active RMW does not propagate publisher history depth through "     \
                    "discovery; depth aggregation cannot be observed with real values."; \
  }

TEST_F(GenericSubscriptionManagerTest, AdaptQosDepthMatchesSinglePublisher) {
  SKIP_IF_RMW_HIDES_DEPTH();
  auto publisher = node_->create_publisher<sensor_msgs::msg::Imu>("/qos_depth_topic1", rclcpp::QoS(10));
  wait_for_publisher_count(node_, "/qos_depth_topic1", 1);

  rclcpp::QoS qos = manager_->adapt_qos("/qos_depth_topic1");

  EXPECT_EQ(qos.depth(), 10u);
}

TEST_F(GenericSubscriptionManagerTest, AdaptQosDepthSumsAcrossPublishersClampedToMax) {
  SKIP_IF_RMW_HIDES_DEPTH();
  auto publisher1 = node_->create_publisher<sensor_msgs::msg::Imu>("/qos_depth_topic2", rclcpp::QoS(60));
  auto publisher2 = node_->create_publisher<sensor_msgs::msg::Imu>("/qos_depth_topic2", rclcpp::QoS(60));
  wait_for_publisher_count(node_, "/qos_depth_topic2", 2);

  rclcpp::QoS qos = manager_->adapt_qos("/qos_depth_topic2");

  // 60 + 60 = 120, clamped to the default max_qos_depth of 100.
  EXPECT_EQ(qos.depth(), 100u);
}

TEST_F(GenericSubscriptionManagerTest, AdaptQosDepthClampedToConfiguredMinimum) {
  SKIP_IF_RMW_HIDES_DEPTH();
  auto manager_with_min = std::make_unique<GenericSubscriptionManager>(node_, /*min_qos_depth=*/30);
  auto publisher = node_->create_publisher<sensor_msgs::msg::Imu>("/qos_depth_topic3", rclcpp::QoS(5));
  wait_for_publisher_count(node_, "/qos_depth_topic3", 1);

  rclcpp::QoS qos = manager_with_min->adapt_qos("/qos_depth_topic3");

  EXPECT_EQ(qos.depth(), 30u);
}

TEST_F(GenericSubscriptionManagerTest, AdaptQosDepthDefaultsTo100WhenNoPublishers) {
  // RMW-independent: no publishers are involved, so no skip guard needed.
  rclcpp::QoS qos = manager_->adapt_qos("/qos_depth_no_publishers");

  EXPECT_EQ(qos.depth(), 100u);
}

TEST_F(GenericSubscriptionManagerTest, AdaptQosDepthFallsBackTo100WhenDepthUnknown) {
  SKIP_IF_RMW_HIDES_DEPTH();
  // A KEEP_ALL publisher reports history depth 0 through discovery — the
  // same value RMWs that don't propagate depth at all (e.g. rmw_fastrtps_cpp)
  // report for every publisher. Depth 0 means "unknown", so the publisher
  // contributes the fallback of 100 instead of 0 — not clamped up to
  // min_qos_depth (a depth-1 queue would drop messages on high-rate topics).
  auto publisher =
      node_->create_publisher<sensor_msgs::msg::Imu>("/qos_depth_keep_all_topic", rclcpp::QoS(rclcpp::KeepAll()));
  wait_for_publisher_count(node_, "/qos_depth_keep_all_topic", 1);

  ASSERT_EQ(node_->get_publishers_info_by_topic("/qos_depth_keep_all_topic")[0].qos_profile().depth(), 0u)
      << "Precondition: discovery must report depth 0 for a KEEP_ALL publisher";

  rclcpp::QoS qos = manager_->adapt_qos("/qos_depth_keep_all_topic");

  EXPECT_EQ(qos.depth(), 100u);
}

TEST_F(GenericSubscriptionManagerTest, AdaptQosDepthMixedKnownAndUnknownPublishers) {
  SKIP_IF_RMW_HIDES_DEPTH();
  // One KEEP_ALL publisher (reports 0 → contributes the fallback of 100)
  // plus one depth-10 publisher: 100 + 10 saturates at the default
  // max_qos_depth of 100.
  auto publisher_keep_all =
      node_->create_publisher<sensor_msgs::msg::Imu>("/qos_depth_mixed_topic", rclcpp::QoS(rclcpp::KeepAll()));
  auto publisher_depth_10 = node_->create_publisher<sensor_msgs::msg::Imu>("/qos_depth_mixed_topic", rclcpp::QoS(10));
  wait_for_publisher_count(node_, "/qos_depth_mixed_topic", 2);

  rclcpp::QoS qos = manager_->adapt_qos("/qos_depth_mixed_topic");

  EXPECT_EQ(qos.depth(), 100u);
}

// ---------------------------------------------------------------------------
// is_transient_local()
//
// Durability (unlike history depth) is one of the QoS policies DDS discovery
// is required to propagate, since it affects wire compatibility — every RMW
// reports it correctly, so these tests need no SKIP_IF_RMW_HIDES_DEPTH guard.
// ---------------------------------------------------------------------------

TEST_F(GenericSubscriptionManagerTest, IsTransientLocalTrueWhenPublisherOffersIt) {
  auto publisher = node_->create_publisher<sensor_msgs::msg::Imu>("/latched_topic", rclcpp::QoS(1).transient_local());
  wait_for_publisher_count(node_, "/latched_topic", 1);

  auto callback = [](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {};
  ASSERT_TRUE(manager_->subscribe("/latched_topic", "sensor_msgs/msg/Imu", callback));

  EXPECT_TRUE(manager_->is_transient_local("/latched_topic"));
}

TEST_F(GenericSubscriptionManagerTest, IsTransientLocalFalseForVolatilePublisher) {
  auto publisher = node_->create_publisher<sensor_msgs::msg::Imu>("/volatile_topic", rclcpp::QoS(1));
  wait_for_publisher_count(node_, "/volatile_topic", 1);

  auto callback = [](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {};
  ASSERT_TRUE(manager_->subscribe("/volatile_topic", "sensor_msgs/msg/Imu", callback));

  EXPECT_FALSE(manager_->is_transient_local("/volatile_topic"));
}

TEST_F(GenericSubscriptionManagerTest, IsTransientLocalFalseForUnsubscribedTopic) {
  EXPECT_FALSE(manager_->is_transient_local("/never_subscribed_topic"));
}

// ---------------------------------------------------------------------------
// Draining a burst within one executor wait cycle
//
// An rclcpp executor hands over only ONE message per subscription per wait
// cycle. Without draining, a single spin_once() delivers 1 message even if
// 20 are queued in the reader's history. subscribe()'s callback must drain
// the rest via take_serialized() after delivering the one the executor gave
// it, so a single wait cycle empties a burst instead of taking one cycle per
// message.
// ---------------------------------------------------------------------------
TEST_F(GenericSubscriptionManagerTest, DrainsAllPendingMessagesInOneExecutorPass) {
  // Publisher first, with enough depth (>=20) for the subscription's QoS
  // (derived from the publisher via adapt_qos()) to hold a 20-message burst,
  // and RELIABLE so nothing is dropped before the executor ever spins.
  auto publisher = node_->create_publisher<std_msgs::msg::String>("/drain_burst_topic", rclcpp::QoS(50).reliable());

  // Wait for the publisher to be discoverable before subscribing so
  // adapt_qos() sees it and derives a >=20 depth.
  {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (node_->count_publishers("/drain_burst_topic") == 0 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  ASSERT_GT(node_->count_publishers("/drain_burst_topic"), 0u);

  std::atomic<int> received_count{0};
  auto callback = [&received_count](const std::string&, const std::shared_ptr<rclcpp::SerializedMessage>&, uint64_t) {
    received_count++;
  };

  ASSERT_TRUE(manager_->subscribe("/drain_burst_topic", "std_msgs/msg/String", callback));

  // Wait until the publisher sees the subscription matched. Nothing has been
  // published yet, so spinning here would be harmless — but no spin is
  // needed for local graph updates either.
  {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (publisher->get_subscription_count() == 0 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  ASSERT_GT(publisher->get_subscription_count(), 0u);

  // Publish a burst back-to-back with no executor running, so all 20 land in
  // the reader's history before anything is ever delivered.
  for (int i = 0; i < 20; ++i) {
    std_msgs::msg::String msg;
    msg.data = "msg";
    publisher->publish(msg);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  // An executor's wait cycle hands over exactly one message per
  // subscription; spin_once() (unlike spin_some(), which may loop through
  // several wait cycles in one call) executes exactly one ready callback per
  // call. A freshly-added node's very first wait cycle in this environment
  // can spuriously find nothing ready yet even though data is already
  // sitting in the reader (an executor/RMW wait-set warm-up quirk, not
  // something the fix under test controls), so we retry spin_once() calls
  // until something is delivered — but the discriminating check is that the
  // *first* non-zero observation must already be all 20: without the drain
  // loop in subscribe()'s callback, a single ready wait cycle only ever
  // delivers 1 message, so received_count would stop at 1 instead of
  // jumping straight to 20.
  rclcpp::executors::SingleThreadedExecutor executor;
  executor.add_node(node_);
  int spin_calls = 0;
  constexpr int kMaxSpinCalls = 30;
  for (; spin_calls < kMaxSpinCalls && received_count.load() == 0; ++spin_calls) {
    executor.spin_once(std::chrono::milliseconds(200));
  }

  ASSERT_GT(received_count.load(), 0) << "no message delivered after " << spin_calls << " spin_once() call(s)";
  EXPECT_EQ(received_count.load(), 20) << "the wait cycle that delivered the first message only delivered "
                                       << received_count.load() << " of 20 — drain loop did not run";

  executor.remove_node(node_);
  manager_->unsubscribe("/drain_burst_topic");
}
