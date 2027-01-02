#include "vision/image_degradation.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace sentinel::vision {
namespace {

std::uint64_t splitmix64(std::uint64_t& state) {
  std::uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
  z = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31U);
}

// Uniform (0,1] without relying on std::normal_distribution implementation
// details, so noise is reproducible across Linux GCC and Windows MSVC.
double next_uniform(std::uint64_t& state) {
  const double unit = static_cast<double>(splitmix64(state) >> 11U) *
                      (1.0 / 9007199254740992.0);
  return std::max(unit, 1.0 / 9007199254740992.0);
}

double next_gaussian(std::uint64_t& state) {
  constexpr double kTwoPi = 6.28318530717958647692;
  const double u1 = next_uniform(state);
  const double u2 = next_uniform(state);
  return std::sqrt(-2.0 * std::log(u1)) * std::cos(kTwoPi * u2);
}

std::uint8_t clamp_byte(double value) {
  return static_cast<std::uint8_t>(std::clamp(std::lround(value), 0L, 255L));
}

}  // namespace

std::optional<ImageDegradation> parse_degradation_preset(std::string_view name) {
  ImageDegradation spec;
  if (name == "dark") {
    spec.gain = 0.35;
    spec.gamma = 1.3;
    return spec;
  }
  if (name == "lowlight") {
    spec.gain = 0.55;
    spec.gamma = 2.4;
    return spec;
  }
  if (name == "ir") {
    spec.grayscale = true;
    spec.gain = 1.05;
    return spec;
  }
  if (name == "blur") {
    spec.blur_sigma = 2.5;
    return spec;
  }
  if (name == "noise") {
    spec.noise_sigma = 16.0;
    return spec;
  }
  if (name == "jpeg30") {
    spec.jpeg_quality = 30;
    return spec;
  }
  if (name == "occlude") {
    spec.has_occlusion = true;
    spec.occlusion = NormalizedRect{0.35F, 0.30F, 0.65F, 0.80F};
    return spec;
  }
  if (name == "downscale") {
    spec.downscale = 0.5;
    return spec;
  }
  return std::nullopt;
}

std::string_view degradation_preset_list() noexcept {
  return "dark,lowlight,ir,blur,noise,jpeg30,occlude,downscale";
}

cv::Mat apply_degradation(const cv::Mat& bgr, const ImageDegradation& degradation) {
  if (bgr.empty() || bgr.type() != CV_8UC3) {
    throw std::invalid_argument("apply_degradation requires a non-empty CV_8UC3 frame");
  }
  if (!std::isfinite(degradation.gain) || degradation.gain < 0.0 ||
      !std::isfinite(degradation.gamma) || degradation.gamma <= 0.0 ||
      !std::isfinite(degradation.blur_sigma) || degradation.blur_sigma < 0.0 ||
      !std::isfinite(degradation.noise_sigma) || degradation.noise_sigma < 0.0 ||
      degradation.jpeg_quality < 0 || degradation.jpeg_quality > 100 ||
      !(degradation.downscale > 0.0 && degradation.downscale <= 1.0) ||
      (degradation.has_occlusion && !degradation.occlusion.valid())) {
    throw std::invalid_argument("apply_degradation parameters are out of range");
  }

  cv::Mat out = bgr.clone();

  if (degradation.downscale < 1.0) {
    const int width = std::max(1, static_cast<int>(std::lround(out.cols * degradation.downscale)));
    const int height = std::max(1, static_cast<int>(std::lround(out.rows * degradation.downscale)));
    cv::Mat small;
    cv::resize(out, small, cv::Size(width, height), 0.0, 0.0, cv::INTER_AREA);
    cv::resize(small, out, bgr.size(), 0.0, 0.0, cv::INTER_LINEAR);
  }

  if (degradation.has_occlusion) {
    const int x1 = std::clamp(
        static_cast<int>(std::lround(static_cast<double>(degradation.occlusion.x1) * static_cast<double>(out.cols))), 0, out.cols);
    const int y1 = std::clamp(
        static_cast<int>(std::lround(static_cast<double>(degradation.occlusion.y1) * static_cast<double>(out.rows))), 0, out.rows);
    const int x2 = std::clamp(
        static_cast<int>(std::lround(static_cast<double>(degradation.occlusion.x2) * static_cast<double>(out.cols))), 0, out.cols);
    const int y2 = std::clamp(
        static_cast<int>(std::lround(static_cast<double>(degradation.occlusion.y2) * static_cast<double>(out.rows))), 0, out.rows);
    if (x2 > x1 && y2 > y1) {
      out(cv::Rect(x1, y1, x2 - x1, y2 - y1)).setTo(cv::Scalar::all(0));
    }
  }

  if (degradation.grayscale) {
    cv::Mat gray;
    cv::cvtColor(out, gray, cv::COLOR_BGR2GRAY);
    cv::cvtColor(gray, out, cv::COLOR_GRAY2BGR);
  }

  if (degradation.gain != 1.0 || degradation.gamma != 1.0) {
    std::array<std::uint8_t, 256> lut{};
    for (int i = 0; i < 256; ++i) {
      const double normalized =
          std::pow(std::clamp((static_cast<double>(i) / 255.0) * degradation.gain, 0.0, 1.0),
                   degradation.gamma);
      lut[static_cast<std::size_t>(i)] = clamp_byte(normalized * 255.0);
    }
    cv::Mat lut_mat(1, 256, CV_8U, lut.data());
    cv::LUT(out, lut_mat, out);
  }

  if (degradation.blur_sigma > 0.0) {
    cv::GaussianBlur(out, out, cv::Size(0, 0), degradation.blur_sigma);
  }

  if (degradation.noise_sigma > 0.0) {
    std::uint64_t state = degradation.seed;
    // Advance once so seed=0 still produces a non-trivial stream.
    static_cast<void>(splitmix64(state));
    for (int y = 0; y < out.rows; ++y) {
      auto* row = out.ptr<cv::Vec3b>(y);
      for (int x = 0; x < out.cols; ++x) {
        for (int c = 0; c < 3; ++c) {
          const double noise = next_gaussian(state) * degradation.noise_sigma;
          row[x][c] = clamp_byte(static_cast<double>(row[x][c]) + noise);
        }
      }
    }
  }

  if (degradation.jpeg_quality > 0) {
    std::vector<std::uint8_t> encoded;
    const std::vector<int> params{cv::IMWRITE_JPEG_QUALITY, degradation.jpeg_quality};
    if (!cv::imencode(".jpg", out, encoded, params)) {
      throw std::runtime_error("JPEG encode failed during synthetic degradation");
    }
    const cv::Mat decoded = cv::imdecode(encoded, cv::IMREAD_COLOR);
    if (decoded.empty() || decoded.type() != CV_8UC3) {
      throw std::runtime_error("JPEG decode failed during synthetic degradation");
    }
    out = decoded;
  }
  return out;
}

}  // namespace sentinel::vision
