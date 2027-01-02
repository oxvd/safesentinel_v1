#include "core/metrics.hpp"

#include <gtest/gtest.h>

#include <limits>
#include <string>
#include <thread>
#include <vector>

using sentinel::core::MetricLabels;
using sentinel::core::MetricsRegistry;

TEST(MetricsRegistryTest, CountersAreLabelAware) {
  MetricsRegistry registry;
  EXPECT_EQ(registry.counter("missing"), 0);
  registry.increment("frames_decoded");
  registry.increment("frames_decoded", 4);
  registry.increment("frames_decoded", MetricLabels{{"camera_id", "cam_a"}}, 3);
  registry.increment("frames_decoded", MetricLabels{{"camera_id", "cam_b"}});
  EXPECT_EQ(registry.counter("frames_decoded"), 5);
  EXPECT_EQ(registry.counter("frames_decoded", MetricLabels{{"camera_id", "cam_a"}}), 3);
  EXPECT_EQ(registry.counter("frames_decoded", MetricLabels{{"camera_id", "cam_b"}}), 1);
  EXPECT_EQ(registry.counter("frames_decoded", MetricLabels{{"camera_id", "cam_c"}}), 0);
}

TEST(MetricsRegistryTest, GaugesOverwriteAndIgnoreNonFinite) {
  MetricsRegistry registry;
  EXPECT_FALSE(registry.gauge("queue_depth").has_value());
  registry.set_gauge("queue_depth", 3.0);
  EXPECT_EQ(registry.gauge("queue_depth").value(), 3.0);
  registry.set_gauge("queue_depth", 1.0);
  EXPECT_EQ(registry.gauge("queue_depth").value(), 1.0);
  registry.set_gauge("queue_depth", std::numeric_limits<double>::quiet_NaN());
  EXPECT_EQ(registry.gauge("queue_depth").value(), 1.0);
  registry.set_gauge("queue_depth", MetricLabels{{"camera_id", "cam_a"}}, 9.0);
  EXPECT_EQ(registry.gauge("queue_depth", MetricLabels{{"camera_id", "cam_a"}}).value(), 9.0);
}

TEST(MetricsRegistryTest, HistogramComputesNearestRankPercentiles) {
  MetricsRegistry registry;
  EXPECT_FALSE(registry.histogram("detect_latency_ms").has_value());
  for (int i = 1; i <= 100; ++i) {
    registry.observe("detect_latency_ms", static_cast<double>(i));
  }
  const auto summary = registry.histogram("detect_latency_ms");
  ASSERT_TRUE(summary.has_value());
  EXPECT_EQ(summary->count, 100U);
  EXPECT_DOUBLE_EQ(summary->sum, 5050.0);
  EXPECT_DOUBLE_EQ(summary->min, 1.0);
  EXPECT_DOUBLE_EQ(summary->max, 100.0);
  EXPECT_DOUBLE_EQ(summary->p50, 50.0);
  EXPECT_DOUBLE_EQ(summary->p95, 95.0);
  EXPECT_DOUBLE_EQ(summary->p99, 99.0);
}

TEST(MetricsRegistryTest, HistogramKeepsBoundedRecentSampleWindow) {
  MetricsRegistry registry(4);
  for (int i = 1; i <= 6; ++i) {
    registry.observe("latency", static_cast<double>(i));
  }
  const auto summary = registry.histogram("latency");
  ASSERT_TRUE(summary.has_value());
  EXPECT_EQ(summary->count, 6U);
  EXPECT_DOUBLE_EQ(summary->sum, 21.0);
  EXPECT_DOUBLE_EQ(summary->min, 1.0);
  EXPECT_DOUBLE_EQ(summary->max, 6.0);
  // Window holds the newest four samples: [3, 4, 5, 6].
  EXPECT_DOUBLE_EQ(summary->p50, 4.0);
  EXPECT_DOUBLE_EQ(summary->p95, 6.0);
  EXPECT_DOUBLE_EQ(summary->p99, 6.0);
}

