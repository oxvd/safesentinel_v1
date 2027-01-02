#include "baseline/baseline_service.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "geom/polygon.hpp"
#include "store/migrations.hpp"
#include "store/sqlite.hpp"

namespace {

using namespace sentinel::baseline;
using sentinel::geom::Point;
using sentinel::geom::Polygon;
using sentinel::store::Database;
using sentinel::store::migrate;

constexpr std::int64_t kMinuteMs = 60'000;
constexpr std::int64_t kDayMs = 86'400'000;
constexpr std::int64_t kEpochMs = 1'767'225'600'000;  // 2026-01-01T00:00:00Z (Thursday)

class TempDb {
 public:
  explicit TempDb(const std::string& tag) {
    std::random_device device;
    const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            ("sentinel_baseline_" + tag + "_" + std::to_string(stamp) + "_" +
             std::to_string(device()) + ".db");
    auto opened = Database::open(path_);
    if (!opened) {
      throw std::runtime_error(opened.error().describe());
    }
    db_ = std::make_unique<Database>(std::move(opened.value()));
    const auto migrated = migrate(*db_);
    if (!migrated) {
      throw std::runtime_error(migrated.error().describe());
    }
  }
  ~TempDb() {
    if (db_) {
      (void)db_->close();
    }
    std::error_code ec;
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
      std::filesystem::remove(path_.string() + suffix, ec);
    }
  }
  TempDb(const TempDb&) = delete;
  TempDb& operator=(const TempDb&) = delete;

  [[nodiscard]] Database& db() { return *db_; }

 private:
  std::filesystem::path path_;
  std::unique_ptr<Database> db_;
};

Polygon bay_polygon(float shift = 0.0F) {
  return Polygon{Point{0.4F + shift, 0.3F}, Point{0.9F, 0.3F}, Point{0.9F, 0.9F},
                 Point{0.4F + shift, 0.9F}};
}

BaselineConfig default_config() {
  BaselineConfig config;
  config.enabled = true;
  config.warmup_days = 7;
  config.bucket_minutes = 1.0;
  config.min_samples_per_bucket = 12;
  config.z_threshold = 3.5;
  config.sigma_floor_ratio = 0.1;
  config.sigma_floor_min = 0.5;
  config.ewma_alpha = 0.05;
  return config;
}

BaselineZoneConfig make_zone(const std::string& zone_id, const Polygon& polygon,
                             bool enabled = true) {
  BaselineZoneConfig zone;
  zone.camera_id = "cam_1";
  zone.zone_id = zone_id;
  zone.zone_name = "Loading Bay";
  zone.polygon = polygon;
  zone.classes = {"person"};
  zone.zone_hash = compute_zone_hash(zone.zone_id, zone.polygon, zone.classes);
  zone.enabled = enabled;
  return zone;
}

BaselineCameraConfig make_camera(const BaselineConfig& config, const Polygon& polygon,
                                 const std::string& zone_id = "bay", bool zone_enabled = true) {
  BaselineCameraConfig camera;
  camera.camera_id = "cam_1";
  camera.timezone = "UTC";
  camera.config = config;
  camera.zones.push_back(make_zone(zone_id, polygon, zone_enabled));
  return camera;
}

BaselineWindowObservation make_observation(const std::string& zone_id, const std::string& hash,
                                           std::int64_t start_ms, int count, double dwell = 0.0,
                                           double speed = 0.01) {
  BaselineWindowObservation obs;
  obs.camera_id = "cam_1";
  obs.zone_id = zone_id;
  obs.class_name = "person";
  obs.zone_hash = hash;
  obs.window_start_utc_ms = start_ms;
  obs.window_end_utc_ms = start_ms + kMinuteMs;
  obs.object_count = count;
  obs.max_dwell_seconds = dwell;
  obs.mean_speed = speed;
  return obs;
}

BaselineServiceOptions make_service_options(Database& db, const BaselineCameraConfig& camera,
                                            std::int64_t* clock_ms) {
  BaselineServiceOptions options;
  options.db = &db;
  options.site_timezone = "UTC";
  options.config = camera.config;
  options.cameras.emplace(camera.camera_id, camera);
  options.background = false;
  options.retention_days = 400;
  options.now_utc_ms = [clock_ms] { return *clock_ms; };
  return options;
}

