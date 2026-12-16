// Copyright 2020 Open Source Robotics Foundation, Inc.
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

#include <string>

#include "gtest/gtest.h"

#include "rmw/qos_profiles.h"
#include "rmw/validate_full_topic_name.h"

#include "rmw_fastrtps_shared_cpp/demangle.hpp"
#include "rmw_fastrtps_shared_cpp/names.hpp"
#include "rmw_fastrtps_shared_cpp/namespace_prefix.hpp"

TEST(NamespaceTest, get_prefix) {
  EXPECT_EQ("", _get_ros_prefix_if_exists(""));
  EXPECT_EQ("", _get_ros_prefix_if_exists("not/a_ros_prefix"));
  for (const auto & prefix : _get_all_ros_prefixes()) {
    EXPECT_EQ("", _get_ros_prefix_if_exists(prefix));
    EXPECT_EQ("", _get_ros_prefix_if_exists(prefix + "_should_not_match"));
    EXPECT_EQ("", _get_ros_prefix_if_exists("th/is_should_not_match/" + prefix));
    EXPECT_EQ(prefix, _get_ros_prefix_if_exists(prefix + "/"));
    EXPECT_EQ(prefix, _get_ros_prefix_if_exists(prefix + "/should_match"));
  }
}

TEST(NamespaceTest, strip_prefix) {
  EXPECT_EQ("", _strip_ros_prefix_if_exists(""));
  EXPECT_EQ("/no_ros_prefix/test", _strip_ros_prefix_if_exists("/no_ros_prefix/test"));
  for (const auto & prefix : _get_all_ros_prefixes()) {
    EXPECT_EQ(prefix, _strip_ros_prefix_if_exists(prefix));
    EXPECT_EQ("/", _strip_ros_prefix_if_exists(prefix + "/"));
    EXPECT_EQ(
      prefix + "should_not_be_stripped",
      _strip_ros_prefix_if_exists(prefix + "should_not_be_stripped"));
    EXPECT_EQ(
      "th/is_should_not_be_stripped/" + prefix,
      _strip_ros_prefix_if_exists("th/is_should_not_be_stripped/" + prefix));
    EXPECT_EQ("/should_be_stripped", _strip_ros_prefix_if_exists(prefix + "/should_be_stripped"));
  }
}

TEST(NamespaceTest, resolve_prefix) {
  EXPECT_EQ("", _resolve_prefix("", ""));
  EXPECT_EQ("", _resolve_prefix("", "some_ros_prefix"));
  EXPECT_EQ("", _resolve_prefix("/test", "some_ros_prefix"));
  EXPECT_EQ("/test", _resolve_prefix("/test", ""));
  EXPECT_EQ("", _resolve_prefix("some_ros_prefix", "some_ros_prefix"));
  EXPECT_EQ("/", _resolve_prefix("some_ros_prefix/", "some_ros_prefix"));
  EXPECT_EQ(
    "/test_some_ros_prefix",
    _resolve_prefix("some_ros_prefix/test_some_ros_prefix", "some_ros_prefix"));
  EXPECT_EQ(
    "", _resolve_prefix("some_ros_prefix_test", "some_ros_prefix"));
  EXPECT_EQ(
    "", _resolve_prefix("this_ros_prefix/test/some_ros_prefix", "some_ros_prefix"));
}

TEST(NamespaceTest, name_mangling) {
  rmw_qos_profile_t qos_profile = rmw_qos_profile_unknown;
  qos_profile.avoid_ros_namespace_conventions = false;

#ifndef NDEBUG
  EXPECT_DEATH(_create_topic_name(nullptr, "", "", ""), "");

  EXPECT_DEATH(_create_topic_name(&qos_profile, "", nullptr, ""), "");
#endif

  EXPECT_STREQ(
    "some_ros_prefix/test__suffix", _create_topic_name(
      &qos_profile, "some_ros_prefix", "/test", "__suffix").c_str());

  EXPECT_STREQ(
    "/test__suffix", _create_topic_name(
      &qos_profile, nullptr, "/test", "__suffix").c_str());

  EXPECT_STREQ(
    "some_ros_prefix/test", _create_topic_name(
      &qos_profile, "some_ros_prefix", "/test", nullptr).c_str());

  qos_profile.avoid_ros_namespace_conventions = true;
  EXPECT_STREQ(
    "/test__suffix", _create_topic_name(
      &qos_profile, "some_ros_prefix", "/test", "__suffix").c_str());
}

