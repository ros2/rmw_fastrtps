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

#include <exception>
#include <new>

#include "rmw/allocators.h"
#include "rmw/error_handling.h"
#include "rmw/impl/cpp/macros.hpp"
#include "rmw/serialized_message.h"
#include "rmw/rmw.h"

#include "fastcdr/Cdr.h"
#include "fastcdr/FastBuffer.h"
#include "fastcdr/exceptions/Exception.h"

#include "fastdds/dds/subscriber/SampleInfo.hpp"
#include "fastdds/dds/core/StackAllocatedSequence.hpp"

#include "rcutils/logging_macros.h"

#include "rmw_fastrtps_shared_cpp/custom_subscriber_info.hpp"
#include "rmw_fastrtps_shared_cpp/guid_utils.hpp"
#include "rmw_fastrtps_shared_cpp/qos.hpp"
#include "rmw_fastrtps_shared_cpp/rmw_common.hpp"
#include "rmw_fastrtps_shared_cpp/subscription.hpp"
#include "rmw_fastrtps_shared_cpp/TypeSupport.hpp"

#include "fastdds/dds/builtin/topic/PublicationBuiltinTopicData.hpp"

#include "identifier.hpp"
#include "buffer_backend_context.hpp"

#include "rosidl_typesupport_fastrtps_cpp/message_type_support.h"

#include "rcpputils/scope_exit.hpp"

namespace
{

/// Resolve the main publisher GID that buffer-aware side-channel DataWriters (CPU
/// channel and per-subscriber endpoints) advertise in their user_data. Samples
/// taken from those readers carry the side-channel writer GUID instead.
/// It is cached per writer, as this is called for every sample, and removed from the
/// cache by the reader listener when the writer is unmatched.
/// Returns false if the writer is no longer matched or does not advertise it.
bool
resolve_main_publisher_gid(
  BufferSubscriptionState & state,
  eprosima::fastdds::dds::DataReader * reader,
  const eprosima::fastdds::dds::SampleInfo & sample_info,
  rmw_gid_t & main_gid)
{
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    auto it = state.main_publisher_gids.find(sample_info.publication_handle);
    if (it != state.main_publisher_gids.end()) {
      main_gid = it->second;
      return true;
    }
  }

  eprosima::fastdds::rtps::PublicationBuiltinTopicData pub_data;
  if (eprosima::fastdds::dds::RETCODE_OK !=
    reader->get_matched_publication_data(pub_data, sample_info.publication_handle))
  {
    return false;
  }
  const auto & ud = pub_data.user_data.data_vec();
  if (!parse_endpoint_gid_from_user_data(ud.data(), ud.size(), "PGID:", main_gid)) {
    return false;
  }

  std::lock_guard<std::mutex> lock(state.mutex);
  state.main_publisher_gids[sample_info.publication_handle] = main_gid;
  return true;
}

/// Replace the sender GID in message_info with the main publisher GID, which
/// matches rmw_get_gid_for_publisher(); clients such as rclcpp depend on that
/// match to deduplicate intra-process deliveries. It is unknown when the publisher
/// is no longer matched, or does not advertise it (older rmw_fastrtps_cpp); the
/// sender GID is kept then.
void
assign_main_publisher_gid(
  BufferSubscriptionState & state,
  eprosima::fastdds::dds::DataReader * reader,
  const eprosima::fastdds::dds::SampleInfo & sample_info,
  rmw_message_info_t * message_info)
{
  rmw_gid_t main_gid{};
  if (resolve_main_publisher_gid(state, reader, sample_info, main_gid)) {
    std::memcpy(message_info->publisher_gid.data, main_gid.data, RMW_GID_STORAGE_SIZE);
  } else {
    RCUTILS_LOG_DEBUG_NAMED(
      "rmw_fastrtps_cpp",
      "Main publisher GID of a buffer-aware sample is unknown, "
      "using the CPU channel GID '%s'",
      rmw_fastrtps_shared_cpp::gid_to_hex(message_info->publisher_gid).c_str());
  }
}

