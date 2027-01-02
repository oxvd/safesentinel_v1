#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include <opencv2/core/mat.hpp>

namespace sentinel::vision {

struct NormalizedRect {
  float x1 = 0.0F;
  float y1 = 0.0F;
  float x2 = 0.0F;
  float y2 = 0.0F;

  [[nodiscard]] bool valid() const noexcept {
    return x2 > x1 && y2 > y1;
  }
};

// Deterministic synthetic degradation stages used by the perception
// qualification suite and `sentinel-perception-eval --degrade`. These simulate
// controlled sensor/stream degradation (lighting, IR-like grayscale, blur,
// noise, JPEG, occlusion, downscale) — they are not a claim of real camera or
// IR sensor accuracy.
struct ImageDegradation {
  double gain = 1.0;            // linear brightness multiplier before gamma
  double gamma = 1.0;           // >1 darkens midtones, <1 brightens
  bool grayscale = false;       // collapse to equal BGR channels (IR-like)
  double blur_sigma = 0.0;      // Gaussian blur sigma in pixels; <=0 disables
  double noise_sigma = 0.0;     // additive luminance noise sigma (0..255); 0 disables
  int jpeg_quality = 0;         // 1..100; 0 disables JPEG round-trip
  double downscale = 1.0;       // (0,1] resize down then back up
  bool has_occlusion = false;
  NormalizedRect occlusion;
  std::uint64_t seed = 0x5eedULL;
};

// Built-in named presets: dark, lowlight, ir, blur, noise, jpeg30, occlude,
// downscale. Returns nullopt for unknown names.
std::optional<ImageDegradation> parse_degradation_preset(std::string_view name);
std::string_view degradation_preset_list() noexcept;

// Applies a single deterministic degradation to a CV_8UC3 BGR frame. Throws
// std::invalid_argument for an invalid frame or out-of-range parameters.
cv::Mat apply_degradation(const cv::Mat& bgr, const ImageDegradation& degradation);

}  // namespace sentinel::vision
