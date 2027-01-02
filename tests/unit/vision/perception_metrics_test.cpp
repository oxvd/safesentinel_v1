#include "vision/perception_metrics.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <map>
#include <string>
#include <vector>

using sentinel::vision::DetectionEvaluationOptions;
using sentinel::vision::EvalBox;
using sentinel::vision::eval_box_iou;
using sentinel::vision::evaluate_detections;
using sentinel::vision::ImageDetections;
using sentinel::vision::ImageGroundTruth;

namespace {

EvalBox box(int class_id, float score, float x1, float y1, float x2, float y2) {
  EvalBox out;
  out.class_id = class_id;
  out.score = score;
  out.x1 = x1;
  out.y1 = y1;
  out.x2 = x2;
  out.y2 = y2;
  return out;
}

DetectionEvaluationOptions options() {
  DetectionEvaluationOptions opts;
  opts.class_map = {{0, "person"}, {2, "car"}};
  opts.operating_confidence = 0.5F;
  opts.operating_thresholds = {0.25F, 0.5F, 0.75F};
  return opts;
}

}  // namespace

TEST(PerceptionMetricsTest, ComputesIouAndRejectsDegenerateBoxes) {
  const EvalBox a = box(0, 1.0F, 0.0F, 0.0F, 0.5F, 0.5F);
  const EvalBox b = box(0, 1.0F, 0.25F, 0.25F, 0.75F, 0.75F);
  // Intersection 0.25*0.25=0.0625, union 0.25+0.25-0.0625=0.4375.
  EXPECT_NEAR(eval_box_iou(a, b), 0.0625 / 0.4375, 1e-9);
  EXPECT_DOUBLE_EQ(eval_box_iou(a, box(0, 1.0F, 0.5F, 0.0F, 1.0F, 0.5F)), 0.0);
  EXPECT_DOUBLE_EQ(eval_box_iou(a, box(0, 1.0F, 0.2F, 0.2F, 0.2F, 0.4F)), 0.0);
}

TEST(PerceptionMetricsTest, PerfectDetectionsScoreOne) {
  const ImageGroundTruth truth{{box(0, 1.0F, 0.1F, 0.1F, 0.3F, 0.5F),
                                box(2, 1.0F, 0.6F, 0.2F, 0.9F, 0.6F)}};
  const ImageDetections det{{box(0, 0.9F, 0.1F, 0.1F, 0.3F, 0.5F),
                             box(2, 0.8F, 0.6F, 0.2F, 0.9F, 0.6F)}};
  const auto result = evaluate_detections({det}, {truth}, options());
  EXPECT_EQ(result.images, 1U);
  EXPECT_EQ(result.ground_truths, 2U);
  EXPECT_EQ(result.detections, 2U);
  EXPECT_DOUBLE_EQ(result.ap50, 1.0);
  EXPECT_DOUBLE_EQ(result.ap50_95, 1.0);
  EXPECT_EQ(result.operating.tp, 2U);
  EXPECT_EQ(result.operating.fp, 0U);
  EXPECT_EQ(result.operating.fn, 0U);
  EXPECT_DOUBLE_EQ(result.operating.precision, 1.0);
  EXPECT_DOUBLE_EQ(result.operating.recall, 1.0);
  EXPECT_DOUBLE_EQ(result.operating.f1, 1.0);
  ASSERT_EQ(result.per_class.size(), 2U);
  EXPECT_DOUBLE_EQ(result.per_class.at(0).ap50, 1.0);
  EXPECT_DOUBLE_EQ(result.per_class.at(2).ap50, 1.0);
}

