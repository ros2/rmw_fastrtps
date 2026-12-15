// Copyright 2019 Amazon.com, Inc. or its affiliates. All Rights Reserved.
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

#include "rmw_fastrtps_shared_cpp/custom_subscriber_info.hpp"

#include "fastdds/dds/core/status/DeadlineMissedStatus.hpp"
#include "fastdds/dds/core/status/LivelinessChangedStatus.hpp"

#include "event_helpers.hpp"
#include "types/event_types.hpp"

#include "rcpputils/unique_lock.hpp"

EventListenerInterface *
CustomSubscriberInfo::get_listener() const
{
  return subscription_event_;
}

CustomDataReaderListener::CustomDataReaderListener(RMWSubscriptionEvent * sub_event)
: subscription_event_(sub_event)
{
}

void
CustomDataReaderListener::on_subscription_matched(
  eprosima::fastdds::dds::DataReader * reader,
  const eprosima::fastdds::dds::SubscriptionMatchedStatus & info)
{
  (void)reader;

  if (info.current_count_change == 1) {
    subscription_event_->track_unique_publisher(
      eprosima::fastdds::rtps::iHandle2GUID(info.last_publication_handle));
  } else if (info.current_count_change == -1) {
    subscription_event_->untrack_unique_publisher(
      eprosima::fastdds::rtps::iHandle2GUID(info.last_publication_handle));
  } else {
    return;
  }

  subscription_event_->update_matched(
    info.total_count,
    info.total_count_change,
    info.current_count,
    info.current_count_change);
}

void
CustomDataReaderListener::on_data_available(
  eprosima::fastdds::dds::DataReader * reader)
{
  subscription_event_->update_data_available(reader);
}

void
CustomDataReaderListener::on_requested_deadline_missed(
  eprosima::fastdds::dds::DataReader * reader,
  const eprosima::fastdds::dds::RequestedDeadlineMissedStatus & status)
{
  (void)reader;

  subscription_event_->update_requested_deadline_missed(
    status.total_count, status.total_count_change);
}

void CustomDataReaderListener::on_liveliness_changed(
  eprosima::fastdds::dds::DataReader * reader,
  const eprosima::fastdds::dds::LivelinessChangedStatus & status)
{
  (void)reader;

  subscription_event_->update_liveliness_changed(
    status.alive_count, status.not_alive_count,
    status.alive_count_change, status.not_alive_count_change);
}

void CustomDataReaderListener::on_sample_lost(
  eprosima::fastdds::dds::DataReader * reader,
  const eprosima::fastdds::dds::SampleLostStatus & status)
{
  (void)reader;

  subscription_event_->update_sample_lost(status.total_count, status.total_count_change);
}

void CustomDataReaderListener::on_requested_incompatible_qos(
  eprosima::fastdds::dds::DataReader * reader,
  const eprosima::fastdds::dds::RequestedIncompatibleQosStatus & status)
{
  (void)reader;

  subscription_event_->update_requested_incompatible_qos(
    status.last_policy_id, status.total_count, status.total_count_change);
}

RMWSubscriptionEvent::RMWSubscriptionEvent(CustomSubscriberInfo * info)
: subscriber_info_(info),
  deadline_changed_(false),
  liveliness_changed_(false),
  sample_lost_changed_(false),
  incompatible_qos_changed_(false),
  matched_changes_(false)
{
}

eprosima::fastdds::dds::StatusCondition & RMWSubscriptionEvent::get_statuscondition() const
{
  return subscriber_info_->data_reader_->get_statuscondition();
}

