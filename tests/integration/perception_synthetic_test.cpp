// Synthetic correct-perception qualification suite.
//
// These tests exercise exact ground-truth scenes/trajectories and the real
// tracker/rule pipeline without physical cameras. They prove pipeline logic,
// degradation handling and metric behavior; they are explicitly synthetic
// qualification, not real-camera detection accuracy.

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include "app/camera_pipeline.hpp"
#include "app/vision_config.hpp"
#include "geom/polygon.hpp"
#include "rules/rule_engine.hpp"
#include "rules/rule_types.hpp"
#include "track/tracker.hpp"
#include "vision/image_degradation.hpp"
#include "vision/perception_metrics.hpp"
#include "vision/sequence_metrics.hpp"

using sentinel::app::CameraPipeline;
using sentinel::app::VisionPipelineConfig;
using sentinel::geom::Polygon;
using sentinel::geom::Point;
using sentinel::rules::CooldownScope;
using sentinel::rules::RuleDefinition;
using sentinel::rules::RuleEvent;
using sentinel::rules::RuleEventKind;
using sentinel::rules::RuleType;
using sentinel::rules::Severity;
using sentinel::rules::ZoneRuleView;
using sentinel::track::Track;
using sentinel::track::Tracker;
using sentinel::track::TrackerOptions;
using sentinel::track::TrackState;
using sentinel::track::ZoneDefinition;
using sentinel::vision::Detection;
using sentinel::vision::EvalBox;
using sentinel::vision::EventObservation;
using sentinel::vision::ImageDegradation;
using sentinel::vision::ImageDetections;
using sentinel::vision::ImageGroundTruth;
using sentinel::vision::SequenceBox;
using sentinel::vision::TrackingFrame;
using sentinel::vision::TrackingMetrics;
using sentinel::vision::TrackObservation;

