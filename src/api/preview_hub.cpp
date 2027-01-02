#include "api/preview_hub.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/imgproc.hpp>

#include "core/time.hpp"
#include "evidence/overlay.hpp"

namespace sentinel::api {
namespace {

constexpr std::int64_t kWantedWindowMs = 5000;

}  // namespace

PreviewHub::PreviewHub(std::function<std::int64_t()> mono_ms)
    : mono_ms_(mono_ms ? std::move(mono_ms) : [] { return core::mono_now_ms(); }) {}

void PreviewHub::publish(std::string_view camera_id, std::string jpeg,
                         std::int64_t captured_wall_ms) {
  if (camera_id.empty() || jpeg.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  Entry& entry = entries_[std::string(camera_id)];
  entry.jpeg = std::move(jpeg);
  entry.captured_wall_ms = captured_wall_ms;
}

std::optional<PreviewFrame> PreviewHub::get(std::string_view camera_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  Entry& entry = entries_[std::string(camera_id)];
  entry.last_request_mono_ms = mono_ms_();
  if (entry.jpeg.empty()) {
    return std::nullopt;
  }
  return PreviewFrame{entry.jpeg, entry.captured_wall_ms};
}

bool PreviewHub::wanted(std::string_view camera_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = entries_.find(std::string(camera_id));
  if (it == entries_.end()) {
    return false;
  }
  return mono_ms_() - it->second.last_request_mono_ms <= kWantedWindowMs;
}

void PreviewHub::publish_live(std::string_view camera_id, std::string jpeg, int width,
                              int height, std::int64_t captured_wall_ms) {
  if (camera_id.empty() || jpeg.empty()) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) {
      return;
    }
    Entry& entry = entries_[std::string(camera_id)];
    entry.live_jpeg = std::move(jpeg);
    entry.live_width = width;
    entry.live_height = height;
    entry.live_wall_ms = captured_wall_ms;
    entry.live_seq += 1;
  }
  live_cv_.notify_all();
}

void PreviewHub::add_live_viewer(std::string_view camera_id) {
  if (camera_id.empty()) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) {
      return;
    }
    Entry& entry = entries_[std::string(camera_id)];
    entry.live_viewers += 1;
    entry.last_request_mono_ms = mono_ms_();
  }
  live_cv_.notify_all();
}

void PreviewHub::remove_live_viewer(std::string_view camera_id) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(std::string(camera_id));
    if (it == entries_.end()) {
      return;
    }
    if (it->second.live_viewers > 0) {
      it->second.live_viewers -= 1;
    }
  }
  live_cv_.notify_all();
}

bool PreviewHub::live_wanted(std::string_view camera_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) {
    return false;
  }
  const auto it = entries_.find(std::string(camera_id));
  return it != entries_.end() && it->second.live_viewers > 0;
}

int PreviewHub::live_viewers(std::string_view camera_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = entries_.find(std::string(camera_id));
  return it != entries_.end() ? it->second.live_viewers : 0;
}

bool PreviewHub::wait_live(std::string_view camera_id, std::uint64_t after_seq,
                           int timeout_ms, LiveFrame& out) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (stopping_) {
    return false;
  }
  auto it = entries_.find(std::string(camera_id));
  if (it == entries_.end()) {
    return false;
  }
  const int bounded_timeout = std::clamp(timeout_ms, 1, 5000);
  const bool ready = live_cv_.wait_for(
      lock, std::chrono::milliseconds(bounded_timeout), [&] {
        return stopping_ ||
               entries_.find(std::string(camera_id)) == entries_.end() ||
               entries_.find(std::string(camera_id))->second.live_seq != after_seq;
      });
  if (!ready || stopping_) {
    return false;
  }
  it = entries_.find(std::string(camera_id));
  if (it == entries_.end() || it->second.live_jpeg.empty() ||
      it->second.live_seq == after_seq) {
    return false;
  }
  out.jpeg = it->second.live_jpeg;
  out.width = it->second.live_width;
  out.height = it->second.live_height;
  out.captured_wall_ms = it->second.live_wall_ms;
  out.seq = it->second.live_seq;
  return true;
}

