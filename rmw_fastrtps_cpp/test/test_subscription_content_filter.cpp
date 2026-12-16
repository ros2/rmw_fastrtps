// Copyright 2026 Open Source Robotics Foundation, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <chrono>
#include <thread>

#include "gtest/gtest.h"

#include "osrf_testing_tools_cpp/scope_exit.hpp"

#include "rcutils/allocator.h"

#include "rmw/error_handling.h"
#include "rmw/rmw.h"
#include "rmw/subscription_content_filter_options.h"

#include "rmw_fastrtps_cpp/get_subscriber.hpp"

#include "rosidl_runtime_c/string_functions.h"

#include "test_msgs/msg/strings.h"

class TestSubscriptionContentFilter : public ::testing::Test
{
protected:
  void SetUp() override
  {
    rcutils_allocator_t allocator = rcutils_get_default_allocator();
    rmw_init_options_t options = rmw_get_zero_initialized_init_options();
    rmw_ret_t ret = rmw_init_options_init(&options, allocator);
    ASSERT_EQ(RMW_RET_OK, ret) << rcutils_get_error_string().str;
    OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
    {
      rmw_ret_t fini_ret = rmw_init_options_fini(&options);
      EXPECT_EQ(RMW_RET_OK, fini_ret) << rmw_get_error_string().str;
    });
    ret = rmw_enclave_options_copy("/", &allocator, &options.enclave);
    ASSERT_EQ(RMW_RET_OK, ret) << rmw_get_error_string().str;
    options.discovery_options.automatic_discovery_range = RMW_AUTOMATIC_DISCOVERY_RANGE_LOCALHOST;
    ret = rmw_init(&options, &context);
    ASSERT_EQ(RMW_RET_OK, ret) << rmw_get_error_string().str;
    node = rmw_create_node(&context, "test_subscription_content_filter", "/");
    ASSERT_NE(nullptr, node) << rmw_get_error_string().str;
  }

  void TearDown() override
  {
    rmw_ret_t ret = rmw_destroy_node(node);
    EXPECT_EQ(RMW_RET_OK, ret) << rmw_get_error_string().str;
    ret = rmw_shutdown(&context);
    EXPECT_EQ(RMW_RET_OK, ret) << rmw_get_error_string().str;
    ret = rmw_context_fini(&context);
    EXPECT_EQ(RMW_RET_OK, ret) << rmw_get_error_string().str;
  }

  rmw_context_t context{rmw_get_zero_initialized_context()};
  rmw_node_t * node{nullptr};
};

