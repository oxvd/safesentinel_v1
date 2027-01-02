#include "vision/perception_metrics.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace sentinel::vision {
namespace {

bool finite_box(const EvalBox& box) {
  return std::isfinite(box.x1) && std::isfinite(box.y1) && std::isfinite(box.x2) &&
         std::isfinite(box.y2) && std::isfinite(box.score) && box.x2 > box.x1 &&
         box.y2 > box.y1;
}

struct DetectionRef {
  std::size_t image = 0;
  std::size_t box = 0;
  float score = 0.0F;
};

struct ClassData {
  int class_id = -1;
  std::string name;
  std::size_t gt_count = 0;
  std::vector<std::vector<std::size_t>> gt_per_image;
  std::vector<DetectionRef> detections;
};

struct ClassCounts {
  std::size_t tp = 0;
  std::size_t fp = 0;
  std::size_t fn = 0;
};

struct ClassMatch {
  ClassCounts counts;
  // matched_gt[image][gt_box_index] is 1 when that ground-truth box was
  // matched by a true-positive detection in this class.
  std::vector<std::vector<std::uint8_t>> matched_gt;
  std::vector<std::size_t> false_positives_per_image;
};

ClassCounts match_counts_at_threshold(const ClassData& cls,
                                      const std::vector<ImageDetections>& detections,
                                      const std::vector<ImageGroundTruth>& ground_truths,
                                      float confidence_threshold, double iou_threshold) {
  ClassCounts counts;
  std::vector<std::vector<std::uint8_t>> matched(ground_truths.size());
  for (std::size_t image = 0; image < ground_truths.size(); ++image) {
    matched[image].assign(ground_truths[image].boxes.size(), 0);
  }
  for (const DetectionRef& ref : cls.detections) {
    if (ref.score < confidence_threshold) {
      break;  // sorted descending
    }
    const EvalBox& det_box = detections[ref.image].boxes[ref.box];
    double best_iou = -1.0;
    std::size_t best_gt = 0;
    bool found = false;
    for (const std::size_t gt_index : cls.gt_per_image[ref.image]) {
      if (matched[ref.image][gt_index] != 0) {
        continue;
      }
      const double iou = eval_box_iou(det_box, ground_truths[ref.image].boxes[gt_index]);
      if (iou > best_iou) {
        best_iou = iou;
        best_gt = gt_index;
        found = true;
      }
    }
    if (found && best_iou >= iou_threshold) {
      matched[ref.image][best_gt] = 1;
      ++counts.tp;
    } else {
      ++counts.fp;
    }
  }
  counts.fn = cls.gt_count > counts.tp ? cls.gt_count - counts.tp : 0;
  return counts;
}

ClassMatch match_at_threshold(const ClassData& cls,
                              const std::vector<ImageDetections>& detections,
                              const std::vector<ImageGroundTruth>& ground_truths,
                              float confidence_threshold, double iou_threshold) {
  ClassMatch result;
  result.matched_gt.resize(ground_truths.size());
  result.false_positives_per_image.assign(ground_truths.size(), 0);
  for (std::size_t image = 0; image < ground_truths.size(); ++image) {
    result.matched_gt[image].assign(ground_truths[image].boxes.size(), 0);
  }
  for (const DetectionRef& ref : cls.detections) {
    if (ref.score < confidence_threshold) {
      break;  // sorted descending
    }
    const EvalBox& det_box = detections[ref.image].boxes[ref.box];
    double best_iou = -1.0;
    std::size_t best_gt = 0;
    bool found = false;
    for (const std::size_t gt_index : cls.gt_per_image[ref.image]) {
      if (result.matched_gt[ref.image][gt_index] != 0) {
        continue;
      }
      const double iou = eval_box_iou(det_box, ground_truths[ref.image].boxes[gt_index]);
      if (iou > best_iou) {
        best_iou = iou;
        best_gt = gt_index;
        found = true;
      }
    }
    if (found && best_iou >= iou_threshold) {
      result.matched_gt[ref.image][best_gt] = 1;
      ++result.counts.tp;
    } else {
      ++result.counts.fp;
      ++result.false_positives_per_image[ref.image];
    }
  }
  result.counts.fn = cls.gt_count > result.counts.tp ? cls.gt_count - result.counts.tp : 0;
  return result;
}

double average_precision_at(const ClassData& cls,
                            const std::vector<ImageDetections>& detections,
                            const std::vector<ImageGroundTruth>& ground_truths,
                            double iou_threshold) {
  if (cls.gt_count == 0) {
    return 0.0;
  }
  std::vector<std::vector<std::uint8_t>> matched(ground_truths.size());
  for (std::size_t image = 0; image < ground_truths.size(); ++image) {
    matched[image].assign(ground_truths[image].boxes.size(), 0);
  }
  std::size_t tp = 0;
  std::size_t fp = 0;
  std::vector<double> precision;
  std::vector<double> recall;
  precision.reserve(cls.detections.size());
  recall.reserve(cls.detections.size());
  for (const DetectionRef& ref : cls.detections) {
    const EvalBox& det_box = detections[ref.image].boxes[ref.box];
    double best_iou = -1.0;
    std::size_t best_gt = 0;
    bool found = false;
    for (const std::size_t gt_index : cls.gt_per_image[ref.image]) {
      if (matched[ref.image][gt_index] != 0) {
        continue;
      }
      const double iou = eval_box_iou(det_box, ground_truths[ref.image].boxes[gt_index]);
      if (iou > best_iou) {
        best_iou = iou;
        best_gt = gt_index;
        found = true;
      }
    }
    if (found && best_iou >= iou_threshold) {
      matched[ref.image][best_gt] = 1;
      ++tp;
    } else {
      ++fp;
    }
    precision.push_back(static_cast<double>(tp) / static_cast<double>(tp + fp));
    recall.push_back(static_cast<double>(tp) / static_cast<double>(cls.gt_count));
  }
  // 101-point COCO-style interpolated AP.
  double ap = 0.0;
  for (int step = 0; step <= 100; ++step) {
    const double target_recall = static_cast<double>(step) / 100.0;
    double best_precision = 0.0;
    for (std::size_t i = 0; i < recall.size(); ++i) {
      if (recall[i] >= target_recall) {
        best_precision = std::max(best_precision, precision[i]);
      }
    }
    ap += best_precision;
  }
  return ap / 101.0;
}

OperatingPoint make_operating_point(float threshold, std::size_t tp, std::size_t fp,
                                    std::size_t fn) {
  OperatingPoint point;
  point.threshold = threshold;
  point.tp = tp;
  point.fp = fp;
  point.fn = fn;
  const double denom = static_cast<double>(tp + fp);
  point.precision = denom > 0.0 ? static_cast<double>(tp) / denom : 0.0;
  const std::size_t total = tp + fn;
  point.recall =
      total > 0 ? static_cast<double>(tp) / static_cast<double>(total) : 0.0;
  point.f1 = (point.precision + point.recall) > 0.0
                 ? 2.0 * point.precision * point.recall / (point.precision + point.recall)
                 : 0.0;
  return point;
}

bool is_edge_box(const EvalBox& box) {
  constexpr float kBorderTolerance = 0.01F;
  return box.x1 <= kBorderTolerance || box.y1 <= kBorderTolerance ||
         box.x2 >= 1.0F - kBorderTolerance || box.y2 >= 1.0F - kBorderTolerance;
}

bool overlaps_same_class(const std::vector<EvalBox>& boxes, std::size_t index) {
  constexpr double kOverlapIou = 0.10;
  const EvalBox& box = boxes[index];
  for (std::size_t other = 0; other < boxes.size(); ++other) {
    if (other == index || boxes[other].class_id != box.class_id ||
        !finite_box(boxes[other])) {
      continue;
    }
    if (eval_box_iou(box, boxes[other]) >= kOverlapIou) {
      return true;
    }
  }
  return false;
}

}  // namespace

