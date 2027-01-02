// sentinel-clip-bench: manual benchmark harness for the evidence clip encoder.
//
// Encodes a directory of frame_*.jpg files (the exact evidence frame input
// format) through the production FfmpegClipEncoder and prints one JSON object
// with output bytes and CPU/wall time. Used for OpenH264 tuning and the
// benchmark table in docs/evidence-clip-codec-benchmark.md.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

#include <opencv2/core.hpp>

#include "evidence/ffmpeg_clip_encoder.hpp"
#include "evidence/overlay.hpp"

namespace {

using nlohmann::ordered_json;

std::string read_file(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

struct Metrics {
  double psnr_db = 0.0;
  double ssim = 0.0;
  int frames = 0;
};

Metrics measure_metrics(const std::filesystem::path& clip,
                        const std::vector<std::filesystem::path>& frame_paths) {
  Metrics out;
  AVFormatContext* raw_format = nullptr;
  if (avformat_open_input(&raw_format, clip.string().c_str(), nullptr, nullptr) < 0 ||
      raw_format == nullptr) {
    return out;
  }
  std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> format(
      raw_format, [](AVFormatContext* ctx) { avformat_close_input(&ctx); });
  if (avformat_find_stream_info(format.get(), nullptr) < 0) {
    return out;
  }
  int video_index = -1;
  for (unsigned i = 0; i < format->nb_streams; ++i) {
    if (format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
      video_index = static_cast<int>(i);
      break;
    }
  }
  if (video_index < 0) {
    return out;
  }
  const AVStream* stream = format->streams[static_cast<std::size_t>(video_index)];
  const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
  if (decoder == nullptr) {
    return out;
  }
  AVCodecContext* raw_codec = avcodec_alloc_context3(decoder);
  if (raw_codec == nullptr ||
      avcodec_parameters_to_context(raw_codec, stream->codecpar) < 0 ||
      avcodec_open2(raw_codec, decoder, nullptr) < 0) {
    if (raw_codec != nullptr) {
      avcodec_free_context(&raw_codec);
    }
    return out;
  }
  std::unique_ptr<AVCodecContext, void (*)(AVCodecContext*)> codec(
      raw_codec, [](AVCodecContext* ctx) { avcodec_free_context(&ctx); });
  AVFrame* raw_frame = av_frame_alloc();
  AVPacket* packet = av_packet_alloc();
  if (raw_frame == nullptr || packet == nullptr) {
    if (raw_frame != nullptr) av_frame_free(&raw_frame);
    if (packet != nullptr) av_packet_free(&packet);
    return out;
  }
  std::unique_ptr<AVFrame, void (*)(AVFrame*)> frame(
      raw_frame, [](AVFrame* f) { av_frame_free(&f); });
  std::unique_ptr<AVPacket, void (*)(AVPacket*)> pkt(
      packet, [](AVPacket* p) { av_packet_free(&p); });

  double squared_sum = 0.0;
  double ssim_sum = 0.0;
  std::uint64_t ssim_windows = 0;
  std::uint64_t pixel_count = 0;
  SwsContext* raw_scaler = nullptr;
  std::unique_ptr<SwsContext, void (*)(SwsContext*)> scaler(
      nullptr, [](SwsContext* s) { sws_freeContext(s); });

  const auto handle_frame = [&]() {
    if (out.frames >= static_cast<int>(frame_paths.size())) {
      return;
    }
    const std::filesystem::path& source_path = frame_paths[static_cast<std::size_t>(out.frames)];
    std::ifstream source_input(source_path, std::ios::binary);
    const std::string jpeg((std::istreambuf_iterator<char>(source_input)),
                           std::istreambuf_iterator<char>());
    const cv::Mat source = sentinel::evidence::decode_jpeg(jpeg);
    if (source.empty() || source.cols != frame->width || source.rows != frame->height) {
      return;
    }
    if (!scaler) {
      raw_scaler = sws_getContext(frame->width, frame->height,
                                  static_cast<AVPixelFormat>(frame->format), frame->width,
                                  frame->height, AV_PIX_FMT_BGR24, SWS_BILINEAR, nullptr,
                                  nullptr, nullptr);
      if (raw_scaler != nullptr) {
        scaler.reset(raw_scaler);
      }
    }
    if (!scaler) {
      return;
    }
    cv::Mat decoded(frame->height, frame->width, CV_8UC3);
    std::uint8_t* dst[4] = {decoded.data, nullptr, nullptr, nullptr};
    const int dst_stride[4] = {static_cast<int>(decoded.step[0]), 0, 0, 0};
    sws_scale(scaler.get(), frame->data, frame->linesize, 0, frame->height, dst, dst_stride);
    for (int y = 0; y < source.rows; ++y) {
      const std::uint8_t* srow = source.ptr<std::uint8_t>(y);
      const std::uint8_t* drow = decoded.ptr<std::uint8_t>(y);
      for (int x = 0; x < source.cols * 3; ++x) {
        const double diff = static_cast<double>(srow[x]) - static_cast<double>(drow[x]);
        squared_sum += diff * diff;
        ++pixel_count;
      }
    }
    // Uniform 8x8-window SSIM on grayscale luma (BT.601 weights).
    const auto luma = [](const cv::Mat& bgr) {
      cv::Mat gray(bgr.rows, bgr.cols, CV_32F);
      for (int y = 0; y < bgr.rows; ++y) {
        const std::uint8_t* row = bgr.ptr<std::uint8_t>(y);
        float* out_row = gray.ptr<float>(y);
        for (int x = 0; x < bgr.cols; ++x) {
          out_row[x] = 0.114F * row[x * 3] + 0.587F * row[x * 3 + 1] +
                       0.299F * row[x * 3 + 2];
        }
      }
      return gray;
    };
    const cv::Mat source_gray = luma(source);
    const cv::Mat decoded_gray = luma(decoded);
    constexpr int kWindow = 8;
    constexpr double c1 = (0.01 * 255.0) * (0.01 * 255.0);
    constexpr double c2 = (0.03 * 255.0) * (0.03 * 255.0);
    for (int y = 0; y + kWindow <= source.rows; y += 4) {
      for (int x = 0; x + kWindow <= source.cols; x += 4) {
        double sum_a = 0.0;
        double sum_b = 0.0;
        double sum_aa = 0.0;
        double sum_bb = 0.0;
        double sum_ab = 0.0;
        for (int wy = 0; wy < kWindow; ++wy) {
          const float* ra = source_gray.ptr<float>(y + wy);
          const float* rb = decoded_gray.ptr<float>(y + wy);
          for (int wx = 0; wx < kWindow; ++wx) {
            const double a = ra[x + wx];
            const double b = rb[x + wx];
            sum_a += a;
            sum_b += b;
            sum_aa += a * a;
            sum_bb += b * b;
            sum_ab += a * b;
          }
        }
        constexpr double n = static_cast<double>(kWindow * kWindow);
        const double mean_a = sum_a / n;
        const double mean_b = sum_b / n;
        const double var_a = sum_aa / n - mean_a * mean_a;
        const double var_b = sum_bb / n - mean_b * mean_b;
        const double cov = sum_ab / n - mean_a * mean_b;
        const double numerator = (2.0 * mean_a * mean_b + c1) * (2.0 * cov + c2);
        const double denominator = (mean_a * mean_a + mean_b * mean_b + c1) *
                                   (var_a + var_b + c2);
        ssim_sum += denominator > 0.0 ? numerator / denominator : 0.0;
        ++ssim_windows;
      }
    }
    ++out.frames;
  };

  for (;;) {
    const int read = av_read_frame(format.get(), pkt.get());
    if (read < 0) {
      break;
    }
    if (pkt->stream_index == video_index && avcodec_send_packet(codec.get(), pkt.get()) >= 0) {
      while (avcodec_receive_frame(codec.get(), frame.get()) == 0) {
        handle_frame();
      }
    }
    av_packet_unref(pkt.get());
  }
  if (avcodec_send_packet(codec.get(), nullptr) >= 0) {
    while (avcodec_receive_frame(codec.get(), frame.get()) == 0) {
      handle_frame();
    }
  }
  if (pixel_count > 0) {
    const double mse = squared_sum / static_cast<double>(pixel_count);
    out.psnr_db = mse > 0.0 ? 10.0 * std::log10(255.0 * 255.0 / mse) : 99.0;
  }
  if (ssim_windows > 0) {
    out.ssim = ssim_sum / static_cast<double>(ssim_windows);
  }
  return out;
}

void usage() {
  std::cerr << "usage: sentinel-clip-bench --frames-dir <dir> --output <file.mp4> [options]\n"
               "  --fps <n> (default 12)\n"
               "  --bits-per-pixel <double> (default 0.25)\n"
               "  --min-bitrate <bps> (default 400000)\n"
               "  --max-bitrate <bps> (default 4000000)\n"
               "  --gop-seconds <n> (default 2)\n"
               "  --profile constrained_baseline|main|high (default main)\n"
               "  --coder cabac|cavlc (default cabac)\n"
               "  --rc-mode quality|bitrate|buffer|timestamp (default quality)\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::filesystem::path frames_dir;
  std::filesystem::path output;
  int fps = 12;
  sentinel::evidence::OpenH264Tuning tuning;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value = [&](const char* flag) -> std::string {
      if (i + 1 >= argc) {
        usage();
        std::exit(2);
      }
      (void)flag;
      return argv[++i];
    };
    if (arg == "--frames-dir") {
      frames_dir = value(arg.c_str());
    } else if (arg == "--output") {
      output = value(arg.c_str());
    } else if (arg == "--fps") {
      fps = std::stoi(value(arg.c_str()));
    } else if (arg == "--bits-per-pixel") {
      tuning.bits_per_pixel = std::stod(value(arg.c_str()));
    } else if (arg == "--min-bitrate") {
      tuning.min_bitrate_bps = std::stoll(value(arg.c_str()));
    } else if (arg == "--max-bitrate") {
      tuning.max_bitrate_bps = std::stoll(value(arg.c_str()));
    } else if (arg == "--gop-seconds") {
      tuning.gop_seconds = std::stoi(value(arg.c_str()));
    } else if (arg == "--profile") {
      tuning.profile = value(arg.c_str());
    } else if (arg == "--coder") {
      tuning.coder = value(arg.c_str());
    } else if (arg == "--rc-mode") {
      tuning.rc_mode = value(arg.c_str());
    } else {
      usage();
      return 2;
    }
  }
  if (frames_dir.empty() || output.empty()) {
    usage();
    return 2;
  }
  std::vector<std::filesystem::path> frame_paths;
  for (const auto& entry : std::filesystem::directory_iterator(frames_dir)) {
    if (entry.is_regular_file() && entry.path().extension() == ".jpg") {
      frame_paths.push_back(entry.path());
    }
  }
  std::sort(frame_paths.begin(), frame_paths.end());
  if (frame_paths.empty()) {
    std::cerr << "no .jpg frames in " << frames_dir << "\n";
    return 2;
  }
  sentinel::evidence::ClipEncodeRequest request;
  request.output_path = output;
  request.fps = fps;
  request.frames.reserve(frame_paths.size());
  for (const auto& path : frame_paths) {
    sentinel::evidence::ClipFrame frame;
    frame.jpeg = read_file(path);
    request.frames.push_back(std::move(frame));
  }
  sentinel::evidence::FfmpegClipEncoder encoder(sentinel::evidence::ClipCodec::openh264, tuning);
  const std::clock_t cpu_start = std::clock();
  const auto wall_start = std::chrono::steady_clock::now();
  const auto encoded = encoder.encode(request);
  const auto wall_end = std::chrono::steady_clock::now();
  const std::clock_t cpu_end = std::clock();
  if (!encoded) {
    std::cerr << "encode failed: " << encoded.error().describe() << "\n";
    return 1;
  }
  const auto bytes = std::filesystem::file_size(*encoded);
  const double wall_ms =
      std::chrono::duration<double, std::milli>(wall_end - wall_start).count();
  const double cpu_ms = static_cast<double>(cpu_end - cpu_start) * 1000.0 / CLOCKS_PER_SEC;
  const Metrics metrics = measure_metrics(*encoded, frame_paths);
  ordered_json result;
  result["codec"] = encoder.codec_name();
  result["frames"] = request.frames.size();
  result["fps"] = fps;
  result["bytes"] = bytes;
  result["wall_ms"] = wall_ms;
  result["cpu_ms"] = cpu_ms;
  result["psnr_db_bgr"] = metrics.psnr_db;
  result["ssim_luma"] = metrics.ssim;
  result["metric_frames"] = metrics.frames;
  result["bits_per_pixel"] = tuning.bits_per_pixel;
  result["min_bitrate_bps"] = tuning.min_bitrate_bps;
  result["max_bitrate_bps"] = tuning.max_bitrate_bps;
  result["gop_seconds"] = tuning.gop_seconds;
  result["profile"] = tuning.profile;
  result["coder"] = tuning.coder;
  result["rc_mode"] = tuning.rc_mode;
  result["output"] = encoded->string();
  std::cout << result.dump(2) << "\n";
  return 0;
}