rmw_ret_t
take_buffer_aware(
  const rmw_subscription_t * subscription,
  void * ros_message,
  bool * taken,
  rmw_message_info_t * message_info)
{
  *taken = false;
  auto info = static_cast<CustomSubscriberInfo *>(subscription->data);
  auto callbacks = static_cast<const message_type_support_callbacks_t *>(
    info->type_support_impl_);

  // CPU-only path: take from the shared CPU channel DataReader.
  if (info->cpu_data_reader_) {
    rmw_fastrtps_shared_cpp::SerializedData cpu_recv_data;
    cpu_recv_data.type = rmw_fastrtps_shared_cpp::FASTDDS_SERIALIZED_DATA_TYPE_ROS_MESSAGE;
    cpu_recv_data.data = ros_message;
    cpu_recv_data.impl = info->type_support_impl_;

    eprosima::fastdds::dds::StackAllocatedSequence<void *, 1> cpu_vals;
    const_cast<void **>(cpu_vals.buffer())[0] = &cpu_recv_data;
    eprosima::fastdds::dds::SampleInfoSeq cpu_info_seq{1};

    while (eprosima::fastdds::dds::RETCODE_OK ==
      info->cpu_data_reader_->take(cpu_vals, cpu_info_seq, 1))
    {
      const bool deliver = cpu_info_seq[0].valid_data &&
        !rmw_fastrtps_shared_cpp::is_ignored_local_sample(subscription, info, cpu_info_seq[0]);
      if (deliver) {
        *taken = true;
        if (message_info) {
          rmw_fastrtps_shared_cpp::_assign_message_info(
            eprosima_fastrtps_identifier, message_info, &cpu_info_seq[0]);
          assign_main_publisher_gid(
            *info->buffer_state_, info->cpu_data_reader_, cpu_info_seq[0], message_info);
        }
      }
      cpu_vals.length(0);
      cpu_info_seq.length(0);
      if (deliver) {
        return RMW_RET_OK;
      }
    }
  }

  // Accelerated path: single shared DataReader for all buffer-aware publishers.
  if (!info->accel_data_reader_) {
    return RMW_RET_OK;
  }

  eprosima::fastcdr::FastBuffer receive_buffer;
  rmw_fastrtps_shared_cpp::SerializedData data;
  data.type = rmw_fastrtps_shared_cpp::FASTDDS_SERIALIZED_DATA_TYPE_CDR_BUFFER;
  data.data = &receive_buffer;
  data.impl = nullptr;

  eprosima::fastdds::dds::StackAllocatedSequence<void *, 1> data_values;
  const_cast<void **>(data_values.buffer())[0] = &data;
  eprosima::fastdds::dds::SampleInfoSeq info_seq{1};

  while (true) {
    if (eprosima::fastdds::dds::RETCODE_OK !=
      info->accel_data_reader_->take(data_values, info_seq, 1))
    {
      return RMW_RET_OK;
    }
    if (info_seq[0].valid_data &&
      !rmw_fastrtps_shared_cpp::is_ignored_local_sample(subscription, info, info_seq[0]))
    {
      break;
    }
    data_values.length(0);
    info_seq.length(0);
  }

  auto reset = rcpputils::make_scope_exit(
    [&]() {
      data_values.length(0);
      info_seq.length(0);
    });

  // Look up publisher metadata by the main publisher GID, as recorded at discovery.
  // It is unknown once the publisher is no longer matched, e.g. when it was destroyed
  // before this sample was taken; the accelerated channel GID is used then.
  rmw_gid_t writer_gid{};
  if (!resolve_main_publisher_gid(
      *info->buffer_state_, info->accel_data_reader_, info_seq[0], writer_gid))
  {
    rmw_fastrtps_shared_cpp::copy_from_fastdds_guid_to_byte_array(
      info_seq[0].sample_identity.writer_guid(),
      writer_gid.data);
    RCUTILS_LOG_DEBUG_NAMED(
      "rmw_fastrtps_cpp",
      "Main publisher GID of a buffer-aware sample is unknown, "
      "using the accelerated channel GID '%s'",
      rmw_fastrtps_shared_cpp::gid_to_hex(writer_gid).c_str());
  }
  std::string writer_hex = rmw_fastrtps_shared_cpp::gid_to_hex(writer_gid);

  rmw_topic_endpoint_info_t pub_endpoint_info = rmw_get_zero_initialized_topic_endpoint_info();
  pub_endpoint_info.endpoint_type = RMW_ENDPOINT_PUBLISHER;
  std::memcpy(pub_endpoint_info.endpoint_gid, writer_gid.data, RMW_GID_STORAGE_SIZE);

  {
    std::lock_guard<std::mutex> lock(info->buffer_state_->mutex);
    auto it = info->buffer_state_->publisher_metadata.find(writer_hex);
    if (it != info->buffer_state_->publisher_metadata.end()) {
      pub_endpoint_info = it->second.publisher_endpoint_info;
    }
  }

  eprosima::fastcdr::Cdr deser(
    receive_buffer, eprosima::fastcdr::Cdr::DEFAULT_ENDIAN);
  try {
    deser.read_encapsulation();
  } catch (...) {
    RCUTILS_LOG_ERROR_ONCE_NAMED(
      "rmw_fastrtps_cpp",
      "Failed to read encapsulation in buffer-aware topic from publisher '%s': "
      "Please ensure that the publisher is using the last version of rmw_fastrtps_cpp",
      writer_hex.c_str());
    return RMW_RET_OK;
  }

  if (deser.get_cdr_version() != eprosima::fastcdr::CdrVersion::XCDRv1) {
    RCUTILS_LOG_ERROR_ONCE_NAMED(
      "rmw_fastrtps_cpp",
      "Unsupported CDR version in buffer-aware topic from publisher '%s': "
      "only XCDRv1 is supported",
      writer_hex.c_str());
    return RMW_RET_OK;
  }

  auto * backend_context =
    static_cast<const rmw_fastrtps_cpp::BufferBackendContext *>(info->serialization_context_);
  if (!backend_context) {
    RCUTILS_LOG_ERROR_NAMED(
      "rmw_fastrtps_cpp",
      "Buffer-aware deserialize missing buffer backend context");
    return RMW_RET_OK;
  }

  bool deser_ok = false;
  try {
    deser_ok = callbacks->cdr_deserialize_with_endpoint(
      deser, ros_message, pub_endpoint_info,
      backend_context->serialization_context);
  } catch (const eprosima::fastcdr::exception::Exception &) {
    RCUTILS_LOG_ERROR_NAMED(
      "rmw_fastrtps_cpp",
      "Fast CDR exception during buffer-aware deserialize for publisher '%s'",
      writer_hex.c_str());
    return RMW_RET_OK;
  } catch (const std::bad_alloc &) {
    RCUTILS_LOG_ERROR_NAMED(
      "rmw_fastrtps_cpp",
      "'Bad alloc' exception during buffer-aware deserialize for publisher '%s'",
      writer_hex.c_str());
    return RMW_RET_OK;
  } catch (const std::exception & e) {
    RCUTILS_LOG_ERROR_NAMED(
      "rmw_fastrtps_cpp",
      "Standard exception during buffer-aware deserialize for publisher '%s': %s",
      writer_hex.c_str(), e.what());
    return RMW_RET_OK;
  } catch (...) {
    RCUTILS_LOG_ERROR_NAMED(
      "rmw_fastrtps_cpp",
      "Unknown exception during buffer-aware deserialize for publisher '%s'",
      writer_hex.c_str());
    return RMW_RET_OK;
  }

  if (!deser_ok) {
    RCUTILS_LOG_ERROR_NAMED(
      "rmw_fastrtps_cpp",
      "Buffer-aware deserialize failed for publisher '%s'", writer_hex.c_str());
    return RMW_RET_OK;
  }

  *taken = true;
  if (message_info) {
    rmw_fastrtps_shared_cpp::_assign_message_info(
      eprosima_fastrtps_identifier, message_info, &info_seq[0]);
    std::memcpy(message_info->publisher_gid.data, writer_gid.data, RMW_GID_STORAGE_SIZE);
  }

  return RMW_RET_OK;
}

