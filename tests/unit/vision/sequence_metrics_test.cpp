#include "vision/sequence_metrics.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

using sentinel::vision::evaluate_events;
using sentinel::vision::evaluate_tracking;
using sentinel::vision::EventEvaluationOptions;
using sentinel::vision::EventMetrics;
using sentinel::vision::EventObservation;
using sentinel::vision::sequence_box_iou;
using sentinel::vision::SequenceBox;
using sentinel::vision::TrackObservation;
using sentinel::vision::TrackingEvaluationOptions;
using sentinel::vision::TrackingFrame;
using sentinel::vision::TrackingMetrics;

namespace {

SequenceBox box(float x1, float y1, float x2, float y2, int class_id = 0) {
  SequenceBox out;
  out.class_id = class_id;
  out.x1 = x1;
  out.y1 = y1;
  out.x2 = x2;
  out.y2 = y2;
  return out;
}

TrackObservation observation(std::uint64_t id, SequenceBox b) {
  TrackObservation obs;
  obs.id = id;
  obs.class_id = b.class_id;
  obs.box = b;
  return obs;
}

EventObservation event(std::string id, std::string rule, std::string zone,
                       std::int64_t start, std::int64_t end) {
  EventObservation out;
  out.id = std::move(id);
  out.rule_id = std::move(rule);
  out.zone_id = std::move(zone);
  out.started_ms = start;
  out.ended_ms = end;
  return out;
}

}  // namespace

TEST(SequenceMetricsTest, ComputesBoxIouAndRejectsDegenerateBoxes) {
  const SequenceBox a = box(0.0F, 0.0F, 0.5F, 0.5F);
  EXPECT_NEAR(sequence_box_iou(a, box(0.25F, 0.25F, 0.75F, 0.75F)), 0.0625 / 0.4375,
              1e-9);
  EXPECT_DOUBLE_EQ(sequence_box_iou(a, box(0.5F, 0.0F, 1.0F, 0.5F)), 0.0);
  EXPECT_DOUBLE_EQ(sequence_box_iou(a, box(0.2F, 0.2F, 0.2F, 0.4F)), 0.0);
  const float nan = std::numeric_limits<float>::quiet_NaN();
  EXPECT_DOUBLE_EQ(sequence_box_iou(a, box(nan, 0.0F, 0.5F, 0.5F)), 0.0);
}

TEST(SequenceMetricsTest, PerfectTrackingScoresOne) {
  const SequenceBox b1 = box(0.1F, 0.1F, 0.3F, 0.5F);
  const SequenceBox b2 = box(0.6F, 0.2F, 0.9F, 0.6F, 2);
  std::vector<TrackingFrame> frames;
  for (int i = 0; i < 3; ++i) {
    TrackingFrame frame;
    frame.timestamp_ms = i * 100;
    frame.ground_truth = {observation(10, b1), observation(20, b2)};
    frame.predictions = {observation(101, b1), observation(202, b2)};
    frames.push_back(std::move(frame));
  }
  const TrackingMetrics metrics = evaluate_tracking(frames);
  EXPECT_EQ(metrics.frames, 3U);
  EXPECT_EQ(metrics.ground_truth_objects, 6U);
  EXPECT_EQ(metrics.predicted_objects, 6U);
  EXPECT_EQ(metrics.tp, 6U);
  EXPECT_EQ(metrics.fp, 0U);
  EXPECT_EQ(metrics.fn, 0U);
  EXPECT_EQ(metrics.id_switches, 0U);
  EXPECT_EQ(metrics.fragmentations, 0U);
  EXPECT_EQ(metrics.ground_truth_tracks, 2U);
  EXPECT_EQ(metrics.predicted_tracks, 2U);
  EXPECT_EQ(metrics.matched_ground_truth_tracks, 2U);
  EXPECT_EQ(metrics.false_tracks, 0U);
  EXPECT_DOUBLE_EQ(metrics.mota, 1.0);
  EXPECT_DOUBLE_EQ(metrics.motp, 1.0);
  EXPECT_DOUBLE_EQ(metrics.precision, 1.0);
  EXPECT_DOUBLE_EQ(metrics.recall, 1.0);
  EXPECT_DOUBLE_EQ(metrics.idf1, 1.0);
  EXPECT_DOUBLE_EQ(metrics.mean_confirmation_delay_ms, 0.0);
  EXPECT_DOUBLE_EQ(metrics.max_confirmation_delay_ms, 0.0);
}