TEST_F(TestSubscriptionContentFilter, invalid_filter_on_unfiltered_subscription_preserves_reader) {
  const rosidl_message_type_support_t * ts =
    ROSIDL_GET_MSG_TYPE_SUPPORT(test_msgs, msg, Strings);
  constexpr char topic_name[] = "/test_cft_invalid_unfiltered";

  rmw_publisher_options_t pub_options = rmw_get_default_publisher_options();
  rmw_publisher_t * pub = rmw_create_publisher(
    node, ts, topic_name, &rmw_qos_profile_default, &pub_options);
  ASSERT_NE(nullptr, pub) << rmw_get_error_string().str;
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(RMW_RET_OK, rmw_destroy_publisher(node, pub)) << rmw_get_error_string().str;
  });

  rmw_subscription_options_t sub_options = rmw_get_default_subscription_options();
  rmw_subscription_t * sub = rmw_create_subscription(
    node, ts, topic_name, &rmw_qos_profile_default, &sub_options);
  ASSERT_NE(nullptr, sub) << rmw_get_error_string().str;
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(RMW_RET_OK, rmw_destroy_subscription(node, sub)) << rmw_get_error_string().str;
  });

  size_t sub_matched = 0;
  size_t pub_matched = 0;
  const auto match_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while ((sub_matched == 0 || pub_matched == 0) &&
    std::chrono::steady_clock::now() < match_deadline)
  {
    ASSERT_EQ(RMW_RET_OK, rmw_subscription_count_matched_publishers(sub, &sub_matched));
    ASSERT_EQ(RMW_RET_OK, rmw_publisher_count_matched_subscriptions(pub, &pub_matched));
    if (sub_matched == 0 || pub_matched == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }
  ASSERT_EQ(1u, sub_matched);
  ASSERT_EQ(1u, pub_matched);

  auto * original_reader = rmw_fastrtps_cpp::get_datareader(sub);
  ASSERT_NE(nullptr, original_reader);
  EXPECT_FALSE(sub->is_cft_enabled);

  rcutils_allocator_t allocator = rcutils_get_default_allocator();
  rmw_subscription_content_filter_options_t invalid_options =
    rmw_get_zero_initialized_content_filter_options();
  ASSERT_EQ(
    RMW_RET_OK,
    rmw_subscription_content_filter_options_init(
      "string_value = 123", 0, nullptr, &allocator, &invalid_options));
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(
      RMW_RET_OK,
      rmw_subscription_content_filter_options_fini(&invalid_options, &allocator));
  });

  EXPECT_EQ(RMW_RET_ERROR, rmw_subscription_set_content_filter(sub, &invalid_options));
  rmw_reset_error();

  EXPECT_EQ(original_reader, rmw_fastrtps_cpp::get_datareader(sub));
  EXPECT_FALSE(sub->is_cft_enabled);

  rmw_wait_set_t * wait_set = rmw_create_wait_set(&context, 1);
  ASSERT_NE(nullptr, wait_set) << rmw_get_error_string().str;
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(RMW_RET_OK, rmw_destroy_wait_set(wait_set)) << rmw_get_error_string().str;
  });

  test_msgs__msg__Strings sent_msg;
  ASSERT_TRUE(test_msgs__msg__Strings__init(&sent_msg));
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    test_msgs__msg__Strings__fini(&sent_msg);
  });
  ASSERT_TRUE(rosidl_runtime_c__String__assign(&sent_msg.string_value, "after_invalid"));
  ASSERT_EQ(RMW_RET_OK, rmw_publish(pub, &sent_msg, nullptr)) << rmw_get_error_string().str;

  test_msgs__msg__Strings recv_msg;
  ASSERT_TRUE(test_msgs__msg__Strings__init(&recv_msg));
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    test_msgs__msg__Strings__fini(&recv_msg);
  });

  bool taken = false;
  const auto recv_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!taken && std::chrono::steady_clock::now() < recv_deadline) {
    void * sub_data = sub->data;
    rmw_subscriptions_t subs{1, &sub_data};
    rmw_time_t timeout{0, 100000000};
    rmw_ret_t wait_ret = rmw_wait(&subs, nullptr, nullptr, nullptr, nullptr, wait_set, &timeout);
    ASSERT_TRUE(wait_ret == RMW_RET_OK || wait_ret == RMW_RET_TIMEOUT)
      << rmw_get_error_string().str;
    if (subs.subscribers[0] != nullptr) {
      ASSERT_EQ(RMW_RET_OK, rmw_take(sub, &recv_msg, &taken, nullptr))
        << rmw_get_error_string().str;
    }
  }
  ASSERT_TRUE(taken);
  EXPECT_STREQ("after_invalid", recv_msg.string_value.data);

  const char * params[] = {"'allowed'"};
  rmw_subscription_content_filter_options_t valid_options =
    rmw_get_zero_initialized_content_filter_options();
  ASSERT_EQ(
    RMW_RET_OK,
    rmw_subscription_content_filter_options_init(
      "string_value = %0", 1, params, &allocator, &valid_options));
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(
      RMW_RET_OK,
      rmw_subscription_content_filter_options_fini(&valid_options, &allocator));
  });

  EXPECT_EQ(RMW_RET_OK, rmw_subscription_set_content_filter(sub, &valid_options))
    << rmw_get_error_string().str;
  EXPECT_TRUE(sub->is_cft_enabled);
  EXPECT_NE(nullptr, rmw_fastrtps_cpp::get_datareader(sub));
}