TEST(MetricsRegistryTest, HistogramIgnoresNonFiniteValues) {
  MetricsRegistry registry;
  registry.observe("latency", std::numeric_limits<double>::quiet_NaN());
  registry.observe("latency", std::numeric_limits<double>::infinity());
  EXPECT_FALSE(registry.histogram("latency").has_value());
  registry.observe("latency", 2.5);
  const auto summary = registry.histogram("latency");
  ASSERT_TRUE(summary.has_value());
  EXPECT_EQ(summary->count, 1U);
  EXPECT_DOUBLE_EQ(summary->sum, 2.5);
  EXPECT_DOUBLE_EQ(summary->p50, 2.5);
  EXPECT_DOUBLE_EQ(summary->p95, 2.5);
  EXPECT_DOUBLE_EQ(summary->p99, 2.5);
}

TEST(MetricsRegistryTest, SnapshotJsonContainsCanonicalSeriesKeys) {
  MetricsRegistry registry;
  registry.increment("frames_decoded", MetricLabels{{"camera_id", "cam_a"}}, 7);
  registry.set_gauge("queue_depth", 2.5);
  registry.observe("detect_latency_ms",
                   MetricLabels{{"zone_id", "z1"}, {"camera_id", "cam_a"}}, 10.0);
  registry.observe("detect_latency_ms",
                   MetricLabels{{"zone_id", "z1"}, {"camera_id", "cam_a"}}, 20.0);

  const nlohmann::ordered_json snapshot = registry.snapshot_json();
  const nlohmann::json parsed = nlohmann::json::parse(snapshot.dump());
  EXPECT_EQ(parsed.at("counters").at("frames_decoded{camera_id=cam_a}"), 7);
  EXPECT_DOUBLE_EQ(parsed.at("gauges").at("queue_depth").get<double>(), 2.5);
  const auto& histogram = parsed.at("histograms").at("detect_latency_ms{camera_id=cam_a,zone_id=z1}");
  EXPECT_EQ(histogram.at("count"), 2);
  EXPECT_DOUBLE_EQ(histogram.at("sum").get<double>(), 30.0);
  EXPECT_DOUBLE_EQ(histogram.at("max").get<double>(), 20.0);
}

TEST(MetricsRegistryTest, EscapesLabelsToPreventSeriesKeyCollisions) {
  const MetricLabels first{{"a", "b,c=d"}};
  const MetricLabels second{{"a", "b"}, {"c", "d"}};
  EXPECT_NE(MetricsRegistry::series_key("m", first),
            MetricsRegistry::series_key("m", second));
  EXPECT_EQ(MetricsRegistry::series_key("m", first), "m{a=b\\,c\\=d}");
  EXPECT_EQ(MetricsRegistry::series_key("m", MetricLabels{{"k", "line\nbreak"}}),
            "m{k=line\\nbreak}");

  MetricsRegistry registry;
  registry.increment("m", first, 5);
  registry.increment("m", second, 7);
  EXPECT_EQ(registry.counter("m", first), 5);
  EXPECT_EQ(registry.counter("m", second), 7);
  const nlohmann::json snapshot = nlohmann::json::parse(registry.snapshot_json().dump());
  EXPECT_EQ(snapshot.at("counters").size(), 2U);
  EXPECT_EQ(snapshot.at("counters").at("m{a=b\\,c\\=d}"), 5);
  EXPECT_EQ(snapshot.at("counters").at("m{a=b,c=d}"), 7);
}