TEST(SequenceMetricsTest, MeasuresMissedFrameFragmentationAndDelay) {
  const SequenceBox b = box(0.2F, 0.2F, 0.4F, 0.6F);
  std::vector<TrackingFrame> frames;
  // Frame 0: GT visible, no prediction yet.
  TrackingFrame f0;
  f0.timestamp_ms = 0;
  f0.ground_truth = {observation(1, b)};
  frames.push_back(f0);
  // Frame 1: matched (confirmation delay 100 ms).
  TrackingFrame f1;
  f1.timestamp_ms = 100;
  f1.ground_truth = {observation(1, b)};
  f1.predictions = {observation(7, b)};
  frames.push_back(f1);
  // Frame 2: detection missed -> FN.
  TrackingFrame f2;
  f2.timestamp_ms = 200;
  f2.ground_truth = {observation(1, b)};
  frames.push_back(f2);
  // Frame 3: same predicted id returns after gap -> fragmentation, no ID switch.
  TrackingFrame f3;
  f3.timestamp_ms = 300;
  f3.ground_truth = {observation(1, b)};
  f3.predictions = {observation(7, b)};
  frames.push_back(f3);

  const TrackingMetrics metrics = evaluate_tracking(frames);
  EXPECT_EQ(metrics.tp, 2U);
  EXPECT_EQ(metrics.fp, 0U);
  EXPECT_EQ(metrics.fn, 2U);
  EXPECT_EQ(metrics.id_switches, 0U);
  EXPECT_EQ(metrics.fragmentations, 1U);
  EXPECT_NEAR(metrics.mota, 0.5, 1e-9);
  EXPECT_NEAR(metrics.recall, 0.5, 1e-9);
  EXPECT_DOUBLE_EQ(metrics.precision, 1.0);
  EXPECT_NEAR(metrics.idf1, 2.0 * 2.0 / 6.0, 1e-9);
  EXPECT_DOUBLE_EQ(metrics.mean_confirmation_delay_ms, 100.0);
  EXPECT_DOUBLE_EQ(metrics.max_confirmation_delay_ms, 100.0);
}

TEST(SequenceMetricsTest, CountsIdSwitchesFalseTracksAndPrecisionLoss) {
  const SequenceBox b = box(0.3F, 0.3F, 0.5F, 0.7F);
  std::vector<TrackingFrame> frames;
  TrackingFrame f0;
  f0.timestamp_ms = 0;
  f0.ground_truth = {observation(1, b)};
  f0.predictions = {observation(10, b)};
  frames.push_back(f0);
  TrackingFrame f1;
  f1.timestamp_ms = 100;
  f1.ground_truth = {observation(1, b)};
  f1.predictions = {observation(11, b), observation(99, box(0.75F, 0.1F, 0.85F, 0.3F))};
  frames.push_back(f1);

  const TrackingMetrics metrics = evaluate_tracking(frames, TrackingEvaluationOptions{0.5});
  EXPECT_EQ(metrics.tp, 2U);
  EXPECT_EQ(metrics.fp, 1U);
  EXPECT_EQ(metrics.fn, 0U);
  EXPECT_EQ(metrics.id_switches, 1U);
  EXPECT_EQ(metrics.fragmentations, 1U);
  EXPECT_EQ(metrics.predicted_tracks, 3U);
  EXPECT_EQ(metrics.matched_ground_truth_tracks, 1U);
  EXPECT_EQ(metrics.false_tracks, 1U);
  EXPECT_NEAR(metrics.mota, 1.0 - 2.0 / 2.0, 1e-9);
  EXPECT_NEAR(metrics.precision, 2.0 / 3.0, 1e-9);
  EXPECT_DOUBLE_EQ(metrics.recall, 1.0);
  // Greedy one-to-one ID pairing takes one of the two single-frame pairs.
  EXPECT_NEAR(metrics.idf1, 2.0 * 1.0 / 5.0, 1e-9);
}