TEST(PerceptionMetricsTest, DuplicateAndLowConfidenceDetectionsCountAsFalsePositives) {
  const ImageGroundTruth truth{{box(0, 1.0F, 0.1F, 0.1F, 0.3F, 0.5F)}};
  const ImageDetections det{{box(0, 0.9F, 0.1F, 0.1F, 0.3F, 0.5F),
                             box(0, 0.8F, 0.1F, 0.1F, 0.3F, 0.5F),
                             box(0, 0.3F, 0.1F, 0.1F, 0.3F, 0.5F)}};
  auto opts = options();
  const auto result = evaluate_detections({det}, {truth}, opts);
  // 101-point interpolated AP takes the envelope; duplicates after the only
  // GT is recalled do not reduce the envelope, but operating-point counts do.
  EXPECT_DOUBLE_EQ(result.ap50, 1.0);
  EXPECT_DOUBLE_EQ(result.per_class.at(0).precision, 0.5);
  EXPECT_DOUBLE_EQ(result.per_class.at(0).recall, 1.0);
  EXPECT_EQ(result.operating.tp, 1U);
  EXPECT_EQ(result.operating.fp, 1U);
  EXPECT_EQ(result.operating.fn, 0U);
  // At 0.75 only the top detection counts; at 0.25 all three count.
  ASSERT_EQ(result.operating_points.size(), 3U);
  EXPECT_EQ(result.operating_points[0].threshold, 0.25F);
  EXPECT_EQ(result.operating_points[0].fp, 2U);
  EXPECT_EQ(result.operating_points[2].threshold, 0.75F);
  EXPECT_EQ(result.operating_points[2].tp, 1U);
  EXPECT_EQ(result.operating_points[2].fp, 1U);  // duplicate at 0.8 still above 0.75
  opts.operating_confidence = 0.85F;
  const auto high = evaluate_detections({det}, {truth}, opts);
  EXPECT_EQ(high.operating.tp, 1U);
  EXPECT_EQ(high.operating.fp, 0U);
}

TEST(PerceptionMetricsTest, ClassMismatchIsFalsePositiveAndFalseNegative) {
  const ImageGroundTruth truth{{box(0, 1.0F, 0.1F, 0.1F, 0.3F, 0.5F)}};
  const ImageDetections det{{box(2, 0.9F, 0.1F, 0.1F, 0.3F, 0.5F)}};
  const auto result = evaluate_detections({det}, {truth}, options());
  EXPECT_DOUBLE_EQ(result.per_class.at(0).ap50, 0.0);
  EXPECT_EQ(result.per_class.at(0).fn, 1U);
  EXPECT_DOUBLE_EQ(result.per_class.at(2).ap50, 0.0);
  EXPECT_EQ(result.per_class.at(2).fp, 1U);
  EXPECT_EQ(result.operating.tp, 0U);
  EXPECT_EQ(result.operating.fp, 1U);
  EXPECT_EQ(result.operating.fn, 1U);
}

TEST(PerceptionMetricsTest, UnsupportedClassesAndNonFiniteBoxesAreIgnored) {
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const ImageGroundTruth truth{{box(0, 1.0F, 0.1F, 0.1F, 0.3F, 0.5F),
                                box(7, 1.0F, 0.4F, 0.4F, 0.6F, 0.6F),
                                box(0, 1.0F, nan, 0.1F, 0.3F, 0.5F)}};
  const ImageDetections det{{box(0, 0.9F, 0.1F, 0.1F, 0.3F, 0.5F),
                             box(7, 0.9F, 0.4F, 0.4F, 0.6F, 0.6F)}};
  const auto result = evaluate_detections({det}, {truth}, options());
  EXPECT_EQ(result.ground_truths, 1U);
  EXPECT_EQ(result.detections, 1U);
  EXPECT_DOUBLE_EQ(result.ap50, 1.0);
  EXPECT_EQ(result.operating.tp, 1U);
  EXPECT_EQ(result.operating.fp, 0U);
  EXPECT_EQ(result.operating.fn, 0U);
}