TEST(BaselineServiceTest, ColdStartIsSilentAndWarmedBucketFiresOnSpike) {
  TempDb temp("sim");
  const BaselineConfig config = default_config();
  const BaselineCameraConfig camera = make_camera(config, bay_polygon());
  const std::string hash = camera.zones[0].zone_hash;
  std::int64_t now_ms = kEpochMs;

  {
    BaselineService service(make_service_options(temp.db(), camera, &now_ms));
    ASSERT_TRUE(service.start().ok());

    bool cold_spike_seen = false;
    for (int minute = 0; minute < 7 * 1440; ++minute) {
      const std::int64_t start = kEpochMs + static_cast<std::int64_t>(minute) * kMinuteMs;
      now_ms = start;
      const bool spike = minute == 2 * 1440 + 5 * 60;  // day 2, 05:00 (bucket not used later)
      const auto evaluations = service.commit_window(
          make_observation("bay", hash, start, spike ? 50 : 2), start + kMinuteMs);
      ASSERT_EQ(evaluations.size(), 3U);
      for (const auto& evaluation : evaluations) {
        EXPECT_FALSE(evaluation.warmed_up) << "minute " << minute;
        EXPECT_FALSE(evaluation.at_boundary == false);
        EXPECT_DOUBLE_EQ(evaluation.s_b, 0.0);
      }
      if (spike) {
        cold_spike_seen = true;
        const auto it = std::find_if(evaluations.begin(), evaluations.end(),
                                     [](const auto& e) { return e.metric == "count"; });
        ASSERT_NE(it, evaluations.end());
        EXPECT_DOUBLE_EQ(it->observed, 50.0);
        EXPECT_DOUBLE_EQ(it->min_absolute_delta, 1.0);
      }
    }
    EXPECT_TRUE(cold_spike_seen);
    service.flush();
    service.stop();
  }

  // Restart on the same DB: warm-up state survives, so the day-7 spike fires.
  now_ms = kEpochMs + 7 * kDayMs;
  {
    BaselineService service(make_service_options(temp.db(), camera, &now_ms));
    ASSERT_TRUE(service.start().ok());
    const BaselineCoverageReport before = service.coverage();
    ASSERT_EQ(before.entries.size(), 1U);
    EXPECT_EQ(before.entries[0].state, "warmed");
    EXPECT_EQ(before.entries[0].warmup_day, 7);
    EXPECT_EQ(before.entries[0].buckets_expected, 168);
    EXPECT_EQ(before.entries[0].buckets, 168);
    EXPECT_EQ(before.entries[0].buckets_warmed, 168);
    EXPECT_DOUBLE_EQ(before.entries[0].coverage, 1.0);
    EXPECT_EQ(before.entries[0].samples, 60U);
    EXPECT_DOUBLE_EQ(before.coverage, 1.0);

    const std::int64_t start = kEpochMs + 7 * kDayMs;  // same dow/hour as day 0 00:00
    const auto evaluations =
        service.commit_window(make_observation("bay", hash, start, 50), start + kMinuteMs);
    ASSERT_EQ(evaluations.size(), 3U);
    const auto count_it = std::find_if(evaluations.begin(), evaluations.end(),
                                       [](const auto& e) { return e.metric == "count"; });
    ASSERT_NE(count_it, evaluations.end());
    EXPECT_TRUE(count_it->warmed_up);
    EXPECT_TRUE(count_it->at_boundary);
    EXPECT_DOUBLE_EQ(count_it->observed, 50.0);
    EXPECT_NEAR(count_it->mean, 2.0, 1e-9);
    EXPECT_NEAR(count_it->sigma, 0.5, 1e-9);
    EXPECT_NEAR(count_it->z, 96.0, 1e-6);
    EXPECT_NEAR(count_it->s_b, 1.0, 1e-12);

    const auto dwell_it = std::find_if(evaluations.begin(), evaluations.end(),
                                       [](const auto& e) { return e.metric == "dwell"; });
    ASSERT_NE(dwell_it, evaluations.end());
    EXPECT_TRUE(dwell_it->warmed_up);
    EXPECT_FALSE(dwell_it->observed - dwell_it->mean >= dwell_it->min_absolute_delta);

    service.flush();
    const auto reset = service.reset("all");
    ASSERT_TRUE(reset.ok()) << reset.error().describe();
    EXPECT_EQ(reset.value().meta_rows, 1);
    EXPECT_GE(reset.value().stats_rows, 168);
    EXPECT_GE(reset.value().window_rows, 7 * 1440);
    const BaselineCoverageReport after_reset = service.coverage();
    ASSERT_EQ(after_reset.entries.size(), 1U);
    EXPECT_EQ(after_reset.entries[0].state, "warming_up");
    EXPECT_EQ(after_reset.entries[0].buckets, 0);
    EXPECT_EQ(after_reset.entries[0].buckets_warmed, 0);
    EXPECT_EQ(after_reset.entries[0].warmup_day, 0);
    EXPECT_DOUBLE_EQ(after_reset.entries[0].coverage, 0.0);

    // After reset the next window is cold start again.
    const auto cold = service.commit_window(
        make_observation("bay", hash, start + kMinuteMs, 50), start + 2 * kMinuteMs);
    ASSERT_EQ(cold.size(), 3U);
    for (const auto& evaluation : cold) {
      EXPECT_FALSE(evaluation.warmed_up);
      EXPECT_DOUBLE_EQ(evaluation.s_b, 0.0);
    }
    service.stop();
  }
}

TEST(BaselineServiceTest, ZoneHashChangeDropsOldBuckets) {
  TempDb temp("zonehash");
  BaselineConfig config = default_config();
  config.warmup_days = 0;
  config.min_samples_per_bucket = 1;
  BaselineCameraConfig camera1 = make_camera(config, bay_polygon());
  const std::string hash1 = camera1.zones[0].zone_hash;
  std::int64_t now_ms = kEpochMs;

  BaselineRepo repo(temp.db());
  {
    BaselineService service(make_service_options(temp.db(), camera1, &now_ms));
    ASSERT_TRUE(service.start().ok());
    const auto evaluations = service.commit_window(
        make_observation("bay", hash1, kEpochMs, 3), kEpochMs + kMinuteMs);
    ASSERT_EQ(evaluations.size(), 3U);
    service.flush();
    ASSERT_EQ(repo.list_stats("cam_1", "bay", "person", hash1).value().size(), 1U);
    EXPECT_TRUE(repo.get_meta("cam_1", "bay", "person", hash1).value().has_value());

    BaselineCameraConfig camera2 = make_camera(config, bay_polygon(0.05F));
    const std::string hash2 = camera2.zones[0].zone_hash;
    ASSERT_NE(hash1, hash2);
    service.reconfigure(config, 400, {{"cam_1", camera2}}, "UTC");

    // Stale observations carrying the old hash are ignored.
    EXPECT_TRUE(
        service.commit_window(make_observation("bay", hash1, kEpochMs + kMinuteMs, 3),
                              kEpochMs + 2 * kMinuteMs)
            .empty());

    // The new hash cold-starts and deletes the old geometry's buckets/windows.
    const auto fresh = service.commit_window(
        make_observation("bay", hash2, kEpochMs + kMinuteMs, 4), kEpochMs + 2 * kMinuteMs);
    ASSERT_EQ(fresh.size(), 3U);
    for (const auto& evaluation : fresh) {
      EXPECT_FALSE(evaluation.warmed_up);
    }
    service.flush();
    EXPECT_TRUE(repo.list_stats("cam_1", "bay", "person", hash1).value().empty());
    EXPECT_FALSE(repo.get_meta("cam_1", "bay", "person", hash1).value().has_value());
    EXPECT_EQ(repo.list_stats("cam_1", "bay", "person", hash2).value().size(), 1U);
    EXPECT_TRUE(repo.get_meta("cam_1", "bay", "person", hash2).value().has_value());
    service.stop();
  }
}