TEST(SequenceMetricsTest, EmptyAndInvalidThresholdCases) {
  const TrackingMetrics empty = evaluate_tracking({});
  EXPECT_EQ(empty.frames, 0U);
  EXPECT_DOUBLE_EQ(empty.mota, 1.0);
  EXPECT_DOUBLE_EQ(empty.idf1, 0.0);

  TrackingFrame frame;
  frame.ground_truth = {observation(1, box(0.1F, 0.1F, 0.3F, 0.3F))};
  frame.predictions = {observation(1, box(0.1F, 0.1F, 0.3F, 0.3F))};
  const TrackingMetrics invalid =
      evaluate_tracking({frame}, TrackingEvaluationOptions{1.5});
  EXPECT_EQ(invalid.ground_truth_objects, 0U);
  EXPECT_EQ(invalid.tp, 0U);
}

TEST(SequenceMetricsTest, EventMetricsMatchTimingAndDuplicates) {
  const EventObservation gt = event("gt1", "r1", "bay", 1000, 5000);
  const EventObservation exact = event("p1", "r1", "bay", 1000, 5000);
  EventMetrics metrics = evaluate_events({exact}, {gt});
  EXPECT_EQ(metrics.tp, 1U);
  EXPECT_EQ(metrics.fp, 0U);
  EXPECT_EQ(metrics.fn, 0U);
  EXPECT_EQ(metrics.duplicate_predictions, 0U);
  EXPECT_DOUBLE_EQ(metrics.precision, 1.0);
  EXPECT_DOUBLE_EQ(metrics.recall, 1.0);
  EXPECT_DOUBLE_EQ(metrics.f1, 1.0);
  EXPECT_DOUBLE_EQ(metrics.mean_start_error_ms, 0.0);
  EXPECT_DOUBLE_EQ(metrics.mean_duration_error_ms, 0.0);

  // Temporal IoU: [500,2500] vs [1000,5000] = 1500/4500 = 0.333 < 0.5.
  const EventObservation shifted = event("p2", "r1", "bay", 500, 2500);
  metrics = evaluate_events({shifted}, {gt});
  EXPECT_EQ(metrics.tp, 0U);
  EXPECT_EQ(metrics.fp, 1U);
  EXPECT_EQ(metrics.fn, 1U);

  // Offset within a 0.6 temporal IoU matches; errors measured.
  const EventObservation loose_gt = event("gt2", "r1", "bay", 0, 2000);
  const EventObservation loose_pred = event("p3", "r1", "bay", 500, 2500);
  metrics = evaluate_events({loose_pred}, {loose_gt});
  EXPECT_EQ(metrics.tp, 1U);
  EXPECT_DOUBLE_EQ(metrics.mean_start_error_ms, 500.0);
  EXPECT_DOUBLE_EQ(metrics.mean_duration_error_ms, 0.0);

  // Duplicate prediction overlapping the matched GT counts as FP + duplicate.
  const EventObservation duplicate = event("p4", "r1", "bay", 1100, 4900);
  metrics = evaluate_events({exact, duplicate}, {gt});
  EXPECT_EQ(metrics.tp, 1U);
  EXPECT_EQ(metrics.fp, 1U);
  EXPECT_EQ(metrics.duplicate_predictions, 1U);
  EXPECT_NEAR(metrics.precision, 0.5, 1e-9);
  EXPECT_DOUBLE_EQ(metrics.recall, 1.0);

  // Different rule or zone never matches.
  metrics = evaluate_events({event("p5", "r2", "bay", 1000, 5000)}, {gt});
  EXPECT_EQ(metrics.tp, 0U);
  EXPECT_EQ(metrics.duplicate_predictions, 0U);

  const EventMetrics empty = evaluate_events({}, {});
  EXPECT_EQ(empty.tp, 0U);
  EXPECT_DOUBLE_EQ(empty.f1, 0.0);
}