namespace {

Polygon square(float x1, float y1, float x2, float y2) {
  return {{x1, y1}, {x2, y1}, {x2, y2}, {x1, y2}};
}

std::shared_ptr<VisionPipelineConfig> synthetic_config(double analysis_fps,
                                                       bool include_rule = true) {
  auto config = std::make_shared<VisionPipelineConfig>();
  config->camera_id = "synthetic_cam";
  config->camera_name = "Synthetic qualification camera";
  config->analysis_fps = analysis_fps;
  config->evidence_fps = 12.0;
  config->stream_width = 320;
  config->stream_height = 180;
  config->motion_gate.enabled = false;
  const Polygon bay = square(0.15F, 0.15F, 0.85F, 0.90F);
  config->zone_polygons.push_back(bay);
  config->zones.push_back(ZoneDefinition{"bay", bay});
  config->rule_set.camera_id = config->camera_id;
  ZoneRuleView zone;
  zone.id = "bay";
  zone.polygon = bay;
  zone.baseline_enabled = false;
  config->rule_set.zones.push_back(zone);
  if (include_rule) {
    RuleDefinition rule;
    rule.id = "r_person_bay";
    rule.name = "Synthetic person in bay";
    rule.type = RuleType::zone_presence;
    rule.enabled = true;
    rule.severity = Severity::high;
    rule.zones = {"bay"};
    rule.target_classes = {"person"};
    rule.schedule = "always";
    sentinel::rules::apply_type_defaults(rule);
    rule.params.min_dwell_seconds = 0.5;
    rule.params.min_confidence = 0.0;
    rule.persistence = {2, 2.0, 1.5};
    rule.cooldown = {0.0, CooldownScope::zone};
    rule.use_baseline = false;
    rule.notify = {};
    rule.rule_version = "synthetic001";
    config->rule_set.rules.push_back(rule);
  }
  auto counter = std::make_shared<int>(0);
  config->event_id_factory = [counter]() {
    return "evt_synth_" + std::to_string(++(*counter));
  };
  return config;
}

Detection person_detection(float cx, float cy, float width = 0.08F, float height = 0.18F,
                           float score = 0.9F) {
  Detection detection;
  detection.class_id = 0;
  detection.class_name = "person";
  detection.score = score;
  detection.x1 = cx - width * 0.5F;
  detection.y1 = cy - height * 0.5F;
  detection.x2 = cx + width * 0.5F;
  detection.y2 = cy + height * 0.5F;
  detection.anchor_x = cx;
  detection.anchor_y = detection.y2;
  return detection;
}

SequenceBox sequence_box(const Detection& detection) {
  SequenceBox box;
  box.class_id = detection.class_id;
  box.x1 = detection.x1;
  box.y1 = detection.y1;
  box.x2 = detection.x2;
  box.y2 = detection.y2;
  return box;
}

std::int64_t frame_timestamp_ms(int frame, int fps) {
  return static_cast<std::int64_t>(std::llround(static_cast<double>(frame) * 1000.0 /
                                                static_cast<double>(fps)));
}

struct PersonScenarioResult {
  std::vector<RuleEvent> events;
  TrackingMetrics tracking;
  std::size_t confirmed_tracks = 0;
  std::vector<Track> final_tracks;
};

PersonScenarioResult run_person_scenario(int fps, int frames, double speed_widths_per_sec,
                                         int drop_every_modulus = 0,
                                         int drop_remainder = 0) {
  auto config = synthetic_config(static_cast<double>(fps));
  CameraPipeline pipeline(config);
  cv::Mat blank(180, 320, CV_8UC3, cv::Scalar(30, 30, 30));
  std::vector<TrackingFrame> tracking_frames;
  PersonScenarioResult result;
  constexpr std::int64_t kEpochUtcMs = 1'800'000'000'000LL;
  for (int frame = 0; frame < frames; ++frame) {
    const std::int64_t now_ms = frame_timestamp_ms(frame, fps);
    const float cx = 0.25F + static_cast<float>(speed_widths_per_sec) *
                                (static_cast<float>(now_ms) / 1000.0F);
    const Detection ground_truth = person_detection(cx, 0.45F);
    const bool dropped = drop_every_modulus > 0 &&
                         (frame % drop_every_modulus) == drop_remainder;
    pipeline.prepare(blank, now_ms);
    if (dropped) {
      pipeline.apply_detections({}, now_ms);
    } else {
      pipeline.apply_detections({ground_truth}, now_ms);
    }
    const auto events = pipeline.evaluate_rules(now_ms, kEpochUtcMs + now_ms);
    result.events.insert(result.events.end(), events.begin(), events.end());

    TrackingFrame tracking;
    tracking.timestamp_ms = now_ms;
    tracking.ground_truth.push_back(TrackObservation{1, 0, sequence_box(ground_truth)});
    for (const Track& track : pipeline.tracker().tracks()) {
      if (track.state != TrackState::confirmed) {
        continue;
      }
      SequenceBox predicted;
      predicted.class_id = track.class_id;
      predicted.x1 = track.box.x1;
      predicted.y1 = track.box.y1;
      predicted.x2 = track.box.x2;
      predicted.y2 = track.box.y2;
      tracking.predictions.push_back(TrackObservation{track.id, track.class_id, predicted});
    }
    tracking_frames.push_back(std::move(tracking));
  }
  // Stop injecting the subject and advance until release closes the event.
  const std::int64_t last_ms = frame_timestamp_ms(frames - 1, fps);
  for (std::int64_t now_ms = last_ms + frame_timestamp_ms(1, fps);
       now_ms <= last_ms + 3000; now_ms += frame_timestamp_ms(1, fps)) {
    pipeline.prepare(blank, now_ms);
    pipeline.apply_detections({}, now_ms);
    const auto events = pipeline.evaluate_rules(now_ms, kEpochUtcMs + now_ms);
    result.events.insert(result.events.end(), events.begin(), events.end());
  }
  const auto finish_events = pipeline.finish(last_ms + 3000, kEpochUtcMs + last_ms + 3000);
  result.events.insert(result.events.end(), finish_events.begin(), finish_events.end());
  result.tracking = sentinel::vision::evaluate_tracking(tracking_frames);
  result.confirmed_tracks = pipeline.tracker().total_confirmed();
  result.final_tracks = pipeline.tracker().tracks();
  return result;
}

std::size_t count_kind(const std::vector<RuleEvent>& events, RuleEventKind kind) {
  std::size_t count = 0;
  for (const RuleEvent& event : events) {
    if (event.kind == kind) {
      ++count;
    }
  }
  return count;
}

cv::Mat render_synthetic_scene(std::vector<EvalBox>* ground_truth) {
  constexpr int kWidth = 320;
  constexpr int kHeight = 180;
  cv::Mat scene(kHeight, kWidth, CV_8UC3);
  for (int y = 0; y < kHeight; ++y) {
    for (int x = 0; x < kWidth; ++x) {
      scene.at<cv::Vec3b>(y, x) = cv::Vec3b{
          static_cast<std::uint8_t>(45 + (x * 40) / kWidth),
          static_cast<std::uint8_t>(50 + (y * 40) / kHeight),
          static_cast<std::uint8_t>(70)};
    }
  }
  struct Object {
    int class_id;
    float x1;
    float y1;
    float x2;
    float y2;
    cv::Scalar color;
  };
  const std::vector<Object> objects{
      // Large car (>=96^2 px) with a body and cabin.
      {2, 0.04F, 0.08F, 0.44F, 0.60F, cv::Scalar(190, 170, 30)},
      // Medium person.
      {0, 0.52F, 0.18F, 0.64F, 0.82F, cv::Scalar(30, 200, 40)},
      // Small person (<32^2 px: 20x20 px at 320x180).
      {0, 0.72F, 0.25F, 0.7825F, 0.3625F, cv::Scalar(40, 40, 220)},
      // Edge-touching small person (25.6 x 30.6 px, area < 32^2).
      {0, 0.92F, 0.55F, 1.0F, 0.72F, cv::Scalar(220, 80, 200)},
      // Overlapping pair (same class, IoU >= 0.10).
      {0, 0.18F, 0.66F, 0.28F, 0.92F, cv::Scalar(30, 220, 220)},
      {0, 0.22F, 0.68F, 0.32F, 0.94F, cv::Scalar(220, 220, 30)},
  };
  for (const Object& object : objects) {
    const int x1 = static_cast<int>(std::lround(object.x1 * kWidth));
    const int y1 = static_cast<int>(std::lround(object.y1 * kHeight));
    const int x2 = static_cast<int>(std::lround(object.x2 * kWidth));
    const int y2 = static_cast<int>(std::lround(object.y2 * kHeight));
    cv::rectangle(scene, cv::Rect(x1, y1, x2 - x1, y2 - y1), object.color, cv::FILLED);
    cv::rectangle(scene, cv::Rect(x1 + 2, y1 + 2, std::max(1, x2 - x1 - 4),
                                  std::max(1, y2 - y1 - 4)),
                  object.color, 1);
  }
  if (ground_truth != nullptr) {
    ground_truth->clear();
    for (const Object& object : objects) {
      EvalBox box;
      box.class_id = object.class_id;
      box.score = 1.0F;
      box.x1 = object.x1;
      box.y1 = object.y1;
      box.x2 = object.x2;
      box.y2 = object.y2;
      ground_truth->push_back(box);
    }
  }
  return scene;
}

}  // namespace

