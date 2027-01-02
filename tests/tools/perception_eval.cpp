// sentinel-perception-eval: detector accuracy benchmark harness for labeled
// image datasets (YOLO-format normalized labels).
//
// Evaluates the real production DetectorModel + OnnxRuntimeBackend path and
// reports AP@0.5 / AP@0.5:0.95, operating-point precision/recall/F1, per-class
// metrics and detect latency. Used for preprocessing/threshold A/B tests and
// documented perception benchmarks; never shipped and not run in CI.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "vision/detector_model.hpp"
#include "vision/image_degradation.hpp"
#include "vision/onnx_runtime_backend.hpp"
#include "vision/perception_metrics.hpp"

namespace {

using nlohmann::ordered_json;

std::map<int, std::string> default_class_map() {
  return {{0, "person"},   {1, "bicycle"}, {2, "car"},
          {3, "motorcycle"}, {5, "bus"},     {7, "truck"}};
}

std::map<int, std::string> load_class_map(const std::filesystem::path& path) {
  std::ifstream input(path);
  if (!input) {
    throw std::runtime_error("cannot open class map file: " + path.string());
  }
  nlohmann::json parsed;
  input >> parsed;
  if (!parsed.is_object()) {
    throw std::runtime_error("class map file must be a JSON object id->name");
  }
  std::map<int, std::string> result;
  for (const auto& [key, value] : parsed.items()) {
    if (value.is_string()) {
      result.emplace(std::stoi(key), value.get<std::string>());
    }
  }
  return result;
}

void usage() {
  std::cerr
      << "usage: sentinel-perception-eval --images <dir> --labels <dir> --model <onnx>\n"
         "       --sha256 <hex> [options]\n"
         "  --resize-mode letterbox|stretch (default stretch, D-FINE native)\n"
         "  --input-size <n> (default 640)\n"
         "  --max-width <px> (downscale input images preserving aspect; 0=off)\n"
         "  --confidence-floor <f> (default 0.01)\n"
         "  --operating-threshold <f> (default 0.35)\n"
         "  --thresholds <f,f,f> (default 0.15,0.25,0.35,0.45,0.55,0.65)\n"
         "  --min-box-width <f|default=f,person=f> (default 0)\n"
         "  --min-box-height <f|default=f,person=f> (default 0)\n"
         "  --min-box-area <f|default=f,person=f> (default 0)\n"
         "  --class-map-file <json> (default built-in COCO 6-class map)\n"
         "  --degrade <preset[,preset...]> (dark|lowlight|ir|blur|noise|jpeg30|occlude|downscale)\n"
         "  --dump-detections <jsonl> (per-image raw detections for offline sweeps)\n"
         "  --json-out <file>\n";
}

std::vector<std::filesystem::path> collect_images(const std::filesystem::path& root) {
  std::vector<std::filesystem::path> images;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    const std::string ext = entry.path().extension().string();
    if (ext == ".jpg" || ext == ".jpeg" || ext == ".png") {
      images.push_back(entry.path());
    }
  }
  std::sort(images.begin(), images.end());
  return images;
}

std::vector<sentinel::vision::EvalBox> read_yolo_labels(const std::filesystem::path& path,
                                                        std::uint64_t& non_finite) {
  std::vector<sentinel::vision::EvalBox> boxes;
  std::ifstream input(path);
  if (!input) {
    return boxes;
  }
  std::string line;
  while (std::getline(input, line)) {
    if (line.empty()) {
      continue;
    }
    std::istringstream fields(line);
    int class_id = -1;
    double cx = 0.0;
    double cy = 0.0;
    double width = 0.0;
    double height = 0.0;
    if (!(fields >> class_id >> cx >> cy >> width >> height)) {
      continue;
    }
    if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(width) ||
        !std::isfinite(height) || width <= 0.0 || height <= 0.0) {
      ++non_finite;
      continue;
    }
    sentinel::vision::EvalBox box;
    box.class_id = class_id;
    box.score = 1.0F;
    box.x1 = static_cast<float>(std::clamp(cx - width * 0.5, 0.0, 1.0));
    box.y1 = static_cast<float>(std::clamp(cy - height * 0.5, 0.0, 1.0));
    box.x2 = static_cast<float>(std::clamp(cx + width * 0.5, 0.0, 1.0));
    box.y2 = static_cast<float>(std::clamp(cy + height * 0.5, 0.0, 1.0));
    if (box.x2 > box.x1 && box.y2 > box.y1) {
      boxes.push_back(box);
    }
  }
  return boxes;
}