TEST(BaselineServiceTest, CoverageReportsDisabledZonesAndWarmingDay) {
  TempDb temp("coverage");
  BaselineConfig config = default_config();
  BaselineCameraConfig camera = make_camera(config, bay_polygon());
  camera.zones.push_back(make_zone("lane", bay_polygon(0.02F), false));
  std::int64_t now_ms = kEpochMs + 2 * kDayMs + 5 * 60'000;
  BaselineService service(make_service_options(temp.db(), camera, &now_ms));
  ASSERT_TRUE(service.start().ok());

  const std::string hash = camera.zones[0].zone_hash;
  // One hour of data: first_seen = day 0 00:00; at day 2 + 5 min -> day 3/7.
  for (int minute = 0; minute < 60; ++minute) {
    const std::int64_t start = kEpochMs + static_cast<std::int64_t>(minute) * kMinuteMs;
    (void)service.commit_window(make_observation("bay", hash, start, 1), start + kMinuteMs);
  }
  const BaselineCoverageReport report = service.coverage();
  ASSERT_EQ(report.entries.size(), 2U);
  EXPECT_EQ(report.entries[0].zone_id, "bay");
  EXPECT_EQ(report.entries[0].state, "warming_up");
  EXPECT_EQ(report.entries[0].warmup_days, 7);
  EXPECT_EQ(report.entries[0].warmup_day, 3);
  EXPECT_EQ(report.entries[0].buckets, 1);
  EXPECT_EQ(report.entries[0].buckets_expected, 168);
  EXPECT_EQ(report.entries[0].buckets_warmed, 0);
  EXPECT_EQ(report.entries[0].samples, 60U);
  EXPECT_TRUE(report.entries[0].first_seen_utc.has_value());
  EXPECT_DOUBLE_EQ(report.coverage, 0.0);

  EXPECT_EQ(report.entries[1].zone_id, "lane");
  EXPECT_EQ(report.entries[1].state, "disabled");
  EXPECT_EQ(report.entries[1].warmup_day, 0);
  EXPECT_DOUBLE_EQ(report.entries[1].coverage, 0.0);
  service.stop();
}

TEST(BaselineServiceTest, SiteHolidaysAreExcludedFromBaselineUpdates) {
  TempDb temp("holiday");
  BaselineConfig config = default_config();
  config.warmup_days = 0;
  config.min_samples_per_bucket = 1;
  BaselineCameraConfig camera = make_camera(config, bay_polygon());
  camera.holidays = {"2026-01-01"};
  const std::string hash = camera.zones[0].zone_hash;
  std::int64_t now_ms = kEpochMs;
  BaselineService service(make_service_options(temp.db(), camera, &now_ms));
  ASSERT_TRUE(service.start().ok());

  // 2026-01-01 is a configured site holiday: no scoring, no folding.
  const auto holiday = service.commit_window(make_observation("bay", hash, kEpochMs, 5),
                                             kEpochMs + kMinuteMs);
  EXPECT_TRUE(holiday.empty());
  BaselineCoverageReport report = service.coverage();
  ASSERT_EQ(report.entries.size(), 1U);
  EXPECT_EQ(report.entries[0].buckets, 0);
  EXPECT_EQ(report.entries[0].samples, 0U);

  // The next day is learned normally.
  const std::int64_t next_day = kEpochMs + kDayMs;
  const auto normal =
      service.commit_window(make_observation("bay", hash, next_day, 2), next_day + kMinuteMs);
  ASSERT_EQ(normal.size(), 3U);
  report = service.coverage();
  EXPECT_EQ(report.entries[0].buckets, 1);
  EXPECT_EQ(report.entries[0].samples, 1U);
  service.stop();
}

TEST(BaselineServiceTest, RejectsNonFiniteObservations) {
  TempDb temp("nonfinite");
  BaselineConfig config = default_config();
  BaselineCameraConfig camera = make_camera(config, bay_polygon());
  const std::string hash = camera.zones[0].zone_hash;
  std::int64_t now_ms = kEpochMs;
  BaselineService service(make_service_options(temp.db(), camera, &now_ms));
  ASSERT_TRUE(service.start().ok());

  const double nan = std::numeric_limits<double>::quiet_NaN();
  const auto rejected =
      service.commit_window(make_observation("bay", hash, kEpochMs, 3, nan, 0.1),
                            kEpochMs + kMinuteMs);
  EXPECT_TRUE(rejected.empty());
  const BaselineCoverageReport after_bad = service.coverage();
  ASSERT_EQ(after_bad.entries.size(), 1U);
  EXPECT_EQ(after_bad.entries[0].buckets, 0);

  const auto ok = service.commit_window(make_observation("bay", hash, kEpochMs, 3), kEpochMs + kMinuteMs);
  ASSERT_EQ(ok.size(), 3U);
  const BaselineCoverageReport report = service.coverage();
  ASSERT_EQ(report.entries.size(), 1U);
  EXPECT_EQ(report.entries[0].buckets, 1);
  EXPECT_EQ(report.entries[0].samples, 1U);
  service.stop();
}