TEST(PerceptionSyntheticTest, FastCrossingAtSixFpsProducesOneStableIdAndExactEvent) {
  const PersonScenarioResult result = run_person_scenario(6, 25, 0.12);
  EXPECT_EQ(result.confirmed_tracks, 1U);
  EXPECT_EQ(count_kind(result.events, RuleEventKind::confirmed), 1U);
  EXPECT_EQ(count_kind(result.events, RuleEventKind::closed), 1U);
  ASSERT_GE(result.events.size(), 2U);
  EXPECT_EQ(result.events.front().kind, RuleEventKind::confirmed);
  EXPECT_EQ(result.events.back().kind, RuleEventKind::closed);
  EXPECT_EQ(result.events.front().rule_id, "r_person_bay");
  EXPECT_EQ(result.events.front().zone_id, "bay");
  EXPECT_EQ(result.events.front().track_ids, (std::vector<std::uint64_t>{1}));
  for (const RuleEvent& event : result.events) {
    EXPECT_EQ(event.event_id, result.events.front().event_id);
    EXPECT_TRUE(event.kind == RuleEventKind::confirmed ||
                event.kind == RuleEventKind::updated ||
                event.kind == RuleEventKind::closed);
  }

  const TrackingMetrics& tracking = result.tracking;
  EXPECT_EQ(tracking.ground_truth_objects, 25U);
  EXPECT_EQ(tracking.fp, 0U);
  EXPECT_EQ(tracking.id_switches, 0U);
  EXPECT_EQ(tracking.fragmentations, 0U);
  EXPECT_EQ(tracking.false_tracks, 0U);
  EXPECT_EQ(tracking.ground_truth_tracks, 1U);
  EXPECT_EQ(tracking.matched_ground_truth_tracks, 1U);
  EXPECT_EQ(tracking.predicted_tracks, 1U);
  EXPECT_DOUBLE_EQ(tracking.precision, 1.0);
  EXPECT_DOUBLE_EQ(tracking.mean_confirmation_delay_ms, 333.0);
  EXPECT_DOUBLE_EQ(tracking.max_confirmation_delay_ms, 333.0);
  EXPECT_GT(tracking.motp, 0.80);
  EXPECT_GT(tracking.idf1, 0.90);
  // Confirmation happens after 3 tracker hits (t=333 ms), dwell reaches 0.5 s
  // at t=500 ms, then persistence (2 hits) confirms at t=667 ms.
  EXPECT_EQ(result.events[0].started_mono_ms, 667);
}

