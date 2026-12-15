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

#include <algorithm>
#include <chrono>
#include <limits>
#include <vector>

#include "rcutils/macros.h"

#include "rmw/error_handling.h"
#include "rmw/rmw.h"
#include "rmw/time.h"

#include "rmw_dds_common/time_utils.hpp"

#include "rmw_fastrtps_shared_cpp/custom_client_info.hpp"
#include "rmw_fastrtps_shared_cpp/custom_service_info.hpp"
#include "rmw_fastrtps_shared_cpp/custom_subscriber_info.hpp"
#include "rmw_fastrtps_shared_cpp/rmw_common.hpp"
#include "time_utils.hpp"

#include "fastdds/dds/core/condition/WaitSet.hpp"
#include "fastdds/dds/core/condition/GuardCondition.hpp"
#include "fastdds/dds/subscriber/DataReader.hpp"

namespace rmw_fastrtps_shared_cpp
{
static bool data_reader_has_data(
  eprosima::fastdds::dds::DataReader * data_reader)
{
  if (!data_reader) {
    return false;
  }

  eprosima::fastdds::dds::SampleInfo sample_info;
  return eprosima::fastdds::dds::RETCODE_OK ==
         data_reader->get_first_untaken_info(&sample_info);
}

static bool subscription_has_data(
  const CustomSubscriberInfo * custom_subscriber_info)
{
  auto reader_scope = custom_subscriber_info->acquire_data_reader();
  return data_reader_has_data(custom_subscriber_info->data_reader_) ||
         data_reader_has_data(custom_subscriber_info->cpu_data_reader_) ||
         data_reader_has_data(custom_subscriber_info->accel_data_reader_);
}

/// Check if any condition in the set of entities has a triggered condition.
/**
 * If any condition is triggered before waiting, then we can skip some set-up,
 * tear-down, and the actual wait.
 *
 * \param[in] subscriptions subscriptions to check
 * \param[in] guard_conditions guard conditions to check
 * \param[in] services services to check
 * \param[in] clients clients to check
 * \param[in] events events to check
 * \return true if any condition is triggered, false otherwise
 */
static bool has_triggered_condition(
  rmw_subscriptions_t * subscriptions,
  rmw_guard_conditions_t * guard_conditions,
  rmw_services_t * services,
  rmw_clients_t * clients,
  rmw_events_t * events)
{
  // `get_first_untaken_info` is relatively more expensive than checking guard conditions,
  // so should be skipped if possible.
  // Subscriptions, services, and clients typically have additional waitables
  // connected (eg receive event or intraprocess waitable), so we can hit those first
  // before having to query SampleInfo.
  if (guard_conditions) {
    for (size_t i = 0; i < guard_conditions->guard_condition_count; ++i) {
      void * data = guard_conditions->guard_conditions[i];
      auto guard_condition = static_cast<eprosima::fastdds::dds::GuardCondition *>(data);
      if (guard_condition->get_trigger_value()) {
        return true;
      }
    }
  }

  if (events) {
    for (size_t i = 0; i < events->event_count; ++i) {
      auto event = static_cast<rmw_event_t *>(events->events[i]);
      auto custom_event_info = static_cast<CustomEventInfo *>(event->data);
      auto & guard_condition =
        custom_event_info->get_listener()->get_event_guard(event->event_type);
      if (guard_condition.get_trigger_value()) {
        return true;
      }
    }
  }

  if (subscriptions) {
    for (size_t i = 0; i < subscriptions->subscriber_count; ++i) {
      void * data = subscriptions->subscribers[i];
      auto custom_subscriber_info = static_cast<CustomSubscriberInfo *>(data);
      if (subscription_has_data(custom_subscriber_info)) {
        return true;
      }
    }
  }

  if (clients) {
    for (size_t i = 0; i < clients->client_count; ++i) {
      void * data = clients->clients[i];
      auto custom_client_info = static_cast<CustomClientInfo *>(data);
      eprosima::fastdds::dds::SampleInfo sample_info;
      if (eprosima::fastdds::dds::RETCODE_OK ==
        custom_client_info->response_reader_->get_first_untaken_info(&sample_info))
      {
        return true;
      }
    }
  }

  if (services) {
    for (size_t i = 0; i < services->service_count; ++i) {
      void * data = services->services[i];
      auto custom_service_info = static_cast<CustomServiceInfo *>(data);
      eprosima::fastdds::dds::SampleInfo sample_info;
      if (eprosima::fastdds::dds::RETCODE_OK ==
        custom_service_info->request_reader_->get_first_untaken_info(&sample_info))
      {
        return true;
      }
    }
  }
  return false;
}

/// Wait until any of the given entities is ready, or the timeout expires.
/**
 * A QoS event stays ready until rmw_take_event() takes it, like a subscription stays ready
 * while it has unread data.
 * Calling rmw_wait() again without taking a ready event returns immediately, so a caller
 * that waits on an event and never takes it will busy-loop.
 */
rmw_ret_t
__rmw_wait(
  const char * identifier,
  rmw_subscriptions_t * subscriptions,
  rmw_guard_conditions_t * guard_conditions,
  rmw_services_t * services,
  rmw_clients_t * clients,
  rmw_events_t * events,
  rmw_wait_set_t * wait_set,
  const rmw_time_t * wait_timeout)
{
  RCUTILS_CAN_RETURN_WITH_ERROR_OF(RMW_RET_INVALID_ARGUMENT);
  RCUTILS_CAN_RETURN_WITH_ERROR_OF(RMW_RET_INCORRECT_RMW_IMPLEMENTATION);

  RMW_CHECK_ARGUMENT_FOR_NULL(wait_set, RMW_RET_INVALID_ARGUMENT);
  RMW_CHECK_TYPE_IDENTIFIERS_MATCH(
    wait set handle,
    wait_set->implementation_identifier, identifier,
    return RMW_RET_INCORRECT_RMW_IMPLEMENTATION);

  // If wait_set_info is ever nullptr, it can only mean one of three things:
  // - Wait set is invalid. Caller did not respect preconditions.
  // - Implementation is logically broken. Definitely not something we want to treat as a normal
  // error.
  // - Heap is corrupt.
  // In all three cases, it's better if this crashes soon enough.
  auto fastdds_wait_set = static_cast<eprosima::fastdds::dds::WaitSet *>(wait_set->data);

  // Sort and deduplicate subscriptions so acquiring multiple DataReaderScopes never forms a
  // lock-order cycle or double-acquires a duplicate pointer.
  std::vector<CustomSubscriberInfo *> unique_subs;
  if (subscriptions && subscriptions->subscriber_count > 0) {
    unique_subs.reserve(subscriptions->subscriber_count);
    for (size_t i = 0; i < subscriptions->subscriber_count; ++i) {
      if (subscriptions->subscribers[i]) {
        unique_subs.push_back(static_cast<CustomSubscriberInfo *>(subscriptions->subscribers[i]));
      }
    }
    std::sort(unique_subs.begin(), unique_subs.end());
    unique_subs.erase(std::unique(unique_subs.begin(), unique_subs.end()), unique_subs.end());
  }

  const bool has_finite_timeout =
    (wait_timeout != nullptr && !rmw_time_equal(*wait_timeout, RMW_DURATION_INFINITE));
  const rmw_time_t clamped_timeout = has_finite_timeout ?
    rmw_dds_common::clamp_rmw_time_to_dds_time(*wait_timeout) : rmw_time_t{};
  const auto wait_start = has_finite_timeout ?
    std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

  bool skip_wait = false;
  bool wait_result = true;

  for (size_t attempt = 0;; ++attempt) {
    if (has_triggered_condition(subscriptions, guard_conditions, services, clients, events)) {
      skip_wait = true;
      break;
    }

    Duration_t timeout = eprosima::fastdds::dds::c_TimeInfinite;
    if (has_finite_timeout) {
      if (0 == attempt) {
        timeout = rmw_time_to_fastrtps(*wait_timeout);
      } else {
        const auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now() - wait_start).count();
        const uint64_t elapsed_sec = (elapsed_ns > 0) ?
          static_cast<uint64_t>(elapsed_ns) / 1000000000ULL : 0ULL;
        const uint64_t elapsed_rem_nsec = (elapsed_ns > 0) ?
          static_cast<uint64_t>(elapsed_ns) % 1000000000ULL : 0ULL;
        const uint64_t orig_sec = clamped_timeout.sec + (clamped_timeout.nsec / 1000000000ULL);
        const uint64_t orig_nsec = clamped_timeout.nsec % 1000000000ULL;
        if (elapsed_sec > orig_sec ||
          (elapsed_sec == orig_sec && elapsed_rem_nsec >= orig_nsec))
        {
          wait_result = false;
          break;
        }
        uint64_t rem_sec = orig_sec - elapsed_sec;
        uint64_t rem_nsec = 0;
        if (orig_nsec >= elapsed_rem_nsec) {
          rem_nsec = orig_nsec - elapsed_rem_nsec;
        } else {
          --rem_sec;
          rem_nsec = 1000000000ULL + orig_nsec - elapsed_rem_nsec;
        }
        timeout = Duration_t{
          static_cast<int32_t>(std::min<uint64_t>(
            rem_sec, static_cast<uint64_t>(std::numeric_limits<int32_t>::max()))),
          static_cast<uint32_t>(rem_nsec)};
      }
    }

    bool woke_only_for_cft_reset = false;
    eprosima::fastdds::dds::ReturnCode_t ret_code = eprosima::fastdds::dds::RETCODE_TIMEOUT;
    {
      std::vector<CustomSubscriberInfo::DataReaderScope> reader_scopes;
      reader_scopes.reserve(unique_subs.size());
      for (CustomSubscriberInfo * sub : unique_subs) {
        reader_scopes.push_back(sub->acquire_data_reader());
      }

      std::vector<eprosima::fastdds::dds::Condition *> attached_conditions;
      for (CustomSubscriberInfo * sub : unique_subs) {
        if (sub->data_reader_) {
          attached_conditions.push_back(&sub->data_reader_->get_statuscondition());
        }
        attached_conditions.push_back(&sub->data_reader_changed_guard_);
        if (sub->cpu_data_reader_) {
          attached_conditions.push_back(&sub->cpu_data_reader_->get_statuscondition());
        }
        if (sub->accel_data_reader_) {
          attached_conditions.push_back(&sub->accel_data_reader_->get_statuscondition());
        }
      }

      if (clients) {
        for (size_t i = 0; i < clients->client_count; ++i) {
          void * data = clients->clients[i];
          auto custom_client_info = static_cast<CustomClientInfo *>(data);
          attached_conditions.push_back(
            &custom_client_info->response_reader_->get_statuscondition());
        }
      }

      if (services) {
        for (size_t i = 0; i < services->service_count; ++i) {
          void * data = services->services[i];
          auto custom_service_info = static_cast<CustomServiceInfo *>(data);
          attached_conditions.push_back(
            &custom_service_info->request_reader_->get_statuscondition());
        }
      }

      if (events) {
        // Only the event guard: the entity's StatusCondition is shared with its data and its
        // other events, and would wake this wait for statuses that are not this event's.
        for (size_t i = 0; i < events->event_count; ++i) {
          auto event = static_cast<rmw_event_t *>(events->events[i]);
          auto custom_event_info = static_cast<CustomEventInfo *>(event->data);
          attached_conditions.push_back(
            &custom_event_info->get_listener()->get_event_guard(event->event_type));
        }
      }

      if (guard_conditions) {
        for (size_t i = 0; i < guard_conditions->guard_condition_count; ++i) {
          void * data = guard_conditions->guard_conditions[i];
          attached_conditions.push_back(
            static_cast<eprosima::fastdds::dds::GuardCondition *>(data));
        }
      }

      // Attach all of the conditions to the wait set.
      // TODO(mjcarroll): When upstream has the ability to attach a vector of conditions,
      // switch to that API
      for (auto & condition : attached_conditions) {
        fastdds_wait_set->attach_condition(*condition);
      }

      eprosima::fastdds::dds::ConditionSeq triggered_conditions;
      ret_code = fastdds_wait_set->wait(triggered_conditions, timeout);

      // Detach all of the conditions from the wait set before releasing DataReaderScopes so no
      // WaitSet holds a pointer to a StatusCondition destroyed by set_content_filter().
      // TODO(mjcarroll): When upstream has the ability to detach a vector of conditions,
      // switch to that API
      for (auto & condition : attached_conditions) {
        fastdds_wait_set->detach_condition(*condition);
      }

      if (eprosima::fastdds::dds::RETCODE_OK == ret_code && !triggered_conditions.empty()) {
        woke_only_for_cft_reset = std::all_of(
          triggered_conditions.begin(),
          triggered_conditions.end(),
          [&unique_subs](const eprosima::fastdds::dds::Condition * cond)
          {
            return std::any_of(
              unique_subs.begin(),
              unique_subs.end(),
              [cond](const CustomSubscriberInfo * sub)
              {
                return cond == &sub->data_reader_changed_guard_;
              });
          });
      }
    }

    if (!woke_only_for_cft_reset) {
      wait_result = (ret_code == eprosima::fastdds::dds::RETCODE_OK);
      break;
    }
  }

