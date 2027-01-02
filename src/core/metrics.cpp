#include "core/metrics.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace sentinel::core {
namespace {

double nearest_rank_percentile(const std::vector<double>& sorted, double percentile) {
  if (sorted.empty()) {
    return 0.0;
  }
  const double rank = std::ceil(percentile / 100.0 * static_cast<double>(sorted.size()));
  const auto index = static_cast<std::size_t>(
      std::clamp(rank - 1.0, 0.0, static_cast<double>(sorted.size() - 1)));
  return sorted[index];
}

std::string escape_label_component(std::string_view text) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(text.size());
  for (const char raw : text) {
    const unsigned char ch = static_cast<unsigned char>(raw);
    switch (ch) {
      case '\\':
        out += "\\\\";
        break;
      case ',':
        out += "\\,";
        break;
      case '=':
        out += "\\=";
        break;
      case '{':
        out += "\\{";
        break;
      case '}':
        out += "\\}";
        break;
      case '"':
        out += "\\\"";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (ch < 0x20U || ch == 0x7fU) {
          out += "\\x";
          out.push_back(kHex[(ch >> 4U) & 0x0fU]);
          out.push_back(kHex[ch & 0x0fU]);
        } else {
          out.push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  return out;
}

}  // namespace

MetricsRegistry::MetricsRegistry(std::size_t max_samples_per_histogram, std::size_t max_series)
    : max_samples_(max_samples_per_histogram == 0 ? kDefaultMaxSamples
                                                  : std::min(max_samples_per_histogram,
                                                             kMaxHistogramSamples)),
      max_series_(max_series == 0 ? kDefaultMaxSeries : max_series) {}

std::string MetricsRegistry::series_key(std::string_view name, const MetricLabels& labels) {
  if (labels.empty()) {
    return std::string(name);
  }
  std::string out(name);
  out.push_back('{');
  bool first = true;
  for (const auto& [key, value] : labels) {
    if (!first) {
      out.push_back(',');
    }
    first = false;
    out += escape_label_component(key);
    out.push_back('=');
    out += escape_label_component(value);
  }
  out.push_back('}');
  return out;
}

std::size_t MetricsRegistry::total_series_locked() const noexcept {
  return counters_.size() + gauges_.size() + histograms_.size();
}

void MetricsRegistry::increment(std::string_view name, std::int64_t delta) {
  increment(name, MetricLabels{}, delta);
}

void MetricsRegistry::increment(std::string_view name, const MetricLabels& labels, std::int64_t delta) {
  const std::string key = series_key(name, labels);
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = counters_.find(key);
  if (it != counters_.end()) {
    it->second += delta;
    return;
  }
  if (total_series_locked() >= max_series_) {
    ++dropped_series_;
    return;
  }
  counters_.emplace(key, delta);
}

void MetricsRegistry::set_gauge(std::string_view name, double value) {
  set_gauge(name, MetricLabels{}, value);
}

void MetricsRegistry::set_gauge(std::string_view name, const MetricLabels& labels, double value) {
  if (!std::isfinite(value)) {
    return;
  }
  const std::string key = series_key(name, labels);
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = gauges_.find(key);
  if (it != gauges_.end()) {
    it->second = value;
    return;
  }
  if (total_series_locked() >= max_series_) {
    ++dropped_series_;
    return;
  }
  gauges_.emplace(key, value);
}

void MetricsRegistry::observe(std::string_view name, double value) {
  observe(name, MetricLabels{}, value);
}

void MetricsRegistry::observe(std::string_view name, const MetricLabels& labels, double value) {
  if (!std::isfinite(value)) {
    return;
  }
  const std::string key = series_key(name, labels);
  std::lock_guard<std::mutex> lock(mutex_);
  auto histogram_it = histograms_.find(key);
  if (histogram_it == histograms_.end()) {
    if (total_series_locked() >= max_series_) {
      ++dropped_series_;
      return;
    }
    histogram_it = histograms_.emplace(key, Histogram{}).first;
  }
  Histogram& histogram = histogram_it->second;
  if (histogram.samples.size() < max_samples_) {
    histogram.samples.push_back(value);
  } else {
    histogram.samples[histogram.next] = value;
    histogram.next = (histogram.next + 1) % max_samples_;
  }
  if (histogram.count == 0) {
    histogram.min = value;
    histogram.max = value;
  } else {
    histogram.min = std::min(histogram.min, value);
    histogram.max = std::max(histogram.max, value);
  }
  histogram.count += 1;
  histogram.sum += value;
}

std::int64_t MetricsRegistry::counter(std::string_view name, const MetricLabels& labels) const {
  const std::string key = series_key(name, labels);
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = counters_.find(key);
  return it == counters_.end() ? 0 : it->second;
}

std::optional<double> MetricsRegistry::gauge(std::string_view name,
                                             const MetricLabels& labels) const {
  const std::string key = series_key(name, labels);
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = gauges_.find(key);
  if (it == gauges_.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<MetricsRegistry::HistogramSummary> MetricsRegistry::histogram(
    std::string_view name, const MetricLabels& labels) const {
  const std::string key = series_key(name, labels);
  thread_local std::vector<double> samples_copy;
  samples_copy.clear();
  HistogramSummary summary;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = histograms_.find(key);
    if (it == histograms_.end()) {
      return std::nullopt;
    }
    const Histogram& histogram = it->second;
    samples_copy.assign(histogram.samples.begin(), histogram.samples.end());
    summary.count = histogram.count;
    summary.sum = histogram.sum;
    summary.min = histogram.min;
    summary.max = histogram.max;
  }
  std::sort(samples_copy.begin(), samples_copy.end());
  summary.p50 = nearest_rank_percentile(samples_copy, 50.0);
  summary.p95 = nearest_rank_percentile(samples_copy, 95.0);
  summary.p99 = nearest_rank_percentile(samples_copy, 99.0);
  return summary;
}

nlohmann::ordered_json MetricsRegistry::snapshot_json() const {
  nlohmann::ordered_json counters_json = nlohmann::ordered_json::object();
  nlohmann::ordered_json gauges_json = nlohmann::ordered_json::object();
  nlohmann::ordered_json histograms_json = nlohmann::ordered_json::object();

  std::map<std::string, std::int64_t> counters_copy;
  std::map<std::string, double> gauges_copy;
  std::vector<std::string> histogram_keys;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    counters_copy = counters_;
    gauges_copy = gauges_;
    histogram_keys.reserve(histograms_.size());
    for (const auto& [key, histogram] : histograms_) {
      (void)histogram;
      histogram_keys.push_back(key);
    }
  }

  for (const auto& [key, value] : counters_copy) {
    counters_json[key] = value;
  }
  for (const auto& [key, value] : gauges_copy) {
    gauges_json[key] = value;
  }

  // Copy/percentile one histogram at a time to avoid duplicating every sample
  // window in memory for large registries. Each histogram is internally
  // consistent (lifetime stats and sample window copied under the same lock).
  thread_local std::vector<double> samples;
  for (const std::string& key : histogram_keys) {
    samples.clear();
    struct Lifetime {
      std::uint64_t count = 0;
      double sum = 0.0;
      double min = 0.0;
      double max = 0.0;
    } lifetime;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto it = histograms_.find(key);
      if (it == histograms_.end()) {
        continue;
      }
      const Histogram& histogram = it->second;
      samples.assign(histogram.samples.begin(), histogram.samples.end());
      lifetime.count = histogram.count;
      lifetime.sum = histogram.sum;
      lifetime.min = histogram.min;
      lifetime.max = histogram.max;
    }
    std::sort(samples.begin(), samples.end());
    nlohmann::ordered_json entry = nlohmann::ordered_json::object();
    entry["count"] = lifetime.count;
    entry["sum"] = lifetime.sum;
    entry["min"] = lifetime.min;
    entry["max"] = lifetime.max;
    entry["p50"] = nearest_rank_percentile(samples, 50.0);
    entry["p95"] = nearest_rank_percentile(samples, 95.0);
    entry["p99"] = nearest_rank_percentile(samples, 99.0);
    histograms_json[key] = std::move(entry);
  }

  nlohmann::ordered_json root = nlohmann::ordered_json::object();
  root["counters"] = std::move(counters_json);
  root["gauges"] = std::move(gauges_json);
  root["histograms"] = std::move(histograms_json);
  return root;
}

void MetricsRegistry::reset() {
  std::lock_guard<std::mutex> lock(mutex_);
  counters_.clear();
  gauges_.clear();
  histograms_.clear();
  dropped_series_ = 0;
}

std::uint64_t MetricsRegistry::dropped_series_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return dropped_series_;
}

}  // namespace sentinel::core
