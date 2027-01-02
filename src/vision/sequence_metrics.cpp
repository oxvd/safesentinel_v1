#include "vision/sequence_metrics.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

namespace sentinel::vision {
namespace {

bool valid_box(const SequenceBox& box) {
  return std::isfinite(box.x1) && std::isfinite(box.y1) && std::isfinite(box.x2) &&
         std::isfinite(box.y2) && box.x2 > box.x1 && box.y2 > box.y1;
}

double temporal_iou(const EventObservation& a, const EventObservation& b) {
  const std::int64_t a_start = std::min(a.started_ms, a.ended_ms);
  const std::int64_t a_end = std::max(a.started_ms, a.ended_ms);
  const std::int64_t b_start = std::min(b.started_ms, b.ended_ms);
  const std::int64_t b_end = std::max(b.started_ms, b.ended_ms);
  const std::int64_t intersection =
      std::max<std::int64_t>(0, std::min(a_end, b_end) - std::max(a_start, b_start));
  const std::int64_t union_length =
      std::max(a_end, b_end) - std::min(a_start, b_start);
  if (union_length <= 0) {
    return a.started_ms == b.started_ms ? 1.0 : 0.0;
  }
  return static_cast<double>(intersection) / static_cast<double>(union_length);
}

}  // namespace

double sequence_box_iou(const SequenceBox& a, const SequenceBox& b) {
  if (!valid_box(a) || !valid_box(b)) {
    return 0.0;
  }
  const float ix1 = std::max(a.x1, b.x1);
  const float iy1 = std::max(a.y1, b.y1);
  const float ix2 = std::min(a.x2, b.x2);
  const float iy2 = std::min(a.y2, b.y2);
  const float iw = ix2 - ix1;
  const float ih = iy2 - iy1;
  if (iw <= 0.0F || ih <= 0.0F) {
    return 0.0;
  }
  const double intersection = static_cast<double>(iw) * static_cast<double>(ih);
  const double area_a = static_cast<double>(a.x2 - a.x1) * static_cast<double>(a.y2 - a.y1);
  const double area_b = static_cast<double>(b.x2 - b.x1) * static_cast<double>(b.y2 - b.y1);
  const double union_area = area_a + area_b - intersection;
  return union_area > 0.0 ? intersection / union_area : 0.0;
}

TrackingMetrics evaluate_tracking(const std::vector<TrackingFrame>& frames,
                                  const TrackingEvaluationOptions& options) {
  TrackingMetrics metrics;
  metrics.frames = frames.size();
  if (!(options.iou_threshold >= 0.0 && options.iou_threshold <= 1.0)) {
    return metrics;
  }

  struct GtHistory {
    int64_t first_seen_ms = 0;
    bool seen = false;
    bool matched_once = false;
    int64_t first_match_ms = 0;
    std::uint64_t last_pred_id = 0;
    bool has_last_pred = false;
    std::size_t last_matched_frame = 0;
    std::size_t segments = 0;
  };
  std::map<std::uint64_t, GtHistory> gt_history;
  std::map<std::uint64_t, std::size_t> matched_pred_ids;
  std::map<std::pair<std::uint64_t, std::uint64_t>, std::size_t> pair_counts;
  double iou_sum = 0.0;

  for (std::size_t frame_index = 0; frame_index < frames.size(); ++frame_index) {
    const TrackingFrame& frame = frames[frame_index];
    for (const TrackObservation& gt : frame.ground_truth) {
      auto& history = gt_history[gt.id];
      if (!history.seen) {
        history.seen = true;
        history.first_seen_ms = frame.timestamp_ms;
      }
    }
    metrics.ground_truth_objects += frame.ground_truth.size();
    metrics.predicted_objects += frame.predictions.size();

    struct Candidate {
      double iou = 0.0;
      std::size_t gt_index = 0;
      std::size_t pred_index = 0;
    };
    std::vector<Candidate> candidates;
    for (std::size_t gi = 0; gi < frame.ground_truth.size(); ++gi) {
      for (std::size_t pi = 0; pi < frame.predictions.size(); ++pi) {
        const TrackObservation& gt = frame.ground_truth[gi];
        const TrackObservation& pred = frame.predictions[pi];
        if (gt.class_id != pred.class_id) {
          continue;
        }
        const double iou = sequence_box_iou(gt.box, pred.box);
        if (iou >= options.iou_threshold) {
          candidates.push_back(Candidate{iou, gi, pi});
        }
      }
    }
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const Candidate& a, const Candidate& b) {
                       if (a.iou != b.iou) {
                         return a.iou > b.iou;
                       }
                       if (a.gt_index != b.gt_index) {
                         return a.gt_index < b.gt_index;
                       }
                       return a.pred_index < b.pred_index;
                     });
    std::vector<bool> gt_used(frame.ground_truth.size(), false);
    std::vector<bool> pred_used(frame.predictions.size(), false);
    std::vector<std::pair<std::size_t, std::size_t>> matches;
    for (const Candidate& candidate : candidates) {
      if (gt_used[candidate.gt_index] || pred_used[candidate.pred_index]) {
        continue;
      }
      gt_used[candidate.gt_index] = true;
      pred_used[candidate.pred_index] = true;
      matches.emplace_back(candidate.gt_index, candidate.pred_index);
      iou_sum += candidate.iou;
      ++metrics.tp;
    }
    metrics.fp += frame.predictions.size() - matches.size();
    metrics.fn += frame.ground_truth.size() - matches.size();
    for (const auto& [gt_index, pred_index] : matches) {
      const TrackObservation& gt = frame.ground_truth[gt_index];
      const TrackObservation& pred = frame.predictions[pred_index];
      auto& history = gt_history[gt.id];
      if (history.matched_once) {
        if (history.last_pred_id != pred.id) {
          ++metrics.id_switches;
        }
      } else {
        history.matched_once = true;
        history.first_match_ms = frame.timestamp_ms;
      }
      if (history.segments == 0 || history.last_pred_id != pred.id ||
          frame_index > history.last_matched_frame + 1) {
        ++history.segments;
      }
      history.last_pred_id = pred.id;
      history.has_last_pred = true;
      history.last_matched_frame = frame_index;
      ++matched_pred_ids[pred.id];
      ++pair_counts[{gt.id, pred.id}];
    }
  }

  metrics.ground_truth_tracks = gt_history.size();
  metrics.matched_ground_truth_tracks = 0;
  double delay_sum = 0.0;
  for (const auto& [id, history] : gt_history) {
    (void)id;
    if (history.matched_once) {
      ++metrics.matched_ground_truth_tracks;
      const double delay =
          static_cast<double>(history.first_match_ms - history.first_seen_ms);
      delay_sum += delay;
      metrics.max_confirmation_delay_ms = std::max(metrics.max_confirmation_delay_ms, delay);
    }
    if (history.segments > 1) {
      metrics.fragmentations += history.segments - 1;
    }
  }
  metrics.predicted_tracks = matched_pred_ids.size();
  // Distinct predicted track ids including entirely unmatched (false) tracks.
  std::map<std::uint64_t, bool> all_pred_ids;
  for (const TrackingFrame& frame : frames) {
    for (const TrackObservation& pred : frame.predictions) {
      all_pred_ids.emplace(pred.id, matched_pred_ids.count(pred.id) != 0);
    }
  }
  metrics.predicted_tracks = all_pred_ids.size();
  for (const auto& [id, matched] : all_pred_ids) {
    (void)id;
    if (!matched) {
      ++metrics.false_tracks;
    }
  }
  if (metrics.matched_ground_truth_tracks > 0) {
    metrics.mean_confirmation_delay_ms =
        delay_sum / static_cast<double>(metrics.matched_ground_truth_tracks);
  }
  if (metrics.ground_truth_objects > 0) {
    metrics.mota = 1.0 - static_cast<double>(metrics.fp + metrics.fn + metrics.id_switches) /
                             static_cast<double>(metrics.ground_truth_objects);
  } else if (metrics.predicted_objects == 0) {
    metrics.mota = 1.0;
  }
  metrics.motp = metrics.tp > 0 ? iou_sum / static_cast<double>(metrics.tp) : 0.0;
  const double pred_denom = static_cast<double>(metrics.tp + metrics.fp);
  const double gt_denom = static_cast<double>(metrics.tp + metrics.fn);
  metrics.precision = pred_denom > 0.0 ? static_cast<double>(metrics.tp) / pred_denom : 0.0;
  metrics.recall = gt_denom > 0.0 ? static_cast<double>(metrics.tp) / gt_denom : 0.0;

  // Identity F1: globally pair GT and predicted IDs one-to-one, maximizing
  // matched-object counts (greedy by pair count, deterministic ties).
  struct PairEntry {
    std::size_t count = 0;
    std::uint64_t gt_id = 0;
    std::uint64_t pred_id = 0;
  };
  std::vector<PairEntry> pairs;
  pairs.reserve(pair_counts.size());
  for (const auto& [key, count] : pair_counts) {
    pairs.push_back(PairEntry{count, key.first, key.second});
  }
  std::stable_sort(pairs.begin(), pairs.end(), [](const PairEntry& a, const PairEntry& b) {
    if (a.count != b.count) {
      return a.count > b.count;
    }
    if (a.gt_id != b.gt_id) {
      return a.gt_id < b.gt_id;
    }
    return a.pred_id < b.pred_id;
  });
  std::map<std::uint64_t, bool> used_gt;
  std::map<std::uint64_t, bool> used_pred;
  std::size_t idtp = 0;
  for (const PairEntry& pair : pairs) {
    if (used_gt.count(pair.gt_id) != 0 || used_pred.count(pair.pred_id) != 0) {
      continue;
    }
    used_gt[pair.gt_id] = true;
    used_pred[pair.pred_id] = true;
    idtp += pair.count;
  }
  const double id_denom =
      static_cast<double>(metrics.ground_truth_objects + metrics.predicted_objects);
  metrics.idf1 =
      id_denom > 0.0 ? 2.0 * static_cast<double>(idtp) / id_denom : 0.0;
  return metrics;
}