bool PreviewHub::wait_live_any(const std::vector<std::string>& camera_ids,
                               const std::map<std::string, std::uint64_t>& after_seq,
                               int timeout_ms,
                               std::vector<std::pair<std::string, LiveFrame>>& out) {
  out.clear();
  std::unique_lock<std::mutex> lock(mutex_);
  if (stopping_) {
    return false;
  }
  const int bounded_timeout = std::clamp(timeout_ms, 1, 5000);
  const auto has_new_frame = [&] {
    for (const std::string& camera_id : camera_ids) {
      const auto it = entries_.find(camera_id);
      if (it == entries_.end() || it->second.live_jpeg.empty()) {
        continue;
      }
      const auto last = after_seq.find(camera_id);
      const std::uint64_t last_seq = last == after_seq.end() ? 0U : last->second;
      if (it->second.live_seq > last_seq) {
        return true;
      }
    }
    return false;
  };
  live_cv_.wait_for(lock, std::chrono::milliseconds(bounded_timeout),
                    [&] { return stopping_ || has_new_frame(); });
  if (stopping_) {
    return false;
  }
  for (const std::string& camera_id : camera_ids) {
    const auto it = entries_.find(camera_id);
    if (it == entries_.end() || it->second.live_jpeg.empty()) {
      continue;
    }
    const auto last = after_seq.find(camera_id);
    const std::uint64_t last_seq = last == after_seq.end() ? 0U : last->second;
    if (it->second.live_seq <= last_seq) {
      continue;
    }
    LiveFrame frame;
    frame.jpeg = it->second.live_jpeg;
    frame.width = it->second.live_width;
    frame.height = it->second.live_height;
    frame.captured_wall_ms = it->second.live_wall_ms;
    frame.seq = it->second.live_seq;
    out.emplace_back(camera_id, std::move(frame));
  }
  return true;
}

bool PreviewHub::try_acquire_live_stream() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_ || active_live_streams_ >= kMaxLiveStreams) {
    return false;
  }
  ++active_live_streams_;
  return true;
}

void PreviewHub::release_live_stream() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (active_live_streams_ > 0) {
    --active_live_streams_;
  }
}

std::size_t PreviewHub::active_live_streams() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return active_live_streams_;
}

bool PreviewHub::live_frame_after(std::string_view camera_id, std::uint64_t after_seq,
                                  LiveFrame& out) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) {
    return false;
  }
  const auto it = entries_.find(std::string(camera_id));
  if (it == entries_.end() || it->second.live_jpeg.empty() ||
      it->second.live_seq <= after_seq) {
    return false;
  }
  out.jpeg = it->second.live_jpeg;
  out.width = it->second.live_width;
  out.height = it->second.live_height;
  out.captured_wall_ms = it->second.live_wall_ms;
  out.seq = it->second.live_seq;
  return true;
}

void PreviewHub::publish_overlay(std::string_view camera_id, std::string overlay_json) {
  if (camera_id.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  entries_[std::string(camera_id)].overlay_json = std::move(overlay_json);
}

std::optional<std::string> PreviewHub::overlay(std::string_view camera_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = entries_.find(std::string(camera_id));
  if (it == entries_.end() || it->second.overlay_json.empty()) {
    return std::nullopt;
  }
  return it->second.overlay_json;
}

void PreviewHub::remove_camera(std::string_view camera_id) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.erase(std::string(camera_id));
  }
  live_cv_.notify_all();
}

void PreviewHub::clear() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
  }
  live_cv_.notify_all();
}

void PreviewHub::shutdown() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    entries_.clear();
  }
  live_cv_.notify_all();
}

// wait_live_any and stream-slot helpers live above with the other live APIs.

