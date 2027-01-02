#include "vision/inference.hpp"

#include <chrono>
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>

namespace sentinel::vision {
namespace {

core::MetricLabels camera_labels(const std::string& camera_id) {
  return core::MetricLabels{{"camera_id", camera_id}};
}

}  // namespace

InferenceService::InferenceService(DetectorBackendFactory backend_factory,
                                   InferenceServiceOptions options)
    : backend_factory_(std::move(backend_factory)), options_(std::move(options)) {
  if (!backend_factory_) {
    throw std::invalid_argument("InferenceService requires a backend factory");
  }
  if (options_.workers < 1) {
    throw std::invalid_argument("InferenceService workers must be at least 1");
  }
  if (options_.max_queue_depth < 1) {
    throw std::invalid_argument("InferenceService max_queue_depth must be at least 1");
  }
}

InferenceService::~InferenceService() { stop(); }

void InferenceService::start() {
  std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
  std::vector<std::thread> previous_workers;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
      return;
    }
    previous_workers = std::move(workers_);
    workers_.clear();
  }
  for (std::thread& worker : previous_workers) {
    if (worker.joinable()) {
      worker.join();
    }
  }
  std::vector<std::unique_ptr<IDetectorBackend>> backends;
  try {
    backends.reserve(static_cast<std::size_t>(options_.workers));
    for (int i = 0; i < options_.workers; ++i) {
      std::unique_ptr<IDetectorBackend> backend = backend_factory_();
      if (!backend) {
        throw std::runtime_error("InferenceService backend factory returned null");
      }
      backends.push_back(std::move(backend));
    }
  } catch (...) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      running_ = false;
      stopping_ = false;
      order_.clear();
      pending_.clear();
      in_flight_.clear();
      update_queue_gauge_locked();
    }
    throw;
  }

  bool spawn_failed = false;
  std::exception_ptr spawn_error;
  std::vector<std::thread> cleanup_workers;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = false;
    running_ = true;
    ++run_generation_;
    const std::uint64_t generation = run_generation_;
    order_.clear();
    pending_.clear();
    in_flight_.clear();
    update_queue_gauge_locked();
    try {
      workers_.reserve(static_cast<std::size_t>(options_.workers));
      for (auto& backend : backends) {
        workers_.emplace_back([this, generation, instance = std::move(backend)]() mutable {
          worker_loop(std::move(instance), generation);
        });
      }
    } catch (...) {
      spawn_failed = true;
      spawn_error = std::current_exception();
      stopping_ = true;
      running_ = false;
      order_.clear();
      pending_.clear();
      in_flight_.clear();
      update_queue_gauge_locked();
      cleanup_workers = std::move(workers_);
      workers_.clear();
    }
  }
  if (spawn_failed) {
    cv_.notify_all();
    for (std::thread& worker : cleanup_workers) {
      if (worker.joinable()) {
        worker.join();
      }
    }
    std::rethrow_exception(spawn_error);
  }
}

void InferenceService::stop() {
  std::vector<std::thread> to_join;
  {
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!running_ && workers_.empty()) {
        return;
      }
      bool called_from_worker = false;
      const std::thread::id self = std::this_thread::get_id();
      for (const std::thread& worker : workers_) {
        if (worker.get_id() == self) {
          called_from_worker = true;
          break;
        }
      }
      stopping_ = true;
      running_ = false;
      order_.clear();
      pending_.clear();
      in_flight_.clear();
      update_queue_gauge_locked();
      if (!called_from_worker) {
        to_join = std::move(workers_);
        workers_.clear();
      }
    }
    cv_.notify_all();
    if (to_join.empty()) {
      // Either called from a result callback on a worker thread (it cannot
      // join itself or its peers; they exit after callbacks return and are
      // joined by a later stop()/destructor) or there was nothing to join.
      return;
    }
  }
  for (std::thread& worker : to_join) {
    if (!worker.joinable()) {
      continue;
    }
    if (worker.get_id() == std::this_thread::get_id()) {
      worker.detach();
    } else {
      worker.join();
    }
  }
}

