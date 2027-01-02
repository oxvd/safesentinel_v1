#include "store/alert_repo.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <random>
#include <string>

#include "store/event_repo.hpp"
#include "store/migrations.hpp"

namespace {

using sentinel::core::ErrorCode;
using sentinel::store::AlertRecord;
using sentinel::store::AlertRepo;
using sentinel::store::Database;
using sentinel::store::EventRecord;
using sentinel::store::EventRepo;
using sentinel::store::migrate;

class TempDbPath {
 public:
  explicit TempDbPath(const std::string& tag) {
    std::random_device device;
    const auto stamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() / ("sentinel_" + tag + "_" +
                                                      std::to_string(stamp) + "_" +
                                                      std::to_string(device()) + ".db");
  }
  ~TempDbPath() {
    std::error_code ec;
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
      std::filesystem::remove(path_.string() + suffix, ec);
    }
  }
  TempDbPath(const TempDbPath&) = delete;
  TempDbPath& operator=(const TempDbPath&) = delete;

  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

Database open_migrated(const TempDbPath& path) {
  auto opened = Database::open(path.path());
  if (!opened) {
    ADD_FAILURE() << "open failed: " << opened.error().describe();
    return Database{};
  }
  auto migrated = migrate(opened.value());
  if (!migrated) {
    ADD_FAILURE() << "migrate failed: " << migrated.error().describe();
  }
  return std::move(opened.value());
}

void insert_event(EventRepo& repo, std::string id, std::string camera_id, std::string rule_id) {
  EventRecord event;
  event.id = std::move(id);
  event.camera_id = std::move(camera_id);
  event.rule_id = std::move(rule_id);
  event.rule_name = "Rule";
  event.rule_type = "zone_presence";
  event.severity = "high";
  event.started_at_utc = "2026-01-01T00:00:00.000Z";
  event.created_at_utc = event.started_at_utc;
  event.updated_at_utc = event.started_at_utc;
  ASSERT_TRUE(repo.insert(event).ok());
}

AlertRecord make_alert(std::string event_id, std::string channel_id, std::string purpose = "alert") {
  AlertRecord alert;
  alert.event_id = std::move(event_id);
  alert.channel_id = std::move(channel_id);
  alert.purpose = std::move(purpose);
  alert.idempotency_key = alert.event_id + ":" + alert.channel_id + ":" + alert.purpose;
  alert.status = "pending";
  alert.next_attempt_at_utc = "2026-01-01T00:00:00.000Z";
  alert.created_at_utc = "2026-01-01T00:00:00.000Z";
  alert.updated_at_utc = "2026-01-01T00:00:00.000Z";
  return alert;
}

}  // namespace

TEST(AlertRepoTest, EnqueueIsIdempotentByKeyAndListsDueRows) {
  TempDbPath db_path("alert_enqueue");
  Database db = open_migrated(db_path);
  EventRepo events(db);
  AlertRepo repo(db);
  insert_event(events, "evt_1", "cam1", "r1");
  insert_event(events, "evt_2", "cam1", "r1");

  auto first = repo.enqueue(make_alert("evt_1", "telegram_a"));
  ASSERT_TRUE(first.ok()) << first.error().describe();
  EXPECT_TRUE(first.value().inserted);
  EXPECT_GT(first.value().id, 0);

  auto duplicate = repo.enqueue(make_alert("evt_1", "telegram_a"));
  ASSERT_TRUE(duplicate.ok()) << duplicate.error().describe();
  EXPECT_FALSE(duplicate.value().inserted);
  EXPECT_EQ(duplicate.value().id, first.value().id);

  AlertRecord later = make_alert("evt_2", "telegram_a");
  later.next_attempt_at_utc = "2026-01-01T00:05:00.000Z";
  AlertRecord suppressed = make_alert("evt_2", "webhook_b");
  suppressed.status = "suppressed";
  suppressed.last_error = "quiet_hours";
  ASSERT_TRUE(repo.enqueue(later).ok());
  ASSERT_TRUE(repo.enqueue(suppressed).ok());

  const auto due = repo.list_due("2026-01-01T00:04:59.000Z");
  ASSERT_TRUE(due.ok()) << due.error().describe();
  ASSERT_EQ(due.value().size(), 1U);
  EXPECT_EQ(due.value()[0].event_id, "evt_1");
  EXPECT_EQ(due.value()[0].channel_id, "telegram_a");
  EXPECT_EQ(due.value()[0].status, "pending");
  EXPECT_EQ(due.value()[0].max_attempts, 8);

  const auto due_later = repo.list_due("2026-01-01T00:05:00.000Z");
  ASSERT_TRUE(due_later.ok());
  ASSERT_EQ(due_later.value().size(), 2U);
  EXPECT_EQ(due_later.value()[0].event_id, "evt_1");
  EXPECT_EQ(due_later.value()[1].event_id, "evt_2");
  EXPECT_EQ(repo.count_pending().value(), 2);

  const auto by_event = repo.list_by_event("evt_2");
  ASSERT_TRUE(by_event.ok());
  ASSERT_EQ(by_event.value().size(), 2U);

  // Unknown event violates the foreign key.
  auto orphan = repo.enqueue(make_alert("evt_missing", "telegram_a"));
  ASSERT_FALSE(orphan.ok());
  EXPECT_EQ(orphan.error().code, ErrorCode::db_error);

  AlertRecord invalid = make_alert("", "telegram_a");
  EXPECT_EQ(repo.enqueue(invalid).error().code, ErrorCode::invalid_argument);
}

