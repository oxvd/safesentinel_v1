#include "app/vision_config.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/config.hpp"
#include "core/result.hpp"

using nlohmann::json;
using sentinel::app::parse_vision_pipeline_config;
using sentinel::app::VisionPipelineConfig;
using sentinel::core::ErrorCode;

namespace {

json load_example() {
  const auto path =
      std::filesystem::path(SENTINEL_SOURCE_DIR) / "configs" / "sentinel.example.json";
  auto loaded = sentinel::core::config::load_and_validate(path);
  if (!loaded) {
    ADD_FAILURE() << "example config invalid: " << loaded.error().describe();
    return json::object();
  }
  return loaded.value();
}

}  // namespace

TEST(VisionConfigTest, ParsesExampleConfig) {
  const auto parsed = parse_vision_pipeline_config(load_example());
  ASSERT_TRUE(parsed.ok()) << parsed.error().describe();
  const VisionPipelineConfig& config = parsed.value();

  EXPECT_EQ(config.camera_id, "yard_cam_04");
  EXPECT_EQ(config.camera_name, "Gate 2 - Loading Bay 2");
  EXPECT_DOUBLE_EQ(config.analysis_fps, 6.0);
  EXPECT_DOUBLE_EQ(config.evidence_fps, 12.0);
  EXPECT_EQ(config.stream_width, 1280);
  EXPECT_EQ(config.stream_height, 720);

  EXPECT_TRUE(config.motion_gate.enabled);
  EXPECT_FALSE(config.motion_gate.scope_all);
  EXPECT_EQ(config.motion_gate.scale_width, 320);
  EXPECT_EQ(config.motion_gate.pixel_delta_threshold, 18);
  EXPECT_DOUBLE_EQ(config.motion_gate.min_changed_ratio, 0.0025);
  EXPECT_DOUBLE_EQ(config.motion_gate.min_blob_area_ratio, 0.0015);
  EXPECT_DOUBLE_EQ(config.motion_gate.active_hold_seconds, 6.0);
  EXPECT_DOUBLE_EQ(config.motion_gate.heartbeat_seconds, 5.0);
  EXPECT_DOUBLE_EQ(config.motion_gate.track_keepalive_seconds, 1.0);
  EXPECT_DOUBLE_EQ(config.motion_gate.lighting_change_ratio, 0.45);
  EXPECT_EQ(config.motion_gate.lighting_cooldown_ms, 1500);
  EXPECT_DOUBLE_EQ(config.motion_gate.background_alpha, 0.02);

  EXPECT_FLOAT_EQ(config.tracker.high_score_threshold, 0.5F);
  EXPECT_FLOAT_EQ(config.tracker.low_score_threshold, 0.1F);
  EXPECT_FLOAT_EQ(config.tracker.iou_match_threshold, 0.3F);
  EXPECT_FLOAT_EQ(config.tracker.low_iou_match_threshold, 0.2F);
  EXPECT_EQ(config.tracker.min_hits_to_confirm, 3);
  EXPECT_DOUBLE_EQ(config.tracker.confirm_window_seconds, 3.0);
  EXPECT_DOUBLE_EQ(config.tracker.max_lost_seconds, 2.0);
  EXPECT_DOUBLE_EQ(config.tracker.velocity_ema_alpha, 0.4);
  EXPECT_EQ(config.tracker.trajectory_points, 30);
  EXPECT_FLOAT_EQ(config.tracker.center_distance_gate, 0.0F);

  ASSERT_EQ(config.zones.size(), 2U);
  EXPECT_EQ(config.zones[0].id, "loading_bay_2");
  EXPECT_EQ(config.zones[0].polygon.size(), 4U);
  EXPECT_EQ(config.zones[1].id, "gate_lane_in");
  EXPECT_EQ(config.zone_polygons.size(), 2U);

  ASSERT_EQ(config.privacy_masks.size(), 1U);
  EXPECT_EQ(config.privacy_masks[0].id, "neighbor_property");
  EXPECT_TRUE(config.privacy_masks[0].exclude_from_analysis);
  EXPECT_TRUE(config.privacy_masks[0].exclude_from_evidence);
  EXPECT_EQ(config.privacy_masks[0].polygon.size(), 4U);

  const sentinel::vision::ModelSpec& model = config.model;
  EXPECT_EQ(model.model_id, "dfine_nano_coco_v1");
  EXPECT_EQ(model.family, sentinel::vision::ModelFamily::dfine);
  EXPECT_EQ(model.model_path, std::filesystem::path("models/dfine_nano.onnx"));
  EXPECT_EQ(model.expected_sha256,
            "13ef4751802907ccd531d2f07c4cfd5792b4136ef79e868f676f948d7a08936d");
  EXPECT_EQ(model.input_name, "images");
  EXPECT_EQ(model.input_size, (std::vector<int>{640, 640}));
  EXPECT_EQ(model.color_order, sentinel::vision::ColorOrder::rgb);
  EXPECT_EQ(model.normalization, sentinel::vision::Normalization::scale_0_1);
  EXPECT_EQ(model.layout, sentinel::vision::TensorLayout::nchw);
  EXPECT_EQ(model.resize_mode, sentinel::vision::ResizeMode::stretch);
  EXPECT_EQ(model.adapter_settings.class_map.size(), 6U);
  EXPECT_EQ(model.adapter_settings.class_map.at(0), "person");
  EXPECT_EQ(model.adapter_settings.class_map.at(7), "truck");
  EXPECT_FLOAT_EQ(model.adapter_settings.confidence_default, 0.45F);
  EXPECT_FLOAT_EQ(model.adapter_settings.confidence_by_class.at("person"), 0.45F);
  EXPECT_FLOAT_EQ(model.adapter_settings.confidence_by_class.at("car"), 0.45F);
  EXPECT_FLOAT_EQ(model.adapter_settings.confidence_by_class.at("truck"), 0.45F);
  EXPECT_FLOAT_EQ(model.adapter_settings.min_box_width_default, 0.0F);
  EXPECT_FLOAT_EQ(model.adapter_settings.min_box_width_by_class.at("person"), 0.012F);
  EXPECT_FLOAT_EQ(model.adapter_settings.min_box_height_default, 0.015F);
  EXPECT_FLOAT_EQ(model.adapter_settings.min_box_height_by_class.at("person"), 0.02F);
  EXPECT_FLOAT_EQ(model.adapter_settings.min_box_area_default, 0.0003F);
  EXPECT_FLOAT_EQ(model.adapter_settings.min_box_area_by_class.at("person"), 0.0005F);
  EXPECT_EQ(config.model_options.intra_op_threads, 2);
  EXPECT_EQ(config.model_options.inter_op_threads, 1);
  EXPECT_EQ(config.model_options.warmup_runs, 2);
}

