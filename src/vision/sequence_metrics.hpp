#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sentinel::vision {

// Normalized box for sequence/tracking evaluation.
struct SequenceBox {
  int class_id = -1;
  float x1 = 0.0F;
  float y1 = 0.0F;
  float x2 = 0.0F;
  float y2 = 0.0F;
};

struct TrackObservation {
  std::uint64_t id = 0;
  int class_id = -1;
  SequenceBox box;
};

struct TrackingFrame {
  std::int64_t timestamp_ms = 0;
  std::vector<TrackObservation> ground_truth;
  std::vector<TrackObservation> predictions;
};

struct TrackingEvaluationOptions {
  double iou_threshold = 0.50;
};

// CLEAR-MOT-style sequence metrics plus identity/fragmentation/confirmation
// diagnostics. Matching is deterministic greedy highest-IoU per frame,
// same-class, IoU >= threshold. GT tracks are identified by their label id;
// predicted tracks by tracker id.
struct TrackingMetrics {
  std::size_t frames = 0;
  std::size_t ground_truth_objects = 0;
  std::size_t predicted_objects = 0;
  std::size_t tp = 0;
  std::size_t fp = 0;
  std::size_t fn = 0;
  std::size_t id_switches = 0;
  std::size_t fragmentations = 0;
  std::size_t ground_truth_tracks = 0;
  std::size_t predicted_tracks = 0;
  std::size_t matched_ground_truth_tracks = 0;
  std::size_t false_tracks = 0;
  double mota = 0.0;
  double motp = 0.0;
  double precision = 0.0;
  double recall = 0.0;
  double idf1 = 0.0;
  double mean_confirmation_delay_ms = 0.0;
  double max_confirmation_delay_ms = 0.0;
};

// Rule/event labels for future human-labeled event evaluation.
struct EventObservation {
  std::string id;
  std::string rule_id;
  std::string zone_id;
  std::int64_t started_ms = 0;
  std::int64_t ended_ms = 0;
  std::vector<std::uint64_t> track_ids;
};

struct EventEvaluationOptions {
  // One-to-one same rule/zone match with temporal interval IoU >= threshold.
  double temporal_iou_threshold = 0.50;
};

struct EventMetrics {
  std::size_t ground_truth_events = 0;
  std::size_t predicted_events = 0;
  std::size_t tp = 0;
  std::size_t fp = 0;
  std::size_t fn = 0;
  // Extra predicted events overlapping a matched ground-truth event.
  std::size_t duplicate_predictions = 0;
  double precision = 0.0;
  double recall = 0.0;
  double f1 = 0.0;
  double mean_start_error_ms = 0.0;
  double mean_duration_error_ms = 0.0;
};

[[nodiscard]] double sequence_box_iou(const SequenceBox& a, const SequenceBox& b);

[[nodiscard]] TrackingMetrics evaluate_tracking(
    const std::vector<TrackingFrame>& frames,
    const TrackingEvaluationOptions& options = {});

[[nodiscard]] EventMetrics evaluate_events(
    const std::vector<EventObservation>& predictions,
    const std::vector<EventObservation>& ground_truth,
    const EventEvaluationOptions& options = {});

}  // namespace sentinel::vision