TEST(AlertRepoTest, RecordsAttemptsAndTracksRetryState) {
  TempDbPath db_path("alert_attempts");
  Database db = open_migrated(db_path);
  EventRepo events(db);
  AlertRepo repo(db);
  insert_event(events, "evt_1", "cam1", "r1");
  const auto enqueued = repo.enqueue(make_alert("evt_1", "telegram_a"));
  ASSERT_TRUE(enqueued.ok());
  const std::int64_t id = enqueued.value().id;

  ASSERT_TRUE(repo
                  .record_attempt(id, "failed_retryable", 1, "2026-01-01T00:00:05.000Z",
                                  "HTTP 500", 500, "2026-01-01T00:00:01.000Z", std::nullopt)
                  .ok());
  auto fetched = repo.get(id);
  ASSERT_TRUE(fetched.ok() && fetched.value().has_value());
  EXPECT_EQ(fetched.value()->status, "failed_retryable");
  EXPECT_EQ(fetched.value()->attempts, 1);
  EXPECT_EQ(fetched.value()->next_attempt_at_utc, "2026-01-01T00:00:05.000Z");
  EXPECT_EQ(fetched.value()->last_error, "HTTP 500");
  EXPECT_EQ(fetched.value()->http_status, 500);
  EXPECT_FALSE(fetched.value()->sent_at_utc.has_value());

  // Retryable rows are due again at their next_attempt_at_utc.
  EXPECT_TRUE(repo.list_due("2026-01-01T00:00:04.000Z").value().empty());
  EXPECT_EQ(repo.list_due("2026-01-01T00:00:05.000Z").value().size(), 1U);

  ASSERT_TRUE(repo
                  .record_attempt(id, "sent", 2, std::nullopt, std::nullopt, 200,
                                  "2026-01-01T00:00:06.000Z", "2026-01-01T00:00:06.000Z")
                  .ok());
  fetched = repo.get(id);
  ASSERT_TRUE(fetched.ok() && fetched.value().has_value());
  EXPECT_EQ(fetched.value()->status, "sent");
  EXPECT_EQ(fetched.value()->attempts, 2);
  EXPECT_FALSE(fetched.value()->next_attempt_at_utc.has_value());
  EXPECT_FALSE(fetched.value()->last_error.has_value());
  EXPECT_EQ(fetched.value()->sent_at_utc, "2026-01-01T00:00:06.000Z");
  EXPECT_TRUE(repo.list_due("2026-01-01T01:00:00.000Z").value().empty());
  EXPECT_EQ(repo.count_pending().value(), 0);

  const auto missing = repo.record_attempt(9999, "sent", 1, std::nullopt, std::nullopt, 200, "t",
                                           "t");
  EXPECT_EQ(missing.error().code, ErrorCode::not_found);
  const auto suppressed = repo.set_status(id, "suppressed", "t2", "flood_control");
  ASSERT_TRUE(suppressed.ok());
  fetched = repo.get(id);
  EXPECT_EQ(fetched.value()->status, "suppressed");
  EXPECT_EQ(fetched.value()->last_error, "flood_control");
}

