// sentinel-sequence-eval: manual tracking/event evaluation harness for
// labeled sequences (JSONL). Not shipped and not run in CI; the metrics math
// is covered by vision_sequence_metrics_test.
//
// Tracking JSONL row:
//   {"timestamp_ms":0,
//    "ground_truth":[{"id":1,"class_id":0,"x1":0.1,"y1":0.2,"x2":0.3,"y2":0.7}],
//    "predictions":[{"id":10,"class_id":0,"x1":0.1,"y1":0.2,"x2":0.3,"y2":0.7}]}
//
// Event JSONL row (predictions and ground truth files use the same schema):
//   {"id":"evt_1","rule_id":"r1","zone_id":"bay","started_ms":1000,
//    "ended_ms":5000,"track_ids":[10]}

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "vision/sequence_metrics.hpp"

namespace {

using nlohmann::ordered_json;

void usage() {
  std::cerr
      << "usage: sentinel-sequence-eval [--tracking <jsonl>] [options]\n"
         "       sentinel-sequence-eval --events-pred <jsonl> --events-gt <jsonl>\n"
         "  --iou-threshold <f> (default 0.5)\n"
         "  --temporal-iou-threshold <f> (default 0.5)\n"
         "  --json-out <file>\n";
}

template <typename T>
T require_field(const nlohmann::json& row, const char* key, const std::string& context) {
  const auto it = row.find(key);
  if (it == row.end() || it->is_null()) {
    throw std::runtime_error(context + ": missing field '" + key + "'");
  }
  try {
    return it->get<T>();
  } catch (const std::exception&) {
    throw std::runtime_error(context + ": invalid type for field '" + key + "'");
  }
}

sentinel::vision::TrackObservation parse_observation(const nlohmann::json& row,
                                                     const std::string& context) {
  if (!row.is_object()) {
    throw std::runtime_error(context + ": observation must be an object");
  }
  sentinel::vision::TrackObservation out;
  out.id = require_field<std::uint64_t>(row, "id", context);
  out.class_id = require_field<int>(row, "class_id", context);
  out.box.class_id = out.class_id;
  out.box.x1 = require_field<float>(row, "x1", context);
  out.box.y1 = require_field<float>(row, "y1", context);
  out.box.x2 = require_field<float>(row, "x2", context);
  out.box.y2 = require_field<float>(row, "y2", context);
  return out;
}

std::vector<sentinel::vision::TrackingFrame> load_tracking(const std::string& path) {
  std::ifstream input(path);
  if (!input) {
    throw std::runtime_error("cannot open tracking file: " + path);
  }
  std::vector<sentinel::vision::TrackingFrame> frames;
  std::string line;
  std::size_t line_number = 0;
  while (std::getline(input, line)) {
    ++line_number;
    if (line.find_first_not_of(" \t\r\n") == std::string::npos) {
      continue;
    }
    const std::string context = path + ":" + std::to_string(line_number);
    nlohmann::json row;
    try {
      row = nlohmann::json::parse(line);
    } catch (const std::exception& error) {
      throw std::runtime_error(context + ": invalid JSON: " + error.what());
    }
    if (!row.is_object()) {
      throw std::runtime_error(context + ": row must be an object");
    }
    sentinel::vision::TrackingFrame frame;
    frame.timestamp_ms = require_field<std::int64_t>(row, "timestamp_ms", context);
    if (row.contains("ground_truth")) {
      if (!row.at("ground_truth").is_array()) {
        throw std::runtime_error(context + ": ground_truth must be an array");
      }
      for (const auto& item : row.at("ground_truth")) {
        frame.ground_truth.push_back(parse_observation(item, context + " ground_truth"));
      }
    }
    if (row.contains("predictions")) {
      if (!row.at("predictions").is_array()) {
        throw std::runtime_error(context + ": predictions must be an array");
      }
      for (const auto& item : row.at("predictions")) {
        frame.predictions.push_back(parse_observation(item, context + " predictions"));
      }
    }
    frames.push_back(std::move(frame));
  }
  return frames;
}

std::vector<sentinel::vision::EventObservation> load_events(const std::string& path) {
  std::ifstream input(path);
  if (!input) {
    throw std::runtime_error("cannot open events file: " + path);
  }
  std::vector<sentinel::vision::EventObservation> events;
  std::string line;
  std::size_t line_number = 0;
  while (std::getline(input, line)) {
    ++line_number;
    if (line.find_first_not_of(" \t\r\n") == std::string::npos) {
      continue;
    }
    const std::string context = path + ":" + std::to_string(line_number);
    nlohmann::json row;
    try {
      row = nlohmann::json::parse(line);
    } catch (const std::exception& error) {
      throw std::runtime_error(context + ": invalid JSON: " + error.what());
    }
    if (!row.is_object()) {
      throw std::runtime_error(context + ": row must be an object");
    }
    sentinel::vision::EventObservation event;
    event.id = row.value("id", std::string{});
    event.rule_id = require_field<std::string>(row, "rule_id", context);
    event.zone_id = row.value("zone_id", std::string{});
    event.started_ms = require_field<std::int64_t>(row, "started_ms", context);
    event.ended_ms = require_field<std::int64_t>(row, "ended_ms", context);
    if (row.contains("track_ids") && row.at("track_ids").is_array()) {
      for (const auto& id : row.at("track_ids")) {
        if (id.is_number_unsigned() || id.is_number_integer()) {
          event.track_ids.push_back(id.get<std::uint64_t>());
        }
      }
    }
    events.push_back(std::move(event));
  }
  return events;
}

ordered_json tracking_json(const sentinel::vision::TrackingMetrics& metrics) {
  return ordered_json{{"frames", metrics.frames},
                      {"ground_truth_objects", metrics.ground_truth_objects},
                      {"predicted_objects", metrics.predicted_objects},
                      {"tp", metrics.tp},
                      {"fp", metrics.fp},
                      {"fn", metrics.fn},
                      {"id_switches", metrics.id_switches},
                      {"fragmentations", metrics.fragmentations},
                      {"ground_truth_tracks", metrics.ground_truth_tracks},
                      {"predicted_tracks", metrics.predicted_tracks},
                      {"matched_ground_truth_tracks", metrics.matched_ground_truth_tracks},
                      {"false_tracks", metrics.false_tracks},
                      {"mota", metrics.mota},
                      {"motp", metrics.motp},
                      {"precision", metrics.precision},
                      {"recall", metrics.recall},
                      {"idf1", metrics.idf1},
                      {"mean_confirmation_delay_ms", metrics.mean_confirmation_delay_ms},
                      {"max_confirmation_delay_ms", metrics.max_confirmation_delay_ms}};
}

ordered_json events_json(const sentinel::vision::EventMetrics& metrics) {
  return ordered_json{{"ground_truth_events", metrics.ground_truth_events},
                      {"predicted_events", metrics.predicted_events},
                      {"tp", metrics.tp},
                      {"fp", metrics.fp},
                      {"fn", metrics.fn},
                      {"duplicate_predictions", metrics.duplicate_predictions},
                      {"precision", metrics.precision},
                      {"recall", metrics.recall},
                      {"f1", metrics.f1},
                      {"mean_start_error_ms", metrics.mean_start_error_ms},
                      {"mean_duration_error_ms", metrics.mean_duration_error_ms}};
}

}  // namespace