// Samples on the accelerated DataReader carry buffer descriptors, which cannot be returned as
// serialized bytes. Take one so that it does not keep the wait set triggered, and fail.
rmw_ret_t
reject_accelerated_serialized_sample(
  const rmw_subscription_t * subscription,
  CustomSubscriberInfo * info)
{
  if (!info->accel_data_reader_) {
    return RMW_RET_OK;
  }

  eprosima::fastcdr::FastBuffer receive_buffer;
  rmw_fastrtps_shared_cpp::SerializedData data;
  data.type = rmw_fastrtps_shared_cpp::FASTDDS_SERIALIZED_DATA_TYPE_CDR_BUFFER;
  data.data = &receive_buffer;
  data.impl = nullptr;

  eprosima::fastdds::dds::StackAllocatedSequence<void *, 1> data_values;
  const_cast<void **>(data_values.buffer())[0] = &data;
  eprosima::fastdds::dds::SampleInfoSeq info_seq{1};

  while (eprosima::fastdds::dds::RETCODE_OK ==
    info->accel_data_reader_->take(data_values, info_seq, 1))
  {
    const bool valid = info_seq[0].valid_data &&
      !rmw_fastrtps_shared_cpp::is_ignored_local_sample(subscription, info, info_seq[0]);
    data_values.length(0);
    info_seq.length(0);
    if (valid) {
      RMW_SET_ERROR_MSG(
        "cannot take a serialized message received through a non-CPU buffer backend, "
        "set acceptable_buffer_backends to 'cpu' to take serialized messages");
      return RMW_RET_ERROR;
    }
  }

  return RMW_RET_OK;
}