std::string render_preview_jpeg(const cv::Mat& bgr, const std::vector<track::Track>& tracks,
                                const std::vector<track::ZoneDefinition>& zones,
                                const std::string& camera_name, std::int64_t wall_ms,
                                std::string_view site_timezone, int max_width) {
  if (bgr.empty() || bgr.type() != CV_8UC3) {
    return {};
  }
  cv::Mat frame = bgr;
  if (max_width > 0 && frame.cols > max_width) {
    const double scale = static_cast<double>(max_width) / static_cast<double>(frame.cols);
    const int height =
        std::max(1, static_cast<int>(std::lround(static_cast<double>(frame.rows) * scale)));
    cv::Mat resized;
    cv::resize(frame, resized, cv::Size(max_width, height), 0.0, 0.0, cv::INTER_AREA);
    frame = resized;
  } else {
    frame = frame.clone();
  }

  static const std::array<cv::Scalar, 5> kZoneColors{
      cv::Scalar(255, 180, 60), cv::Scalar(60, 200, 255), cv::Scalar(200, 90, 220),
      cv::Scalar(90, 220, 140), cv::Scalar(120, 120, 255)};
  for (std::size_t index = 0; index < zones.size(); ++index) {
    const auto& polygon = zones[index].polygon;
    if (polygon.size() < 3) {
      continue;
    }
    std::vector<cv::Point> points;
    points.reserve(polygon.size());
    for (const auto& point : polygon) {
      points.emplace_back(
          static_cast<int>(std::lround(static_cast<double>(point.x) * frame.cols)),
          static_cast<int>(std::lround(static_cast<double>(point.y) * frame.rows)));
    }
    cv::polylines(frame, points, /*isClosed=*/true, kZoneColors[index % kZoneColors.size()], 2,
                  cv::LINE_AA);
  }

  evidence::OverlayOptions options;
  options.draw_boxes = true;
  options.draw_labels = true;
  options.camera_name = camera_name;
  options.font_scale = std::max(0.35, static_cast<double>(frame.cols) / 1600.0);
  options.line_thickness = 2;
  const auto local = core::format_local_ms(wall_ms, site_timezone);
  if (local) {
    std::string text = local.value();
    if (text.size() >= 19U) {
      text[10] = ' ';
      text.resize(19);
    }
    options.timestamp_text = std::move(text);
  }
  evidence::render_overlay(frame, evidence::overlay_boxes_from_tracks(tracks), options);
  const evidence::EncodedJpeg encoded = evidence::encode_jpeg(frame, 78);
  if (!encoded.ok || encoded.bytes.empty()) {
    return {};
  }
  return std::string(reinterpret_cast<const char*>(encoded.bytes.data()), encoded.bytes.size());
}

std::string render_live_jpeg(const cv::Mat& bgr,
                             const std::vector<vision::PrivacyMaskDefinition>& masks,
                             int max_width, int quality) {
  if (bgr.empty() || bgr.type() != CV_8UC3) {
    return {};
  }
  cv::Mat source = bgr;
  if (!masks.empty()) {
    source = vision::privacy_masked_copy(bgr, masks, vision::PrivacyMaskStage::evidence);
  }
  if (max_width > 0 && source.cols > max_width) {
    const double scale = static_cast<double>(max_width) / static_cast<double>(source.cols);
    const int height =
        std::max(1, static_cast<int>(std::lround(static_cast<double>(source.rows) * scale)));
    cv::Mat resized;
    cv::resize(source, resized, cv::Size(max_width, height), 0.0, 0.0, cv::INTER_AREA);
    source = resized;
  }
  const evidence::EncodedJpeg encoded = evidence::encode_jpeg(source, quality);
  if (!encoded.ok || encoded.bytes.empty()) {
    return {};
  }
  return std::string(reinterpret_cast<const char*>(encoded.bytes.data()), encoded.bytes.size());
}

}  // namespace sentinel::api
