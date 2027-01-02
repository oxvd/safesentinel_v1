#include "geom/polygon.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

#include <opencv2/imgproc.hpp>

namespace sentinel::geom {
namespace {

constexpr double kGridScale = 100000.0;
// Clamp extreme normalized coordinates so integer grid differences/products
// cannot overflow int64. Normalized polygons live in [0,1]; this only affects
// pathological inputs.
constexpr double kMaxGridCoordinate = 1.0e9;
constexpr int kMaxRasterDimension = 8192;
constexpr std::uint64_t kMaxRasterPixels = 64ULL * 1024ULL * 1024ULL;
constexpr int kMaxDilationMargin = 1024;

bool finite_point(const Point& point) {
  return std::isfinite(point.x) && std::isfinite(point.y);
}

std::int64_t grid_coord(float value) {
  const double scaled = static_cast<double>(value) * kGridScale;
  if (!std::isfinite(scaled)) {
    if (scaled > 0.0) {
      return static_cast<std::int64_t>(kMaxGridCoordinate);
    }
    if (scaled < 0.0) {
      return -static_cast<std::int64_t>(kMaxGridCoordinate);
    }
    return 0;
  }
  const double clamped = std::clamp(scaled, -kMaxGridCoordinate, kMaxGridCoordinate);
  return static_cast<std::int64_t>(std::llround(clamped));
}

std::int64_t safe_cross(std::int64_t ax, std::int64_t ay, std::int64_t bx, std::int64_t by,
                        std::int64_t px, std::int64_t py) {
  const std::int64_t dx1 = bx - ax;
  const std::int64_t dy1 = by - ay;
  const std::int64_t dx2 = px - ax;
  const std::int64_t dy2 = py - ay;
  // Grid coordinates are clamped to +/-1e9, so each product fits int64 and
  // their difference cannot overflow.
  const double cross = static_cast<double>(dx1) * static_cast<double>(dy2) -
                       static_cast<double>(dy1) * static_cast<double>(dx2);
  if (cross > 0.0) {
    return 1;
  }
  if (cross < 0.0) {
    return -1;
  }
  return 0;
}

bool point_in_polygon_grid(std::int64_t px, std::int64_t py, const std::vector<std::int64_t>& xs,
                           const std::vector<std::int64_t>& ys) {
  const std::size_t count = xs.size();
  // Boundary counts as inside.
  for (std::size_t i = 0; i < count; ++i) {
    const std::size_t j = (i + count - 1) % count;
    const std::int64_t ax = xs[j];
    const std::int64_t ay = ys[j];
    const std::int64_t bx = xs[i];
    const std::int64_t by = ys[i];
    const std::int64_t cross = safe_cross(ax, ay, bx, by, px, py);
    if (cross != 0) {
      continue;
    }
    if (px < std::min(ax, bx) || px > std::max(ax, bx) || py < std::min(ay, by) ||
        py > std::max(ay, by)) {
      continue;
    }
    return true;
  }
  bool inside = false;
  for (std::size_t i = 0; i < count; ++i) {
    const std::size_t j = (i + count - 1) % count;
    const double xi = static_cast<double>(xs[i]);
    const double yi = static_cast<double>(ys[i]);
    const double xj = static_cast<double>(xs[j]);
    const double yj = static_cast<double>(ys[j]);
    if ((yi > static_cast<double>(py)) != (yj > static_cast<double>(py))) {
      const double x_intersection = xi + (static_cast<double>(py) - yi) * (xj - xi) / (yj - yi);
      if (static_cast<double>(px) < x_intersection) {
        inside = !inside;
      }
    }
  }
  return inside;
}

struct GridPolygon {
  std::vector<std::int64_t> xs;
  std::vector<std::int64_t> ys;
  std::int64_t min_x = 0;
  std::int64_t max_x = 0;
  std::int64_t min_y = 0;
  std::int64_t max_y = 0;
};

}  // namespace

bool point_in_polygon(const Point& point, std::span<const Point> polygon) {
  const std::size_t count = polygon.size();
  if (count < 3 || !finite_point(point)) {
    return false;
  }
  std::vector<std::int64_t> xs(count);
  std::vector<std::int64_t> ys(count);
  for (std::size_t i = 0; i < count; ++i) {
    if (!finite_point(polygon[i])) {
      return false;
    }
    xs[i] = grid_coord(polygon[i].x);
    ys[i] = grid_coord(polygon[i].y);
  }
  return point_in_polygon_grid(grid_coord(point.x), grid_coord(point.y), xs, ys);
}

double polygon_area(std::span<const Point> polygon) {
  const std::size_t count = polygon.size();
  if (count < 3) {
    return 0.0;
  }
  double twice_area = 0.0;
  for (std::size_t i = 0; i < count; ++i) {
    if (!finite_point(polygon[i])) {
      return 0.0;
    }
    const std::size_t j = (i + 1) % count;
    twice_area += static_cast<double>(polygon[i].x) * static_cast<double>(polygon[j].y) -
                  static_cast<double>(polygon[j].x) * static_cast<double>(polygon[i].y);
  }
  if (!std::isfinite(twice_area)) {
    return 0.0;
  }
  return std::abs(twice_area) * 0.5;
}

cv::Mat rasterize_union_mask(int width, int height, const std::vector<Polygon>& polygons,
                             int margin_px) {
  if (width <= 0 || height <= 0) {
    return cv::Mat();
  }
  if (width > kMaxRasterDimension || height > kMaxRasterDimension ||
      static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) >
          kMaxRasterPixels) {
    throw std::invalid_argument("rasterize_union_mask dimensions exceed bounds");
  }
  if (margin_px > kMaxDilationMargin) {
    throw std::invalid_argument("rasterize_union_mask margin exceeds bounds");
  }
  cv::Mat mask = cv::Mat::zeros(height, width, CV_8U);
  if (polygons.empty()) {
    return mask;
  }
  std::vector<GridPolygon> grid_polygons;
  grid_polygons.reserve(polygons.size());
  for (const Polygon& polygon : polygons) {
    if (polygon.size() < 3) {
      continue;
    }
    GridPolygon grid;
    grid.xs.reserve(polygon.size());
    grid.ys.reserve(polygon.size());
    bool valid = true;
    for (const Point& point : polygon) {
      if (!finite_point(point)) {
        valid = false;
        break;
      }
      grid.xs.push_back(grid_coord(point.x));
      grid.ys.push_back(grid_coord(point.y));
    }
    if (!valid) {
      continue;
    }
    grid.min_x = grid.max_x = grid.xs.front();
    grid.min_y = grid.max_y = grid.ys.front();
    for (std::size_t i = 1; i < grid.xs.size(); ++i) {
      grid.min_x = std::min(grid.min_x, grid.xs[i]);
      grid.max_x = std::max(grid.max_x, grid.xs[i]);
      grid.min_y = std::min(grid.min_y, grid.ys[i]);
      grid.max_y = std::max(grid.max_y, grid.ys[i]);
    }
    grid_polygons.push_back(std::move(grid));
  }
  if (grid_polygons.empty()) {
    return mask;
  }