EventMetrics evaluate_events(const std::vector<EventObservation>& predictions,
                             const std::vector<EventObservation>& ground_truth,
                             const EventEvaluationOptions& options) {
  EventMetrics metrics;
  metrics.predicted_events = predictions.size();
  metrics.ground_truth_events = ground_truth.size();
  if (!(options.temporal_iou_threshold >= 0.0 && options.temporal_iou_threshold <= 1.0)) {
    return metrics;
  }
  struct Candidate {
    double iou = 0.0;
    std::int64_t start_error_ms = 0;
    std::size_t gt_index = 0;
    std::size_t pred_index = 0;
  };
  std::vector<Candidate> candidates;
  for (std::size_t gi = 0; gi < ground_truth.size(); ++gi) {
    for (std::size_t pi = 0; pi < predictions.size(); ++pi) {
      if (ground_truth[gi].rule_id != predictions[pi].rule_id ||
          ground_truth[gi].zone_id != predictions[pi].zone_id) {
        continue;
      }
      const double iou = temporal_iou(ground_truth[gi], predictions[pi]);
      if (iou >= options.temporal_iou_threshold) {
        const std::int64_t start_error =
            std::llabs(predictions[pi].started_ms - ground_truth[gi].started_ms);
        candidates.push_back(Candidate{iou, start_error, gi, pi});
      }
    }
  }
  std::stable_sort(candidates.begin(), candidates.end(),
                   [](const Candidate& a, const Candidate& b) {
                     if (a.iou != b.iou) {
                       return a.iou > b.iou;
                     }
                     if (a.start_error_ms != b.start_error_ms) {
                       return a.start_error_ms < b.start_error_ms;
                     }
                     if (a.gt_index != b.gt_index) {
                       return a.gt_index < b.gt_index;
                     }
                     return a.pred_index < b.pred_index;
                   });
  std::vector<bool> gt_used(ground_truth.size(), false);
  std::vector<bool> pred_used(predictions.size(), false);
  double start_error_sum = 0.0;
  double duration_error_sum = 0.0;
  for (const Candidate& candidate : candidates) {
    if (gt_used[candidate.gt_index] || pred_used[candidate.pred_index]) {
      continue;
    }
    gt_used[candidate.gt_index] = true;
    pred_used[candidate.pred_index] = true;
    ++metrics.tp;
    const EventObservation& gt = ground_truth[candidate.gt_index];
    const EventObservation& pred = predictions[candidate.pred_index];
    start_error_sum +=
        static_cast<double>(std::llabs(pred.started_ms - gt.started_ms));
    const std::int64_t gt_duration = std::max(gt.started_ms, gt.ended_ms) -
                                     std::min(gt.started_ms, gt.ended_ms);
    const std::int64_t pred_duration = std::max(pred.started_ms, pred.ended_ms) -
                                       std::min(pred.started_ms, pred.ended_ms);
    duration_error_sum +=
        static_cast<double>(std::llabs(pred_duration - gt_duration));
  }
  metrics.fp = predictions.size() - metrics.tp;
  metrics.fn = ground_truth.size() - metrics.tp;
  metrics.precision = predictions.empty()
                          ? 0.0
                          : static_cast<double>(metrics.tp) /
                                static_cast<double>(predictions.size());
  metrics.recall = ground_truth.empty()
                       ? 0.0
                       : static_cast<double>(metrics.tp) /
                             static_cast<double>(ground_truth.size());
  metrics.f1 = (metrics.precision + metrics.recall) > 0.0
                   ? 2.0 * metrics.precision * metrics.recall /
                         (metrics.precision + metrics.recall)
                   : 0.0;
  if (metrics.tp > 0) {
    metrics.mean_start_error_ms = start_error_sum / static_cast<double>(metrics.tp);
    metrics.mean_duration_error_ms = duration_error_sum / static_cast<double>(metrics.tp);
  }
  // Duplicate predictions: extra predictions that overlap a matched GT event
  // (same rule/zone and temporal IoU >= threshold).
  for (std::size_t pi = 0; pi < predictions.size(); ++pi) {
    if (pred_used[pi]) {
      continue;
    }
    bool duplicate = false;
    for (std::size_t gi = 0; gi < ground_truth.size(); ++gi) {
      if (!gt_used[gi] || ground_truth[gi].rule_id != predictions[pi].rule_id ||
          ground_truth[gi].zone_id != predictions[pi].zone_id) {
        continue;
      }
      if (temporal_iou(ground_truth[gi], predictions[pi]) >=
          options.temporal_iou_threshold) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      ++metrics.duplicate_predictions;
    }
  }
  return metrics;
}

}  // namespace sentinel::vision