TEST(PerceptionSyntheticTest, DetectionDropoutKeepsIdButShowsFragmentation) {
  // Drop every 5th frame (indices 4,9,...,34 = 7 gaps) across 36 frames at 6 FPS.
  const PersonScenarioResult result = run_person_scenario(6, 36, 0.10, 5, 4);
  EXPECT_EQ(result.confirmed_tracks, 1U);
  EXPECT_EQ(count_kind(result.events, RuleEventKind::confirmed), 1U);
  EXPECT_EQ(count_kind(result.events, RuleEventKind::closed), 1U);
  ASSERT_GE(result.events.size(), 2U);
  EXPECT_EQ(result.events.front().kind, RuleEventKind::confirmed);
  EXPECT_EQ(result.events.back().kind, RuleEventKind::closed);
  EXPECT_EQ(result.events.front().track_ids, (std::vector<std::uint64_t>{1}));

  const TrackingMetrics& tracking = result.tracking;
  EXPECT_EQ(tracking.ground_truth_objects, 36U);
  EXPECT_EQ(tracking.fp, 0U);
  EXPECT_EQ(tracking.id_switches, 0U);
  EXPECT_EQ(tracking.false_tracks, 0U);
  EXPECT_EQ(tracking.predicted_tracks, 1U);
  EXPECT_EQ(tracking.fragmentations, 7U);
  EXPECT_DOUBLE_EQ(tracking.precision, 1.0);
  EXPECT_EQ(tracking.tp, 27U);
  EXPECT_EQ(tracking.fn, 9U);
  EXPECT_NEAR(tracking.recall, 0.75, 1e-9);
  EXPECT_NEAR(tracking.mota, 0.75, 1e-9);
  EXPECT_NEAR(tracking.idf1, 54.0 / 63.0, 1e-9);
  EXPECT_DOUBLE_EQ(tracking.mean_confirmation_delay_ms, 333.0);
}