// Serialized counterpart of take_buffer_aware. Reads raw CDR bytes from the
// shared-CPU-channel DataReader that buffer-aware publishers use to serve
// CPU-only subscribers (which is what foxglove_bridge / ros2 bag record /
// any rclcpp generic subscription is, since those don't declare a buffer
// backend). Bytes from the accel reader carry buffer descriptors that only
// make sense after backend resolution, so they are not forwarded here -
// callers using rmw_take_serialized_message can't resolve those.
rmw_ret_t
take_buffer_aware_serialized(
  const rmw_subscription_t * subscription,
  rmw_serialized_message_t * serialized_message,
  bool * taken,
  rmw_message_info_t * message_info)
{
  *taken = false;
  auto info = static_cast<CustomSubscriberInfo *>(subscription->data);

  if (!info->cpu_data_reader_) {
    return reject_accelerated_serialized_sample(subscription, info);
  }

  eprosima::fastcdr::FastBuffer receive_buffer;
  rmw_fastrtps_shared_cpp::SerializedData data;
  data.type = rmw_fastrtps_shared_cpp::FASTDDS_SERIALIZED_DATA_TYPE_CDR_BUFFER;
  data.data = &receive_buffer;
  data.impl = nullptr;

  eprosima::fastdds::dds::StackAllocatedSequence<void *, 1> data_values;
  const_cast<void **>(data_values.buffer())[0] = &data;
  eprosima::fastdds::dds::SampleInfoSeq info_seq{1};

  auto reset = rcpputils::make_scope_exit(
    [&]() {
      data_values.length(0);
      info_seq.length(0);
    });

  while (true) {
    if (eprosima::fastdds::dds::RETCODE_OK !=
      info->cpu_data_reader_->take(data_values, info_seq, 1))
    {
      return reject_accelerated_serialized_sample(subscription, info);
    }
    if (info_seq[0].valid_data &&
      !rmw_fastrtps_shared_cpp::is_ignored_local_sample(subscription, info, info_seq[0]))
    {
      break;
    }
    data_values.length(0);
    info_seq.length(0);
  }

  auto buffer_size = static_cast<size_t>(receive_buffer.getBufferSize());
  if (serialized_message->buffer_capacity < buffer_size) {
    auto rret = rmw_serialized_message_resize(serialized_message, buffer_size);
    if (rret != RMW_RET_OK) {
      return rret;
    }
  }
  serialized_message->buffer_length = buffer_size;
  std::memcpy(serialized_message->buffer, receive_buffer.getBuffer(), buffer_size);

  if (message_info) {
    rmw_fastrtps_shared_cpp::_assign_message_info(
      eprosima_fastrtps_identifier, message_info, &info_seq[0]);
    assign_main_publisher_gid(
      *info->buffer_state_, info->cpu_data_reader_, info_seq[0], message_info);
  }

  *taken = true;

  return RMW_RET_OK;
}

}  // namespace