bool RMWSubscriptionEvent::take_event(
  rmw_event_type_t event_type,
  void * event_info)
{
  assert(rmw_fastrtps_shared_cpp::internal::is_event_supported(event_type));

  // NOTE: the DataReader status queries below (get_*_status) acquire the reader's
  // internal mutex. Fast-DDS may invoke this subscription's listener callbacks --
  // which take on_new_event_m_ -- while holding that reader mutex (e.g.
  // StatefulReader::processHeartbeatMsg -> on_sample_lost). To avoid a lock-order
  // inversion (ABBA deadlock) with the reader's receive threads, on_new_event_m_ must
  // NOT be held across a reader get_*_status() call. Each case that queries the reader
  // releases the lock around the query, copies into a local, then re-acquires and
  // adopts the value only if a listener update has not arrived in the meantime.
  rcpputils::unique_lock<std::mutex> lock_mutex(on_new_event_m_);

  switch (event_type) {
    case RMW_EVENT_LIVELINESS_CHANGED:
      {
        auto rmw_data = static_cast<rmw_liveliness_changed_status_t *>(event_info);
        if (liveliness_changed_) {
          liveliness_changed_ = false;
        } else {
          eprosima::fastdds::dds::LivelinessChangedStatus current;
          bool have_current = false;
          lock_mutex.unlock();
          {
            auto reader_scope = subscriber_info_->acquire_data_reader();
            if (subscriber_info_->data_reader_) {
              subscriber_info_->data_reader_->get_liveliness_changed_status(current);
              have_current = true;
            }
          }
          lock_mutex.lock();
          if (have_current && !liveliness_changed_) {
            liveliness_changed_status_ = current;
          }
          liveliness_changed_ = false;
        }
        rmw_data->alive_count = liveliness_changed_status_.alive_count;
        rmw_data->not_alive_count = liveliness_changed_status_.not_alive_count;
        rmw_data->alive_count_change = liveliness_changed_status_.alive_count_change;
        rmw_data->not_alive_count_change = liveliness_changed_status_.not_alive_count_change;
        liveliness_changed_status_.alive_count_change = 0;
        liveliness_changed_status_.not_alive_count_change = 0;
      }
      break;
    case RMW_EVENT_REQUESTED_DEADLINE_MISSED:
      {
        auto rmw_data = static_cast<rmw_requested_deadline_missed_status_t *>(event_info);
        if (deadline_changed_) {
          deadline_changed_ = false;
        } else {
          eprosima::fastdds::dds::RequestedDeadlineMissedStatus current;
          bool have_current = false;
          lock_mutex.unlock();
          {
            auto reader_scope = subscriber_info_->acquire_data_reader();
            if (subscriber_info_->data_reader_) {
              subscriber_info_->data_reader_->get_requested_deadline_missed_status(current);
              have_current = true;
            }
          }
          lock_mutex.lock();
          if (have_current && !deadline_changed_) {
            requested_deadline_missed_status_ = current;
          }
          deadline_changed_ = false;
        }
        rmw_data->total_count = requested_deadline_missed_status_.total_count;
        rmw_data->total_count_change = requested_deadline_missed_status_.total_count_change;
        requested_deadline_missed_status_.total_count_change = 0;
      }
      break;
    case RMW_EVENT_MESSAGE_LOST:
      {
        auto rmw_data = static_cast<rmw_message_lost_status_t *>(event_info);
        if (sample_lost_changed_) {
          sample_lost_changed_ = false;
        } else {
          eprosima::fastdds::dds::SampleLostStatus current;
          bool have_current = false;
          lock_mutex.unlock();
          {
            auto reader_scope = subscriber_info_->acquire_data_reader();
            if (subscriber_info_->data_reader_) {
              subscriber_info_->data_reader_->get_sample_lost_status(current);
              have_current = true;
            }
          }
          lock_mutex.lock();
          if (have_current && !sample_lost_changed_) {
            sample_lost_status_ = current;
          }
          sample_lost_changed_ = false;
        }
        rmw_data->total_count = sample_lost_status_.total_count;
        rmw_data->total_count_change = sample_lost_status_.total_count_change;
        sample_lost_status_.total_count_change = 0;
      }
      break;
    case RMW_EVENT_REQUESTED_QOS_INCOMPATIBLE:
      {
        auto rmw_data = static_cast<rmw_requested_qos_incompatible_event_status_t *>(event_info);
        if (incompatible_qos_changed_) {
          incompatible_qos_changed_ = false;
        } else {
          eprosima::fastdds::dds::RequestedIncompatibleQosStatus current;
          bool have_current = false;
          lock_mutex.unlock();
          {
            auto reader_scope = subscriber_info_->acquire_data_reader();
            if (subscriber_info_->data_reader_) {
              subscriber_info_->data_reader_->get_requested_incompatible_qos_status(current);
              have_current = true;
            }
          }
          lock_mutex.lock();
          if (have_current && !incompatible_qos_changed_) {
            incompatible_qos_status_ = current;
          }
          incompatible_qos_changed_ = false;
        }
        rmw_data->total_count = incompatible_qos_status_.total_count;
        rmw_data->total_count_change = incompatible_qos_status_.total_count_change;
        rmw_data->last_policy_kind =
          rmw_fastrtps_shared_cpp::internal::dds_qos_policy_to_rmw_qos_policy(
          incompatible_qos_status_.last_policy_id);
        incompatible_qos_status_.total_count_change = 0;
      }
      break;
    case RMW_EVENT_SUBSCRIPTION_INCOMPATIBLE_TYPE:
      {
        // get_inconsistent_topic_status() operates on the Topic, not the DataReader, so
        // it does not take the reader mutex and is not part of the reader-mutex inversion;
        // left querying under the lock unchanged.
        auto rmw_data = static_cast<rmw_incompatible_type_status_t *>(event_info);
        if (inconsistent_topic_changed_) {
          inconsistent_topic_changed_ = false;
        } else {
          subscriber_info_->topic_->get_inconsistent_topic_status(inconsistent_topic_status_);
        }
        rmw_data->total_count = inconsistent_topic_status_.total_count;
        rmw_data->total_count_change = inconsistent_topic_status_.total_count_change;
        inconsistent_topic_status_.total_count_change = 0;
      }
      break;
    case RMW_EVENT_SUBSCRIPTION_MATCHED:
      {
        auto rmw_data = static_cast<rmw_matched_status_t *>(event_info);

        eprosima::fastdds::dds::SubscriptionMatchedStatus matched_status{};
        lock_mutex.unlock();
        {
          auto reader_scope = subscriber_info_->acquire_data_reader();
          if (subscriber_info_->data_reader_) {
            subscriber_info_->data_reader_->get_subscription_matched_status(matched_status);
          }
        }
        lock_mutex.lock();

        rmw_data->total_count = static_cast<size_t>(matched_status.total_count);
        rmw_data->total_count_change = static_cast<size_t>(matched_status.total_count_change);
        rmw_data->current_count = static_cast<size_t>(matched_status.current_count);
        rmw_data->current_count_change = matched_status.current_count_change;

        if (matched_changes_) {
          rmw_data->total_count_change += static_cast<size_t>(matched_status_.total_count_change);
          rmw_data->current_count_change += matched_status_.current_count_change;
          matched_changes_ = false;
        }

        matched_status_.total_count_change = 0;
        matched_status_.current_count_change = 0;
      }
      break;
    default:
      return false;
  }

  event_guard[event_type].set_trigger_value(false);
  return true;
}