TEST(PerceptionSyntheticTest, ShortFalsePositivesAndLowScoreNoiseCreateNoEvents) {
  auto config = synthetic_config(6.0);
  CameraPipeline pipeline(config);
  cv::Mat blank(180, 320, CV_8UC3, cv::Scalar(20, 20, 20));
  std::vector<RuleEvent> events;
  constexpr std::int64_t kEpochUtcMs = 1'800'000'000'000LL;
  for (int frame = 0; frame < 36; ++frame) {
    const std::int64_t now_ms = frame_timestamp_ms(frame, 6);
    std::vector<Detection> detections;
    // Same false box for only 2 frames -> tentative track can never confirm.
    if (frame < 2) {
      detections.push_back(person_detection(0.40F, 0.45F, 0.08F, 0.18F, 0.90F));
    }
    // Low-score (< tracker high_score_threshold 0.5) noise cannot start a track.
    detections.push_back(person_detection(0.20F + 0.01F * static_cast<float>(frame),
                                          0.50F, 0.08F, 0.18F, 0.45F));
    pipeline.prepare(blank, now_ms);
    pipeline.apply_detections(detections, now_ms);
    const auto frame_events = pipeline.evaluate_rules(now_ms, kEpochUtcMs + now_ms);
    events.insert(events.end(), frame_events.begin(), frame_events.end());
  }
  const auto finish = pipeline.finish(6000, kEpochUtcMs + 6000);
  events.insert(events.end(), finish.begin(), finish.end());
  EXPECT_TRUE(events.empty());
  EXPECT_EQ(pipeline.tracker().total_confirmed(), 0U);
  EXPECT_FALSE(pipeline.tracker().has_live_tracks());
}

TEST(PerceptionSyntheticTest, OverlappingPeopleKeepSeparateStableIds) {
  Tracker tracker(TrackerOptions{}, {});
  std::vector<TrackingFrame> frames;
  for (int frame = 0; frame < 30; ++frame) {
    const std::int64_t now_ms = frame_timestamp_ms(frame, 6);
    const float shift = 0.015F * static_cast<float>(frame);
    const Detection first = person_detection(0.30F + shift, 0.45F, 0.08F, 0.18F, 0.9F);
    const Detection second = person_detection(0.35F + shift, 0.47F, 0.08F, 0.18F, 0.85F);
    tracker.update({first, second}, now_ms);
    TrackingFrame eval;
    eval.timestamp_ms = now_ms;
    eval.ground_truth.push_back(TrackObservation{1, 0, sequence_box(first)});
    eval.ground_truth.push_back(TrackObservation{2, 0, sequence_box(second)});
    for (const Track& track : tracker.tracks()) {
      if (track.state != TrackState::confirmed) {
        continue;
      }
      SequenceBox box;
      box.class_id = track.class_id;
      box.x1 = track.box.x1;
      box.y1 = track.box.y1;
      box.x2 = track.box.x2;
      box.y2 = track.box.y2;
      eval.predictions.push_back(TrackObservation{track.id, track.class_id, box});
    }
    frames.push_back(std::move(eval));
  }
  const TrackingMetrics metrics = sentinel::vision::evaluate_tracking(frames);
  EXPECT_EQ(metrics.ground_truth_tracks, 2U);
  EXPECT_EQ(metrics.matched_ground_truth_tracks, 2U);
  EXPECT_EQ(metrics.id_switches, 0U);
  EXPECT_EQ(metrics.fragmentations, 0U);
  EXPECT_EQ(metrics.false_tracks, 0U);
  EXPECT_DOUBLE_EQ(metrics.precision, 1.0);
  EXPECT_GT(metrics.motp, 0.75);
  EXPECT_GT(metrics.idf1, 0.85);
}

