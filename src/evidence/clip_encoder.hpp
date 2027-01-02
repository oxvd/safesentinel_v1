#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "core/result.hpp"

namespace sentinel::evidence {

// One frame at evidence_fps (pre-roll from the ring buffer or a post-roll
// spool frame), with overlays already burned in when enabled.
struct ClipFrame {
  std::string jpeg;
  std::int64_t capture_wall_ms = 0;
};

struct ClipEncodeRequest {
  std::filesystem::path output_path;  // final container path (.mp4 or .avi)
  std::vector<ClipFrame> frames;
  int fps = 5;
};

// Codec boundary (Sections 6.11, 17.1 O-04): primary OpenH264 H.264 encoder,
// optional libx264 H.264 fallback for browser-playable MP4 when OpenH264 is
// not present, then FFmpeg native MPEG-4 / MJPEG fallback.
// Implementations finalize atomically (temp file -> close/sync -> rename).
class ClipEncoder {
 public:
  virtual ~ClipEncoder() = default;
  ClipEncoder(const ClipEncoder&) = delete;
  ClipEncoder& operator=(const ClipEncoder&) = delete;

  [[nodiscard]] virtual std::string_view codec_name() const noexcept = 0;
  [[nodiscard]] virtual core::Result<std::filesystem::path> encode(
      const ClipEncodeRequest& request) = 0;
  // Requests cancellation of an in-flight encode (shutdown deadline). The
  // encoder should return promptly with ErrorCode::cancelled.
  virtual void request_stop() {}

 protected:
  ClipEncoder() = default;
};

}  // namespace sentinel::evidence