double eval_box_iou(const EvalBox& a, const EvalBox& b) {
  if (!finite_box(a) || !finite_box(b)) {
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
  const double area_a =
      static_cast<double>(a.x2 - a.x1) * static_cast<double>(a.y2 - a.y1);
  const double area_b =
      static_cast<double>(b.x2 - b.x1) * static_cast<double>(b.y2 - b.y1);
  const double union_area = area_a + area_b - intersection;
  return union_area > 0.0 ? intersection / union_area : 0.0;
}

DetectionEvaluation evaluate_detections(
    const std::vector<ImageDetections>& detections,
    const std::vector<ImageGroundTruth>& ground_truths,
    const DetectionEvaluationOptions& options) {
  DetectionEvaluation result;
  if (detections.size() != ground_truths.size()) {
    return result;
  }
  result.images = detections.size();

  std::set<int> class_ids;
  for (const auto& [class_id, name] : options.class_map) {
    (void)name;
    class_ids.insert(class_id);
  }
  const bool filter_classes = !options.class_map.empty();
  if (!filter_classes) {
    for (const ImageGroundTruth& image : ground_truths) {
      for (const EvalBox& box : image.boxes) {
        if (finite_box(box)) {
          class_ids.insert(box.class_id);
        }
      }
    }
    for (const ImageDetections& image : detections) {
      for (const EvalBox& box : image.boxes) {
        if (finite_box(box)) {
          class_ids.insert(box.class_id);
        }
      }
    }
  }

  std::map<int, ClassData> classes;
  for (const int class_id : class_ids) {
    ClassData cls;
    cls.class_id = class_id;
    const auto name_it = options.class_map.find(class_id);
    cls.name = name_it != options.class_map.end() ? name_it->second : std::to_string(class_id);
    cls.gt_per_image.resize(ground_truths.size());
    classes.emplace(class_id, std::move(cls));
  }
  std::vector<std::size_t> supported_gt_per_image(ground_truths.size(), 0);
  for (std::size_t image = 0; image < ground_truths.size(); ++image) {
    for (std::size_t i = 0; i < ground_truths[image].boxes.size(); ++i) {
      const EvalBox& box = ground_truths[image].boxes[i];
      if (!finite_box(box) || (filter_classes && class_ids.count(box.class_id) == 0)) {
        continue;
      }
      classes.at(box.class_id).gt_per_image[image].push_back(i);
      classes.at(box.class_id).gt_count++;
      ++result.ground_truths;
      ++supported_gt_per_image[image];
    }
    for (std::size_t i = 0; i < detections[image].boxes.size(); ++i) {
      const EvalBox& box = detections[image].boxes[i];
      if (!finite_box(box) || (filter_classes && class_ids.count(box.class_id) == 0)) {
        continue;
      }
      classes.at(box.class_id).detections.push_back(
          DetectionRef{image, i, box.score});
      ++result.detections;
    }
  }
  for (auto& [class_id, cls] : classes) {
    (void)class_id;
    std::stable_sort(cls.detections.begin(), cls.detections.end(),
                     [](const DetectionRef& a, const DetectionRef& b) {
                       return a.score > b.score;
                     });
  }

  std::vector<float> thresholds = options.operating_thresholds;
  if (std::find(thresholds.begin(), thresholds.end(), options.operating_confidence) ==
      thresholds.end()) {
    thresholds.push_back(options.operating_confidence);
  }
  std::sort(thresholds.begin(), thresholds.end());
  thresholds.erase(std::unique(thresholds.begin(), thresholds.end()), thresholds.end());

  constexpr std::array<double, 10> kIouThresholds{
      0.50, 0.55, 0.60, 0.65, 0.70, 0.75, 0.80, 0.85, 0.90, 0.95};
  std::size_t ap_classes = 0;
  double ap50_sum = 0.0;
  double ap_sum = 0.0;

  std::vector<std::size_t> false_positives_per_image(ground_truths.size(), 0);
  struct SubsetTotals {
    std::size_t gt = 0;
    std::size_t tp = 0;
  };
  // Order matches the public subset list: small, medium, large, edge, overlapping.
  std::array<SubsetTotals, 5> subsets{};

  for (auto& [class_id, cls] : classes) {
    (void)class_id;
    const double ap50 = average_precision_at(cls, detections, ground_truths, 0.50);
    double ap_sum_class = 0.0;
    for (const double threshold : kIouThresholds) {
      ap_sum_class += average_precision_at(cls, detections, ground_truths, threshold);
    }
    const double ap50_95 = ap_sum_class / static_cast<double>(kIouThresholds.size());
    const ClassMatch operating =
        match_at_threshold(cls, detections, ground_truths, options.operating_confidence, 0.50);
    for (std::size_t image = 0; image < false_positives_per_image.size(); ++image) {
      false_positives_per_image[image] += operating.false_positives_per_image[image];
    }

    // Subset recall at the operating point.
    for (std::size_t image = 0; image < ground_truths.size(); ++image) {
      const ImageGroundTruth& gt = ground_truths[image];
      const bool have_dims = gt.image_width > 0 && gt.image_height > 0;
      for (const std::size_t gt_index : cls.gt_per_image[image]) {
        const EvalBox& box = gt.boxes[gt_index];
        const bool matched = operating.matched_gt[image][gt_index] != 0;
        const auto record = [&](std::size_t subset) {
          ++subsets[subset].gt;
          if (matched) {
            ++subsets[subset].tp;
          }
        };
        if (have_dims) {
          const double width_px =
              static_cast<double>(box.x2 - box.x1) * static_cast<double>(gt.image_width);
          const double height_px =
              static_cast<double>(box.y2 - box.y1) * static_cast<double>(gt.image_height);
          const double area_px = width_px * height_px;
          if (area_px < 32.0 * 32.0) {
            record(0);
          } else if (area_px < 96.0 * 96.0) {
            record(1);
          } else {
            record(2);
          }
        }
        if (is_edge_box(box)) {
          record(3);
        }
        if (overlaps_same_class(gt.boxes, gt_index)) {
          record(4);
        }
      }
    }

    PerClassMetrics metrics;
    metrics.class_name = cls.name;
    metrics.ground_truths = cls.gt_count;
    metrics.detections = cls.detections.size();
    metrics.ap50 = ap50;
    metrics.ap50_95 = ap50_95;
    metrics.tp = operating.counts.tp;
    metrics.fp = operating.counts.fp;
    metrics.fn = operating.counts.fn;
    const OperatingPoint class_point = make_operating_point(
        options.operating_confidence, operating.counts.tp, operating.counts.fp,
        operating.counts.fn);
    metrics.precision = class_point.precision;
    metrics.recall = class_point.recall;
    metrics.f1 = class_point.f1;
    for (const float threshold : thresholds) {
      const ClassCounts counts = match_counts_at_threshold(
          cls, detections, ground_truths, threshold, 0.50);
      metrics.operating_points.push_back(
          make_operating_point(threshold, counts.tp, counts.fp, counts.fn));
    }
    result.per_class[class_id] = std::move(metrics);
    if (cls.gt_count > 0) {
      ++ap_classes;
      ap50_sum += ap50;
      ap_sum += ap50_95;
    }
  }
  if (ap_classes > 0) {
    result.ap50 = ap50_sum / static_cast<double>(ap_classes);
    result.ap50_95 = ap_sum / static_cast<double>(ap_classes);
  }

  const auto operating_at = [&](float threshold) {
    std::size_t tp = 0;
    std::size_t fp = 0;
    std::size_t fn = 0;
    for (const auto& [class_id, cls] : classes) {
      (void)class_id;
      const ClassCounts counts =
          match_counts_at_threshold(cls, detections, ground_truths, threshold, 0.50);
      tp += counts.tp;
      fp += counts.fp;
      fn += counts.fn;
    }
    return make_operating_point(threshold, tp, fp, fn);
  };
  result.operating = operating_at(options.operating_confidence);
  for (const float threshold : thresholds) {
    result.operating_points.push_back(operating_at(threshold));
  }

  if (result.images > 0) {
    result.false_boxes_per_image =
        static_cast<double>(result.operating.fp) / static_cast<double>(result.images);
  }
  for (std::size_t image = 0; image < ground_truths.size(); ++image) {
    if (supported_gt_per_image[image] == 0) {
      ++result.images_without_ground_truth;
      result.false_positives_on_empty_images += false_positives_per_image[image];
    }
  }
  constexpr std::array<const char*, 5> kSubsetNames{
      "small", "medium", "large", "edge", "overlapping"};
  for (std::size_t i = 0; i < kSubsetNames.size(); ++i) {
    SubsetMetrics metrics;
    metrics.name = kSubsetNames[i];
    metrics.ground_truths = subsets[i].gt;
    metrics.tp = subsets[i].tp;
    metrics.fn = subsets[i].gt > subsets[i].tp ? subsets[i].gt - subsets[i].tp : 0;
    metrics.recall = subsets[i].gt > 0
                         ? static_cast<double>(subsets[i].tp) /
                               static_cast<double>(subsets[i].gt)
                         : 0.0;
    result.subsets.push_back(std::move(metrics));
  }
  return result;
}

}  // namespace sentinel::vision