extern "C"
{
rmw_ret_t
rmw_take(
  const rmw_subscription_t * subscription,
  void * ros_message,
  bool * taken,
  rmw_subscription_allocation_t * allocation)
{
  RMW_CHECK_FOR_NULL_WITH_MSG(
    subscription, "subscription handle is null",
    return RMW_RET_INVALID_ARGUMENT);
  RMW_CHECK_TYPE_IDENTIFIERS_MATCH(
    subscription, subscription->implementation_identifier, eprosima_fastrtps_identifier,
    return RMW_RET_INCORRECT_RMW_IMPLEMENTATION);
  RMW_CHECK_FOR_NULL_WITH_MSG(
    ros_message, "ros message handle is null",
    return RMW_RET_INVALID_ARGUMENT);
  RMW_CHECK_FOR_NULL_WITH_MSG(
    taken, "taken handle is null",
    return RMW_RET_INVALID_ARGUMENT);

  auto info = static_cast<CustomSubscriberInfo *>(subscription->data);
  if (info->is_buffer_aware_) {
    rmw_ret_t ret = take_buffer_aware(subscription, ros_message, taken, nullptr);
    if (ret != RMW_RET_OK || *taken) {
      return ret;
    }
    // No data from buffer endpoints; fall back to the main DataReader for
    // messages published by non-buffer-aware publishers (e.g. cross-RMW).
    return rmw_fastrtps_shared_cpp::__rmw_take(
      eprosima_fastrtps_identifier, subscription, ros_message, taken, allocation);
  }

  return rmw_fastrtps_shared_cpp::__rmw_take(
    eprosima_fastrtps_identifier, subscription, ros_message, taken, allocation);
}

rmw_ret_t
rmw_take_with_info(
  const rmw_subscription_t * subscription,
  void * ros_message,
  bool * taken,
  rmw_message_info_t * message_info,
  rmw_subscription_allocation_t * allocation)
{
  RMW_CHECK_FOR_NULL_WITH_MSG(
    subscription, "subscription handle is null",
    return RMW_RET_INVALID_ARGUMENT);
  RMW_CHECK_TYPE_IDENTIFIERS_MATCH(
    subscription, subscription->implementation_identifier, eprosima_fastrtps_identifier,
    return RMW_RET_INCORRECT_RMW_IMPLEMENTATION);
  RMW_CHECK_FOR_NULL_WITH_MSG(
    ros_message, "ros message handle is null",
    return RMW_RET_INVALID_ARGUMENT);
  RMW_CHECK_FOR_NULL_WITH_MSG(
    taken, "taken handle is null",
    return RMW_RET_INVALID_ARGUMENT);
  RMW_CHECK_FOR_NULL_WITH_MSG(
    message_info, "message info handle is null",
    return RMW_RET_INVALID_ARGUMENT);

  auto info = static_cast<CustomSubscriberInfo *>(subscription->data);
  if (info->is_buffer_aware_) {
    rmw_ret_t ret = take_buffer_aware(subscription, ros_message, taken, message_info);
    if (ret != RMW_RET_OK || *taken) {
      return ret;
    }
    return rmw_fastrtps_shared_cpp::__rmw_take_with_info(
      eprosima_fastrtps_identifier, subscription, ros_message, taken, message_info, allocation);
  }

  return rmw_fastrtps_shared_cpp::__rmw_take_with_info(
    eprosima_fastrtps_identifier, subscription, ros_message, taken, message_info, allocation);
}

rmw_ret_t
rmw_take_sequence(
  const rmw_subscription_t * subscription,
  size_t count,
  rmw_message_sequence_t * message_sequence,
  rmw_message_info_sequence_t * message_info_sequence,
  size_t * taken,
  rmw_subscription_allocation_t * allocation)
{
  RMW_CHECK_ARGUMENT_FOR_NULL(
    subscription, RMW_RET_INVALID_ARGUMENT);

  RMW_CHECK_ARGUMENT_FOR_NULL(
    message_sequence, RMW_RET_INVALID_ARGUMENT);

  RMW_CHECK_ARGUMENT_FOR_NULL(
    message_info_sequence, RMW_RET_INVALID_ARGUMENT);

  RMW_CHECK_ARGUMENT_FOR_NULL(
    taken, RMW_RET_INVALID_ARGUMENT);

  if (0u == count) {
    RMW_SET_ERROR_MSG("count cannot be 0");
    return RMW_RET_INVALID_ARGUMENT;
  }

  if (count > message_sequence->capacity) {
    RMW_SET_ERROR_MSG("Insufficient capacity in message_sequence");
    return RMW_RET_INVALID_ARGUMENT;
  }

  if (count > message_info_sequence->capacity) {
    RMW_SET_ERROR_MSG("Insufficient capacity in message_info_sequence");
    return RMW_RET_INVALID_ARGUMENT;
  }

  RMW_CHECK_TYPE_IDENTIFIERS_MATCH(
    subscription, subscription->implementation_identifier, eprosima_fastrtps_identifier,
    return RMW_RET_INCORRECT_RMW_IMPLEMENTATION);

  auto info = static_cast<CustomSubscriberInfo *>(subscription->data);
  if (info && info->is_buffer_aware_) {
    // Buffer-aware publishers write to the buffer channels instead of the main
    // DataReader, so take one message at a time through rmw_take_with_info,
    // which covers the buffer channels and the main DataReader fallback.
    *taken = 0u;
    rmw_ret_t ret = RMW_RET_OK;
    while (*taken < count) {
      bool taken_flag = false;
      ret = rmw_take_with_info(
        subscription, message_sequence->data[*taken], &taken_flag,
        &message_info_sequence->data[*taken], allocation);
      if (RMW_RET_OK != ret || !taken_flag) {
        break;
      }
      ++(*taken);
    }
    message_sequence->size = *taken;
    message_info_sequence->size = *taken;
    return ret;
  }

  return rmw_fastrtps_shared_cpp::__rmw_take_sequence(
    eprosima_fastrtps_identifier, subscription, count, message_sequence, message_info_sequence,
    taken, allocation);
}

rmw_ret_t
rmw_take_serialized_message(
  const rmw_subscription_t * subscription,
  rmw_serialized_message_t * serialized_message,
  bool * taken,
  rmw_subscription_allocation_t * allocation)
{
  RMW_CHECK_FOR_NULL_WITH_MSG(
    subscription, "subscription handle is null",
    return RMW_RET_INVALID_ARGUMENT);
  RMW_CHECK_TYPE_IDENTIFIERS_MATCH(
    subscription, subscription->implementation_identifier, eprosima_fastrtps_identifier,
    return RMW_RET_INCORRECT_RMW_IMPLEMENTATION);
  RMW_CHECK_FOR_NULL_WITH_MSG(
    serialized_message, "serialized message handle is null",
    return RMW_RET_INVALID_ARGUMENT);
  RMW_CHECK_FOR_NULL_WITH_MSG(
    taken, "taken handle is null",
    return RMW_RET_INVALID_ARGUMENT);

  auto info = static_cast<CustomSubscriberInfo *>(subscription->data);
  if (info->is_buffer_aware_) {
    rmw_ret_t ret = take_buffer_aware_serialized(
      subscription, serialized_message, taken, nullptr);
    if (ret != RMW_RET_OK || *taken) {
      return ret;
    }
    // No data from buffer endpoints; fall back to the main DataReader for
    // messages published by non-buffer-aware publishers (e.g. cross-RMW).
    return rmw_fastrtps_shared_cpp::__rmw_take_serialized_message(
      eprosima_fastrtps_identifier, subscription, serialized_message, taken, allocation);
  }

  return rmw_fastrtps_shared_cpp::__rmw_take_serialized_message(
    eprosima_fastrtps_identifier, subscription, serialized_message, taken, allocation);
}

rmw_ret_t
rmw_take_serialized_message_with_info(
  const rmw_subscription_t * subscription,
  rmw_serialized_message_t * serialized_message,
  bool * taken,
  rmw_message_info_t * message_info,
  rmw_subscription_allocation_t * allocation)
{
  RMW_CHECK_FOR_NULL_WITH_MSG(
    subscription, "subscription handle is null",
    return RMW_RET_INVALID_ARGUMENT);
  RMW_CHECK_TYPE_IDENTIFIERS_MATCH(
    subscription, subscription->implementation_identifier, eprosima_fastrtps_identifier,
    return RMW_RET_INCORRECT_RMW_IMPLEMENTATION);
  RMW_CHECK_FOR_NULL_WITH_MSG(
    serialized_message, "serialized message handle is null",
    return RMW_RET_INVALID_ARGUMENT);
  RMW_CHECK_FOR_NULL_WITH_MSG(
    taken, "taken handle is null",
    return RMW_RET_INVALID_ARGUMENT);

  auto info = static_cast<CustomSubscriberInfo *>(subscription->data);
  if (info->is_buffer_aware_) {
    rmw_ret_t ret = take_buffer_aware_serialized(
      subscription, serialized_message, taken, message_info);
    if (ret != RMW_RET_OK || *taken) {
      return ret;
    }
    return rmw_fastrtps_shared_cpp::__rmw_take_serialized_message_with_info(
      eprosima_fastrtps_identifier, subscription, serialized_message, taken, message_info,
      allocation);
  }

  return rmw_fastrtps_shared_cpp::__rmw_take_serialized_message_with_info(
    eprosima_fastrtps_identifier, subscription, serialized_message, taken, message_info,
    allocation);
}

rmw_ret_t
rmw_take_loaned_message(
  const rmw_subscription_t * subscription,
  void ** loaned_message,
  bool * taken,
  rmw_subscription_allocation_t * allocation)
{
  static_cast<void>(allocation);
  return rmw_fastrtps_shared_cpp::__rmw_take_loaned_message_internal(
    eprosima_fastrtps_identifier, subscription, loaned_message, taken, nullptr);
}

rmw_ret_t
rmw_take_loaned_message_with_info(
  const rmw_subscription_t * subscription,
  void ** loaned_message,
  bool * taken,
  rmw_message_info_t * message_info,
  rmw_subscription_allocation_t * allocation)
{
  static_cast<void>(allocation);
  RMW_CHECK_ARGUMENT_FOR_NULL(message_info, RMW_RET_INVALID_ARGUMENT);
  return rmw_fastrtps_shared_cpp::__rmw_take_loaned_message_internal(
    eprosima_fastrtps_identifier, subscription, loaned_message, taken, message_info);
}

rmw_ret_t
rmw_return_loaned_message_from_subscription(
  const rmw_subscription_t * subscription,
  void * loaned_message)
{
  return rmw_fastrtps_shared_cpp::__rmw_return_loaned_message_from_subscription(
    eprosima_fastrtps_identifier, subscription, loaned_message);
}

rmw_ret_t
rmw_take_event(
  const rmw_event_t * event_handle,
  void * event_info,
  bool * taken)
{
  return rmw_fastrtps_shared_cpp::__rmw_take_event(
    eprosima_fastrtps_identifier, event_handle, event_info, taken);
}
}  // extern "C"
