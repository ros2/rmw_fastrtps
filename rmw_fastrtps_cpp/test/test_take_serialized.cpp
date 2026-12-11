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

#include <array>
#include <cstdint>
#include <cstring>

#include "gtest/gtest.h"

#include "fastcdr/Cdr.h"
#include "fastcdr/FastBuffer.h"
#include "fastdds/rtps/common/SerializedPayload.hpp"

#include "osrf_testing_tools_cpp/scope_exit.hpp"

#include "rcutils/allocator.h"

#include "rmw/error_handling.h"
#include "rmw/rmw.h"
#include "rmw/serialized_message.h"

#include "rmw_fastrtps_cpp/get_subscriber.hpp"
#include "rmw_fastrtps_shared_cpp/TypeSupport.hpp"

#include "rosidl_runtime_c/string_functions.h"

#include "rosidl_typesupport_fastrtps_c/identifier.h"

#include "test_msgs/msg/strings.h"

class TestTakeSerialized : public ::testing::Test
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
      rmw_ret_t ret = rmw_init_options_fini(&options);
      EXPECT_EQ(RMW_RET_OK, ret) << rmw_get_error_string().str;
    });
    ret = rmw_enclave_options_copy("/", &allocator, &options.enclave);
    ASSERT_EQ(RMW_RET_OK, ret) << rmw_get_error_string().str;
    options.discovery_options.automatic_discovery_range = RMW_AUTOMATIC_DISCOVERY_RANGE_LOCALHOST;
    ret = rmw_init(&options, &context);
    ASSERT_EQ(RMW_RET_OK, ret) << rmw_get_error_string().str;
    node = rmw_create_node(&context, "test_take_serialized", "/");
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

// Take loops reuse one buffer when they skip a sample, so each payload must replace the last
TEST_F(TestTakeSerialized, cdr_buffer_takes_each_payload) {
  rmw_subscription_options_t options = rmw_get_default_subscription_options();
  rmw_subscription_t * sub = rmw_create_subscription(
    node, ROSIDL_GET_MSG_TYPE_SUPPORT(test_msgs, msg, Strings), "/test_take_serialized",
    &rmw_qos_profile_default, &options);
  ASSERT_NE(nullptr, sub) << rmw_get_error_string().str;
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(RMW_RET_OK, rmw_destroy_subscription(node, sub));
  });
  auto type_support = rmw_fastrtps_cpp::get_datareader(sub)->type();

  eprosima::fastcdr::FastBuffer buffer;
  rmw_fastrtps_shared_cpp::SerializedData data{
    rmw_fastrtps_shared_cpp::FASTDDS_SERIALIZED_DATA_TYPE_CDR_BUFFER, &buffer, nullptr};
  eprosima::fastdds::rtps::SerializedPayload_t skipped(8);
  skipped.length = skipped.max_size;
  std::memset(skipped.data, 'a', skipped.length);
  ASSERT_TRUE(type_support.deserialize(skipped, &data));

  eprosima::fastdds::rtps::SerializedPayload_t next(16);
  next.length = next.max_size;
  std::memset(next.data, 'b', next.length);
  ASSERT_TRUE(type_support.deserialize(next, &data));
  ASSERT_EQ(next.length, buffer.getBufferSize());
  EXPECT_EQ(0, std::memcmp(next.data, buffer.getBuffer(), next.length));
}