TEST(PerceptionMetricsTest, ApAcrossIouThresholdsAveragesMatchingThresholds) {
  const ImageGroundTruth truth{{box(0, 1.0F, 0.0F, 0.0F, 0.5F, 0.5F)}};
  // IoU 0.5 / (1.0 - 0.5?) Choose shifted box with exact IoU 0.75:
  // A = 0..0.5 (0.25 area); B = 0..0.4 x 0..0.5 (0.2) -> intersection 0.2,
  // union 0.25+0.2-0.2=0.25 -> IoU 0.8. Matches thresholds 0.50..0.80 (7/10).
  const ImageDetections det{{box(0, 0.9F, 0.0F, 0.0F, 0.4F, 0.5F)}};
  const auto result = evaluate_detections({det}, {truth}, options());
  EXPECT_DOUBLE_EQ(result.per_class.at(0).ap50, 1.0);
  EXPECT_NEAR(result.per_class.at(0).ap50_95, 0.7, 1e-9);
  EXPECT_NEAR(result.ap50_95, 0.7, 1e-9);
}

TEST(PerceptionMetricsTest, MultipleImagesAndEmptyClassMap) {
  ImageGroundTruth gt0;
  gt0.boxes = {box(0, 1.0F, 0.1F, 0.1F, 0.3F, 0.3F)};
  ImageGroundTruth gt1;
  ImageGroundTruth gt2;
  gt2.boxes = {box(3, 1.0F, 0.5F, 0.5F, 0.7F, 0.7F)};
  const std::vector<ImageGroundTruth> truths{gt0, gt1, gt2};
  ImageDetections det0;
  det0.boxes = {box(0, 0.9F, 0.1F, 0.1F, 0.3F, 0.3F)};
  ImageDetections det1;
  det1.boxes = {box(0, 0.8F, 0.1F, 0.1F, 0.3F, 0.3F)};  // FP in empty image
  ImageDetections det2;
  det2.boxes = {box(3, 0.9F, 0.5F, 0.5F, 0.7F, 0.7F)};
  const std::vector<ImageDetections> dets{det0, det1, det2};
  DetectionEvaluationOptions opts;
  opts.operating_confidence = 0.5F;
  const auto result = evaluate_detections(dets, truths, opts);
  EXPECT_EQ(result.images, 3U);
  EXPECT_EQ(result.ground_truths, 2U);
  EXPECT_EQ(result.detections, 3U);
  EXPECT_DOUBLE_EQ(result.ap50, 1.0);
  EXPECT_EQ(result.operating.tp, 2U);
  EXPECT_EQ(result.operating.fp, 1U);
  EXPECT_EQ(result.operating.fn, 0U);
  EXPECT_EQ(result.per_class.size(), 2U);
  EXPECT_EQ(result.per_class.at(3).class_name, "3");
}

TEST(PerceptionMetricsTest, MismatchedSequenceSizesReturnEmptyEvaluation) {
  const auto result = evaluate_detections({ImageDetections{}}, {}, options());
  EXPECT_EQ(result.images, 0U);
  EXPECT_EQ(result.ground_truths, 0U);
  EXPECT_EQ(result.detections, 0U);
}