TEST(DemangleTest, demangle_if_ros_topic) {
  EXPECT_EQ("", _demangle_if_ros_topic(""));
  EXPECT_EQ("not_ros/chatter", _demangle_if_ros_topic("not_ros/chatter"));
  EXPECT_EQ("rt/", _demangle_if_ros_topic("rt/"));
  EXPECT_EQ("rq/", _demangle_if_ros_topic("rq/"));
  EXPECT_EQ("rr/", _demangle_if_ros_topic("rr/"));
  EXPECT_EQ("rt/foo/", _demangle_if_ros_topic("rt/foo/"));
  EXPECT_EQ("rt//foo", _demangle_if_ros_topic("rt//foo"));
  EXPECT_EQ("rt/123", _demangle_if_ros_topic("rt/123"));
  EXPECT_EQ("rt/foo-bar", _demangle_if_ros_topic("rt/foo-bar"));
  const std::string embedded_nul("rt/foo\0bar", 10);
  EXPECT_EQ(embedded_nul, _demangle_if_ros_topic(embedded_nul));
  const std::string overlong_topic = "rt/" + std::string(RMW_TOPIC_MAX_NAME_LENGTH, 'a');
  EXPECT_EQ(overlong_topic, _demangle_if_ros_topic(overlong_topic));
  EXPECT_EQ("/chatter", _demangle_if_ros_topic("rt/chatter"));
  EXPECT_EQ("/srvRequest", _demangle_if_ros_topic("rq/srvRequest"));
  EXPECT_EQ("/srvReply", _demangle_if_ros_topic("rr/srvReply"));
}

TEST(DemangleTest, demangle_ros_topic_from_topic) {
  EXPECT_EQ("", _demangle_ros_topic_from_topic(""));
  EXPECT_EQ("", _demangle_ros_topic_from_topic("not_ros"));
  EXPECT_EQ("", _demangle_ros_topic_from_topic("rq/srvRequest"));
  EXPECT_EQ("", _demangle_ros_topic_from_topic("rt/"));
  EXPECT_EQ("", _demangle_ros_topic_from_topic("rt/foo/"));
  EXPECT_EQ("", _demangle_ros_topic_from_topic("rt//foo"));
  EXPECT_EQ("", _demangle_ros_topic_from_topic("rt/foo//bar"));
  EXPECT_EQ("", _demangle_ros_topic_from_topic("rt/123"));
  EXPECT_EQ("", _demangle_ros_topic_from_topic("rt/foo/1bar"));
  EXPECT_EQ("", _demangle_ros_topic_from_topic("rt/foo-bar"));
  EXPECT_EQ("", _demangle_ros_topic_from_topic("rt/foo bar"));
  const std::string embedded_nul("rt/foo\0bar", 10);
  EXPECT_EQ("", _demangle_ros_topic_from_topic(embedded_nul));
  const std::string max_topic(RMW_TOPIC_MAX_NAME_LENGTH - 1, 'a');
  EXPECT_EQ("/" + max_topic, _demangle_ros_topic_from_topic("rt/" + max_topic));
  EXPECT_EQ(
    "", _demangle_ros_topic_from_topic("rt/" + std::string(RMW_TOPIC_MAX_NAME_LENGTH, 'a')));
  EXPECT_EQ("/chatter", _demangle_ros_topic_from_topic("rt/chatter"));
  EXPECT_EQ("/ns/chatter", _demangle_ros_topic_from_topic("rt/ns/chatter"));
  EXPECT_EQ(
    "/my_action/_action/status",
    _demangle_ros_topic_from_topic("rt/my_action/_action/status"));
}