void RMWSubscriptionEvent::set_on_new_event_callback(
  rmw_event_type_t event_type,
  const void * user_data,
  rmw_event_callback_t callback)
{
  // NOTE: like take_event(), this method must not hold on_new_event_m_ across any
  // DataReader call (get_*_status): those acquire the reader's internal mutex, and
  // Fast-DDS may invoke this subscription's listener callbacks -- which take
  // on_new_event_m_ -- while holding that reader mutex. Holding on_new_event_m_ across a
  // reader call is therefore a lock-order inversion (ABBA deadlock). The lock is released
  // around every reader query below; each get_*_status copies into a local and
  // re-acquires before adopting, keeping any value a listener delivered during the
  // unlocked window. get_inconsistent_topic_status() operates on the Topic (not the
  // reader) and is left under the lock, as in take_event().
  //
  // The listener callback for event_type was enabled by enable_event() when the event was
  // initialized, and stays enabled when the callback is removed, because the event guard
  // that rmw_wait() waits on is raised by that listener callback.
  rcpputils::unique_lock<std::mutex> lock_mutex(on_new_event_m_);

  if (callback) {
    switch (event_type) {
      case RMW_EVENT_LIVELINESS_CHANGED:
        {
          eprosima::fastdds::dds::LivelinessChangedStatus current;
          bool have_current = false;
          lock_mutex.unlock();
          {
            auto reader_scope = subscriber_info_->acquire_data_reader();
            if (subscriber_info_->data_reader_) {
              subscriber_info_->data_reader_->get_liveliness_changed_status(current);
              have_current = true;
            }
          }
          lock_mutex.lock();
          if (have_current && !liveliness_changed_) {
            liveliness_changed_status_ = current;
          }

          if ((liveliness_changed_status_.alive_count_change > 0) ||
            (liveliness_changed_status_.not_alive_count_change > 0))
          {
            callback(
              user_data, liveliness_changed_status_.alive_count_change +
              liveliness_changed_status_.not_alive_count_change);

            liveliness_changed_status_.alive_count_change = 0;
            liveliness_changed_status_.not_alive_count_change = 0;
          }
        }
        break;
      case RMW_EVENT_REQUESTED_DEADLINE_MISSED:
        {
          eprosima::fastdds::dds::RequestedDeadlineMissedStatus current;
          bool have_current = false;
          lock_mutex.unlock();
          {
            auto reader_scope = subscriber_info_->acquire_data_reader();
            if (subscriber_info_->data_reader_) {
              subscriber_info_->data_reader_->get_requested_deadline_missed_status(current);
              have_current = true;
            }
          }
          lock_mutex.lock();
          if (have_current && !deadline_changed_) {
            requested_deadline_missed_status_ = current;
          }

          if (requested_deadline_missed_status_.total_count_change > 0) {
            callback(user_data, requested_deadline_missed_status_.total_count_change);
            requested_deadline_missed_status_.total_count_change = 0;
          }
        }
        break;
      case RMW_EVENT_MESSAGE_LOST:
        {
          eprosima::fastdds::dds::SampleLostStatus current;
          bool have_current = false;
          lock_mutex.unlock();
          {
            auto reader_scope = subscriber_info_->acquire_data_reader();
            if (subscriber_info_->data_reader_) {
              subscriber_info_->data_reader_->get_sample_lost_status(current);
              have_current = true;
            }
          }
          lock_mutex.lock();
          if (have_current && !sample_lost_changed_) {
            sample_lost_status_ = current;
          }

          if (sample_lost_status_.total_count_change > 0) {
            callback(user_data, sample_lost_status_.total_count_change);
            sample_lost_status_.total_count_change = 0;
          }
        }
        break;
      case RMW_EVENT_REQUESTED_QOS_INCOMPATIBLE:
        {
          eprosima::fastdds::dds::RequestedIncompatibleQosStatus current;
          bool have_current = false;
          lock_mutex.unlock();
          {
            auto reader_scope = subscriber_info_->acquire_data_reader();
            if (subscriber_info_->data_reader_) {
              subscriber_info_->data_reader_->get_requested_incompatible_qos_status(current);
              have_current = true;
            }
          }
          lock_mutex.lock();
          if (have_current && !incompatible_qos_changed_) {
            incompatible_qos_status_ = current;
          }

          if (incompatible_qos_status_.total_count_change > 0) {
            callback(user_data, incompatible_qos_status_.total_count_change);
            incompatible_qos_status_.total_count_change = 0;
          }
        }
        break;
      case RMW_EVENT_SUBSCRIPTION_INCOMPATIBLE_TYPE:
        {
          // get_inconsistent_topic_status() operates on the Topic, not the DataReader,
          // so it does not take the reader mutex; left querying under the lock.
          subscriber_info_->topic_->get_inconsistent_topic_status(inconsistent_topic_status_);
          if (inconsistent_topic_status_.total_count_change > 0) {
            callback(user_data, inconsistent_topic_status_.total_count_change);
            inconsistent_topic_status_.total_count_change = 0;
          }
        }
        break;
      case RMW_EVENT_SUBSCRIPTION_MATCHED:
        {
          if (matched_status_.total_count_change > 0) {
            callback(user_data, matched_status_.total_count_change);
            eprosima::fastdds::dds::SubscriptionMatchedStatus current;
            bool have_current = false;
            lock_mutex.unlock();
            {
              auto reader_scope = subscriber_info_->acquire_data_reader();
              if (subscriber_info_->data_reader_) {
                subscriber_info_->data_reader_->get_subscription_matched_status(current);
                have_current = true;
              }
            }
            lock_mutex.lock();
            if (have_current) {
              matched_status_ = current;
              matched_status_.total_count_change = 0;
              matched_status_.current_count_change = 0;
            }
          }
        }
        break;
      default:
        break;
    }

    user_data_[event_type] = user_data;
    on_new_event_cb_[event_type] = callback;
  } else {
    user_data_[event_type] = nullptr;
    on_new_event_cb_[event_type] = nullptr;
  }
}

