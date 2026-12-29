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
#include <cstdint>
#include <string>
#include <thread>

#include "gtest/gtest.h"

#include "fastcdr/Cdr.h"
#include "fastcdr/FastBuffer.h"
#include "fastdds/rtps/common/WriteParams.hpp"

#include "osrf_testing_tools_cpp/scope_exit.hpp"

#include "rcutils/allocator.h"

#include "rmw/error_handling.h"
#include "rmw/rmw.h"

#include "rmw_fastrtps_cpp/get_client.hpp"
#include "rmw_fastrtps_cpp/get_service.hpp"
#include "rmw_fastrtps_shared_cpp/TypeSupport.hpp"

#include "rosidl_runtime_c/message_type_support_struct.h"
#include "rosidl_runtime_c/service_type_support_struct.h"
#include "rosidl_runtime_cpp/message_type_support_decl.hpp"
#include "rosidl_typesupport_fastrtps_cpp/identifier.hpp"
#include "rosidl_typesupport_fastrtps_cpp/service_type_support.h"

#include "test_msgs/msg/detail/unbounded_sequences__rosidl_typesupport_fastrtps_cpp.hpp"
#include "test_msgs/msg/unbounded_sequences.hpp"

namespace
{

const rosidl_service_type_support_t *
get_test_service_typesupport_handle(
  const rosidl_service_type_support_t * handle,
  const char * identifier)
{
  if (std::string(handle->typesupport_identifier) == identifier) {
    return handle;
  }
  return nullptr;
}

const rosidl_type_hash_t *
get_test_service_type_hash(const rosidl_service_type_support_t *)
{
  static const rosidl_type_hash_t zero_hash = rosidl_get_zero_initialized_type_hash();
  return &zero_hash;
}

const rosidl_service_type_support_t *
get_unbounded_sequences_service_ts()
{
  static const rosidl_message_type_support_t * msg_ts_dispatch =
    rosidl_typesupport_cpp::get_message_type_support_handle<test_msgs::msg::UnboundedSequences>();
  static const rosidl_message_type_support_t * msg_ts_fastrtps =
    ROSIDL_TYPESUPPORT_INTERFACE__MESSAGE_SYMBOL_NAME(
    rosidl_typesupport_fastrtps_cpp, test_msgs, msg, UnboundedSequences)();
  static const service_type_support_callbacks_t callbacks = {
    "test_msgs::srv",
    "UnboundedSequencesCdrBounds",
    msg_ts_fastrtps,
    msg_ts_fastrtps,
  };
  static const rosidl_service_type_support_t handle = {
    rosidl_typesupport_fastrtps_cpp::typesupport_identifier,
    &callbacks,
    &get_test_service_typesupport_handle,
    msg_ts_dispatch,
    msg_ts_dispatch,
    nullptr,
    nullptr,
    nullptr,
    &get_test_service_type_hash,
    nullptr,
    nullptr,
  };
  return &handle;
}

bool
wait_for_match(
  eprosima::fastdds::dds::DataWriter * writer,
  std::chrono::milliseconds timeout = std::chrono::milliseconds(5000))
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  eprosima::fastdds::dds::PublicationMatchedStatus status;
  while (std::chrono::steady_clock::now() < deadline) {
    if (writer->get_publication_matched_status(status) == eprosima::fastdds::dds::RETCODE_OK &&
      status.current_count > 0)
    {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool
wait_for_unread(
  eprosima::fastdds::dds::DataReader * reader,
  std::chrono::milliseconds timeout = std::chrono::milliseconds(5000))
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (reader->get_unread_count() > 0) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

void
serialize_malformed_unbounded_sequences(
  eprosima::fastcdr::Cdr & ser,
  uint32_t bogus_count)
{
  ser.serialize_encapsulation();
  // Write 0-length counts for the 14 primitive/string sequences preceding basic_types_values.
  for (int i = 0; i < 14; ++i) {
    ser << static_cast<uint32_t>(0);
  }
  // Advertise an impossibly large basic_types_values sequence with no remaining bytes.
  ser << bogus_count;
}

class TestServiceCdrBounds : public ::testing::Test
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
        EXPECT_EQ(RMW_RET_OK, rmw_init_options_fini(&options)) << rmw_get_error_string().str;
    });
    ret = rmw_enclave_options_copy("/", &allocator, &options.enclave);
    ASSERT_EQ(RMW_RET_OK, ret) << rcutils_get_error_string().str;
    options.discovery_options.automatic_discovery_range = RMW_AUTOMATIC_DISCOVERY_RANGE_LOCALHOST;
    ret = rmw_init(&options, &context);
    ASSERT_EQ(RMW_RET_OK, ret) << rmw_get_error_string().str;
    node = rmw_create_node(&context, "test_service_cdr_bounds", "/");
    ASSERT_NE(nullptr, node) << rmw_get_error_string().str;
    service = rmw_create_service(
      node, get_unbounded_sequences_service_ts(), "/test_service_cdr_bounds",
      &rmw_qos_profile_services_default);
    ASSERT_NE(nullptr, service) << rmw_get_error_string().str;
    client = rmw_create_client(
      node, get_unbounded_sequences_service_ts(), "/test_service_cdr_bounds",
      &rmw_qos_profile_services_default);
    ASSERT_NE(nullptr, client) << rmw_get_error_string().str;