TEST_F(TestSubscriptionContentFilter, invalid_filter_on_filtered_subscription_preserves_filter) {
  const rosidl_message_type_support_t * ts =
    ROSIDL_GET_MSG_TYPE_SUPPORT(test_msgs, msg, Strings);
  rmw_subscription_options_t sub_options = rmw_get_default_subscription_options();
  rmw_subscription_t * sub = rmw_create_subscription(
    node, ts, "/test_cft_invalid_filtered", &rmw_qos_profile_default, &sub_options);
  ASSERT_NE(nullptr, sub) << rmw_get_error_string().str;
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(RMW_RET_OK, rmw_destroy_subscription(node, sub)) << rmw_get_error_string().str;
  });

  rcutils_allocator_t allocator = rcutils_get_default_allocator();
  const char * params[] = {"'keep'"};
  rmw_subscription_content_filter_options_t valid_options =
    rmw_get_zero_initialized_content_filter_options();
  ASSERT_EQ(
    RMW_RET_OK,
    rmw_subscription_content_filter_options_init(
      "string_value = %0", 1, params, &allocator, &valid_options));
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(
      RMW_RET_OK,
      rmw_subscription_content_filter_options_fini(&valid_options, &allocator));
  });

  ASSERT_EQ(RMW_RET_OK, rmw_subscription_set_content_filter(sub, &valid_options))
    << rmw_get_error_string().str;
  EXPECT_TRUE(sub->is_cft_enabled);
  auto * filtered_reader = rmw_fastrtps_cpp::get_datareader(sub);
  ASSERT_NE(nullptr, filtered_reader);

  rmw_subscription_content_filter_options_t invalid_options =
    rmw_get_zero_initialized_content_filter_options();
  ASSERT_EQ(
    RMW_RET_OK,
    rmw_subscription_content_filter_options_init(
      "string_value = 123", 0, nullptr, &allocator, &invalid_options));
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(
      RMW_RET_OK,
      rmw_subscription_content_filter_options_fini(&invalid_options, &allocator));
  });

  EXPECT_EQ(RMW_RET_ERROR, rmw_subscription_set_content_filter(sub, &invalid_options));
  rmw_reset_error();

  EXPECT_EQ(filtered_reader, rmw_fastrtps_cpp::get_datareader(sub));
  EXPECT_TRUE(sub->is_cft_enabled);

  rmw_subscription_content_filter_options_t current_options =
    rmw_get_zero_initialized_content_filter_options();
  ASSERT_EQ(
    RMW_RET_OK,
    rmw_subscription_get_content_filter(sub, &allocator, &current_options))
    << rmw_get_error_string().str;
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(
      RMW_RET_OK,
      rmw_subscription_content_filter_options_fini(&current_options, &allocator));
  });
  EXPECT_STREQ("string_value = %0", current_options.filter_expression);
  ASSERT_EQ(1u, current_options.expression_parameters.size);
  EXPECT_STREQ("'keep'", current_options.expression_parameters.data[0]);

  rmw_subscription_content_filter_options_t clear_options =
    rmw_get_zero_initialized_content_filter_options();
  ASSERT_EQ(
    RMW_RET_OK,
    rmw_subscription_content_filter_options_init("", 0, nullptr, &allocator, &clear_options));
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(
      RMW_RET_OK,
      rmw_subscription_content_filter_options_fini(&clear_options, &allocator));
  });

  EXPECT_EQ(RMW_RET_OK, rmw_subscription_set_content_filter(sub, &clear_options))
    << rmw_get_error_string().str;
  EXPECT_FALSE(sub->is_cft_enabled);
  EXPECT_NE(nullptr, rmw_fastrtps_cpp::get_datareader(sub));
}

TEST_F(TestSubscriptionContentFilter, empty_filter_on_unfiltered_subscription_preserves_reader) {
  const rosidl_message_type_support_t * ts =
    ROSIDL_GET_MSG_TYPE_SUPPORT(test_msgs, msg, Strings);
  rmw_subscription_options_t sub_options = rmw_get_default_subscription_options();
  rmw_subscription_t * sub = rmw_create_subscription(
    node, ts, "/test_cft_empty_unfiltered", &rmw_qos_profile_default, &sub_options);
  ASSERT_NE(nullptr, sub) << rmw_get_error_string().str;
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(RMW_RET_OK, rmw_destroy_subscription(node, sub)) << rmw_get_error_string().str;
  });

  auto * original_reader = rmw_fastrtps_cpp::get_datareader(sub);
  ASSERT_NE(nullptr, original_reader);

  rcutils_allocator_t allocator = rcutils_get_default_allocator();
  rmw_subscription_content_filter_options_t clear_options =
    rmw_get_zero_initialized_content_filter_options();
  ASSERT_EQ(
    RMW_RET_OK,
    rmw_subscription_content_filter_options_init("", 0, nullptr, &allocator, &clear_options));
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(
      RMW_RET_OK,
      rmw_subscription_content_filter_options_fini(&clear_options, &allocator));
  });

  EXPECT_EQ(RMW_RET_ERROR, rmw_subscription_set_content_filter(sub, &clear_options));
  rmw_reset_error();

  EXPECT_EQ(original_reader, rmw_fastrtps_cpp::get_datareader(sub));
  EXPECT_FALSE(sub->is_cft_enabled);
}