void RMWSubscriptionEvent::enable_event(rmw_event_type_t event_type)
{
  // Inconsistent topic is reported by the topic listener, which is always enabled.
  if (RMW_EVENT_SUBSCRIPTION_INCOMPATIBLE_TYPE == event_type) {
    return;
  }

  auto reader_scope = subscriber_info_->acquire_data_reader();
  eprosima::fastdds::dds::DataReader * data_reader = subscriber_info_->data_reader_;
  if (nullptr == data_reader) {
    return;
  }
  const eprosima::fastdds::dds::StatusMask event_mask =
    rmw_fastrtps_shared_cpp::internal::rmw_event_to_dds_statusmask(event_type);
  bool newly_enabled = false;
  {
    // set_listener() acquires the reader's internal mutex, so on_new_event_m_ must not be
    // held here (see take_event()). listener_mask_m_ only keeps concurrent mask updates
    // from overwriting each other.
    std::lock_guard<std::mutex> lock(listener_mask_m_);
    eprosima::fastdds::dds::StatusMask status_mask = data_reader->get_status_mask();
    if (!status_mask.is_active(event_mask)) {
      status_mask |= event_mask;
      data_reader->set_listener(subscriber_info_->data_reader_listener_, status_mask);
      newly_enabled = true;
    }
  }

  // A status raised before its listener callback was enabled never reached the listener,
  // but it stays in the reader's status changes until a get_*_status() call reads it.
  // Any status raised after the callback was enabled goes through the listener, so
  // checking here, after set_listener(), leaves no window in which a status is missed.
  // If the callback was already enabled, every status went through the listener and the
  // status change may be stale: Fast DDS sets it again after calling the listener, and
  // take_event() does not read it when the listener already delivered the status.
  if (newly_enabled && data_reader->get_status_changes().is_active(event_mask)) {
    std::lock_guard<std::mutex> lock(on_new_event_m_);
    event_guard[event_type].set_trigger_value(true);
  }
}