double percentile(std::vector<double> values, double fraction) {
  if (values.empty()) {
    return 0.0;
  }
  std::sort(values.begin(), values.end());
  const double position = fraction * static_cast<double>(values.size() - 1);
  const std::size_t index = static_cast<std::size_t>(std::llround(position));
  return values[std::min(index, values.size() - 1)];
}

struct SizeFilterArg {
  float default_value = 0.0F;
  std::map<std::string, float> by_class;
};

SizeFilterArg parse_size_filter(const std::string& text) {
  SizeFilterArg result;
  if (text.find('=') == std::string::npos) {
    result.default_value = std::stof(text);
    return result;
  }
  std::istringstream list(text);
  std::string item;
  while (std::getline(list, item, ',')) {
    const std::size_t equals = item.find('=');
    if (equals == std::string::npos) {
      throw std::invalid_argument("expected class=value in size filter spec: " + item);
    }
    const std::string key = item.substr(0, equals);
    const float value = std::stof(item.substr(equals + 1));
    if (key == "default") {
      result.default_value = value;
    } else {
      result.by_class[key] = value;
    }
  }
  return result;
}

void apply_size_filter(const SizeFilterArg& arg, float& default_field,
                       std::map<std::string, float>& class_field) {
  default_field = arg.default_value;
  class_field = arg.by_class;
}

}  // namespace

