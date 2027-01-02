#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace sentinel::vision {

// Normalized detection/ground-truth box used by the perception evaluator.
struct EvalBox {
  int class_id = -1;
  float score = 1.0F;
  float x1 = 0.0F;
  float y1 = 0.0F;
  float x2 = 0.0F;
  float y2 = 0.0F;
};

struct ImageGroundTruth {
  std::vector<EvalBox> boxes;
  // Optional source image dimensions. When both are positive, pixel-area
  // subsets (small/medium/large, COCO 32^2 / 96^2 thresholds) are computed.
  int image_width = 0;
  int image_height = 0;
};

struct ImageDetections {
  std::vector<EvalBox> boxes;
};

struct OperatingPoint {
  float threshold = 0.35F;
  std::size_t tp = 0;
  std::size_t fp = 0;
  std::size_t fn = 0;
  double precision = 0.0;
  double recall = 0.0;
  double f1 = 0.0;
};

struct PerClassMetrics {
  std::string class_name;
  std::size_t ground_truths = 0;
  std::size_t detections = 0;
  double ap50 = 0.0;
  double ap50_95 = 0.0;
  std::size_t tp = 0;
  std::size_t fp = 0;
  std::size_t fn = 0;
  double precision = 0.0;
  double recall = 0.0;
  double f1 = 0.0;
  // Per-class operating points for confidence-threshold calibration.
  std::vector<OperatingPoint> operating_points;
};

struct SubsetMetrics {
  std::string name;
  std::size_t ground_truths = 0;
  std::size_t tp = 0;
  std::size_t fn = 0;
  double recall = 0.0;
};

struct DetectionEvaluationOptions {
  std::map<int, std::string> class_map;
  // Operating point used for the top-level precision/recall/F1 and per-class
  // tp/fp/fn counts (default matches the shipped person threshold).
  float operating_confidence = 0.35F;
  // Additional precision/recall/F1 points reported for threshold tuning.
  std::vector<float> operating_thresholds{0.25F, 0.35F, 0.45F, 0.50F};
};

struct DetectionEvaluation {
  std::size_t images = 0;
  std::size_t ground_truths = 0;
  std::size_t detections = 0;
  // Macro averages over classes present in the ground truth.
  double ap50 = 0.0;
  double ap50_95 = 0.0;
  OperatingPoint operating;
  std::vector<OperatingPoint> operating_points;
  std::map<int, PerClassMetrics> per_class;
  // Operating-point diagnostics (IoU >= 0.50, same class).
  double false_boxes_per_image = 0.0;
  std::size_t images_without_ground_truth = 0;
  std::size_t false_positives_on_empty_images = 0;
  // Recall views at the operating point: small/medium/large pixel-area boxes
  // (COCO 32^2 / 96^2 thresholds; requires image dimensions), boxes touching
  // the image border (within 1% of frame extent), and boxes overlapping another
  // same-class ground truth with IoU >= 0.10.
  std::vector<SubsetMetrics> subsets;
};

// Intersection-over-union of two normalized boxes; 0 for degenerate/empty or
// non-finite boxes.
double eval_box_iou(const EvalBox& a, const EvalBox& b);

// Standard object-detection evaluation:
//  - boxes whose class_id is not present in options.class_map are ignored
//    (both predictions and ground truth, like COCOeval's non-evaluated classes);
//  - AP@0.5 and AP@0.5:0.95 use 101-point recall interpolation with greedy
//    highest-score matching per image/class at each IoU threshold (0.50 step
//    0.05 through 0.95);
//  - operating-point metrics use IoU >= 0.50 at each confidence threshold.
DetectionEvaluation evaluate_detections(
    const std::vector<ImageDetections>& detections,
    const std::vector<ImageGroundTruth>& ground_truths,
    const DetectionEvaluationOptions& options = {});

}  // namespace sentinel::vision
