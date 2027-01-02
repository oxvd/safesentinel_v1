#include "vision/image_degradation.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include "vision/preprocess.hpp"

using sentinel::vision::apply_degradation;
using sentinel::vision::degradation_preset_list;
using sentinel::vision::ImageDegradation;
using sentinel::vision::LetterboxPreprocessor;
using sentinel::vision::NormalizedRect;
using sentinel::vision::parse_degradation_preset;
using sentinel::vision::PreprocessMeta;
using sentinel::vision::PreprocessSpec;

namespace {

cv::Mat test_scene(int width = 160, int height = 90) {
  cv::Mat frame(height, width, CV_8UC3);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      frame.at<cv::Vec3b>(y, x) = cv::Vec3b{
          static_cast<std::uint8_t>((x * 255) / std::max(1, width - 1)),
          static_cast<std::uint8_t>((y * 255) / std::max(1, height - 1)),
          static_cast<std::uint8_t>(((x + y) * 127) / std::max(1, width + height - 2))};
    }
  }
  cv::rectangle(frame, cv::Rect(40, 15, 35, 60), cv::Scalar(20, 220, 30), cv::FILLED);
  return frame;
}

bool mats_equal(const cv::Mat& a, const cv::Mat& b) {
  if (a.size() != b.size() || a.type() != b.type()) {
    return false;
  }
  cv::Mat diff;
  cv::absdiff(a, b, diff);
  const cv::Scalar sum = cv::sum(diff);
  return sum[0] == 0.0 && sum[1] == 0.0 && sum[2] == 0.0;
}

double mean_brightness(const cv::Mat& frame) {
  const cv::Scalar mean = cv::mean(frame);
  return (mean[0] + mean[1] + mean[2]) / 3.0;
}

}  // namespace

TEST(ImageDegradationTest, PresetListAndUnknownNames) {
  EXPECT_FALSE(degradation_preset_list().empty());
  EXPECT_TRUE(parse_degradation_preset("ir").has_value());
  EXPECT_TRUE(parse_degradation_preset("jpeg30").has_value());
  EXPECT_FALSE(parse_degradation_preset("unknown").has_value());
  EXPECT_FALSE(parse_degradation_preset("").has_value());
}

TEST(ImageDegradationTest, PresetsApplyExpectedPhotometricEffects) {
  const cv::Mat base = test_scene();

  const cv::Mat dark = apply_degradation(base, *parse_degradation_preset("dark"));
  ASSERT_EQ(dark.size(), base.size());
  EXPECT_LT(mean_brightness(dark), mean_brightness(base) * 0.6);
  EXPECT_TRUE(mats_equal(apply_degradation(base, *parse_degradation_preset("dark")), dark));

  const cv::Mat lowlight = apply_degradation(base, *parse_degradation_preset("lowlight"));
  EXPECT_LT(mean_brightness(lowlight), mean_brightness(dark));

  const cv::Mat ir = apply_degradation(base, *parse_degradation_preset("ir"));
  double max_channel_diff = 0.0;
  for (int y = 0; y < ir.rows; y += 7) {
    for (int x = 0; x < ir.cols; x += 7) {
      const cv::Vec3b pixel = ir.at<cv::Vec3b>(y, x);
      max_channel_diff =
          std::max(max_channel_diff,
                   static_cast<double>(std::max({pixel[0], pixel[1], pixel[2]}) -
                                       std::min({pixel[0], pixel[1], pixel[2]})));
    }
  }
  EXPECT_DOUBLE_EQ(max_channel_diff, 0.0);

  const cv::Mat occluded = apply_degradation(base, *parse_degradation_preset("occlude"));
  const ImageDegradation occlusion_spec = *parse_degradation_preset("occlude");
  const int cx = static_cast<int>(static_cast<double>(occlusion_spec.occlusion.x1) *
                                   static_cast<double>(base.cols)) + 2;
  const int cy = static_cast<int>(static_cast<double>(occlusion_spec.occlusion.y1) *
                                   static_cast<double>(base.rows)) + 2;
  EXPECT_EQ(occluded.at<cv::Vec3b>(cy, cx), cv::Vec3b(0, 0, 0));
  EXPECT_NE(occluded.at<cv::Vec3b>(2, 2), cv::Vec3b(0, 0, 0));
}