    auto * req_writer = rmw_fastrtps_cpp::get_request_datawriter(client);
    auto * resp_writer = rmw_fastrtps_cpp::get_response_datawriter(service);
    ASSERT_NE(nullptr, req_writer);
    ASSERT_NE(nullptr, resp_writer);
    ASSERT_TRUE(wait_for_match(req_writer));
    ASSERT_TRUE(wait_for_match(resp_writer));
  }

  void TearDown() override
  {
    if (client) {
      EXPECT_EQ(RMW_RET_OK, rmw_destroy_client(node, client)) << rmw_get_error_string().str;
    }
    if (service) {
      EXPECT_EQ(RMW_RET_OK, rmw_destroy_service(node, service)) << rmw_get_error_string().str;
    }
    if (node) {
      EXPECT_EQ(RMW_RET_OK, rmw_destroy_node(node)) << rmw_get_error_string().str;
    }
    EXPECT_EQ(RMW_RET_OK, rmw_shutdown(&context)) << rmw_get_error_string().str;
    EXPECT_EQ(RMW_RET_OK, rmw_context_fini(&context)) << rmw_get_error_string().str;
  }

  rmw_context_t context{rmw_get_zero_initialized_context()};
  rmw_node_t * node{nullptr};
  rmw_service_t * service{nullptr};
  rmw_client_t * client{nullptr};
};

TEST_F(TestServiceCdrBounds, reject_oversized_request_sequence_without_growing_buffer)
{
  constexpr uint32_t kBogusCount = 4000000;
  char raw_bytes[128]{};
  eprosima::fastcdr::FastBuffer fastbuffer(raw_bytes, sizeof(raw_bytes));
  eprosima::fastcdr::Cdr ser(
    fastbuffer, eprosima::fastcdr::Cdr::DEFAULT_ENDIAN, eprosima::fastcdr::CdrVersion::XCDRv1);
  serialize_malformed_unbounded_sequences(ser, kBogusCount);

  auto * req_writer = rmw_fastrtps_cpp::get_request_datawriter(client);
  auto * req_reader = rmw_fastrtps_cpp::get_request_datareader(service);
  auto * resp_reader = rmw_fastrtps_cpp::get_response_datareader(client);
  ASSERT_NE(nullptr, req_writer);
  ASSERT_NE(nullptr, req_reader);
  ASSERT_NE(nullptr, resp_reader);

  rmw_fastrtps_shared_cpp::SerializedData data{
    rmw_fastrtps_shared_cpp::FASTDDS_SERIALIZED_DATA_TYPE_CDR_BUFFER, &ser, nullptr};
  eprosima::fastdds::rtps::WriteParams wparams;
  wparams.related_sample_identity().writer_guid() = resp_reader->guid();
  ASSERT_EQ(eprosima::fastdds::dds::RETCODE_OK, req_writer->write(&data, wparams));
  ASSERT_TRUE(wait_for_unread(req_reader));

  rmw_service_info_t request_header{};
  test_msgs::msg::UnboundedSequences request_msg;
  bool taken = false;

  testing::internal::CaptureStderr();
  const rmw_ret_t ret = rmw_take_request(service, &request_header, &request_msg, &taken);
  const std::string stderr_output = testing::internal::GetCapturedStderr();

  EXPECT_EQ(RMW_RET_OK, ret);
  EXPECT_FALSE(taken);
  EXPECT_EQ(0u, request_msg.basic_types_values.size());
  EXPECT_NE(std::string::npos, stderr_output.find("sequence size exceeds remaining buffer"))
    << "stderr was: " << stderr_output;
}

