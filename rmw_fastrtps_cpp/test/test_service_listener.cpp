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
#include <cstddef>
#include <cstdint>
#include <thread>

#include "gtest/gtest.h"

#include "osrf_testing_tools_cpp/scope_exit.hpp"

#include "rcutils/allocator.h"

#include "rmw/error_handling.h"
#include "rmw/rmw.h"

#include "rmw_fastrtps_shared_cpp/custom_service_info.hpp"

#include "test_msgs/srv/basic_types.h"

class TestServiceListener : public ::testing::Test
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
    node = rmw_create_node(&context, "test_service_listener", "/");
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

// A Fast DDS thread may already be about to notify new data when the on-new-request callback is
// cleared, and then call on_data_available() right after it, so it must handle no callback.
TEST_F(TestServiceListener, data_available_after_callback_cleared) {
  const rosidl_service_type_support_t * ts =
    ROSIDL_GET_SRV_TYPE_SUPPORT(test_msgs, srv, BasicTypes);
  rmw_qos_profile_t qos_profile = rmw_qos_profile_services_default;
  rmw_service_t * service = rmw_create_service(
    node, ts, "/test_service_listener", &qos_profile);
  ASSERT_NE(nullptr, service) << rmw_get_error_string().str;
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(RMW_RET_OK, rmw_destroy_service(node, service)) << rmw_get_error_string().str;
  });
  rmw_client_t * client = rmw_create_client(node, ts, "/test_service_listener", &qos_profile);
  ASSERT_NE(nullptr, client) << rmw_get_error_string().str;
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    EXPECT_EQ(RMW_RET_OK, rmw_destroy_client(node, client)) << rmw_get_error_string().str;
  });

  size_t notified_requests = 0;
  auto callback = [](const void * user_data, size_t number_of_events) {
      *static_cast<size_t *>(const_cast<void *>(user_data)) += number_of_events;
    };
  ASSERT_EQ(
    RMW_RET_OK,
    rmw_service_set_on_new_request_callback(service, callback, &notified_requests)) <<
    rmw_get_error_string().str;
  ASSERT_EQ(
    RMW_RET_OK, rmw_service_set_on_new_request_callback(service, nullptr, nullptr)) <<
    rmw_get_error_string().str;

  bool is_available = false;
  for (int i = 0; i < 100 && !is_available; ++i) {
    ASSERT_EQ(RMW_RET_OK, rmw_service_server_is_available(node, client, &is_available));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  ASSERT_TRUE(is_available);

  test_msgs__srv__BasicTypes_Request request;
  ASSERT_TRUE(test_msgs__srv__BasicTypes_Request__init(&request));
  OSRF_TESTING_TOOLS_CPP_SCOPE_EXIT(
  {
    test_msgs__srv__BasicTypes_Request__fini(&request);
  });
  int64_t sequence_id = 0;
  ASSERT_EQ(RMW_RET_OK, rmw_send_request(client, &request, &sequence_id)) <<
    rmw_get_error_string().str;

  auto info = static_cast<CustomServiceInfo *>(service->data);
  for (int i = 0; i < 100 && 0u == info->request_reader_->get_unread_count(false); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  ASSERT_LT(0u, info->request_reader_->get_unread_count(false));

  info->listener_->on_data_available(info->request_reader_);
  EXPECT_EQ(0u, notified_requests);
}
