// Copyright 2019 Open Source Robotics Foundation, Inc.
// Copyright 2016-2018 Proyectos y Sistemas de Mantenimiento SL (eProsima).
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

#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

#include "fastdds/dds/core/policy/QosPolicies.hpp"
#include "fastdds/dds/domain/DomainParticipant.hpp"
#include "fastdds/dds/publisher/Publisher.hpp"
#include "fastdds/dds/publisher/qos/DataWriterQos.hpp"
#include "fastdds/dds/topic/TypeSupport.hpp"
#include "fastdds/dds/topic/Topic.hpp"
#include "fastdds/dds/topic/TopicDescription.hpp"
#include "fastdds/dds/topic/qos/TopicQos.hpp"
#include "fastdds/rtps/attributes/ResourceManagement.hpp"

#include "rcutils/error_handling.h"
#include "rcutils/logging_macros.h"
#include "rcutils/macros.h"

#include "rmw/allocators.h"
#include "rmw/error_handling.h"
#include "rmw/rmw.h"
#include "rmw/validate_full_topic_name.h"

#include "rcpputils/scope_exit.hpp"

#include "rmw_fastrtps_shared_cpp/create_rmw_gid.hpp"
#include "rmw_fastrtps_shared_cpp/custom_participant_info.hpp"
#include "rmw_fastrtps_shared_cpp/custom_publisher_info.hpp"
#include "rmw_fastrtps_shared_cpp/names.hpp"
#include "rmw_fastrtps_shared_cpp/namespace_prefix.hpp"
#include "rmw_fastrtps_shared_cpp/qos.hpp"
#include "rmw_fastrtps_shared_cpp/rmw_common.hpp"
#include "rmw_fastrtps_shared_cpp/utils.hpp"

#include "identifier.hpp"
#include "publisher.hpp"

#include "buffer_backend_context.hpp"
#include "rosidl_buffer_backend_registry/backend_utils.hpp"
#include "rosidl_typesupport_fastrtps_cpp/message_type_support.h"

#include "tracetools/tracetools.h"

#include "type_support_common.hpp"

namespace
{

// Only BufferPublisherState::deadline_writer is reported, so that a publish to
// several channels counts as one missed deadline.
class BufferChannelDataWriterListener final : public eprosima::fastdds::dds::DataWriterListener
{
public:
  BufferChannelDataWriterListener(
    RMWPublisherEvent * event, std::shared_ptr<BufferPublisherState> state)
  : event_(event), state_(std::move(state)) {}

  void on_offered_deadline_missed(
    eprosima::fastdds::dds::DataWriter * writer,
    const eprosima::fastdds::dds::OfferedDeadlineMissedStatus & status) override
  {
    if (event_ != nullptr && writer == state_->deadline_writer.load()) {
      event_->update_deadline(status.total_count, status.total_count_change);
    }
  }

private:
  RMWPublisherEvent * event_;
  std::shared_ptr<BufferPublisherState> state_;
};

}  // namespace