TEST(BaselineServiceTest, RetentionPruningInvalidatesInMemoryBuckets) {
  TempDb temp("prune_memory");
  BaselineConfig config = default_config();
  config.warmup_days = 0;
  config.min_samples_per_bucket = 1;
  BaselineCameraConfig camera = make_camera(config, bay_polygon());
  const std::string hash = camera.zones[0].zone_hash;
  std::int64_t now_ms = kEpochMs;
  BaselineServiceOptions options = make_service_options(temp.db(), camera, &now_ms);
  options.retention_days = 1;
  BaselineService service(std::move(options));
  ASSERT_TRUE(service.start().ok());

  for (int i = 0; i < 3; ++i) {
    const auto evaluations = service.commit_window(
        make_observation("bay", hash, kEpochMs + static_cast<std::int64_t>(i) * kMinuteMs, 2),
        kEpochMs + static_cast<std::int64_t>(i + 1) * kMinuteMs);
    ASSERT_EQ(evaluations.size(), 3U);
  }
  service.flush();
  BaselineRepo repo(temp.db());
  BaselineBucketKey key;
  key.camera_id = "cam_1";
  key.zone_id = "bay";
  key.class_name = "person";
  key.dow_local = 3;  // Thursday 2026-01-01
  key.hour_local = 0;
  key.zone_hash = hash;
  auto before = repo.get_stats(key);
  ASSERT_TRUE(before.ok() && before.value().has_value());
  EXPECT_EQ(before.value()->n, 3U);

  // Advance past retention_days=1 (and before daily drift hour 03:00 UTC).
  now_ms = kEpochMs + 2 * kDayMs + 2 * 3'600'000;
  service.run_maintenance(now_ms);
  auto pruned = repo.get_stats(key);
  ASSERT_TRUE(pruned.ok());
  EXPECT_FALSE(pruned.value().has_value());

  // The cached bucket must be gone: the next sample starts from n=0.
  const auto evaluations =
      service.commit_window(make_observation("bay", hash, kEpochMs, 5), now_ms + kMinuteMs);
  ASSERT_EQ(evaluations.size(), 3U);
  for (const auto& evaluation : evaluations) {
    EXPECT_EQ(evaluation.samples, 0U);
  }
  service.flush();
  auto after = repo.get_stats(key);
  ASSERT_TRUE(after.ok() && after.value().has_value());
  EXPECT_EQ(after.value()->n, 1U);
  service.stop();
}

TEST(BaselineServiceTest, MetadataReadErrorSkipsObservationWithoutReset) {
  TempDb temp("meta_error");
  BaselineConfig config = default_config();
  BaselineCameraConfig old_camera = make_camera(config, bay_polygon());
  const std::string old_hash = old_camera.zones[0].zone_hash;
  BaselineCameraConfig new_camera = make_camera(config, bay_polygon(0.05F));
  const std::string new_hash = new_camera.zones[0].zone_hash;
  ASSERT_NE(old_hash, new_hash);

  BaselineRepo repo(temp.db());
  BaselineBucketKey key;
  key.camera_id = "cam_1";
  key.zone_id = "bay";
  key.class_name = "person";
  key.dow_local = 3;
  key.hour_local = 0;
  key.zone_hash = old_hash;
  BaselineStatsRow old_stats;
  old_stats.key = key;
  old_stats.n = 50;
  old_stats.count_mean = 2.0;
  old_stats.updated_at_utc = "2026-01-01T01:00:00.000Z";
  ASSERT_TRUE(repo.upsert_stats(old_stats).ok());
  BaselineMetaRow old_meta;
  old_meta.camera_id = "cam_1";
  old_meta.zone_id = "bay";
  old_meta.class_name = "person";
  old_meta.zone_hash = old_hash;
  old_meta.first_seen_utc = "2026-01-01T00:00:00.000Z";
  ASSERT_TRUE(repo.upsert_meta(old_meta).ok());
  ASSERT_TRUE(repo
                  .insert_window(BaselineWindowRow{"cam_1", "bay", "person",
                                                   "2026-01-01T00:00:00.000Z", 2, 0.0, 0.01})
                  .ok());

  std::int64_t now_ms = kEpochMs;
  BaselineService service(make_service_options(temp.db(), new_camera, &now_ms));
  ASSERT_TRUE(service.start().ok());

  // Simulate a transient metadata read failure.
  ASSERT_TRUE(temp.db().exec("ALTER TABLE baseline_meta RENAME TO baseline_meta_offline").ok());
  const auto failed = service.commit_window(make_observation("bay", new_hash, kEpochMs, 3),
                                            kEpochMs + kMinuteMs);
  EXPECT_TRUE(failed.empty());
  auto old_stats_after = repo.list_stats("cam_1", "bay", "person", old_hash);
  ASSERT_TRUE(old_stats_after.ok());
  EXPECT_EQ(old_stats_after.value().size(), 1U);
  EXPECT_EQ(old_stats_after.value()[0].n, 50U);
  auto old_windows = repo.list_windows("cam_1", "bay", "person", "2026-01-01T00:00:00.000Z",
                                       "2026-01-01T00:02:00.000Z");
  ASSERT_TRUE(old_windows.ok());
  EXPECT_EQ(old_windows.value().size(), 1U);

  // Recover and retry: the new hash cold-starts and resets old-hash data.
  ASSERT_TRUE(temp.db().exec("ALTER TABLE baseline_meta_offline RENAME TO baseline_meta").ok());
  const auto retried = service.commit_window(
      make_observation("bay", new_hash, kEpochMs + kMinuteMs, 4), kEpochMs + 2 * kMinuteMs);
  ASSERT_EQ(retried.size(), 3U);
  for (const auto& evaluation : retried) {
    EXPECT_FALSE(evaluation.warmed_up);
  }
  service.flush();
  EXPECT_TRUE(repo.list_stats("cam_1", "bay", "person", old_hash).value().empty());
  EXPECT_FALSE(repo.get_meta("cam_1", "bay", "person", old_hash).value().has_value());
  EXPECT_TRUE(repo.get_meta("cam_1", "bay", "person", new_hash).value().has_value());
  EXPECT_EQ(repo.list_stats("cam_1", "bay", "person", new_hash).value().size(), 1U);
  service.stop();
}