void
RMWSubscriptionEvent::set_on_new_message_callback(
  const void * user_data,
  rmw_event_callback_t callback)
{
  if (callback) {
    {
      std::lock_guard<std::mutex> lock_mutex(on_new_message_m_);
      new_message_user_data_ = user_data;
      on_new_message_cb_ = callback;
    }

    size_t unread_messages = 0;
    {
      auto reader_scope = subscriber_info_->acquire_data_reader();
      if (nullptr != subscriber_info_->data_reader_) {
        {
          // set_listener() acquires the reader's internal mutex, so on_new_message_m_ must not
          // be held here (see update_data_available()).
          std::lock_guard<std::mutex> lock_mask(listener_mask_m_);
          eprosima::fastdds::dds::StatusMask status_mask =
            subscriber_info_->data_reader_->get_status_mask();
          status_mask |= eprosima::fastdds::dds::StatusMask::data_available();
          subscriber_info_->data_reader_->set_listener(
            subscriber_info_->data_reader_listener_, status_mask);
        }
        unread_messages = subscriber_info_->data_reader_->get_unread_count(true);
      }
      // Buffer-aware samples are received on the buffer channel DataReaders instead.
      for (auto * reader : {subscriber_info_->cpu_data_reader_,
          subscriber_info_->accel_data_reader_})
      {
        if (reader) {
          unread_messages += reader->get_unread_count(true);
        }
      }
    }

    if (0 < unread_messages) {
      std::lock_guard<std::mutex> lock_mutex(on_new_message_m_);
      if (on_new_message_cb_) {
        on_new_message_cb_(new_message_user_data_, unread_messages);
      }
    }
  } else {
    {
      auto reader_scope = subscriber_info_->acquire_data_reader();
      if (nullptr != subscriber_info_->data_reader_) {
        std::lock_guard<std::mutex> lock_mask(listener_mask_m_);
        eprosima::fastdds::dds::StatusMask status_mask =
          subscriber_info_->data_reader_->get_status_mask();
        status_mask &= ~eprosima::fastdds::dds::StatusMask::data_available();
        subscriber_info_->data_reader_->set_listener(
          subscriber_info_->data_reader_listener_, status_mask);
      }
    }

    std::lock_guard<std::mutex> lock_mutex(on_new_message_m_);
    new_message_user_data_ = nullptr;
    on_new_message_cb_ = nullptr;
  }
}

size_t RMWSubscriptionEvent::publisher_count() const
{
  std::lock_guard<std::mutex> lock(publishers_mutex_);
  return publishers_.size();
}

void RMWSubscriptionEvent::track_unique_publisher(eprosima::fastdds::rtps::GUID_t guid)
{
  std::lock_guard<std::mutex> lock(publishers_mutex_);
  publishers_.insert(guid);
}

void RMWSubscriptionEvent::untrack_unique_publisher(eprosima::fastdds::rtps::GUID_t guid)
{
  std::lock_guard<std::mutex> lock(publishers_mutex_);
  publishers_.erase(guid);
}

void RMWSubscriptionEvent::update_data_available(eprosima::fastdds::dds::DataReader * reader)
{
  rcpputils::unique_lock<std::mutex> lock_mutex(on_new_message_m_);

  if (on_new_message_cb_) {
    // Use the reader that raised the callback, not subscriber_info_->data_reader_:
    // rmw_subscription_set_content_filter() deletes the old reader before the new one is
    // stored there, and the new reader can deliver data while it is being created.
    auto unread_messages = reader->get_unread_count(true);

    if (0 < unread_messages) {
      on_new_message_cb_(new_message_user_data_, unread_messages);
    }
  }
}