TEST(VisionConfigTest, AppliesCameraOverridesAndModelRoot) {
  json document = load_example();
  document["cameras"][0]["runtime_overrides"] = json{
      {"analysis_fps", 5},
      {"evidence_fps", 6},
      {"motion_gate", json{{"enabled", false}, {"track_keepalive_seconds", 0.5}}},
      {"tracker",
       json{{"min_hits_to_confirm", 2},
            {"max_lost_seconds", 1.5},
            {"center_distance_gate", 0.08}}}};
  document["runtime"]["inference"]["min_box_height_norm"] = json{{"default", 0.0}, {"person", 0.03}};
  document["runtime"]["inference"]["min_box_area_norm"] = json{{"default", 0.0}, {"person", 0.002}};
  document["models"]["dfine_nano_coco_v1"]["resize_mode"] = "stretch";
  const auto parsed =
      parse_vision_pipeline_config(document, std::filesystem::path("/models-root"));
  ASSERT_TRUE(parsed.ok()) << parsed.error().describe();
  const VisionPipelineConfig& config = parsed.value();
  EXPECT_DOUBLE_EQ(config.analysis_fps, 5.0);
  EXPECT_DOUBLE_EQ(config.evidence_fps, 6.0);
  EXPECT_FALSE(config.motion_gate.enabled);
  EXPECT_DOUBLE_EQ(config.motion_gate.heartbeat_seconds, 5.0);  // section defaults remain
  EXPECT_DOUBLE_EQ(config.motion_gate.track_keepalive_seconds, 0.5);
  EXPECT_EQ(config.tracker.min_hits_to_confirm, 2);
  EXPECT_DOUBLE_EQ(config.tracker.max_lost_seconds, 1.5);
  EXPECT_EQ(config.tracker.trajectory_points, 30);
  EXPECT_FLOAT_EQ(config.tracker.center_distance_gate, 0.08F);
  EXPECT_EQ(config.model.resize_mode, sentinel::vision::ResizeMode::stretch);
  EXPECT_FLOAT_EQ(config.model.adapter_settings.min_box_height_default, 0.0F);
  EXPECT_FLOAT_EQ(config.model.adapter_settings.min_box_height_by_class.at("person"), 0.03F);
  EXPECT_FLOAT_EQ(config.model.adapter_settings.min_box_area_default, 0.0F);
  EXPECT_FLOAT_EQ(config.model.adapter_settings.min_box_area_by_class.at("person"), 0.002F);
  EXPECT_EQ(config.model.model_path,
            std::filesystem::path("/models-root") / "models" / "dfine_nano.onnx");
}