TEST(BaselineServiceTest, ReconfigurePreservesUnflushedDataWhenFlushFails) {
  TempDb temp("reconfigure_dirty");
  BaselineConfig config = default_config();
  BaselineCameraConfig camera = make_camera(config, bay_polygon());
  const std::string hash = camera.zones[0].zone_hash;
  std::int64_t now_ms = kEpochMs;
  BaselineService service(make_service_options(temp.db(), camera, &now_ms));
  ASSERT_TRUE(service.start().ok());
  const auto evaluations =
      service.commit_window(make_observation("bay", hash, kEpochMs, 3), kEpochMs + kMinuteMs);
  ASSERT_EQ(evaluations.size(), 3U);

  ASSERT_TRUE(
      temp.db()
          .exec("CREATE TRIGGER fail_stats_ins BEFORE INSERT ON stats_hourly BEGIN "
                "SELECT RAISE(ABORT, 'injected'); END;")
          .ok());
  ASSERT_TRUE(
      temp.db()
          .exec("CREATE TRIGGER fail_stats_upd BEFORE UPDATE ON stats_hourly BEGIN "
                "SELECT RAISE(ABORT, 'injected'); END;")
          .ok());
  ASSERT_TRUE(
      temp.db()
          .exec("CREATE TRIGGER fail_win_ins BEFORE INSERT ON baseline_windows BEGIN "
                "SELECT RAISE(ABORT, 'injected'); END;")
          .ok());

  // Reconfigure attempts a flush; it fails, so dirty state must survive.
  service.reconfigure(config, 400, {{"cam_1", camera}}, "UTC");
  BaselineRepo repo(temp.db());
  EXPECT_TRUE(repo.list_stats("cam_1", "bay", "person", hash).value().empty());

  ASSERT_TRUE(temp.db()
                  .exec("DROP TRIGGER fail_stats_ins; DROP TRIGGER fail_stats_upd; "
                        "DROP TRIGGER fail_win_ins;")
                  .ok());
  service.flush();
  auto stats = repo.list_stats("cam_1", "bay", "person", hash);
  ASSERT_TRUE(stats.ok());
  ASSERT_EQ(stats.value().size(), 1U);
  EXPECT_EQ(stats.value()[0].n, 1U);
  auto windows = repo.list_windows("cam_1", "bay", "person", "2026-01-01T00:00:00.000Z",
                                   "2026-01-01T00:01:00.000Z");
  ASSERT_TRUE(windows.ok());
  EXPECT_EQ(windows.value().size(), 1U);
  service.stop();
}