rmw_publisher_t *
rmw_fastrtps_cpp::create_publisher(
  CustomParticipantInfo * participant_info,
  const rosidl_message_type_support_t * type_supports,
  const char * topic_name,
  const rmw_qos_profile_t * qos_policies,
  const rmw_publisher_options_t * publisher_options)
{
  /////
  // Check input parameters
  RCUTILS_CAN_RETURN_WITH_ERROR_OF(nullptr);

  RMW_CHECK_ARGUMENT_FOR_NULL(participant_info, nullptr);
  RMW_CHECK_ARGUMENT_FOR_NULL(type_supports, nullptr);
  RMW_CHECK_ARGUMENT_FOR_NULL(topic_name, nullptr);
  if (0 == strlen(topic_name)) {
    RMW_SET_ERROR_MSG("create_publisher() called with an empty topic_name argument");
    return nullptr;
  }
  RMW_CHECK_ARGUMENT_FOR_NULL(qos_policies, nullptr);
  if (!qos_policies->avoid_ros_namespace_conventions) {
    int validation_result = RMW_TOPIC_VALID;
    rmw_ret_t ret = rmw_validate_full_topic_name(topic_name, &validation_result, nullptr);
    if (RMW_RET_OK != ret) {
      return nullptr;
    }
    if (RMW_TOPIC_VALID != validation_result) {
      const char * reason = rmw_full_topic_name_validation_result_string(validation_result);
      RMW_SET_ERROR_MSG_WITH_FORMAT_STRING(
        "create_publisher() called with invalid topic name: %s", reason);
      return nullptr;
    }
  }
  RMW_CHECK_ARGUMENT_FOR_NULL(publisher_options, nullptr);

  if (RMW_UNIQUE_NETWORK_FLOW_ENDPOINTS_STRICTLY_REQUIRED ==
    publisher_options->require_unique_network_flow_endpoints)
  {
    RMW_SET_ERROR_MSG("Unique network flow endpoints not supported on publishers");
    return nullptr;
  }

  /////
  // Check RMW QoS
  if (!is_valid_qos(*qos_policies)) {
    RMW_SET_ERROR_MSG("create_publisher() called with invalid QoS");
    return nullptr;
  }

  /////
  // Get RMW Type Support
  const rosidl_message_type_support_t * type_support = get_message_typesupport_handle(
    type_supports, RMW_FASTRTPS_CPP_TYPESUPPORT_C);
  if (!type_support) {
    rcutils_error_string_t prev_error_string = rcutils_get_error_string();
    rcutils_reset_error();
    type_support = get_message_typesupport_handle(
      type_supports, RMW_FASTRTPS_CPP_TYPESUPPORT_CPP);
    if (!type_support) {
      rcutils_error_string_t error_string = rcutils_get_error_string();
      rcutils_reset_error();
      RMW_SET_ERROR_MSG_WITH_FORMAT_STRING(
        "Type support not from this implementation. Got:\n"
        "    %s\n"
        "    %s\n"
        "while fetching it",
        prev_error_string.str, error_string.str);
      return nullptr;
    }
  }

  std::lock_guard<std::mutex> lck(participant_info->entity_creation_mutex_);

  /////
  // Find and check existing topic and type

  // Create Topic and Type names
  auto callbacks = static_cast<const message_type_support_callbacks_t *>(type_support->data);
  std::string type_name = _create_type_name(callbacks);
  auto topic_name_mangled =
    _create_topic_name(qos_policies, ros_topic_prefix, topic_name).to_string();

  eprosima::fastdds::dds::TypeSupport fastdds_type;
  eprosima::fastdds::dds::TopicDescription * des_topic;
  if (!rmw_fastrtps_shared_cpp::find_and_check_topic_and_type(
      participant_info,
      topic_name_mangled,
      type_name,
      &des_topic,
      &fastdds_type))
  {
    RMW_SET_ERROR_MSG_WITH_FORMAT_STRING(
      "create_publisher() called for existing topic name %s with incompatible type %s",
      topic_name_mangled.c_str(), type_name.c_str());
    return nullptr;
  }

  /////
  // Get Participant and Publisher
  eprosima::fastdds::dds::DomainParticipant * dds_participant = participant_info->participant_;
  eprosima::fastdds::dds::Publisher * publisher = participant_info->publisher_;

  /////
  // Create the custom Publisher struct (info)
  auto info = new (std::nothrow) CustomPublisherInfo();
  if (!info) {
    RMW_SET_ERROR_MSG("create_publisher() failed to allocate CustomPublisherInfo");
    return nullptr;
  }

  auto cleanup_info = rcpputils::make_scope_exit(
    [info, participant_info]() {
      rmw_fastrtps_shared_cpp::remove_topic_and_type(
        participant_info, info->publisher_event_, info->topic_, info->type_support_);
      delete info->data_writer_listener_;
      delete info->publisher_event_;
      delete info;
    });

  info->typesupport_identifier_ = type_support->typesupport_identifier;
  info->type_support_impl_ = callbacks;

  /////
  // Create the Type Support struct
  if (!fastdds_type) {
    auto tsupport = new (std::nothrow) MessageTypeSupport_cpp(callbacks, type_supports);
    if (!tsupport) {
      RMW_SET_ERROR_MSG("create_publisher() failed to allocate MessageTypeSupport");
      return nullptr;
    }

    // Transfer ownership to fastdds_type
    fastdds_type.reset(tsupport);
  }

  if (eprosima::fastdds::dds::RETCODE_OK != fastdds_type.register_type(dds_participant)) {
    RMW_SET_ERROR_MSG("create_publisher() failed to register type");
    return nullptr;
  }
  info->type_support_ = fastdds_type;

  info->type_support_->register_type_object_representation();

  /////
  // Create Listener
  info->publisher_event_ = new (std::nothrow) RMWPublisherEvent(info);
  if (!info->publisher_event_) {
    RMW_SET_ERROR_MSG("create_publisher() could not create publisher event");
    return nullptr;
  }

  info->data_writer_listener_ = new (std::nothrow) CustomDataWriterListener(info->publisher_event_);
  if (!info->data_writer_listener_) {
    RMW_SET_ERROR_MSG("create_publisher() could not create publisher data writer listener");
    return nullptr;
  }

  /////
  // Create and register Topic
  eprosima::fastdds::dds::TopicQos topic_qos = dds_participant->get_default_topic_qos();
  if (!get_topic_qos(*qos_policies, topic_qos)) {
    // get_topic_qos already set the error
    return nullptr;
  }

  info->topic_ = participant_info->find_or_create_topic(
    topic_name_mangled, type_name, topic_qos, info->publisher_event_);
  if (!info->topic_) {
    RMW_SET_ERROR_MSG("create_publisher() failed to create topic");
    return nullptr;
  }

  /////
  // Create DataWriter

  // If the user defined an XML file via env "FASTDDS_DEFAULT_PROFILES_FILE", try to load
  // datawriter which profile name matches with topic_name. If such profile does not exist,
  // then use the default Fast DDS QoS.
  eprosima::fastdds::dds::DataWriterQos writer_qos = publisher->get_default_datawriter_qos();

  // Try to load the profile with the topic name
  // It does not need to check the return code, as if the profile does not exist,
  // the QoS is already the default
  publisher->get_datawriter_qos_from_profile(topic_name, writer_qos);

  // Modify specific DataWriter Qos
  if (!participant_info->leave_middleware_default_qos) {
    if (participant_info->publishing_mode == publishing_mode_t::ASYNCHRONOUS) {
      writer_qos.publish_mode().kind = eprosima::fastdds::dds::ASYNCHRONOUS_PUBLISH_MODE;
    } else if (participant_info->publishing_mode == publishing_mode_t::SYNCHRONOUS) {
      writer_qos.publish_mode().kind = eprosima::fastdds::dds::SYNCHRONOUS_PUBLISH_MODE;
    }

    writer_qos.endpoint().history_memory_policy =
      eprosima::fastdds::rtps::PREALLOCATED_WITH_REALLOC_MEMORY_MODE;

    writer_qos.data_sharing().off();
  }

  // Resolve the effective QoS before deciding whether to enable buffer endpoints.
  const bool has_buffer_fields = callbacks->has_buffer_fields;
  if (!get_datawriter_qos(
      *qos_policies, *type_supports->get_type_hash_func(type_supports),
      writer_qos, nullptr, nullptr))
  {
    RMW_SET_ERROR_MSG("create_publisher() failed setting data writer QoS");
    return nullptr;
  }

  // Buffer backends do not support transient-local durability. Those publishers
  // use only the base DataWriter, which provides the required history cache.
  const bool use_buffer_endpoints = has_buffer_fields &&
    writer_qos.durability().kind !=
    eprosima::fastdds::dds::TRANSIENT_LOCAL_DURABILITY_QOS;

  std::unordered_map<std::string, std::string> backend_metadata;
  if (use_buffer_endpoints) {
    auto * backend_context =
      static_cast<rmw_fastrtps_cpp::BufferBackendContext *>(
      participant_info->buffer_serialization_context_);
    if (backend_context) {
      backend_metadata = rosidl_buffer_backend_registry::get_all_backend_metadata(
        backend_context->backend_instances);
    }
    // CPU serialization is always implicitly supported by buffer-aware publishers.
    // Advertise "cpu" so subscribers can discover this publisher via user_data.
    if (backend_metadata.find("cpu") == backend_metadata.end()) {
      backend_metadata["cpu"] = "";
    }

    // Rebuild user_data with buffer backend metadata for discovery.
    if (!get_datawriter_qos(
        *qos_policies, *type_supports->get_type_hash_func(type_supports),
        writer_qos, nullptr, &backend_metadata))
    {
      RMW_SET_ERROR_MSG("create_publisher() failed setting buffer-aware data writer QoS");
      return nullptr;
    }
  }

  // Apply resource limits QoS if the type is keyed
  if (fastdds_type->is_compute_key_provided &&
    !participant_info->leave_middleware_default_qos)
  {
    rmw_fastrtps_shared_cpp::apply_qos_resource_limits_for_keys(
      writer_qos.history(),
      writer_qos.resource_limits());
  }

  // Creates DataWriter with a mask enabling publication_matched calls for the listener
  info->data_writer_ = publisher->create_datawriter(
    info->topic_,
    writer_qos,
    info->data_writer_listener_,
    eprosima::fastdds::dds::StatusMask::publication_matched());

  if (!info->data_writer_) {
    RMW_SET_ERROR_MSG("create_publisher() could not create data writer");
    return nullptr;
  }

  // Set the StatusCondition to none to prevent triggering via WaitSets
  info->data_writer_->get_statuscondition().set_enabled_statuses(
    eprosima::fastdds::dds::StatusMask::none());

  // lambda to delete datawriter
  auto cleanup_datawriter = rcpputils::make_scope_exit(
    [publisher, info]() {
      publisher->delete_datawriter(info->data_writer_);
    });

  /////
  // Create RMW GID
  info->publisher_gid = rmw_fastrtps_shared_cpp::create_rmw_gid(
    eprosima_fastrtps_identifier, info->data_writer_->guid());

  /////
  // Allocate publisher
  rmw_publisher_t * rmw_publisher = rmw_publisher_allocate();
  if (!rmw_publisher) {
    RMW_SET_ERROR_MSG("create_publisher() failed to allocate rmw_publisher");
    return nullptr;
  }
  auto cleanup_rmw_publisher = rcpputils::make_scope_exit(
    [rmw_publisher]() {
      rmw_free(const_cast<char *>(rmw_publisher->topic_name));
      rmw_publisher_free(rmw_publisher);
    });

  // The type support in the RMW implementation is always XCDR1.
  rmw_publisher->can_loan_messages =
    info->type_support_->is_plain(eprosima::fastdds::dds::XCDR_DATA_REPRESENTATION);
  rmw_publisher->implementation_identifier = eprosima_fastrtps_identifier;
  rmw_publisher->data = info;

  rmw_publisher->topic_name = static_cast<char *>(rmw_allocate(strlen(topic_name) + 1));
  if (!rmw_publisher->topic_name) {
    RMW_SET_ERROR_MSG("create_publisher() failed to allocate memory for rmw_publisher topic name");
    return nullptr;
  }
  memcpy(const_cast<char *>(rmw_publisher->topic_name), topic_name, strlen(topic_name) + 1);

  rmw_publisher->options = *publisher_options;

  // Buffer-aware publisher setup
  info->is_buffer_aware_ = use_buffer_endpoints;
  if (use_buffer_endpoints) {
    info->serialization_context_ = participant_info->buffer_serialization_context_;
    info->backend_metadata_ = backend_metadata;
    info->participant_ = dds_participant;
    info->participant_info_ = participant_info;
    info->dds_publisher_ = publisher;

    info->local_endpoint_info_ = rmw_get_zero_initialized_topic_endpoint_info();
    info->local_endpoint_info_.endpoint_type = RMW_ENDPOINT_PUBLISHER;
    std::memcpy(
      info->local_endpoint_info_.endpoint_gid,
      info->publisher_gid.data, RMW_GID_STORAGE_SIZE);

    auto * backend_context =
      static_cast<const rmw_fastrtps_cpp::BufferBackendContext *>(
      info->serialization_context_);
    if (backend_context) {
      rosidl_buffer_backend_registry::notify_endpoint_created(
        backend_context->backend_instances, info->local_endpoint_info_);
    }

    // Create CPU-only shared channel DataWriter.
    // All CPU-only subscribers share this single channel instead of
    // individual peer-to-peer endpoints.
    std::string cpu_topic_name = topic_name_mangled + "/_buf_cpu";
    eprosima::fastdds::dds::TopicQos cpu_topic_qos = dds_participant->get_default_topic_qos();
    if (!get_topic_qos(*qos_policies, cpu_topic_qos)) {
      RMW_SET_ERROR_MSG("create_publisher() failed setting CPU channel topic QoS");
      return nullptr;
    }
    info->cpu_topic_ = participant_info->find_or_create_topic(
      cpu_topic_name, type_name, cpu_topic_qos, nullptr);
    if (!info->cpu_topic_) {
      RMW_SET_ERROR_MSG("create_publisher() failed to create CPU channel topic");
      return nullptr;
    }

    eprosima::fastdds::dds::DataWriterQos cpu_writer_qos = info->data_writer_->get_qos();
    {
      // Advertise the main DataWriter GID in user_data so that subscribers
      // taking from the CPU channel can report it as publisher_gid. It must
      // match rmw_get_gid_for_publisher(), which rclcpp relies on to drop the
      // DDS copy of messages already delivered intra-process.
      std::string main_gid_str =
        encode_endpoint_gid_for_user_data(info->publisher_gid, "PGID:");
      auto ud_vec = cpu_writer_qos.user_data().data_vec();
      ud_vec.insert(ud_vec.end(), main_gid_str.begin(), main_gid_str.end());
      cpu_writer_qos.user_data().setValue(ud_vec);
    }
    info->buffer_data_writer_listener_ = std::make_shared<BufferChannelDataWriterListener>(
      info->publisher_event_, info->buffer_state_);
    info->cpu_data_writer_ = publisher->create_datawriter(
      info->cpu_topic_, cpu_writer_qos, info->buffer_data_writer_listener_.get(),
      eprosima::fastdds::dds::StatusMask::offered_deadline_missed());
    if (!info->cpu_data_writer_) {
      info->buffer_data_writer_listener_.reset();
      participant_info->delete_topic(info->cpu_topic_, nullptr);
      info->cpu_topic_ = nullptr;
      RMW_SET_ERROR_MSG("create_publisher() failed to create CPU channel DataWriter");
      return nullptr;
    }
    info->cpu_data_writer_->get_statuscondition().set_enabled_statuses(
      eprosima::fastdds::dds::StatusMask::none());

    RCUTILS_LOG_DEBUG_NAMED(
      "rmw_fastrtps_cpp",
      "Created buffer-aware publisher on '%s'", topic_name);
  }

  cleanup_rmw_publisher.cancel();
  cleanup_datawriter.cancel();
  cleanup_info.cancel();

  TRACETOOLS_TRACEPOINT(
    rmw_publisher_init,
    static_cast<const void *>(rmw_publisher),
    info->publisher_gid.data);
  return rmw_publisher;
}