TEST(VisionConfigTest, RejectsMissingCameraUnknownModelFamilyAndDtype) {
  {
    json document = load_example();
    document["cameras"][0]["enabled"] = false;
    const auto parsed = parse_vision_pipeline_config(document);
    ASSERT_FALSE(parsed.ok());
    EXPECT_EQ(parsed.error().code, ErrorCode::invalid_argument);
    EXPECT_NE(parsed.error().message.find("no enabled camera"), std::string::npos);
  }
  {
    json document = load_example();
    document["runtime"]["inference"]["model_id"] = "unknown_model";
    const auto parsed = parse_vision_pipeline_config(document);
    ASSERT_FALSE(parsed.ok());
    EXPECT_EQ(parsed.error().code, ErrorCode::invalid_argument);
  }
  {
    json document = load_example();
    document["models"]["dfine_nano_coco_v1"]["family"] = "bogus";
    const auto parsed = parse_vision_pipeline_config(document);
    ASSERT_FALSE(parsed.ok());
    EXPECT_EQ(parsed.error().code, ErrorCode::invalid_argument);
    EXPECT_NE(parsed.error().message.find("unsupported model family"), std::string::npos);
  }
  {
    json document = load_example();
    document["models"]["dfine_nano_coco_v1"]["dtype"] = "int8";
    const auto parsed = parse_vision_pipeline_config(document);
    ASSERT_FALSE(parsed.ok());
    EXPECT_EQ(parsed.error().code, ErrorCode::invalid_argument);
    EXPECT_NE(parsed.error().message.find("float32"), std::string::npos);
  }
  {
    const auto parsed = parse_vision_pipeline_config(json::array());
    ASSERT_FALSE(parsed.ok());
    EXPECT_EQ(parsed.error().code, ErrorCode::invalid_argument);
  }
}

TEST(VisionConfigTest, DefaultsResizeModeToFamilyTrainingTransform) {
  json document = load_example();
  document["models"]["dfine_nano_coco_v1"].erase("resize_mode");
  const auto dfine = parse_vision_pipeline_config(document);
  ASSERT_TRUE(dfine.ok()) << dfine.error().describe();
  EXPECT_EQ(dfine.value().model.resize_mode, sentinel::vision::ResizeMode::stretch);

  document["models"]["dfine_nano_coco_v1"]["family"] = "yolo_v8";
  const auto yolo = parse_vision_pipeline_config(document);
  ASSERT_TRUE(yolo.ok()) << yolo.error().describe();
  EXPECT_EQ(yolo.value().model.resize_mode, sentinel::vision::ResizeMode::letterbox);

  document["models"]["dfine_nano_coco_v1"]["resize_mode"] = "letterbox";
  document["models"]["dfine_nano_coco_v1"]["family"] = "dfine";
  const auto explicit_letterbox = parse_vision_pipeline_config(document);
  ASSERT_TRUE(explicit_letterbox.ok()) << explicit_letterbox.error().describe();
  EXPECT_EQ(explicit_letterbox.value().model.resize_mode,
            sentinel::vision::ResizeMode::letterbox);
}