bool InferenceService::submit(InferenceRequest request) {
  if (request.camera_id.empty() || request.frame.empty()) {
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (!running_ || stopping_) {
    return false;
  }
  const auto existing = pending_.find(request.camera_id);
  if (existing != pending_.end()) {
    // Newest frame replaces the stale pending frame for this camera.
    existing->second = std::move(request);
    ++dropped_count_;
    if (options_.metrics != nullptr) {
      options_.metrics->increment("frames_dropped", camera_labels(existing->first), 1);
    }
    return true;
  }
  if (pending_.size() >= options_.max_queue_depth) {
    // Drop-oldest on overflow: evict the camera at the head of the queue.
    const std::string evicted = order_.front();
    order_.pop_front();
    pending_.erase(evicted);
    ++dropped_count_;
    if (options_.metrics != nullptr) {
      options_.metrics->increment("frames_dropped", camera_labels(evicted), 1);
    }
  }
  order_.push_back(request.camera_id);
  pending_.emplace(request.camera_id, std::move(request));
  update_queue_gauge_locked();
  cv_.notify_one();
  return true;
}

void InferenceService::update_queue_gauge_locked() const {
  if (options_.metrics != nullptr) {
    options_.metrics->set_gauge("queue_depth", static_cast<double>(pending_.size()));
  }
}

bool InferenceService::has_eligible_locked() const {
  for (const std::string& camera_id : order_) {
    if (in_flight_.find(camera_id) == in_flight_.end()) {
      return true;
    }
  }
  return false;
}

std::string InferenceService::take_eligible_locked() {
  for (auto it = order_.begin(); it != order_.end(); ++it) {
    if (in_flight_.find(*it) == in_flight_.end()) {
      const std::string camera_id = *it;
      order_.erase(it);
      return camera_id;
    }
  }
  return {};
}

void InferenceService::worker_loop(std::unique_ptr<IDetectorBackend> backend,
                                   std::uint64_t generation) {
  for (;;) {
    InferenceRequest request;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this, generation] {
        return stopping_ || run_generation_ != generation || has_eligible_locked();
      });
      if (stopping_ || run_generation_ != generation) {
        return;
      }
      const std::string camera_id = take_eligible_locked();
      if (camera_id.empty()) {
        continue;
      }
      const auto it = pending_.find(camera_id);
      if (it == pending_.end()) {
        continue;
      }
      request = std::move(it->second);
      pending_.erase(it);
      in_flight_.insert(camera_id);
      update_queue_gauge_locked();
    }

    InferenceResult result;
    result.camera_id = request.camera_id;
    result.frame_seq = request.frame_seq;
    result.timestamp_mono_ms = request.timestamp_mono_ms;
    result.generation = request.generation;
    const auto started = std::chrono::steady_clock::now();
    try {
      result.detections = backend->detect(request.frame);
    } catch (const std::exception& error) {
      result.failed = true;
      result.error = error.what();
    } catch (...) {
      result.failed = true;
      result.error = "unknown inference error";
    }
    const double elapsed_ms =
        static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count()) /
        1000.0;

    bool deliver = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (result.failed) {
        ++failed_count_;
      } else {
        ++processed_count_;
      }
      deliver = !stopping_ && run_generation_ == generation;
    }
    if (options_.metrics != nullptr) {
      options_.metrics->observe("detect_latency_ms", elapsed_ms);
    }
    if (deliver && options_.on_result) {
      try {
        options_.on_result(result);
      } catch (...) {
        // A failing result consumer must never terminate an inference worker.
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (run_generation_ == generation) {
        in_flight_.erase(request.camera_id);
      }
    }
    cv_.notify_all();
    if (!deliver) {
      return;
    }
  }
}

std::size_t InferenceService::pending_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pending_.size();
}

std::uint64_t InferenceService::dropped_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return dropped_count_;
}

std::uint64_t InferenceService::processed_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return processed_count_;
}

std::uint64_t InferenceService::failed_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return failed_count_;
}

bool InferenceService::running() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return running_;
}

}  // namespace sentinel::vision