TEST(BaselineServiceTest, DailyEwmaDriftAdaptsMeanAndBoundsVariance) {
  TempDb temp("drift");
  BaselineConfig config = default_config();
  std::int64_t now_ms = 0;
  BaselineServiceOptions options;
  options.db = &temp.db();
  options.site_timezone = "UTC";
  options.config = config;
  options.background = false;
  options.now_utc_ms = [&now_ms] { return now_ms; };
  BaselineService service(std::move(options));
  ASSERT_TRUE(service.start().ok());

  BaselineRepo repo(temp.db());
  const std::string hash = "hash00000001";
  BaselineBucketKey key;
  key.camera_id = "cam_1";
  key.zone_id = "bay";
  key.class_name = "person";
  key.dow_local = 3;  // Thursday
  key.hour_local = 10;
  key.zone_hash = hash;
  BaselineStatsRow stats;
  stats.key = key;
  stats.n = 100;
  stats.count_mean = 10.0;
  stats.count_m2 = 100.0;
  stats.dwell_mean = 20.0;
  stats.dwell_m2 = 100.0;
  stats.speed_mean = 0.1;
  stats.speed_m2 = 100.0;
  stats.updated_at_utc = "2026-01-01T10:00:00.000Z";
  ASSERT_TRUE(repo.upsert_stats(stats).ok());
  BaselineMetaRow meta;
  meta.camera_id = "cam_1";
  meta.zone_id = "bay";
  meta.class_name = "person";
  meta.zone_hash = hash;
  meta.first_seen_utc = "2026-01-01T00:00:00.000Z";
  ASSERT_TRUE(repo.upsert_meta(meta).ok());

  // Old window outside the 7-day drift window is pruned; recent Thursday 10:00
  // windows have count 30 / dwell 40 / speed 0.2.
  ASSERT_TRUE(repo
                  .insert_window(BaselineWindowRow{"cam_1", "bay", "person",
                                                   "2026-01-01T10:00:00.000Z", 5, 5.0, 0.05})
                  .ok());
  for (int i = 0; i < 5; ++i) {
    const std::string start =
        "2026-01-08T10:0" + std::to_string(i) + ":00.000Z";
    ASSERT_TRUE(repo
                    .insert_window(BaselineWindowRow{"cam_1", "bay", "person", start, 30, 40.0,
                                                     0.2})
                    .ok());
  }

  // 2026-01-15T03:05:00Z is a Thursday, after 03:00 local -> drift runs.
  now_ms = 1'768'446'300'000;
  service.run_maintenance(now_ms);
  auto drifted = repo.get_stats(key);
  ASSERT_TRUE(drifted.ok());
  ASSERT_TRUE(drifted.value().has_value());
  EXPECT_NEAR(drifted.value()->count_mean, 11.0, 1e-9);
  EXPECT_NEAR(drifted.value()->count_m2, 95.0, 1e-9);  // EWMA 5% step toward 0 variance
  EXPECT_NEAR(drifted.value()->dwell_mean, 21.0, 1e-9);
  EXPECT_NEAR(drifted.value()->dwell_m2, 95.0, 1e-9);
  EXPECT_NEAR(drifted.value()->speed_mean, 0.105, 1e-9);
  EXPECT_NEAR(drifted.value()->speed_m2, 95.0, 1e-9);
  auto stored_meta = repo.get_meta("cam_1", "bay", "person", hash);
  ASSERT_TRUE(stored_meta.ok());
  ASSERT_TRUE(stored_meta.value().has_value());
  ASSERT_TRUE(stored_meta.value()->last_drift_date.has_value());
  EXPECT_EQ(*stored_meta.value()->last_drift_date, "2026-01-15");

  const auto windows = repo.list_windows("cam_1", "bay", "person", "2000-01-01T00:00:00.000Z",
                                         "2100-01-01T00:00:00.000Z");
  ASSERT_TRUE(windows.ok());
  EXPECT_EQ(windows.value().size(), 5U);  // old Jan 1 window pruned

  // Repeated maintenance on the same local date does not adapt twice.
  service.run_maintenance(now_ms + 60'000);
  drifted = repo.get_stats(key);
  ASSERT_TRUE(drifted.ok());
  ASSERT_TRUE(drifted.value().has_value());
  EXPECT_NEAR(drifted.value()->count_mean, 11.0, 1e-9);

  // Next day (now 2026-01-16, after pruning the Jan 8 windows): high and low
  // windows on Jan 15 produce a large recent variance; m2 is clamped to the
  // +20% per-adaptation bound and the mean moves toward the recent mean 60.
  now_ms = 1'768'532'700'000;  // 2026-01-16T03:05:00Z
  for (int i = 0; i < 5; ++i) {
    const std::string start = "2026-01-15T10:0" + std::to_string(i) + ":00.000Z";
    ASSERT_TRUE(repo
                    .insert_window(BaselineWindowRow{"cam_1", "bay", "person", start, 100, 40.0,
                                                     0.2})
                    .ok());
  }
  for (int i = 5; i < 10; ++i) {
    const std::string start = "2026-01-15T10:0" + std::to_string(i) + ":00.000Z";
    ASSERT_TRUE(repo
                    .insert_window(BaselineWindowRow{"cam_1", "bay", "person", start, 20, 40.0,
                                                     0.2})
                    .ok());
  }
  service.run_maintenance(now_ms);
  drifted = repo.get_stats(key);
  ASSERT_TRUE(drifted.ok());
  ASSERT_TRUE(drifted.value().has_value());
  EXPECT_NEAR(drifted.value()->count_mean, 13.45, 1e-9);
  EXPECT_NEAR(drifted.value()->count_m2, 95.0 * 1.2, 1e-9);
  service.stop();
}

TEST(BaselineServiceTest, DailyDriftKeepsActiveInMemoryGroupInSync) {
  TempDb temp("drift_active_memory");
  BaselineConfig config = default_config();
  std::int64_t now_ms = 0;
  BaselineServiceOptions options;
  options.db = &temp.db();
  options.site_timezone = "UTC";
  options.config = config;
  options.background = false;
  options.now_utc_ms = [&now_ms] { return now_ms; };
  BaselineService service(std::move(options));
  ASSERT_TRUE(service.start().ok());

  BaselineRepo repo(temp.db());
  const std::string hash = "hash00000001";
  BaselineBucketKey key;
  key.camera_id = "cam_1";
  key.zone_id = "bay";
  key.class_name = "person";
  key.dow_local = 3;  // Thursday
  key.hour_local = 10;
  key.zone_hash = hash;
  BaselineStatsRow stats;
  stats.key = key;
  stats.n = 100;
  stats.count_mean = 10.0;
  stats.count_m2 = 100.0;
  stats.dwell_mean = 20.0;
  stats.dwell_m2 = 100.0;
  stats.speed_mean = 0.1;
  stats.speed_m2 = 100.0;
  stats.updated_at_utc = "2026-01-01T10:00:00.000Z";
  ASSERT_TRUE(repo.upsert_stats(stats).ok());
  BaselineMetaRow meta;
  meta.camera_id = "cam_1";
  meta.zone_id = "bay";
  meta.class_name = "person";
  meta.zone_hash = hash;
  meta.first_seen_utc = "2026-01-01T00:00:00.000Z";
  ASSERT_TRUE(repo.upsert_meta(meta).ok());
  for (int i = 0; i < 5; ++i) {
    const std::string start = "2026-01-08T10:0" + std::to_string(i) + ":00.000Z";
    ASSERT_TRUE(repo
                    .insert_window(BaselineWindowRow{"cam_1", "bay", "person", start, 30, 40.0,
                                                     0.2})
                    .ok());
  }

  // Load the group into the service's in-memory cache by committing a window
  // in a different bucket (Friday 2026-01-09 11:00).
  const std::int64_t load_start = kEpochMs + 8 * kDayMs + 11 * 3'600'000;
  const auto loaded =
      service.commit_window(make_observation("bay", hash, load_start, 2), load_start + kMinuteMs);
  ASSERT_EQ(loaded.size(), 3U);

  now_ms = 1'768'446'300'000;  // 2026-01-15T03:05:00Z, after 03:00 Thursday
  service.run_maintenance(now_ms);

  auto drifted = repo.get_stats(key);
  ASSERT_TRUE(drifted.ok());
  ASSERT_TRUE(drifted.value().has_value());
  EXPECT_NEAR(drifted.value()->count_mean, 11.0, 1e-9);

  // The next camera observation must score against the drifted in-memory mean
  // (11.0), not the stale pre-drift value (10.0), and flush from memory must
  // not overwrite the DB drift with stale data.
  const std::int64_t next_start = kEpochMs + 14 * kDayMs + 10 * 3'600'000;  // Thu Jan 15 10:00
  const auto evaluated =
      service.commit_window(make_observation("bay", hash, next_start, 21), next_start + kMinuteMs);
  ASSERT_EQ(evaluated.size(), 3U);
  const auto count_it = std::find_if(evaluated.begin(), evaluated.end(),
                                     [](const auto& evaluation) {
                                       return evaluation.metric == "count";
                                     });
  ASSERT_NE(count_it, evaluated.end());
  EXPECT_NEAR(count_it->mean, 11.0, 1e-9);
  service.flush();
  drifted = repo.get_stats(key);
  ASSERT_TRUE(drifted.ok());
  ASSERT_TRUE(drifted.value().has_value());
  EXPECT_NEAR(drifted.value()->count_mean, 11.0 + 10.0 / 101.0, 1e-9);
  service.stop();
}

}  // namespace

