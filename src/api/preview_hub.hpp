#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <opencv2/core/mat.hpp>

#include "track/tracker.hpp"
#include "vision/privacy_mask.hpp"

namespace sentinel::api {

struct PreviewFrame {
  std::string jpeg;
  std::int64_t captured_wall_ms = 0;
};

struct LiveFrame {
  std::string jpeg;
  int width = 0;
  int height = 0;
  std::int64_t captured_wall_ms = 0;
  std::uint64_t seq = 0;
};

// Bounded in-memory cache of the latest annotated preview JPEG per camera
// (Section 6.15). Cameras only publish previews while a viewer has requested
// one recently (PreviewHub::wanted); entries stay below ~100 KB each.
class PreviewHub {
 public:
  explicit PreviewHub(std::function<std::int64_t()> mono_ms = {});

  void publish(std::string_view camera_id, std::string jpeg, std::int64_t captured_wall_ms);
  [[nodiscard]] std::optional<PreviewFrame> get(std::string_view camera_id);
  [[nodiscard]] bool wanted(std::string_view camera_id) const;

  // Smooth live stream (MJPEG) + decoupled overlay metadata. A camera only
  // encodes live frames while at least one viewer is subscribed
  // (live_wanted == true). Frames are shared by all subscribers.
  void publish_live(std::string_view camera_id, std::string jpeg, int width, int height,
                    std::int64_t captured_wall_ms);
  void add_live_viewer(std::string_view camera_id);
  void remove_live_viewer(std::string_view camera_id);
  [[nodiscard]] bool live_wanted(std::string_view camera_id) const;
  [[nodiscard]] int live_viewers(std::string_view camera_id) const;
  bool wait_live(std::string_view camera_id, std::uint64_t after_seq, int timeout_ms,
                 LiveFrame& out);
  // Condition wait for multiplexed streams: blocks until any camera in
  // `camera_ids` has a frame newer than its after_seq, timeout expires, or the
  // hub shuts down. Returns false only when shutting down.
  bool wait_live_any(const std::vector<std::string>& camera_ids,
                     const std::map<std::string, std::uint64_t>& after_seq, int timeout_ms,
                     std::vector<std::pair<std::string, LiveFrame>>& out);
  [[nodiscard]] bool live_frame_after(std::string_view camera_id, std::uint64_t after_seq,
                                      LiveFrame& out) const;

  // Bounds long-lived HTTP stream connections so they can never occupy the
  // entire HTTP worker pool. Returns false when capacity is exhausted.
  [[nodiscard]] bool try_acquire_live_stream();
  void release_live_stream();
  [[nodiscard]] std::size_t active_live_streams() const;
  static constexpr std::size_t kMaxLiveStreams = 8;
  void publish_overlay(std::string_view camera_id, std::string overlay_json);
  [[nodiscard]] std::optional<std::string> overlay(std::string_view camera_id) const;

  void remove_camera(std::string_view camera_id);
  void clear();
  // Wakes blocked live-stream handlers and prevents new subscribers while the
  // HTTP server is shutting down.
  void shutdown();

 private:
  struct Entry {
    std::string jpeg;
    std::int64_t captured_wall_ms = 0;
    std::int64_t last_request_mono_ms = -1'000'000'000;
    std::string live_jpeg;
    int live_width = 0;
    int live_height = 0;
    std::int64_t live_wall_ms = 0;
    std::uint64_t live_seq = 0;
    int live_viewers = 0;
    std::string overlay_json;
  };

  std::function<std::int64_t()> mono_ms_;
  mutable std::mutex mutex_;
  mutable std::condition_variable live_cv_;
  mutable bool stopping_ = false;
  std::size_t active_live_streams_ = 0;
  std::map<std::string, Entry> entries_;
};

// Renders a low-FPS preview frame: zone polygons + track boxes/labels +
// camera/time banner, downscaled to max_width and JPEG-encoded. Returns an
// empty string on invalid input/encode failure.
std::string render_preview_jpeg(const cv::Mat& bgr, const std::vector<track::Track>& tracks,
                                const std::vector<track::ZoneDefinition>& zones,
                                const std::string& camera_name, std::int64_t wall_ms,
                                std::string_view site_timezone, int max_width = 960);

// Renders a clean live video frame: applies evidence-stage privacy masks,
// downscales to max_width when needed and JPEG-encodes (no burned overlays;
// dashboard overlays are drawn from metadata). Returns empty on failure.
std::string render_live_jpeg(const cv::Mat& bgr,
                             const std::vector<vision::PrivacyMaskDefinition>& masks,
                             int max_width = 960, int quality = 75);

}  // namespace sentinel::api