TEST_F(TestTakeSerialized, reject_xcdr2_encapsulation) {
  const rosidl_message_type_support_t * msg_ts =
    ROSIDL_GET_MSG_TYPE_SUPPORT(test_msgs, msg, Strings);
  const rosidl_message_type_support_t * ts_c = get_message_typesupport_handle(
    msg_ts, rosidl_typesupport_fastrtps_c__identifier);
  ASSERT_NE(nullptr, ts_c);
  rmw_subscription_options_t options = rmw_get_default_subscription_options();
  rmw_subscription_t * sub = rmw_create_subscription(
    node, msg_ts, "/test_take_xcdr2",
    &rmw_qos_profile_default, &options);
  ASSERT_NE(nullptr, sub) << rmw_get_error_string().str;
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(RMW_RET_OK, rmw_destroy_subscription(node, sub));
  });
  auto type_support = rmw_fastrtps_cpp::get_datareader(sub)->type();

  test_msgs__msg__Strings in_msg;
  ASSERT_TRUE(test_msgs__msg__Strings__init(&in_msg));
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    test_msgs__msg__Strings__fini(&in_msg);
  });
  ASSERT_TRUE(rosidl_runtime_c__String__assign(&in_msg.string_value, "hello"));

  rmw_serialized_message_t serialized = rmw_get_zero_initialized_serialized_message();
  rcutils_allocator_t allocator = rcutils_get_default_allocator();
  ASSERT_EQ(RMW_RET_OK, rmw_serialized_message_init(&serialized, 64, &allocator));
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(RMW_RET_OK, rmw_serialized_message_fini(&serialized));
  });
  ASSERT_EQ(RMW_RET_OK, rmw_serialize(&in_msg, msg_ts, &serialized));

  test_msgs__msg__Strings out_msg;
  ASSERT_TRUE(test_msgs__msg__Strings__init(&out_msg));
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    test_msgs__msg__Strings__fini(&out_msg);
  });
  ASSERT_EQ(RMW_RET_OK, rmw_deserialize(&serialized, msg_ts, &out_msg));
  EXPECT_STREQ("hello", out_msg.string_value.data);

  ASSERT_TRUE(rosidl_runtime_c__String__assign(&out_msg.string_value, "reset"));
  eprosima::fastdds::rtps::SerializedPayload_t valid_payload(
    static_cast<uint32_t>(serialized.buffer_length));
  valid_payload.length = static_cast<uint32_t>(serialized.buffer_length);
  std::memcpy(valid_payload.data, serialized.buffer, serialized.buffer_length);
  rmw_fastrtps_shared_cpp::SerializedData valid_ros_data{
    rmw_fastrtps_shared_cpp::FASTDDS_SERIALIZED_DATA_TYPE_ROS_MESSAGE, &out_msg,
    ts_c->data};
  ASSERT_TRUE(type_support.deserialize(valid_payload, &valid_ros_data));
  EXPECT_STREQ("hello", out_msg.string_value.data);

  // Build an XCDR2 payload template (encapsulation + 4-byte DHEADER + string data)
  // and sweep all six XCDR2 encapsulation kinds (PLAIN/DELIMIT/PL CDR2 BE/LE).
  constexpr uint8_t xcdr2_kinds[] = {0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B};
  for (uint8_t kind : xcdr2_kinds) {
    const bool is_little_endian = (kind & 0x01) != 0;
    std::array<uint8_t, 24> raw_payload{};
    raw_payload[0] = 0x00;
    raw_payload[1] = kind;
    raw_payload[2] = 0x00;
    raw_payload[3] = 0x00;
    // 4-byte XCDR2 DHEADER = 8, followed by a 4-byte string length = 4 ("bad\0")
    if (is_little_endian) {
      raw_payload[4] = 0x08;
      raw_payload[8] = 0x04;
    } else {
      raw_payload[7] = 0x08;
      raw_payload[11] = 0x04;
    }
    std::memcpy(&raw_payload[12], "bad", 4);

    ASSERT_TRUE(rosidl_runtime_c__String__assign(&out_msg.string_value, "initial"));
    ASSERT_GE(serialized.buffer_capacity, raw_payload.size());
    std::memcpy(serialized.buffer, raw_payload.data(), raw_payload.size());
    serialized.buffer_length = raw_payload.size();

    rmw_reset_error();
    EXPECT_EQ(RMW_RET_ERROR, rmw_deserialize(&serialized, msg_ts, &out_msg));
    EXPECT_TRUE(rmw_error_is_set());
    rmw_reset_error();
    EXPECT_STREQ("initial", out_msg.string_value.data);

    eprosima::fastdds::rtps::SerializedPayload_t payload(
      static_cast<uint32_t>(raw_payload.size()));
    payload.length = static_cast<uint32_t>(raw_payload.size());
    std::memcpy(payload.data, raw_payload.data(), raw_payload.size());
    rmw_fastrtps_shared_cpp::SerializedData ros_data{
      rmw_fastrtps_shared_cpp::FASTDDS_SERIALIZED_DATA_TYPE_ROS_MESSAGE, &out_msg,
      ts_c->data};
    EXPECT_FALSE(type_support.deserialize(payload, &ros_data));
    EXPECT_TRUE(rmw_error_is_set());
    rmw_reset_error();
    EXPECT_STREQ("initial", out_msg.string_value.data);
  }
}