TEST(AlertRepoTest, CountsRuleNotificationsAndPurgesOldRows) {
  TempDbPath db_path("alert_queries");
  Database db = open_migrated(db_path);
  EventRepo events(db);
  AlertRepo repo(db);
  insert_event(events, "evt_1", "cam1", "r1");
  insert_event(events, "evt_2", "cam1", "r1");
  insert_event(events, "evt_3", "cam2", "r1");

  ASSERT_TRUE(repo.enqueue(make_alert("evt_1", "telegram_a")).ok());
  ASSERT_TRUE(repo.enqueue(make_alert("evt_1", "webhook_b")).ok());
  ASSERT_TRUE(repo.enqueue(make_alert("evt_2", "telegram_a")).ok());
  ASSERT_TRUE(repo.enqueue(make_alert("evt_3", "telegram_a")).ok());
  AlertRecord suppressed = make_alert("evt_2", "webhook_b");
  suppressed.status = "suppressed";
  ASSERT_TRUE(repo.enqueue(suppressed).ok());

  // Distinct events per camera/rule inside the window.
  const auto count = repo.count_notifications_for_rule_since("cam1", "r1",
                                                             "2026-01-01T00:00:00.000Z");
  ASSERT_TRUE(count.ok()) << count.error().describe();
  EXPECT_EQ(count.value(), 2);
  const auto later = repo.count_notifications_for_rule_since("cam1", "r1",
                                                             "2026-01-01T00:00:00.001Z");
  ASSERT_TRUE(later.ok());
  EXPECT_EQ(later.value(), 0);

  AlertRecord old_row = make_alert("evt_2", "telegram_old");
  old_row.status = "sent";
  old_row.created_at_utc = "2025-01-01T00:00:00.000Z";
  old_row.updated_at_utc = "2025-01-01T00:00:00.000Z";
  ASSERT_TRUE(repo.enqueue(old_row).ok());
  AlertRecord old_pending = make_alert("evt_3", "telegram_old_pending");
  old_pending.created_at_utc = "2025-01-01T00:00:00.000Z";
  old_pending.updated_at_utc = "2025-01-01T00:00:00.000Z";
  const auto old_pending_id = repo.enqueue(old_pending);
  ASSERT_TRUE(old_pending_id.ok());
  const auto purged = repo.purge_older_than("2025-06-01T00:00:00.000Z");
  ASSERT_TRUE(purged.ok()) << purged.error().describe();
  EXPECT_EQ(purged.value(), 1);  // terminal old row only; pending row retained
  const auto retained = repo.get(old_pending_id.value().id);
  ASSERT_TRUE(retained.ok() && retained.value().has_value());
  EXPECT_EQ(retained.value()->status, "pending");
  EXPECT_EQ(repo.list_recent(100).value().size(), 6U);

  Database closed;
  AlertRepo closed_repo(closed);
  EXPECT_EQ(closed_repo.enqueue(make_alert("evt_1", "telegram_a")).error().code,
            ErrorCode::db_error);
  EXPECT_EQ(closed_repo.list_due("t").error().code, ErrorCode::db_error);
  EXPECT_EQ(closed_repo.count_pending().error().code, ErrorCode::db_error);
}