TEST(DemangleTest, demangle_service_from_topic) {
  EXPECT_EQ("", _demangle_service_from_topic(""));
  EXPECT_EQ("", _demangle_service_from_topic("not_ros"));
  EXPECT_EQ("", _demangle_service_from_topic("rt/chatter"));
  EXPECT_EQ("", _demangle_service_from_topic("rq/"));
  EXPECT_EQ("", _demangle_service_from_topic("rr/"));
  EXPECT_EQ("", _demangle_service_from_topic("rq/Request"));
  EXPECT_EQ("", _demangle_service_from_topic("rr/Reply"));
  EXPECT_EQ("", _demangle_service_from_topic("rq/foo/Request"));
  EXPECT_EQ("", _demangle_service_from_topic("rr/foo/Reply"));
  EXPECT_EQ("", _demangle_service_from_topic("rq//fooRequest"));
  EXPECT_EQ("", _demangle_service_from_topic("rr/foo//barReply"));
  EXPECT_EQ("", _demangle_service_from_topic("rq/123Request"));
  EXPECT_EQ("", _demangle_service_from_topic("rr/foo/1barReply"));
  EXPECT_EQ("", _demangle_service_from_topic("rq/foo-barRequest"));
  EXPECT_EQ("", _demangle_service_from_topic("rr/foo barReply"));
  const std::string embedded_nul_req("rq/foo\0barRequest", 17);
  const std::string embedded_nul_rep("rr/foo\0barReply", 15);
  EXPECT_EQ("", _demangle_service_request_from_topic(embedded_nul_req));
  EXPECT_EQ("", _demangle_service_reply_from_topic(embedded_nul_rep));
  const std::string max_service(RMW_TOPIC_MAX_NAME_LENGTH - 1, 'a');
  EXPECT_EQ(
    "/" + max_service,
    _demangle_service_request_from_topic("rq/" + max_service + "Request"));
  EXPECT_EQ("/" + max_service, _demangle_service_reply_from_topic("rr/" + max_service + "Reply"));
  EXPECT_EQ(
    "", _demangle_service_request_from_topic(
      "rq/" + std::string(RMW_TOPIC_MAX_NAME_LENGTH, 'a') + "Request"));
  EXPECT_EQ(
    "", _demangle_service_reply_from_topic(
      "rr/" + std::string(RMW_TOPIC_MAX_NAME_LENGTH, 'a') + "Reply"));
  EXPECT_EQ("/add_two_ints", _demangle_service_request_from_topic("rq/add_two_intsRequest"));
  EXPECT_EQ("/ns/add_two_ints", _demangle_service_reply_from_topic("rr/ns/add_two_intsReply"));
  EXPECT_EQ("", _demangle_service_request_from_topic("rr/add_two_intsReply"));
  EXPECT_EQ("", _demangle_service_reply_from_topic("rq/add_two_intsRequest"));
  EXPECT_EQ("/add_two_ints", _demangle_service_from_topic("rq/add_two_intsRequest"));
  EXPECT_EQ("/ns/add_two_ints", _demangle_service_from_topic("rr/ns/add_two_intsReply"));
  EXPECT_EQ(
    "/fib/_action/send_goal",
    _demangle_service_from_topic("rq/fib/_action/send_goalRequest"));
  EXPECT_EQ("/Request", _demangle_service_from_topic("rq/RequestRequest"));
}

TEST(DemangleTest, demangle_if_ros_type) {
  EXPECT_EQ("", _demangle_if_ros_type(""));
  EXPECT_EQ("_", _demangle_if_ros_type("_"));
  EXPECT_EQ("not_a_ros_type", _demangle_if_ros_type("not_a_ros_type"));
  EXPECT_EQ("not_a_ros_type_", _demangle_if_ros_type("not_a_ros_type_"));
  EXPECT_EQ("dds_::", _demangle_if_ros_type("dds_::"));
  EXPECT_EQ("", _demangle_if_ros_type("dds_::_"));
  EXPECT_EQ("std_msgs/msg/String", _demangle_if_ros_type("std_msgs::msg::dds_::String_"));
}
