#include "api/preview_hub.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

#include <opencv2/core.hpp>

#include "evidence/overlay.hpp"
#include "vision/privacy_mask.hpp"

using sentinel::api::LiveFrame;
using sentinel::api::PreviewHub;
using sentinel::api::render_live_jpeg;
using sentinel::geom::Point;
using sentinel::vision::PrivacyMaskDefinition;

TEST(PreviewHubLiveTest, WaitsForNewFramesAndTracksViewers) {
  PreviewHub hub;
  hub.add_live_viewer("cam1");
  EXPECT_TRUE(hub.live_wanted("cam1"));
  EXPECT_EQ(hub.live_viewers("cam1"), 1);
  EXPECT_FALSE(hub.live_wanted("cam2"));

  std::string jpeg_a = "frame-a";
  hub.publish_live("cam1", jpeg_a, 640, 360, 1000);
  LiveFrame frame;
  ASSERT_TRUE(hub.wait_live("cam1", 0, 50, frame));
  EXPECT_EQ(frame.seq, 1U);
  EXPECT_EQ(frame.jpeg, "frame-a");
  EXPECT_EQ(frame.width, 640);
  EXPECT_EQ(frame.height, 360);
  EXPECT_EQ(frame.captured_wall_ms, 1000);

  // No new frame -> wait times out without returning the same frame again.
  EXPECT_FALSE(hub.wait_live("cam1", frame.seq, 10, frame));
  LiveFrame latest;
  EXPECT_FALSE(hub.live_frame_after("cam1", frame.seq, latest));
  hub.publish_live("cam1", std::string("frame-b"), 640, 360, 2000);
  ASSERT_TRUE(hub.live_frame_after("cam1", frame.seq, latest));
  EXPECT_EQ(latest.seq, 2U);
  EXPECT_EQ(latest.jpeg, "frame-b");

  hub.add_live_viewer("cam1");
  EXPECT_EQ(hub.live_viewers("cam1"), 2);
  hub.remove_live_viewer("cam1");
  EXPECT_EQ(hub.live_viewers("cam1"), 1);
  hub.remove_live_viewer("cam1");
  EXPECT_EQ(hub.live_viewers("cam1"), 0);
  EXPECT_FALSE(hub.live_wanted("cam1"));
}

TEST(PreviewHubLiveTest, PublishesAndShutdownWakesWaiters) {
  PreviewHub hub;
  hub.add_live_viewer("cam1");
  hub.publish_overlay("cam1", R"({"boxes":[]})");
  const auto overlay = hub.overlay("cam1");
  ASSERT_TRUE(overlay.has_value());
  EXPECT_EQ(*overlay, R"({"boxes":[]})");

  bool wait_result = true;
  std::thread waiter([&] {
    LiveFrame frame;
    wait_result = hub.wait_live("cam1", 0, 2000, frame);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  hub.shutdown();
  waiter.join();
  EXPECT_FALSE(wait_result);
  EXPECT_FALSE(hub.live_wanted("cam1"));
}

TEST(PreviewHubLiveTest, CleanLiveFrameAppliesPrivacyMaskAndResizes) {
  cv::Mat frame(90, 160, CV_8UC3, cv::Scalar(10, 20, 200));
  PrivacyMaskDefinition mask;
  mask.id = "left";
  mask.polygon = {Point{0.0F, 0.0F}, Point{0.5F, 0.0F}, Point{0.5F, 1.0F}, Point{0.0F, 1.0F}};
  mask.exclude_from_evidence = true;

  const std::string jpeg = render_live_jpeg(frame, {mask}, /*max_width=*/80, /*quality=*/80);
  ASSERT_FALSE(jpeg.empty());
  const cv::Mat decoded = sentinel::evidence::decode_jpeg(std::string_view(jpeg));
  ASSERT_EQ(decoded.cols, 80);
  ASSERT_EQ(decoded.rows, 45);
  const cv::Vec3b masked = decoded.at<cv::Vec3b>(22, 5);
  const cv::Vec3b visible = decoded.at<cv::Vec3b>(22, 70);
  EXPECT_LT(masked[0], 20);
  EXPECT_LT(masked[1], 20);
  EXPECT_LT(masked[2], 20);
  EXPECT_GT(visible[2], 150);
  EXPECT_LT(visible[0], 50);
}