TEST(BaselineServiceTest, InvalidTimezonesAreRejectedInsteadOfFallingBackToUtc) {
  TempDb temp("invalid_tz");
  BaselineConfig config = default_config();
  BaselineCameraConfig camera = make_camera(config, bay_polygon());
  camera.timezone = "Mars/Phobos";
  const std::string hash = camera.zones[0].zone_hash;
  std::int64_t now_ms = kEpochMs;
  BaselineService service(make_service_options(temp.db(), camera, &now_ms));
  ASSERT_TRUE(service.start().ok());
  EXPECT_TRUE(service.commit_window(make_observation("bay", hash, kEpochMs, 3),
                                    kEpochMs + kMinuteMs)
                  .empty());
  service.flush();
  BaselineRepo repo(temp.db());
  EXPECT_TRUE(repo.list_stats("cam_1", "bay", "person", hash).value().empty());
  EXPECT_FALSE(repo.get_meta("cam_1", "bay", "person", hash).value().has_value());
  const BaselineCoverageReport report = service.coverage();
  ASSERT_EQ(report.entries.size(), 1U);
  EXPECT_EQ(report.entries[0].buckets, 0);
  service.stop();

  // With no per-camera profiles, an invalid global site timezone is also
  // rejected rather than silently interpreted as UTC.
  BaselineServiceOptions options;
  options.db = &temp.db();
  options.site_timezone = "Not/AZone";
  options.config = config;
  options.background = false;
  options.now_utc_ms = [&now_ms] { return now_ms; };
  BaselineService global(std::move(options));
  ASSERT_TRUE(global.start().ok());
  EXPECT_TRUE(global.commit_window(make_observation("cam_1", hash, kEpochMs, 3),
                                   kEpochMs + kMinuteMs)
                  .empty());
  global.stop();
}

TEST(BaselineServiceTest, UnknownCameraIsRejectedWhenProfilesAreConfigured) {
  TempDb temp("unknown_cam");
  BaselineConfig config = default_config();
  BaselineCameraConfig camera = make_camera(config, bay_polygon());
  const std::string hash = camera.zones[0].zone_hash;
  std::int64_t now_ms = kEpochMs;
  BaselineService service(make_service_options(temp.db(), camera, &now_ms));
  ASSERT_TRUE(service.start().ok());
  BaselineWindowObservation obs = make_observation("bay", hash, kEpochMs, 3);
  obs.camera_id = "ghost_cam";
  EXPECT_TRUE(service.commit_window(obs, kEpochMs + kMinuteMs).empty());
  service.flush();
  BaselineRepo repo(temp.db());
  EXPECT_TRUE(repo.list_meta().value().empty());
  EXPECT_TRUE(repo.list_stats("ghost_cam", "bay", "person", hash).value().empty());
  service.stop();
}

TEST(BaselineServiceTest, PendingWindowsAreBoundedUnderPersistentDbFailure) {
  TempDb temp("pending_cap");
  BaselineConfig config = default_config();
  config.warmup_days = 0;
  config.min_samples_per_bucket = 1;
  BaselineCameraConfig camera = make_camera(config, bay_polygon());
  const std::string hash = camera.zones[0].zone_hash;
  std::int64_t now_ms = kEpochMs;
  BaselineServiceOptions options = make_service_options(temp.db(), camera, &now_ms);
  options.max_pending_windows = 4;
  BaselineService service(std::move(options));
  ASSERT_TRUE(service.start().ok());

  ASSERT_TRUE(
      temp.db()
          .exec("CREATE TRIGGER fail_stats_ins BEFORE INSERT ON stats_hourly BEGIN "
                "SELECT RAISE(ABORT, 'injected'); END;")
          .ok());
  ASSERT_TRUE(
      temp.db()
          .exec("CREATE TRIGGER fail_stats_upd BEFORE UPDATE ON stats_hourly BEGIN "
                "SELECT RAISE(ABORT, 'injected'); END;")
          .ok());
  ASSERT_TRUE(
      temp.db()
          .exec("CREATE TRIGGER fail_win_ins BEFORE INSERT ON baseline_windows BEGIN "
                "SELECT RAISE(ABORT, 'injected'); END;")
          .ok());
  // Trigger the initial pending buffer as if flushes had been failing.
  for (int minute = 0; minute < 10; ++minute) {
    const std::int64_t start = kEpochMs + static_cast<std::int64_t>(minute) * kMinuteMs;
    const auto evaluations =
        service.commit_window(make_observation("bay", hash, start, 2), start + kMinuteMs);
    ASSERT_EQ(evaluations.size(), 3U);
  }
  ASSERT_TRUE(temp.db()
                  .exec("DROP TRIGGER fail_stats_ins; DROP TRIGGER fail_stats_upd; "
                        "DROP TRIGGER fail_win_ins;")
                  .ok());
  service.flush();
  BaselineRepo repo(temp.db());
  const auto windows = repo.list_windows("cam_1", "bay", "person", "2000-01-01T00:00:00.000Z",
                                         "2100-01-01T00:00:00.000Z");
  ASSERT_TRUE(windows.ok());
  ASSERT_EQ(windows.value().size(), 4U);
  // Oldest rows were dropped; the newest four minutes survive.
  EXPECT_EQ(windows.value().front().window_start_utc, "2026-01-01T00:06:00.000Z");
  EXPECT_EQ(windows.value().back().window_start_utc, "2026-01-01T00:09:00.000Z");
  service.stop();
}