  std::vector<std::int64_t> row_grid(static_cast<std::size_t>(height));
  std::vector<std::int64_t> col_grid(static_cast<std::size_t>(width));
  for (int y = 0; y < height; ++y) {
    row_grid[static_cast<std::size_t>(y)] =
        grid_coord((static_cast<float>(y) + 0.5F) / static_cast<float>(height));
  }
  for (int x = 0; x < width; ++x) {
    col_grid[static_cast<std::size_t>(x)] =
        grid_coord((static_cast<float>(x) + 0.5F) / static_cast<float>(width));
  }
  // Rasterize once with precomputed grid polygons (no per-pixel allocations)
  // and bounding-box rejection; semantics match per-pixel point_in_polygon.
  for (int y = 0; y < height; ++y) {
    auto* row = mask.ptr<std::uint8_t>(y);
    const std::int64_t py = row_grid[static_cast<std::size_t>(y)];
    for (const GridPolygon& polygon : grid_polygons) {
      if (py < polygon.min_y || py > polygon.max_y) {
        continue;
      }
      for (int x = 0; x < width; ++x) {
        if (row[x] != 0) {
          continue;
        }
        const std::int64_t px = col_grid[static_cast<std::size_t>(x)];
        if (px < polygon.min_x || px > polygon.max_x) {
          continue;
        }
        if (point_in_polygon_grid(px, py, polygon.xs, polygon.ys)) {
          row[x] = 255;
        }
      }
    }
  }
  if (margin_px > 0) {
    const int kernel_size = 2 * margin_px + 1;
    const cv::Mat kernel =
        cv::getStructuringElement(cv::MORPH_RECT, cv::Size(kernel_size, kernel_size));
    cv::dilate(mask, mask, kernel);
  }
  return mask;
}

}  // namespace sentinel::geom