TEST(AlertRepoTest, FiltersRecentRowsAndRequeuesForManualRetry) {
  TempDbPath db_path("alert_filter_requeue");
  Database db = open_migrated(db_path);
  EventRepo events(db);
  AlertRepo repo(db);
  insert_event(events, "evt_1", "cam1", "r1");

  AlertRecord first = make_alert("evt_1", "telegram_a");
  AlertRecord second = make_alert("evt_1", "webhook_b", "clip_ready");
  ASSERT_TRUE(repo.enqueue(first).ok());
  ASSERT_TRUE(repo.enqueue(second).ok());
  const auto rows = repo.list_recent(10);
  ASSERT_TRUE(rows.ok() && rows.value().size() == 2U);
  const std::int64_t first_id = rows.value()[1].id;
  const std::int64_t second_id = rows.value()[0].id;

  ASSERT_TRUE(repo.record_attempt(first_id, "failed_permanent", 3, std::nullopt, "HTTP 400", 400,
                                  "2026-01-01T00:05:00.000Z", std::nullopt)
                  .ok());
  ASSERT_TRUE(repo.record_attempt(second_id, "sent", 1, std::nullopt, std::nullopt, 200,
                                  "2026-01-01T00:05:00.000Z", "2026-01-01T00:05:00.000Z")
                  .ok());

  const auto failed = repo.list_filtered("failed_permanent", std::nullopt, 10);
  ASSERT_TRUE(failed.ok());
  ASSERT_EQ(failed.value().size(), 1U);
  EXPECT_EQ(failed.value()[0].id, first_id);
  const auto by_channel = repo.list_filtered(std::nullopt, "webhook_b", 10);
  ASSERT_TRUE(by_channel.ok());
  ASSERT_EQ(by_channel.value().size(), 1U);
  EXPECT_EQ(by_channel.value()[0].id, second_id);
  EXPECT_TRUE(repo.list_filtered("sent", "telegram_a", 10).value().empty());

  // Manual retry moves a failed row back to pending with an immediate due time.
  ASSERT_TRUE(repo.requeue(first_id, "2026-01-01T01:00:00.000Z").ok());
  const auto requeued = repo.get(first_id);
  ASSERT_TRUE(requeued.ok() && requeued.value().has_value());
  EXPECT_EQ(requeued.value()->status, "pending");
  EXPECT_EQ(requeued.value()->next_attempt_at_utc, "2026-01-01T01:00:00.000Z");
  EXPECT_EQ(requeued.value()->attempts, 0);
  EXPECT_FALSE(requeued.value()->claimed_by.has_value());
  const auto due = repo.list_due("2026-01-01T01:00:00.000Z");
  ASSERT_TRUE(due.ok());
  ASSERT_EQ(due.value().size(), 1U);
  EXPECT_EQ(due.value()[0].id, first_id);
  EXPECT_EQ(repo.requeue(9999, "t").error().code, ErrorCode::not_found);
}