TEST(PerceptionMetricsTest, ReportsRecallSubsetsAndEmptyImageFalsePositives) {
  ImageGroundTruth truth;
  truth.image_width = 200;
  truth.image_height = 200;
  truth.boxes = {
      box(0, 1.0F, 0.10F, 0.10F, 0.20F, 0.20F),  // small (20x20), matched
      box(0, 1.0F, 0.30F, 0.30F, 0.55F, 0.55F),  // medium (50x50), matched
      box(0, 1.0F, 0.10F, 0.60F, 0.30F, 0.90F),  // overlapping pair, matched
      box(0, 1.0F, 0.12F, 0.62F, 0.32F, 0.92F),  // overlapping pair, missed
      box(2, 1.0F, 0.00F, 0.70F, 0.10F, 0.90F),  // edge small car, missed
  };
  ImageDetections det;
  det.boxes = {
      box(0, 0.9F, 0.10F, 0.10F, 0.20F, 0.20F),
      box(0, 0.9F, 0.30F, 0.30F, 0.55F, 0.55F),
      box(0, 0.9F, 0.10F, 0.60F, 0.30F, 0.90F),
  };
  ImageGroundTruth empty;
  empty.image_width = 200;
  empty.image_height = 200;
  ImageDetections empty_det;
  empty_det.boxes = {box(0, 0.8F, 0.60F, 0.60F, 0.80F, 0.80F)};
  const auto result =
      evaluate_detections({det, empty_det}, {truth, empty}, options());
  EXPECT_EQ(result.images, 2U);
  EXPECT_EQ(result.operating.tp, 3U);
  EXPECT_EQ(result.operating.fp, 1U);
  EXPECT_EQ(result.operating.fn, 2U);
  EXPECT_DOUBLE_EQ(result.false_boxes_per_image, 0.5);
  EXPECT_EQ(result.images_without_ground_truth, 1U);
  EXPECT_EQ(result.false_positives_on_empty_images, 1U);
  ASSERT_EQ(result.subsets.size(), 5U);
  const auto subset = [&](const std::string& name) {
    for (const auto& entry : result.subsets) {
      if (entry.name == name) {
        return entry;
      }
    }
    ADD_FAILURE() << "missing subset " << name;
    return result.subsets.front();
  };
  EXPECT_EQ(subset("small").ground_truths, 2U);
  EXPECT_EQ(subset("small").tp, 1U);
  EXPECT_DOUBLE_EQ(subset("small").recall, 0.5);
  EXPECT_EQ(subset("medium").ground_truths, 3U);
  EXPECT_EQ(subset("medium").tp, 2U);
  EXPECT_NEAR(subset("medium").recall, 2.0 / 3.0, 1e-9);
  EXPECT_EQ(subset("large").ground_truths, 0U);
  EXPECT_EQ(subset("edge").ground_truths, 1U);
  EXPECT_EQ(subset("edge").tp, 0U);
  EXPECT_DOUBLE_EQ(subset("edge").recall, 0.0);
  EXPECT_EQ(subset("overlapping").ground_truths, 2U);
  EXPECT_EQ(subset("overlapping").tp, 1U);
  EXPECT_DOUBLE_EQ(subset("overlapping").recall, 0.5);
}

TEST(PerceptionMetricsTest, SizeSubsetsRequireImageDimensions) {
  ImageGroundTruth truth;
  truth.boxes = {box(0, 1.0F, 0.1F, 0.1F, 0.3F, 0.4F)};
  ImageDetections det;
  det.boxes = {box(0, 0.9F, 0.1F, 0.1F, 0.3F, 0.4F)};
  const auto result = evaluate_detections({det}, {truth}, options());
  for (const auto& entry : result.subsets) {
    if (entry.name == "small" || entry.name == "medium" || entry.name == "large") {
      EXPECT_EQ(entry.ground_truths, 0U) << entry.name;
    }
  }
  EXPECT_EQ(result.operating.tp, 1U);
}

TEST(PerceptionMetricsTest, PerClassOperatingPointsTrackThresholdSweep) {
  const ImageGroundTruth truth{{box(0, 1.0F, 0.1F, 0.1F, 0.3F, 0.5F)}};
  const ImageDetections det{{box(0, 0.9F, 0.1F, 0.1F, 0.3F, 0.5F),
                             box(0, 0.4F, 0.1F, 0.1F, 0.3F, 0.5F)}};
  auto opts = options();
  opts.operating_confidence = 0.5F;
  opts.operating_thresholds = {0.25F, 0.5F, 0.75F};
  const auto result = evaluate_detections({det}, {truth}, opts);
  const auto& person = result.per_class.at(0);
  ASSERT_EQ(person.operating_points.size(), 3U);
  EXPECT_FLOAT_EQ(person.operating_points[0].threshold, 0.25F);
  EXPECT_EQ(person.operating_points[0].tp, 1U);
  EXPECT_EQ(person.operating_points[0].fp, 1U);
  EXPECT_FLOAT_EQ(person.operating_points[2].threshold, 0.75F);
  EXPECT_EQ(person.operating_points[2].tp, 1U);
  EXPECT_EQ(person.operating_points[2].fp, 0U);
  EXPECT_EQ(person.tp, 1U);
  EXPECT_EQ(person.fp, 0U);
}