int main(int argc, char** argv) {
  std::filesystem::path images_dir;
  std::filesystem::path labels_dir;
  std::filesystem::path model_path;
  std::filesystem::path class_map_file;
  std::filesystem::path json_out;
  std::filesystem::path dump_detections_path;
  std::string sha256;
  bool resize_stretch = true;
  int input_size = 640;
  int max_width = 0;
  float confidence_floor = 0.01F;
  float operating_threshold = 0.35F;
  SizeFilterArg min_box_width;
  SizeFilterArg min_box_height;
  SizeFilterArg min_box_area;
  std::vector<float> thresholds{0.15F, 0.25F, 0.35F, 0.45F, 0.55F, 0.65F};
  std::vector<sentinel::vision::ImageDegradation> degradations;
  std::vector<std::string> degradation_names;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value = [&]() -> std::string {
      if (i + 1 >= argc) {
        usage();
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "--images") {
      images_dir = value();
    } else if (arg == "--labels") {
      labels_dir = value();
    } else if (arg == "--model") {
      model_path = value();
    } else if (arg == "--sha256") {
      sha256 = value();
    } else if (arg == "--resize-mode") {
      const std::string mode = value();
      if (mode == "stretch") {
        resize_stretch = true;
      } else if (mode == "letterbox") {
        resize_stretch = false;
      } else {
        usage();
        return 2;
      }
    } else if (arg == "--input-size") {
      input_size = std::stoi(value());
    } else if (arg == "--max-width") {
      max_width = std::stoi(value());
    } else if (arg == "--confidence-floor") {
      confidence_floor = std::stof(value());
    } else if (arg == "--operating-threshold") {
      operating_threshold = std::stof(value());
    } else if (arg == "--thresholds") {
      thresholds.clear();
      std::istringstream list(value());
      std::string item;
      while (std::getline(list, item, ',')) {
        if (!item.empty()) {
          thresholds.push_back(std::stof(item));
        }
      }
    } else if (arg == "--min-box-width") {
      min_box_width = parse_size_filter(value());
    } else if (arg == "--min-box-height") {
      min_box_height = parse_size_filter(value());
    } else if (arg == "--min-box-area") {
      min_box_area = parse_size_filter(value());
    } else if (arg == "--degrade") {
      std::istringstream list(value());
      std::string item;
      while (std::getline(list, item, ',')) {
        if (item.empty()) {
          continue;
        }
        const auto preset = sentinel::vision::parse_degradation_preset(item);
        if (!preset.has_value()) {
          std::cerr << "unknown degradation preset '" << item << "' (available: "
                    << sentinel::vision::degradation_preset_list() << ")\n";
          return 2;
        }
        degradations.push_back(*preset);
        degradation_names.push_back(item);
      }
    } else if (arg == "--class-map-file") {
      class_map_file = value();
    } else if (arg == "--dump-detections") {
      dump_detections_path = value();
    } else if (arg == "--json-out") {
      json_out = value();
    } else {
      usage();
      return 2;
    }
  }
  if (images_dir.empty() || labels_dir.empty() || model_path.empty() || sha256.empty()) {
    usage();
    return 2;
  }
  try {
    const std::map<int, std::string> class_map =
        class_map_file.empty() ? default_class_map() : load_class_map(class_map_file);
    sentinel::vision::ModelSpec spec;
    spec.model_id = "perception_eval";
    spec.family = sentinel::vision::ModelFamily::dfine;
    spec.model_path = model_path;
    spec.expected_sha256 = sha256;
    spec.input_size = {input_size, input_size};
    spec.color_order = sentinel::vision::ColorOrder::rgb;
    spec.normalization = sentinel::vision::Normalization::scale_0_1;
    spec.layout = sentinel::vision::TensorLayout::nchw;
    spec.resize_mode = resize_stretch ? sentinel::vision::ResizeMode::stretch
                                      : sentinel::vision::ResizeMode::letterbox;
    spec.adapter_settings.class_map = class_map;
    spec.adapter_settings.confidence_default = confidence_floor;
    for (const auto& [class_id, name] : class_map) {
      (void)class_id;
      spec.adapter_settings.confidence_by_class[name] = confidence_floor;
    }
    apply_size_filter(min_box_width, spec.adapter_settings.min_box_width_default,
                      spec.adapter_settings.min_box_width_by_class);
    apply_size_filter(min_box_height, spec.adapter_settings.min_box_height_default,
                      spec.adapter_settings.min_box_height_by_class);
    apply_size_filter(min_box_area, spec.adapter_settings.min_box_area_default,
                      spec.adapter_settings.min_box_area_by_class);
    sentinel::vision::DetectorModelOptions model_options;
    model_options.intra_op_threads = 2;
    model_options.inter_op_threads = 1;
    model_options.warmup_runs = 1;
    const auto loaded = sentinel::vision::DetectorModel::load(spec, model_options);
    if (!loaded) {
      std::cerr << "model load failed: " << loaded.error().describe() << "\n";
      return 1;
    }
    sentinel::vision::OnnxRuntimeBackend backend(loaded.value());

    const std::vector<std::filesystem::path> image_paths = collect_images(images_dir);
    if (image_paths.empty()) {
      std::cerr << "no images found under " << images_dir << "\n";
      return 2;
    }
    std::vector<sentinel::vision::ImageDetections> detections;
    std::vector<sentinel::vision::ImageGroundTruth> ground_truths;
    std::vector<double> latencies_ms;
    detections.reserve(image_paths.size());
    ground_truths.reserve(image_paths.size());
    std::ofstream dump_file;
    if (!dump_detections_path.empty()) {
      dump_file.open(dump_detections_path);
      if (!dump_file) {
        std::cerr << "cannot open detection dump file: " << dump_detections_path << "\n";
        return 2;
      }
    }
    std::uint64_t non_finite_labels = 0;
    std::uint64_t unreadable_images = 0;
    std::uint64_t non_finite_detections = 0;
    for (const std::filesystem::path& image_path : image_paths) {
      cv::Mat bgr = cv::imread(image_path.string(), cv::IMREAD_COLOR);
      if (bgr.empty()) {
        ++unreadable_images;
        continue;
      }
      const int source_width = bgr.cols;
      const int source_height = bgr.rows;
      if (max_width > 0 && bgr.cols > max_width) {
        const double scale = static_cast<double>(max_width) / static_cast<double>(bgr.cols);
        const int height = std::max(
            1, static_cast<int>(std::lround(static_cast<double>(bgr.rows) * scale)));
        cv::Mat resized;
        cv::resize(bgr, resized, cv::Size(max_width, height), 0.0, 0.0, cv::INTER_AREA);
        bgr = std::move(resized);
      }
      for (const sentinel::vision::ImageDegradation& degradation : degradations) {
        bgr = sentinel::vision::apply_degradation(bgr, degradation);
      }
      sentinel::vision::ImageDetections image_detections;
      const auto started = std::chrono::steady_clock::now();
      const std::vector<sentinel::vision::Detection> detected = backend.detect(bgr);
      const auto finished = std::chrono::steady_clock::now();
      latencies_ms.push_back(
          std::chrono::duration<double, std::milli>(finished - started).count());
      for (const sentinel::vision::Detection& detection : detected) {
        if (!std::isfinite(detection.x1) || !std::isfinite(detection.y1) ||
            !std::isfinite(detection.x2) || !std::isfinite(detection.y2) ||
            !std::isfinite(detection.score)) {
          ++non_finite_detections;
          continue;
        }
        sentinel::vision::EvalBox box;
        box.class_id = detection.class_id;
        box.score = detection.score;
        box.x1 = detection.x1;
        box.y1 = detection.y1;
        box.x2 = detection.x2;
        box.y2 = detection.y2;
        image_detections.boxes.push_back(box);
      }
      if (dump_file) {
        ordered_json row;
        row["image"] = image_path.filename().string();
        ordered_json boxes = ordered_json::array();
        for (const sentinel::vision::EvalBox& box : image_detections.boxes) {
          boxes.push_back({{"class_id", box.class_id},
                           {"score", box.score},
                           {"x1", box.x1},
                           {"y1", box.y1},
                           {"x2", box.x2},
                           {"y2", box.y2}});
        }
        row["detections"] = std::move(boxes);
        dump_file << row.dump() << "\n";
      }
      detections.push_back(std::move(image_detections));
      sentinel::vision::ImageGroundTruth image_gt;
      image_gt.boxes = read_yolo_labels(labels_dir / (image_path.stem().string() + ".txt"),
                                        non_finite_labels);
      image_gt.image_width = source_width;
      image_gt.image_height = source_height;
      ground_truths.push_back(std::move(image_gt));
    }
    sentinel::vision::DetectionEvaluationOptions eval_options;
    eval_options.class_map = class_map;
    eval_options.operating_confidence = operating_threshold;
    if (!thresholds.empty()) {
      eval_options.operating_thresholds = thresholds;
    }
    const sentinel::vision::DetectionEvaluation evaluation =
        sentinel::vision::evaluate_detections(detections, ground_truths, eval_options);

    ordered_json out;
    out["model"] = model_path.string();
    out["sha256"] = sha256;
    out["resize_mode"] = resize_stretch ? "stretch" : "letterbox";
    out["input_size"] = input_size;
    out["max_width"] = max_width;
    out["confidence_floor"] = confidence_floor;
    out["degradations"] = degradation_names;
    out["min_box_width_default"] = min_box_width.default_value;
    out["min_box_width_by_class"] = min_box_width.by_class;
    out["min_box_height_default"] = min_box_height.default_value;
    out["min_box_height_by_class"] = min_box_height.by_class;
    out["min_box_area_default"] = min_box_area.default_value;
    out["min_box_area_by_class"] = min_box_area.by_class;
    out["images"] = evaluation.images;
    out["unreadable_images"] = unreadable_images;
    out["ground_truths"] = evaluation.ground_truths;
    out["detections"] = evaluation.detections;
    out["non_finite_labels"] = non_finite_labels;
    out["non_finite_detections"] = non_finite_detections;
    out["ap50"] = evaluation.ap50;
    out["ap50_95"] = evaluation.ap50_95;
    out["false_boxes_per_image"] = evaluation.false_boxes_per_image;
    out["images_without_ground_truth"] = evaluation.images_without_ground_truth;
    out["false_positives_on_empty_images"] =
        evaluation.false_positives_on_empty_images;
    out["operating"] = {{"threshold", evaluation.operating.threshold},
                        {"tp", evaluation.operating.tp},
                        {"fp", evaluation.operating.fp},
                        {"fn", evaluation.operating.fn},
                        {"precision", evaluation.operating.precision},
                        {"recall", evaluation.operating.recall},
                        {"f1", evaluation.operating.f1}};
    ordered_json points = ordered_json::array();
    for (const auto& point : evaluation.operating_points) {
      points.push_back({{"threshold", point.threshold},
                        {"tp", point.tp},
                        {"fp", point.fp},
                        {"fn", point.fn},
                        {"precision", point.precision},
                        {"recall", point.recall},
                        {"f1", point.f1}});
    }
    out["operating_points"] = std::move(points);
    ordered_json per_class = ordered_json::object();
    for (const auto& [class_id, metrics] : evaluation.per_class) {
      ordered_json class_points = ordered_json::array();
      for (const auto& point : metrics.operating_points) {
        class_points.push_back({{"threshold", point.threshold},
                                {"tp", point.tp},
                                {"fp", point.fp},
                                {"fn", point.fn},
                                {"precision", point.precision},
                                {"recall", point.recall},
                                {"f1", point.f1}});
      }
      per_class[std::to_string(class_id)] = {
          {"class_name", metrics.class_name},
          {"ground_truths", metrics.ground_truths},
          {"detections", metrics.detections},
          {"ap50", metrics.ap50},
          {"ap50_95", metrics.ap50_95},
          {"tp", metrics.tp},
          {"fp", metrics.fp},
          {"fn", metrics.fn},
          {"precision", metrics.precision},
          {"recall", metrics.recall},
          {"f1", metrics.f1},
          {"operating_points", std::move(class_points)}};
    }
    out["per_class"] = std::move(per_class);
    ordered_json subsets = ordered_json::array();
    for (const auto& subset : evaluation.subsets) {
      subsets.push_back({{"name", subset.name},
                         {"ground_truths", subset.ground_truths},
                         {"tp", subset.tp},
                         {"fn", subset.fn},
                         {"recall", subset.recall}});
    }
    out["subsets"] = std::move(subsets);
    out["latency_ms"] = {{"mean",
                          latencies_ms.empty()
                              ? 0.0
                              : std::accumulate(latencies_ms.begin(), latencies_ms.end(), 0.0) /
                                    static_cast<double>(latencies_ms.size())},
                         {"p50", percentile(latencies_ms, 0.50)},
                         {"p95", percentile(latencies_ms, 0.95)},
                         {"max", latencies_ms.empty()
                                     ? 0.0
                                     : *std::max_element(latencies_ms.begin(),
                                                         latencies_ms.end())}};
    out["model_load_ms"] = loaded.value()->load_ms();
    const std::string dumped = out.dump(2);
    std::cout << dumped << "\n";
    if (!json_out.empty()) {
      std::ofstream file(json_out);
      file << dumped << "\n";
    }
  } catch (const std::exception& error) {
    std::cerr << "perception eval failed: " << error.what() << "\n";
    return 1;
  }
  return 0;
}