  // Check the results of the wait, and mark ready entities accordingly.
  if (subscriptions) {
    for (size_t i = 0; i < subscriptions->subscriber_count; ++i) {
      void * data = subscriptions->subscribers[i];
      auto custom_subscriber_info = static_cast<CustomSubscriberInfo *>(data);

      if (!subscription_has_data(custom_subscriber_info)) {
        subscriptions->subscribers[i] = 0;
      } else {
        // We are returning a ready subscription,
        // so we need to indicate that the wait was successful.
        wait_result = true;
      }
    }
  }

  if (clients) {
    for (size_t i = 0; i < clients->client_count; ++i) {
      void * data = clients->clients[i];
      auto custom_client_info = static_cast<CustomClientInfo *>(data);

      eprosima::fastdds::dds::SampleInfo sample_info;
      if (eprosima::fastdds::dds::RETCODE_OK !=
        custom_client_info->response_reader_->get_first_untaken_info(&sample_info))
      {
        clients->clients[i] = 0;
      } else {
        // We are returning a ready client,
        // so we need to indicate that the wait was successful.
        wait_result = true;
      }
    }
  }

  if (services) {
    for (size_t i = 0; i < services->service_count; ++i) {
      void * data = services->services[i];
      auto custom_service_info = static_cast<CustomServiceInfo *>(data);

      eprosima::fastdds::dds::SampleInfo sample_info;
      if (eprosima::fastdds::dds::RETCODE_OK !=
        custom_service_info->request_reader_->get_first_untaken_info(&sample_info))
      {
        services->services[i] = 0;
      } else {
        // We are returning a ready service,
        // so we need to indicate that the wait was successful.
        wait_result = true;
      }
    }
  }