void RMWSubscriptionEvent::notify_buffer_data_available(
  eprosima::fastdds::dds::DataReader * reader)
{
  rcpputils::unique_lock<std::mutex> lock_mutex(on_new_message_m_);

  // Samples are only marked as reported while a callback is set, so that the ones that
  // arrive before are reported when it is set.
  if (on_new_message_cb_) {
    auto unread_messages = reader->get_unread_count(true);

    if (0 < unread_messages) {
      on_new_message_cb_(new_message_user_data_, unread_messages);
    }
  }
}

void RMWSubscriptionEvent::update_requested_deadline_missed(
  uint32_t total_count, uint32_t total_count_change)
{
  rcpputils::unique_lock<std::mutex> lock_mutex(on_new_event_m_);

  // Assign absolute values
  requested_deadline_missed_status_.total_count = total_count;
  // Accumulate deltas
  requested_deadline_missed_status_.total_count_change += total_count_change;

  deadline_changed_ = true;

  trigger_event(RMW_EVENT_REQUESTED_DEADLINE_MISSED);
}

void RMWSubscriptionEvent::update_liveliness_changed(
  uint32_t alive_count, uint32_t not_alive_count,
  uint32_t alive_count_change, uint32_t not_alive_count_change)
{
  rcpputils::unique_lock<std::mutex> lock_mutex(on_new_event_m_);

  // Assign absolute values
  liveliness_changed_status_.alive_count = alive_count;
  liveliness_changed_status_.not_alive_count = not_alive_count;
  // Accumulate deltas
  liveliness_changed_status_.alive_count_change += alive_count_change;
  liveliness_changed_status_.not_alive_count_change += not_alive_count_change;

  liveliness_changed_ = true;

  trigger_event(RMW_EVENT_LIVELINESS_CHANGED);
}

void RMWSubscriptionEvent::update_sample_lost(uint32_t total_count, uint32_t total_count_change)
{
  std::lock_guard<std::mutex> lock_mutex(on_new_event_m_);

  // Assign absolute values
  sample_lost_status_.total_count = total_count;
  // Accumulate deltas
  sample_lost_status_.total_count_change += total_count_change;

  sample_lost_changed_ = true;

  trigger_event(RMW_EVENT_MESSAGE_LOST);
}

void RMWSubscriptionEvent::update_requested_incompatible_qos(
  eprosima::fastdds::dds::QosPolicyId_t last_policy_id, uint32_t total_count,
  uint32_t total_count_change)
{
  std::lock_guard<std::mutex> lock_mutex(on_new_event_m_);

  // Assign absolute values
  incompatible_qos_status_.last_policy_id = last_policy_id;
  incompatible_qos_status_.total_count = total_count;
  // Accumulate deltas
  incompatible_qos_status_.total_count_change += total_count_change;

  incompatible_qos_changed_ = true;

  trigger_event(RMW_EVENT_REQUESTED_QOS_INCOMPATIBLE);
}

void RMWSubscriptionEvent::update_inconsistent_topic(
  uint32_t total_count, uint32_t total_count_change)
{
  std::lock_guard<std::mutex> lock_mutex(on_new_event_m_);

  // Assign absolute values
  inconsistent_topic_status_.total_count = total_count;
  // Accumulate deltas
  inconsistent_topic_status_.total_count_change += total_count_change;

  inconsistent_topic_changed_ = true;

  trigger_event(RMW_EVENT_SUBSCRIPTION_INCOMPATIBLE_TYPE);
}

void RMWSubscriptionEvent::update_matched(
  int32_t total_count,
  int32_t total_count_change,
  int32_t current_count,
  int32_t current_count_change)
{
  std::lock_guard<std::mutex> lock(on_new_event_m_);

  matched_status_.total_count = total_count;
  matched_status_.total_count_change += total_count_change;
  matched_status_.current_count = current_count;
  matched_status_.current_count_change += current_count_change;
  matched_changes_ = true;

  trigger_event(RMW_EVENT_SUBSCRIPTION_MATCHED);
}

void RMWSubscriptionEvent::trigger_event(rmw_event_type_t event_type)
{
  if (on_new_event_cb_[event_type]) {
    on_new_event_cb_[event_type](user_data_[event_type], 1);
  }

  event_guard[event_type].set_trigger_value(true);
}