TEST(VisionConfigTest, DeepMergesPartialCameraOverrides) {
  json document = load_example();
  document["runtime"]["motion_gate"]["enabled"] = false;
  document["runtime"]["motion_gate"]["track_keepalive_seconds"] = 1.0;
  document["cameras"][0]["runtime_overrides"] = json{
      {"analysis_fps", 4},
      {"evidence_fps", 8},
      {"inference",
       json{{"confidence_threshold", json{{"person", 0.55}}},
            {"min_box_area_norm", json{{"person", 0.001}}}}},
      {"motion_gate", json{{"track_keepalive_seconds", 0.75}}},
      {"tracker", json{{"min_hits_to_confirm", 2}}}};
  const auto parsed = parse_vision_pipeline_config(document);
  ASSERT_TRUE(parsed.ok()) << parsed.error().describe();
  const VisionPipelineConfig& config = parsed.value();
  EXPECT_DOUBLE_EQ(config.analysis_fps, 4.0);
  EXPECT_DOUBLE_EQ(config.evidence_fps, 8.0);
  // Base motion_gate fields survive a partial camera override.
  EXPECT_FALSE(config.motion_gate.enabled);
  EXPECT_EQ(config.motion_gate.scale_width, 320);
  EXPECT_DOUBLE_EQ(config.motion_gate.heartbeat_seconds, 5.0);
  EXPECT_DOUBLE_EQ(config.motion_gate.track_keepalive_seconds, 0.75);
  // Inference maps merge recursively; model_id and sibling thresholds survive.
  EXPECT_EQ(config.model.model_id, "dfine_nano_coco_v1");
  EXPECT_FLOAT_EQ(config.model.adapter_settings.confidence_default, 0.45F);
  EXPECT_FLOAT_EQ(config.model.adapter_settings.confidence_by_class.at("person"), 0.55F);
  EXPECT_FLOAT_EQ(config.model.adapter_settings.confidence_by_class.at("car"), 0.45F);
  EXPECT_FLOAT_EQ(config.model.adapter_settings.min_box_width_default, 0.0F);
  EXPECT_FLOAT_EQ(config.model.adapter_settings.min_box_width_by_class.at("person"), 0.012F);
  EXPECT_FLOAT_EQ(config.model.adapter_settings.min_box_height_by_class.at("person"), 0.02F);
  EXPECT_FLOAT_EQ(config.model.adapter_settings.min_box_area_default, 0.0003F);
  EXPECT_FLOAT_EQ(config.model.adapter_settings.min_box_area_by_class.at("person"), 0.001F);
  // Tracker fields not named in the override come from the runtime section.
  EXPECT_EQ(config.tracker.min_hits_to_confirm, 2);
  EXPECT_DOUBLE_EQ(config.tracker.confirm_window_seconds, 3.0);
  EXPECT_DOUBLE_EQ(config.tracker.max_lost_seconds, 2.0);
  EXPECT_EQ(config.tracker.trajectory_points, 30);
}

TEST(VisionConfigTest, ExampleUsesFastSingleCameraOverrideAndSafeAddedCameraDefaults) {
  json document = load_example();
  const VisionPipelineConfig first = [&]() {
    const auto parsed = parse_vision_pipeline_config(document, {}, "yard_cam_04");
    EXPECT_TRUE(parsed.ok()) << parsed.error().describe();
    return parsed.value();
  }();
  EXPECT_DOUBLE_EQ(first.analysis_fps, 6.0);
  EXPECT_DOUBLE_EQ(first.evidence_fps, 12.0);

  json added = document.at("cameras").at(0);
  added["id"] = "added_cam";
  added["name"] = "Added camera";
  added.erase("runtime_overrides");
  document["cameras"].push_back(added);
  const VisionPipelineConfig second = [&]() {
    const auto parsed = parse_vision_pipeline_config(document, {}, "added_cam");
    EXPECT_TRUE(parsed.ok()) << parsed.error().describe();
    return parsed.value();
  }();
  EXPECT_DOUBLE_EQ(second.analysis_fps, 3.0);
  EXPECT_DOUBLE_EQ(second.evidence_fps, 5.0);
}