TEST(AlertRepoTest, ClaimsDueRowsAtomicallyWithLeaseAndClearsClaim) {
  TempDbPath db_path("alert_claim");
  Database db = open_migrated(db_path);
  EventRepo events(db);
  AlertRepo repo(db);
  insert_event(events, "evt_1", "cam1", "r1");
  insert_event(events, "evt_2", "cam1", "r1");
  insert_event(events, "evt_3", "cam1", "r1");
  const auto a = repo.enqueue(make_alert("evt_1", "telegram_a"));
  const auto b = repo.enqueue(make_alert("evt_2", "telegram_a"));
  const auto c = repo.enqueue(make_alert("evt_2", "webhook_b"));
  ASSERT_TRUE(a.ok() && b.ok() && c.ok());

  const std::string now = "2026-01-01T00:00:00.000Z";
  const std::string lease = "2026-01-01T00:02:00.000Z";
  const auto first = repo.claim_due("sender_a", now, lease, 2);
  ASSERT_TRUE(first.ok()) << first.error().describe();
  ASSERT_EQ(first.value().size(), 2U);
  EXPECT_EQ(first.value()[0].id, a.value().id);
  EXPECT_EQ(first.value()[1].id, b.value().id);
  for (const auto& row : first.value()) {
    EXPECT_EQ(row.claimed_by, "sender_a");
    EXPECT_EQ(row.claimed_until_utc, lease);
  }
  // A second concurrent sender only sees the remaining row.
  const auto second = repo.claim_due("sender_b", now, lease, 2);
  ASSERT_TRUE(second.ok()) << second.error().describe();
  ASSERT_EQ(second.value().size(), 1U);
  EXPECT_EQ(second.value()[0].id, c.value().id);
  EXPECT_EQ(second.value()[0].claimed_by, "sender_b");
  const auto third = repo.claim_due("sender_c", now, lease, 2);
  ASSERT_TRUE(third.ok());
  EXPECT_TRUE(third.value().empty());
  // Active leases are not listed as due.
  EXPECT_TRUE(repo.list_due(now).value().empty());
  // Before lease expiry the rows stay claimed.
  EXPECT_TRUE(repo
                  .claim_due("sender_c", "2026-01-01T00:01:59.000Z",
                             "2026-01-01T00:03:59.000Z", 2)
                  .value()
                  .empty());

  // After lease expiry another sender reclaims both rows.
  const std::string reclaim_at = "2026-01-01T00:02:00.000Z";
  const auto reclaimed = repo.claim_due("sender_c", reclaim_at,
                                        "2026-01-01T00:04:00.000Z", 2);
  ASSERT_TRUE(reclaimed.ok()) << reclaimed.error().describe();
  ASSERT_EQ(reclaimed.value().size(), 2U);
  for (const auto& row : reclaimed.value()) {
    EXPECT_EQ(row.claimed_by, "sender_c");
  }

  // Recording an outcome clears the claim.
  ASSERT_TRUE(repo
                  .record_attempt(a.value().id, "sent", 1, std::nullopt, std::nullopt, 200,
                                  reclaim_at, reclaim_at)
                  .ok());
  auto sent = repo.get(a.value().id);
  ASSERT_TRUE(sent.ok() && sent.value().has_value());
  EXPECT_EQ(sent.value()->status, "sent");
  EXPECT_FALSE(sent.value()->claimed_by.has_value());
  EXPECT_FALSE(sent.value()->claimed_until_utc.has_value());

  // Releasing a claim leaves the row pending and immediately claimable.
  const std::string before_c_expiry = "2026-01-01T00:01:30.000Z";
  ASSERT_TRUE(repo.release_claim(b.value().id, before_c_expiry).ok());
  auto released = repo.get(b.value().id);
  ASSERT_TRUE(released.ok() && released.value().has_value());
  EXPECT_EQ(released.value()->status, "pending");
  EXPECT_FALSE(released.value()->claimed_by.has_value());
  const auto released_due = repo.list_due(before_c_expiry);
  ASSERT_TRUE(released_due.ok());
  ASSERT_EQ(released_due.value().size(), 1U);
  EXPECT_EQ(released_due.value()[0].id, b.value().id);
  EXPECT_EQ(repo.release_claim(9999, reclaim_at).error().code, ErrorCode::not_found);

  // Requeue clears a stale claim and resets the attempt budget.
  ASSERT_TRUE(repo
                  .record_attempt(c.value().id, "failed_permanent", 8, std::nullopt, "bad", 400,
                                  reclaim_at, std::nullopt)
                  .ok());
  ASSERT_TRUE(repo.claim_due("sender_d", reclaim_at, "2026-01-01T00:04:00.000Z", 1).ok());
  ASSERT_TRUE(repo.requeue(c.value().id, "2026-01-01T05:00:00.000Z").ok());
  auto requeued = repo.get(c.value().id);
  ASSERT_TRUE(requeued.ok() && requeued.value().has_value());
  EXPECT_EQ(requeued.value()->status, "pending");
  EXPECT_EQ(requeued.value()->attempts, 0);
  EXPECT_FALSE(requeued.value()->claimed_by.has_value());
}

TEST(AlertRepoTest, LongListQueriesAreClampedToBoundedLimits) {
  TempDbPath db_path("alert_bounds");
  Database db = open_migrated(db_path);
  EventRepo events(db);
  AlertRepo repo(db);
  insert_event(events, "evt_bounds", "cam1", "r1");
  for (int i = 0; i < 1005; ++i) {
    ASSERT_TRUE(repo.enqueue(make_alert("evt_bounds", "ch_" + std::to_string(i))).ok());
  }
  const auto recent_huge = repo.list_recent(1000000);
  ASSERT_TRUE(recent_huge.ok());
  EXPECT_EQ(recent_huge.value().size(), 1000U);
  const auto filtered_huge = repo.list_filtered(std::nullopt, std::nullopt, 1000000);
  ASSERT_TRUE(filtered_huge.ok());
  EXPECT_EQ(filtered_huge.value().size(), 1000U);
  const auto recent_zero = repo.list_recent(0);
  ASSERT_TRUE(recent_zero.ok());
  EXPECT_EQ(recent_zero.value().size(), 1U);
  const auto filtered_zero = repo.list_filtered("pending", std::nullopt, 0);
  ASSERT_TRUE(filtered_zero.ok());
  EXPECT_EQ(filtered_zero.value().size(), 1U);
}
