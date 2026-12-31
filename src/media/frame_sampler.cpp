#include "media/frame_sampler.hpp"

#include <cmath>
#include <stdexcept>

#include "media/wire_format.hpp"

namespace sentinel::media {
namespace {

constexpr double kMaxSamplingGapMs = 5000.0;

std::int64_t frame_timestamp_ms(const Frame& frame) {
  if (frame.pts_ms != wire::kUnknownPtsMs) {
    return frame.pts_ms;
  }
  return frame.recv_mono_ms;
}

}  // namespace

bool FrameSampler::init_interval(double fps, double& interval_ms) {
  if (!std::isfinite(fps) || fps < 0.0) {
    throw std::invalid_argument("FrameSampler fps must be finite and non-negative");
  }
  if (fps == 0.0) {
    interval_ms = 0.0;
    return false;
  }
  interval_ms = 1000.0 / fps;
  return true;
}

FrameSampler::FrameSampler(double analysis_fps, double evidence_fps)
    : analysis_fps_(analysis_fps), evidence_fps_(evidence_fps) {
  init_interval(analysis_fps, analysis_.interval_ms);
  init_interval(evidence_fps, evidence_.interval_ms);
  reset();
}

void FrameSampler::reset() {
  analysis_.next_due_ms = 0.0;
  analysis_.last_ts_ms = 0;
  analysis_.has_last = false;
  evidence_.next_due_ms = 0.0;
  evidence_.last_ts_ms = 0;
  evidence_.has_last = false;
}

bool FrameSampler::advance(Track& track, std::int64_t ts_ms) {
  if (track.interval_ms <= 0.0) {
    return false;
  }
  if (!track.has_last) {
    track.has_last = true;
    track.last_ts_ms = ts_ms;
    track.next_due_ms = static_cast<double>(ts_ms) + track.interval_ms;
    return true;
  }

  const auto last = track.last_ts_ms;
  track.last_ts_ms = ts_ms;
  const double dt = static_cast<double>(ts_ms - last);
  if (dt < 0.0 || dt > kMaxSamplingGapMs) {
    track.next_due_ms = static_cast<double>(ts_ms) + track.interval_ms;
    return dt > kMaxSamplingGapMs;
  }

  // Schedule against absolute due times rather than accumulating rounded
  // millisecond deltas. A small tolerance absorbs PTS rounding (e.g. a 12 FPS
  // file alternates 83/84 ms) so source_fps == target_fps selects every frame
  // instead of dropping a third of frames.
  constexpr double kTimestampToleranceMs = 0.5;
  const double due_limit = static_cast<double>(ts_ms) + kTimestampToleranceMs;
  if (due_limit < track.next_due_ms) {
    return false;
  }
  const double behind = (due_limit - track.next_due_ms) / track.interval_ms;
  const std::int64_t steps = static_cast<std::int64_t>(std::floor(behind)) + 1;
  track.next_due_ms += static_cast<double>(steps) * track.interval_ms;
  if (track.next_due_ms <= due_limit) {
    track.next_due_ms = due_limit + track.interval_ms;
  }
  return true;
}

FrameSelection FrameSampler::select(const Frame& frame) {
  const std::int64_t ts_ms = frame_timestamp_ms(frame);
  FrameSelection selection;
  selection.analysis = advance(analysis_, ts_ms);
  selection.evidence = advance(evidence_, ts_ms);
  return selection;
}

}  // namespace sentinel::media