  if (events) {
    for (size_t i = 0; i < events->event_count; ++i) {
      auto event = static_cast<rmw_event_t *>(events->events[i]);
      auto custom_event_info = static_cast<CustomEventInfo *>(event->data);

      // The guard is cleared by take_event(), so an event stays ready until it is taken.
      if (!custom_event_info->get_listener()->get_event_guard(event->event_type)
        .get_trigger_value())
      {
        events->events[i] = 0;
      } else {
        // We are returning a ready event,
        // so we need to indicate that the wait was successful.
        wait_result = true;
      }
    }
  }

  if (guard_conditions) {
    for (size_t i = 0; i < guard_conditions->guard_condition_count; ++i) {
      void * data = guard_conditions->guard_conditions[i];
      auto condition = static_cast<eprosima::fastdds::dds::GuardCondition *>(data);
      if (!condition->get_trigger_value()) {
        guard_conditions->guard_conditions[i] = 0;
      } else {
        condition->set_trigger_value(false);
        // We are returning a ready guard condition,
        // so we need to indicate that the wait was successful.
        wait_result = true;
      }
    }
  }

  return (skip_wait || wait_result) ? RMW_RET_OK : RMW_RET_TIMEOUT;
}
}  // namespace rmw_fastrtps_shared_cpp