int main(int argc, char** argv) {
  std::string tracking_path;
  std::string events_pred_path;
  std::string events_gt_path;
  std::string json_out;
  double iou_threshold = 0.5;
  double temporal_iou_threshold = 0.5;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value = [&]() -> std::string {
      if (i + 1 >= argc) {
        usage();
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "--tracking") {
      tracking_path = value();
    } else if (arg == "--events-pred") {
      events_pred_path = value();
    } else if (arg == "--events-gt") {
      events_gt_path = value();
    } else if (arg == "--iou-threshold") {
      iou_threshold = std::stod(value());
    } else if (arg == "--temporal-iou-threshold") {
      temporal_iou_threshold = std::stod(value());
    } else if (arg == "--json-out") {
      json_out = value();
    } else {
      usage();
      return 2;
    }
  }
  if (tracking_path.empty() && events_pred_path.empty() && events_gt_path.empty()) {
    usage();
    return 2;
  }
  if (events_pred_path.empty() != events_gt_path.empty()) {
    std::cerr << "--events-pred and --events-gt must be provided together\\n";
    return 2;
  }
  try {
    ordered_json out = ordered_json::object();
    if (!tracking_path.empty()) {
      sentinel::vision::TrackingEvaluationOptions options;
      options.iou_threshold = iou_threshold;
      out["tracking"] =
          tracking_json(sentinel::vision::evaluate_tracking(load_tracking(tracking_path),
                                                            options));
    }
    if (!events_pred_path.empty()) {
      sentinel::vision::EventEvaluationOptions options;
      options.temporal_iou_threshold = temporal_iou_threshold;
      out["events"] = events_json(sentinel::vision::evaluate_events(
          load_events(events_pred_path), load_events(events_gt_path), options));
    }
    const std::string dumped = out.dump(2);
    std::cout << dumped << "\\n";
    if (!json_out.empty()) {
      std::ofstream file(json_out);
      if (!file) {
        std::cerr << "cannot write " << json_out << "\\n";
        return 1;
      }
      file << dumped << "\\n";
    }
  } catch (const std::exception& error) {
    std::cerr << "sequence eval failed: " << error.what() << "\\n";
    return 1;
  }
  return 0;
}