TEST_F(TestServiceCdrBounds, reject_oversized_response_sequence_without_growing_buffer)
{
  constexpr uint32_t kBogusCount = 4000000;
  char raw_bytes[128]{};
  eprosima::fastcdr::FastBuffer fastbuffer(raw_bytes, sizeof(raw_bytes));
  eprosima::fastcdr::Cdr ser(
    fastbuffer, eprosima::fastcdr::Cdr::DEFAULT_ENDIAN, eprosima::fastcdr::CdrVersion::XCDRv1);
  serialize_malformed_unbounded_sequences(ser, kBogusCount);

  auto * resp_writer = rmw_fastrtps_cpp::get_response_datawriter(service);
  auto * resp_reader = rmw_fastrtps_cpp::get_response_datareader(client);
  ASSERT_NE(nullptr, resp_writer);
  ASSERT_NE(nullptr, resp_reader);

  rmw_fastrtps_shared_cpp::SerializedData data{
    rmw_fastrtps_shared_cpp::FASTDDS_SERIALIZED_DATA_TYPE_CDR_BUFFER, &ser, nullptr};
  eprosima::fastdds::rtps::WriteParams wparams;
  wparams.related_sample_identity().writer_guid() = resp_reader->guid();
  wparams.related_sample_identity().sequence_number().low = 1;
  ASSERT_EQ(eprosima::fastdds::dds::RETCODE_OK, resp_writer->write(&data, wparams));
  ASSERT_TRUE(wait_for_unread(resp_reader));

  rmw_service_info_t response_header{};
  test_msgs::msg::UnboundedSequences response_msg;
  bool taken = false;

  testing::internal::CaptureStderr();
  const rmw_ret_t ret = rmw_take_response(client, &response_header, &response_msg, &taken);
  const std::string stderr_output = testing::internal::GetCapturedStderr();

  EXPECT_EQ(RMW_RET_OK, ret);
  EXPECT_FALSE(taken);
  EXPECT_EQ(0u, response_msg.basic_types_values.size());
  EXPECT_NE(std::string::npos, stderr_output.find("sequence size exceeds remaining buffer"))
    << "stderr was: " << stderr_output;
}

TEST_F(TestServiceCdrBounds, valid_request_and_response_roundtrip)
{
  test_msgs::msg::UnboundedSequences req;
  req.bool_values.push_back(true);
  req.alignment_check = 42;
  int64_t seq_id = 0;
  ASSERT_EQ(RMW_RET_OK, rmw_send_request(client, &req, &seq_id));

  auto * req_reader = rmw_fastrtps_cpp::get_request_datareader(service);
  ASSERT_NE(nullptr, req_reader);
  ASSERT_TRUE(wait_for_unread(req_reader));

  rmw_service_info_t req_header{};
  test_msgs::msg::UnboundedSequences recv_req;
  bool taken = false;
  EXPECT_EQ(RMW_RET_OK, rmw_take_request(service, &req_header, &recv_req, &taken));
  ASSERT_TRUE(taken);
  ASSERT_EQ(1u, recv_req.bool_values.size());
  EXPECT_TRUE(recv_req.bool_values[0]);
  EXPECT_EQ(42, recv_req.alignment_check);

  test_msgs::msg::UnboundedSequences resp;
  resp.int32_values.push_back(-7);
  resp.alignment_check = 99;
  ASSERT_EQ(RMW_RET_OK, rmw_send_response(service, &req_header.request_id, &resp));

  auto * resp_reader = rmw_fastrtps_cpp::get_response_datareader(client);
  ASSERT_NE(nullptr, resp_reader);
  ASSERT_TRUE(wait_for_unread(resp_reader));

  rmw_service_info_t resp_header{};
  test_msgs::msg::UnboundedSequences recv_resp;
  taken = false;
  EXPECT_EQ(RMW_RET_OK, rmw_take_response(client, &resp_header, &recv_resp, &taken));
  ASSERT_TRUE(taken);
  ASSERT_EQ(1u, recv_resp.int32_values.size());
  EXPECT_EQ(-7, recv_resp.int32_values[0]);
  EXPECT_EQ(99, recv_resp.alignment_check);
}

}  // namespace