TEST(PerceptionSyntheticTest, RenderedSceneGroundTruthDrivesSubsetAndDegradationMetrics) {
  std::vector<EvalBox> truth_boxes;
  const cv::Mat scene = render_synthetic_scene(&truth_boxes);
  ASSERT_FALSE(scene.empty());
  ASSERT_EQ(truth_boxes.size(), 6U);
  // Boxes drawn into the scene match the attached pixel extents.
  const EvalBox& car = truth_boxes[0];
  const int car_x = static_cast<int>(std::lround(
      (static_cast<double>(car.x1) + static_cast<double>(car.x2)) * 0.5 *
      static_cast<double>(scene.cols)));
  const int car_y = static_cast<int>(std::lround(
      (static_cast<double>(car.y1) + static_cast<double>(car.y2)) * 0.5 *
      static_cast<double>(scene.rows)));
  EXPECT_EQ(scene.at<cv::Vec3b>(car_y, car_x), cv::Vec3b(190, 170, 30));

  ImageGroundTruth ground_truth;
  ground_truth.boxes = truth_boxes;
  ground_truth.image_width = scene.cols;
  ground_truth.image_height = scene.rows;
  ImageDetections oracle;
  oracle.boxes = truth_boxes;
  sentinel::vision::DetectionEvaluationOptions options;
  options.class_map = {{0, "person"}, {2, "car"}};
  options.operating_confidence = 0.5F;
  auto evaluation = sentinel::vision::evaluate_detections({oracle}, {ground_truth}, options);
  EXPECT_DOUBLE_EQ(evaluation.ap50, 1.0);
  EXPECT_DOUBLE_EQ(evaluation.operating.precision, 1.0);
  EXPECT_DOUBLE_EQ(evaluation.operating.recall, 1.0);
  EXPECT_DOUBLE_EQ(evaluation.false_boxes_per_image, 0.0);
  const auto subset = [&](const std::string& name) {
    for (const auto& entry : evaluation.subsets) {
      if (entry.name == name) {
        return entry;
      }
    }
    ADD_FAILURE() << "missing subset " << name;
    return evaluation.subsets.front();
  };
  EXPECT_GE(subset("small").ground_truths, 2U);  // small person + edge small person
  EXPECT_GE(subset("medium").ground_truths, 1U);
  EXPECT_GE(subset("large").ground_truths, 1U);
  EXPECT_GE(subset("edge").ground_truths, 1U);
  EXPECT_GE(subset("overlapping").ground_truths, 2U);
  EXPECT_DOUBLE_EQ(subset("small").recall, 1.0);
  EXPECT_DOUBLE_EQ(subset("edge").recall, 1.0);
  EXPECT_DOUBLE_EQ(subset("overlapping").recall, 1.0);

  // Simulate a controlled occlusion/dropout degradation: the small and edge
  // subjects are missed while others remain exact.
  ImageDetections degraded;
  for (const EvalBox& box : truth_boxes) {
    if (box.x1 >= 0.70F || box.x2 >= 0.99F) {
      continue;
    }
    degraded.boxes.push_back(box);
  }
  evaluation = sentinel::vision::evaluate_detections({degraded}, {ground_truth}, options);
  EXPECT_LT(evaluation.operating.recall, 1.0);
  EXPECT_FALSE(evaluation.subsets.empty());
  EXPECT_LT(subset("edge").recall, 1.0);

  // Applying every synthetic degradation keeps scene geometry/dimensions and
  // yields valid finite frames for the preprocessing path.
  for (const char* preset_name : {"dark", "lowlight", "ir", "blur", "noise", "jpeg30",
                                  "occlude", "downscale"}) {
    const auto preset = sentinel::vision::parse_degradation_preset(preset_name);
    ASSERT_TRUE(preset.has_value()) << preset_name;
    const cv::Mat degraded_frame =
        sentinel::vision::apply_degradation(scene, *preset);
    EXPECT_EQ(degraded_frame.cols, scene.cols) << preset_name;
    EXPECT_EQ(degraded_frame.rows, scene.rows) << preset_name;
    EXPECT_EQ(degraded_frame.type(), CV_8UC3) << preset_name;
  }
}