TEST(BaselineServiceTest, CoverageDoesNotForceSynchronousFlush) {
  TempDb temp("coverage_no_flush");
  BaselineConfig config = default_config();
  config.warmup_days = 0;
  config.min_samples_per_bucket = 1;
  BaselineCameraConfig camera = make_camera(config, bay_polygon());
  const std::string hash = camera.zones[0].zone_hash;
  std::int64_t now_ms = kEpochMs;
  BaselineService service(make_service_options(temp.db(), camera, &now_ms));
  ASSERT_TRUE(service.start().ok());
  ASSERT_EQ(service
                .commit_window(make_observation("bay", hash, kEpochMs, 3),
                               kEpochMs + kMinuteMs)
                .size(),
            3U);
  BaselineRepo repo(temp.db());
  ASSERT_TRUE(repo.list_stats("cam_1", "bay", "person", hash).ok());
  EXPECT_TRUE(repo.list_stats("cam_1", "bay", "person", hash).value().empty());
  const BaselineCoverageReport report = service.coverage();
  ASSERT_EQ(report.entries.size(), 1U);
  EXPECT_EQ(report.entries[0].buckets, 1);
  EXPECT_EQ(report.entries[0].samples, 1U);
  // Reading coverage must not have persisted the dirty in-memory rows.
  EXPECT_TRUE(repo.list_stats("cam_1", "bay", "person", hash).value().empty());
  service.flush();
  EXPECT_EQ(repo.list_stats("cam_1", "bay", "person", hash).value().size(), 1U);
  service.stop();
}

TEST(BaselineServiceTest, OrphanWindowsArePrunedWhenMetadataIsGone) {
  TempDb temp("orphan_windows");
  BaselineRepo repo(temp.db());
  BaselineMetaRow kept_meta;
  kept_meta.camera_id = "cam_1";
  kept_meta.zone_id = "bay";
  kept_meta.class_name = "person";
  kept_meta.zone_hash = "hash00000001";
  kept_meta.first_seen_utc = "2026-01-01T00:00:00.000Z";
  ASSERT_TRUE(repo.upsert_meta(kept_meta).ok());
  ASSERT_TRUE(repo
                  .insert_window(BaselineWindowRow{"cam_1", "bay", "person",
                                                   "2026-01-01T00:00:00.000Z", 2, 0.0, 0.01})
                  .ok());
  ASSERT_TRUE(repo
                  .insert_window(BaselineWindowRow{"cam_1", "bay", "person",
                                                   "2026-01-01T00:01:00.000Z", 3, 0.0, 0.01})
                  .ok());
  ASSERT_TRUE(repo
                  .insert_window(BaselineWindowRow{"ghost", "bay", "person",
                                                   "2026-01-01T00:00:00.000Z", 4, 0.0, 0.01})
                  .ok());
  std::int64_t now_ms = kEpochMs + kMinuteMs;  // 00:01 UTC (before drift hour)
  BaselineServiceOptions options;
  options.db = &temp.db();
  options.site_timezone = "UTC";
  options.background = false;
  options.now_utc_ms = [&now_ms] { return now_ms; };
  BaselineService service(std::move(options));
  ASSERT_TRUE(service.start().ok());
  service.run_maintenance(now_ms);
  service.stop();

  const auto kept = repo.list_windows("cam_1", "bay", "person", "2000-01-01T00:00:00.000Z",
                                      "2100-01-01T00:00:00.000Z");
  ASSERT_TRUE(kept.ok());
  EXPECT_EQ(kept.value().size(), 2U);
  const auto orphan = repo.list_windows("ghost", "bay", "person", "2000-01-01T00:00:00.000Z",
                                        "2100-01-01T00:00:00.000Z");
  ASSERT_TRUE(orphan.ok());
  EXPECT_TRUE(orphan.value().empty());
}

TEST(BaselineServiceTest, ConcurrentStartStopIsSerializedSafely) {
  TempDb temp("lifecycle");
  BaselineConfig config = default_config();
  BaselineCameraConfig camera = make_camera(config, bay_polygon());
  std::int64_t now_ms = kEpochMs;
  BaselineServiceOptions options = make_service_options(temp.db(), camera, &now_ms);
  options.background = true;
  options.flush_interval_ms = 10;
  options.maintenance_interval_ms = 1000;
  BaselineService service(std::move(options));
  auto worker = [&service] {
    for (int i = 0; i < 25; ++i) {
      EXPECT_TRUE(service.start().ok());
      service.flush();
    }
  };
  std::thread first(worker);
  std::thread second([&service] {
    for (int i = 0; i < 25; ++i) {
      service.flush();
      service.stop();
    }
  });
  first.join();
  second.join();
  EXPECT_TRUE(service.start().ok());
  service.stop();
}