TEST(MetricsRegistryTest, BoundsSeriesCardinalityAcrossMetricTypes) {
  MetricsRegistry registry(8, 3);
  registry.increment("c", MetricLabels{{"id", "1"}});
  registry.increment("c", MetricLabels{{"id", "1"}}, 2);  // existing series allowed
  registry.set_gauge("g", MetricLabels{{"id", "2"}}, 1.0);
  registry.observe("h", MetricLabels{{"id", "3"}}, 1.0);
  EXPECT_EQ(registry.dropped_series_count(), 0U);

  // Cap reached: new series in any map are dropped, existing still update.
  registry.increment("c", MetricLabels{{"id", "4"}}, 9);
  registry.set_gauge("g", MetricLabels{{"id", "5"}}, 2.0);
  registry.observe("h", MetricLabels{{"id", "6"}}, 3.0);
  registry.increment("c", MetricLabels{{"id", "1"}});
  EXPECT_EQ(registry.dropped_series_count(), 3U);
  EXPECT_EQ(registry.counter("c", MetricLabels{{"id", "1"}}), 4);
  EXPECT_EQ(registry.counter("c", MetricLabels{{"id", "4"}}), 0);
  EXPECT_FALSE(registry.gauge("g", MetricLabels{{"id", "5"}}).has_value());
  EXPECT_FALSE(registry.histogram("h", MetricLabels{{"id", "6"}}).has_value());
  EXPECT_TRUE(registry.histogram("h", MetricLabels{{"id", "3"}}).has_value());

  const nlohmann::json snapshot = nlohmann::json::parse(registry.snapshot_json().dump());
  EXPECT_EQ(snapshot.at("counters").size(), 1U);
  EXPECT_EQ(snapshot.at("gauges").size(), 1U);
  EXPECT_EQ(snapshot.at("histograms").size(), 1U);

  registry.reset();
  EXPECT_EQ(registry.dropped_series_count(), 0U);
  registry.increment("c", MetricLabels{{"id", "7"}});
  EXPECT_EQ(registry.counter("c", MetricLabels{{"id", "7"}}), 1);
}

TEST(MetricsRegistryTest, ClampsHistogramSampleWindowToHardLimit) {
  MetricsRegistry registry(1'000'000);
  const std::size_t total = MetricsRegistry::kMaxHistogramSamples + 10;
  for (std::size_t i = 1; i <= total; ++i) {
    registry.observe("latency", static_cast<double>(i));
  }
  const auto summary = registry.histogram("latency");
  ASSERT_TRUE(summary.has_value());
  EXPECT_EQ(summary->count, total);
  // Window holds the newest kMaxHistogramSamples samples:
  // [11, 12, ..., 4106]; nearest-rank p50 = 11 + 2047 = 2058.
  EXPECT_DOUBLE_EQ(summary->p50, 11.0 + static_cast<double>(MetricsRegistry::kMaxHistogramSamples / 2 - 1));
}

TEST(MetricsRegistryTest, ConcurrentIncrementsAreExact) {
  MetricsRegistry registry;
  constexpr int kThreads = 8;
  constexpr int kIterations = 5000;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&registry] {
      for (int i = 0; i < kIterations; ++i) {
        registry.increment("frames_analyzed", MetricLabels{{"camera_id", "cam_a"}});
        if (i % 50 == 0) {
          registry.observe("latency", MetricLabels{{"camera_id", "cam_a"}}, 1.0);
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(registry.counter("frames_analyzed", MetricLabels{{"camera_id", "cam_a"}}),
            kThreads * kIterations);
  const auto summary = registry.histogram("latency", MetricLabels{{"camera_id", "cam_a"}});
  ASSERT_TRUE(summary.has_value());
  EXPECT_EQ(summary->count, static_cast<std::uint64_t>(kThreads * (kIterations / 50)));
}

TEST(MetricsRegistryTest, ResetClearsAllSeries) {
  MetricsRegistry registry;
  registry.increment("c");
  registry.set_gauge("g", 1.0);
  registry.observe("h", 2.0);
  registry.reset();
  EXPECT_EQ(registry.counter("c"), 0);
  EXPECT_FALSE(registry.gauge("g").has_value());
  EXPECT_FALSE(registry.histogram("h").has_value());
}