TEST(ImageDegradationTest, BlurNoiseJpegAndDownscaleAreDeterministic) {
  const cv::Mat base = test_scene();

  const cv::Mat blur = apply_degradation(base, *parse_degradation_preset("blur"));
  ASSERT_EQ(blur.size(), base.size());
  EXPECT_TRUE(mats_equal(apply_degradation(base, *parse_degradation_preset("blur")), blur));
  // Blur must change the image relative to the unblurred base.
  EXPECT_GT(cv::norm(base, blur, cv::NORM_L1), 0.0);

  const cv::Mat noisy = apply_degradation(base, *parse_degradation_preset("noise"));
  EXPECT_FALSE(mats_equal(noisy, base));
  EXPECT_TRUE(mats_equal(apply_degradation(base, *parse_degradation_preset("noise")), noisy));
  ImageDegradation other_seed = *parse_degradation_preset("noise");
  other_seed.seed += 1;
  EXPECT_FALSE(mats_equal(apply_degradation(base, other_seed), noisy));

  const cv::Mat jpeg = apply_degradation(base, *parse_degradation_preset("jpeg30"));
  ASSERT_EQ(jpeg.size(), base.size());
  EXPECT_TRUE(mats_equal(apply_degradation(base, *parse_degradation_preset("jpeg30")), jpeg));
  EXPECT_GT(cv::norm(base, jpeg, cv::NORM_L1), 0.0);

  const cv::Mat downscaled = apply_degradation(base, *parse_degradation_preset("downscale"));
  ASSERT_EQ(downscaled.size(), base.size());
  EXPECT_FALSE(mats_equal(downscaled, base));
  EXPECT_TRUE(mats_equal(apply_degradation(base, *parse_degradation_preset("downscale")),
                         downscaled));
}

TEST(ImageDegradationTest, DegradedFramesStillPreprocessToFiniteTensors) {
  PreprocessSpec spec;
  spec.input_width = 64;
  spec.input_height = 64;
  spec.resize_mode = sentinel::vision::ResizeMode::stretch;
  LetterboxPreprocessor preprocessor(spec);
  const cv::Mat base = test_scene(320, 180);
  for (const char* name : {"dark", "lowlight", "ir", "blur", "noise", "jpeg30", "occlude",
                           "downscale"}) {
    const auto preset = parse_degradation_preset(name);
    ASSERT_TRUE(preset.has_value()) << name;
    const cv::Mat degraded = apply_degradation(base, *preset);
    PreprocessMeta meta;
    const float* tensor = preprocessor.preprocess(degraded, meta);
    ASSERT_EQ(meta.source_width, 320) << name;
    ASSERT_EQ(meta.source_height, 180) << name;
    for (std::size_t i = 0; i < preprocessor.tensor_elements(); ++i) {
      ASSERT_TRUE(std::isfinite(tensor[i])) << name << " index " << i;
      ASSERT_GE(tensor[i], 0.0F) << name;
      ASSERT_LE(tensor[i], 1.0F) << name;
    }
  }
}

TEST(ImageDegradationTest, RejectsInvalidInputsAndParameters) {
  const cv::Mat gray(10, 10, CV_8UC1);
  EXPECT_THROW(apply_degradation(gray, ImageDegradation{}), std::invalid_argument);
  EXPECT_THROW(apply_degradation(cv::Mat{}, ImageDegradation{}), std::invalid_argument);
  ImageDegradation bad;
  bad.gamma = 0.0;
  EXPECT_THROW(apply_degradation(test_scene(), bad), std::invalid_argument);
  bad = ImageDegradation{};
  bad.jpeg_quality = 101;
  EXPECT_THROW(apply_degradation(test_scene(), bad), std::invalid_argument);
  bad = ImageDegradation{};
  bad.has_occlusion = true;
  bad.occlusion = NormalizedRect{0.5F, 0.5F, 0.5F, 0.8F};
  EXPECT_THROW(apply_degradation(test_scene(), bad), std::invalid_argument);
}
