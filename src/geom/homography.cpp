#include "geom/homography.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <utility>

namespace sentinel::geom {
namespace {

bool finite_point(const Vec2& point) {
  return std::isfinite(point.x) && std::isfinite(point.y);
}

// Solves an n x n linear system A x = b (row-major A) with partial pivoting.
bool solve_linear(int n, std::vector<double> matrix, std::vector<double> rhs,
                  std::vector<double>& solution) {
  for (const double value : matrix) {
    if (!std::isfinite(value)) {
      return false;
    }
  }
  for (const double value : rhs) {
    if (!std::isfinite(value)) {
      return false;
    }
  }
  for (int col = 0; col < n; ++col) {
    int pivot = col;
    double best = std::abs(matrix[static_cast<std::size_t>(col * n + col)]);
    for (int row = col + 1; row < n; ++row) {
      const double candidate = std::abs(matrix[static_cast<std::size_t>(row * n + col)]);
      if (candidate > best) {
        best = candidate;
        pivot = row;
      }
    }
    if (!std::isfinite(best) || best < 1e-12) {
      return false;
    }
    if (pivot != col) {
      for (int k = 0; k < n; ++k) {
        std::swap(matrix[static_cast<std::size_t>(col * n + k)],
                  matrix[static_cast<std::size_t>(pivot * n + k)]);
      }
      std::swap(rhs[static_cast<std::size_t>(col)], rhs[static_cast<std::size_t>(pivot)]);
    }
    const double divisor = matrix[static_cast<std::size_t>(col * n + col)];
    if (!std::isfinite(divisor) || std::abs(divisor) < 1e-15) {
      return false;
    }
    for (int k = col; k < n; ++k) {
      matrix[static_cast<std::size_t>(col * n + k)] /= divisor;
    }
    rhs[static_cast<std::size_t>(col)] /= divisor;
    for (int row = 0; row < n; ++row) {
      if (row == col) {
        continue;
      }
      const double factor = matrix[static_cast<std::size_t>(row * n + col)];
      if (factor == 0.0) {
        continue;
      }
      for (int k = col; k < n; ++k) {
        matrix[static_cast<std::size_t>(row * n + k)] -=
            factor * matrix[static_cast<std::size_t>(col * n + k)];
      }
      rhs[static_cast<std::size_t>(row)] -= factor * rhs[static_cast<std::size_t>(col)];
    }
  }
  for (const double value : rhs) {
    if (!std::isfinite(value)) {
      return false;
    }
  }
  solution = std::move(rhs);
  return true;
}

struct Normalization {
  double scale_x = 1.0;
  double scale_y = 1.0;
  double mean_x = 0.0;
  double mean_y = 0.0;
};

bool compute_normalization(const std::vector<Vec2>& points, Normalization& normalization) {
  double mean_x = 0.0;
  double mean_y = 0.0;
  for (const Vec2& point : points) {
    mean_x += point.x;
    mean_y += point.y;
  }
  mean_x /= static_cast<double>(points.size());
  mean_y /= static_cast<double>(points.size());
  double mean_distance = 0.0;
  for (const Vec2& point : points) {
    mean_distance += std::hypot(point.x - mean_x, point.y - mean_y);
  }
  mean_distance /= static_cast<double>(points.size());
  if (!std::isfinite(mean_distance) || mean_distance <= 1e-12) {
    return false;
  }
  const double scale = std::sqrt(2.0) / mean_distance;
  if (!std::isfinite(scale) || scale <= 0.0) {
    return false;
  }
  normalization.mean_x = mean_x;
  normalization.mean_y = mean_y;
  normalization.scale_x = scale;
  normalization.scale_y = scale;
  return true;
}

std::array<double, 9> multiply_3x3(const std::array<double, 9>& a,
                                   const std::array<double, 9>& b) {
  std::array<double, 9> out{};
  for (int row = 0; row < 3; ++row) {
    for (int col = 0; col < 3; ++col) {
      double sum = 0.0;
      for (int k = 0; k < 3; ++k) {
        sum += a[static_cast<std::size_t>(row * 3 + k)] *
               b[static_cast<std::size_t>(k * 3 + col)];
      }
      out[static_cast<std::size_t>(row * 3 + col)] = sum;
    }
  }
  return out;
}

}  // namespace

std::optional<Homography> Homography::compute(const std::vector<Vec2>& image_points,
                                              const std::vector<Vec2>& world_points,
                                              double* reprojection_error) {
  if (image_points.size() != world_points.size() || image_points.size() < 4) {
    return std::nullopt;
  }
  for (std::size_t i = 0; i < image_points.size(); ++i) {
    if (!finite_point(image_points[i]) || !finite_point(world_points[i])) {
      return std::nullopt;
    }
  }
  // Hartley-style conditioning: normalize both point sets to zero mean and
  // average radius sqrt(2) before solving the DLT normal equations. This keeps
  // the system well-conditioned for large world-coordinate offsets.
  Normalization image_norm;
  Normalization world_norm;
  if (!compute_normalization(image_points, image_norm) ||
      !compute_normalization(world_points, world_norm)) {
    return std::nullopt;
  }
  std::vector<double> normal(8 * 8, 0.0);
  std::vector<double> rhs(8, 0.0);
  const auto accumulate = [&normal, &rhs](const std::array<double, 8>& row, double target) {
    for (std::size_t i = 0; i < 8; ++i) {
      rhs[i] += row[i] * target;
      for (std::size_t j = 0; j < 8; ++j) {
        normal[i * 8 + j] += row[i] * row[j];
      }
    }
  };
  const auto make_row = [](double x, double y, double world, bool for_x) {
    std::array<double, 8> row{};
    if (for_x) {
      row[0] = x;
      row[1] = y;
      row[2] = 1.0;
      row[6] = -world * x;
      row[7] = -world * y;
    } else {
      row[3] = x;
      row[4] = y;
      row[5] = 1.0;
      row[6] = -world * x;
      row[7] = -world * y;
    }
    return row;
  };
  for (std::size_t i = 0; i < image_points.size(); ++i) {
    const double x = (image_points[i].x - image_norm.mean_x) * image_norm.scale_x;
    const double y = (image_points[i].y - image_norm.mean_y) * image_norm.scale_y;
    const double world_x =
        (world_points[i].x - world_norm.mean_x) * world_norm.scale_x;
    const double world_y =
        (world_points[i].y - world_norm.mean_y) * world_norm.scale_y;
    accumulate(make_row(x, y, world_x, true), world_x);
    accumulate(make_row(x, y, world_y, false), world_y);
  }
  std::vector<double> solution;
  if (!solve_linear(8, normal, rhs, solution)) {
    return std::nullopt;
  }
  std::array<double, 9> normalized_h{solution[0], solution[1], solution[2],
                                     solution[3], solution[4], solution[5],
                                     solution[6], solution[7], 1.0};
  const std::array<double, 9> to_image_normalized{
      image_norm.scale_x, 0.0, -image_norm.scale_x * image_norm.mean_x,
      0.0, image_norm.scale_y, -image_norm.scale_y * image_norm.mean_y,
      0.0, 0.0, 1.0};
  const std::array<double, 9> from_world_normalized{
      1.0 / world_norm.scale_x, 0.0, world_norm.mean_x,
      0.0, 1.0 / world_norm.scale_y, world_norm.mean_y,
      0.0, 0.0, 1.0};
  std::array<double, 9> denormalized =
      multiply_3x3(from_world_normalized, multiply_3x3(normalized_h, to_image_normalized));
  for (const double value : denormalized) {
    if (!std::isfinite(value)) {
      return std::nullopt;
    }
  }
  if (std::abs(denormalized[8]) > 1e-12) {
    const double divisor = denormalized[8];
    for (double& value : denormalized) {
      value /= divisor;
    }
    for (const double value : denormalized) {
      if (!std::isfinite(value)) {
        return std::nullopt;
      }
    }
  }
  Homography homography;
  homography.h_ = denormalized;

  // Reprojection error over supplied correspondences.
  double squared_sum = 0.0;
  for (std::size_t i = 0; i < image_points.size(); ++i) {
    const Vec2& image = image_points[i];
    const double w = homography.h_[6] * image.x + homography.h_[7] * image.y + homography.h_[8];
    if (!std::isfinite(w) || std::abs(w) < 1e-12) {
      return std::nullopt;
    }
    const double projected_x = (homography.h_[0] * image.x + homography.h_[1] * image.y +
                                homography.h_[2]) /
                               w;
    const double projected_y = (homography.h_[3] * image.x + homography.h_[4] * image.y +
                                homography.h_[5]) /
                               w;
    const double dx = projected_x - world_points[i].x;
    const double dy = projected_y - world_points[i].y;
    if (!std::isfinite(dx) || !std::isfinite(dy)) {
      return std::nullopt;
    }
    squared_sum += dx * dx + dy * dy;
  }
  if (!std::isfinite(squared_sum)) {
    return std::nullopt;
  }
  homography.reprojection_error_ =
      std::sqrt(squared_sum / static_cast<double>(image_points.size()));
  if (!std::isfinite(homography.reprojection_error_)) {
    return std::nullopt;
  }
  if (reprojection_error != nullptr) {
    *reprojection_error = homography.reprojection_error_;
  }
  return homography;
}

std::optional<Vec2> Homography::project(const Vec2& image_point) const {
  if (!finite_point(image_point)) {
    return std::nullopt;
  }
  const double w = h_[6] * image_point.x + h_[7] * image_point.y + h_[8];
  if (!std::isfinite(w) || std::abs(w) < 1e-12) {
    return std::nullopt;
  }
  const double x = (h_[0] * image_point.x + h_[1] * image_point.y + h_[2]) / w;
  const double y = (h_[3] * image_point.x + h_[4] * image_point.y + h_[5]) / w;
  if (!std::isfinite(x) || !std::isfinite(y)) {
    return std::nullopt;
  }
  return Vec2{x, y};
}

std::optional<double> Homography::distance_m(const Vec2& first_image_point,
                                             const Vec2& second_image_point) const {
  const auto first = project(first_image_point);
  const auto second = project(second_image_point);
  if (!first.has_value() || !second.has_value()) {
    return std::nullopt;
  }
  const double distance = std::hypot(second->x - first->x, second->y - first->y);
  if (!std::isfinite(distance)) {
    return std::nullopt;
  }
  return distance;
}

}  // namespace sentinel::geom
