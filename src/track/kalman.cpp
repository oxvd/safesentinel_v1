#include "track/kalman.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <utility>

namespace sentinel::track {
namespace {

using Covariance = std::array<double, 64>;

double& at(Covariance& matrix, int row, int col) {
  return matrix[static_cast<std::size_t>(row * 8 + col)];
}

std::array<double, 8> to_vector(const BoxState& state) {
  return {state.cx, state.cy, state.w, state.h, state.vcx, state.vcy, state.vw, state.vh};
}

BoxState from_vector(const std::array<double, 8>& values) {
  BoxState state;
  state.cx = static_cast<float>(values[0]);
  state.cy = static_cast<float>(values[1]);
  state.w = static_cast<float>(values[2]);
  state.h = static_cast<float>(values[3]);
  state.vcx = static_cast<float>(values[4]);
  state.vcy = static_cast<float>(values[5]);
  state.vw = static_cast<float>(values[6]);
  state.vh = static_cast<float>(values[7]);
  return state;
}

template <std::size_t N>
bool all_finite(const std::array<double, N>& values) {
  for (const double value : values) {
    if (!std::isfinite(value)) {
      return false;
    }
  }
  return true;
}

bool state_is_finite(const BoxState& state) {
  return std::isfinite(state.cx) && std::isfinite(state.cy) && std::isfinite(state.w) &&
         std::isfinite(state.h) && std::isfinite(state.vcx) && std::isfinite(state.vcy) &&
         std::isfinite(state.vw) && std::isfinite(state.vh);
}

// Inverts a 4x4 matrix with partial pivoting; returns false when singular.
bool invert_4x4(const std::array<double, 16>& matrix, std::array<double, 16>& inverse) {
  std::array<double, 4 * 8> augmented{};
  for (int row = 0; row < 4; ++row) {
    for (int col = 0; col < 4; ++col) {
      augmented[static_cast<std::size_t>(row * 8 + col)] =
          matrix[static_cast<std::size_t>(row * 4 + col)];
      augmented[static_cast<std::size_t>(row * 8 + 4 + col)] = row == col ? 1.0 : 0.0;
    }
  }
  for (int col = 0; col < 4; ++col) {
    int pivot = col;
    double best = std::abs(augmented[static_cast<std::size_t>(col * 8 + col)]);
    for (int row = col + 1; row < 4; ++row) {
      const double candidate = std::abs(augmented[static_cast<std::size_t>(row * 8 + col)]);
      if (candidate > best) {
        best = candidate;
        pivot = row;
      }
    }
    if (!std::isfinite(best) || best < 1e-12) {
      return false;
    }
    if (pivot != col) {
      for (int k = 0; k < 8; ++k) {
        std::swap(augmented[static_cast<std::size_t>(col * 8 + k)],
                  augmented[static_cast<std::size_t>(pivot * 8 + k)]);
      }
    }
    const double divisor = augmented[static_cast<std::size_t>(col * 8 + col)];
    if (!std::isfinite(divisor) || std::abs(divisor) < 1e-15) {
      return false;
    }
    for (int k = 0; k < 8; ++k) {
      augmented[static_cast<std::size_t>(col * 8 + k)] /= divisor;
    }
    for (int row = 0; row < 4; ++row) {
      if (row == col) {
        continue;
      }
      const double factor = augmented[static_cast<std::size_t>(row * 8 + col)];
      if (factor == 0.0) {
        continue;
      }
      for (int k = 0; k < 8; ++k) {
        augmented[static_cast<std::size_t>(row * 8 + k)] -=
            factor * augmented[static_cast<std::size_t>(col * 8 + k)];
      }
    }
  }
  for (int row = 0; row < 4; ++row) {
    for (int col = 0; col < 4; ++col) {
      const double value = augmented[static_cast<std::size_t>(row * 8 + 4 + col)];
      if (!std::isfinite(value)) {
        return false;
      }
      inverse[static_cast<std::size_t>(row * 4 + col)] = value;
    }
  }
  return true;
}

}  // namespace

KalmanFilter::KalmanFilter(const BoxState& initial, float process_noise_q,
                           float measurement_noise_r)
    : state_(initial), q_(process_noise_q), r_(measurement_noise_r) {
  if (!state_is_finite(initial)) {
    throw std::invalid_argument("KalmanFilter initial state must be finite");
  }
  if (!std::isfinite(q_) || !(q_ > 0.0F) || !std::isfinite(r_) || !(r_ > 0.0F)) {
    throw std::invalid_argument("KalmanFilter noise parameters must be finite and positive");
  }
  covariance_.fill(0.0);
  const double r = static_cast<double>(r_);
  at(covariance_, 0, 0) = r;
  at(covariance_, 1, 1) = r;
  at(covariance_, 2, 2) = r;
  at(covariance_, 3, 3) = r;
  at(covariance_, 4, 4) = 10.0;
  at(covariance_, 5, 5) = 10.0;
  at(covariance_, 6, 6) = 10.0;
  at(covariance_, 7, 7) = 10.0;
}

void KalmanFilter::predict(float dt_seconds) {
  const double dt = static_cast<double>(dt_seconds);
  if (!std::isfinite(dt) || dt < 0.0) {
    last_dt_ = 0.0F;
    return;
  }
  // F = I with F[i][i+4] = dt for i in 0..3.
  std::array<double, 64> transition{};
  for (int i = 0; i < 8; ++i) {
    at(transition, i, i) = 1.0;
  }
  for (int i = 0; i < 4; ++i) {
    at(transition, i, i + 4) = dt;
  }
  const auto vector = to_vector(state_);
  std::array<double, 8> predicted{};
  for (int row = 0; row < 8; ++row) {
    double sum = 0.0;
    for (int col = 0; col < 8; ++col) {
      sum += at(transition, row, col) * vector[static_cast<std::size_t>(col)];
    }
    predicted[static_cast<std::size_t>(row)] = sum;
  }
  if (!all_finite(predicted)) {
    last_dt_ = 0.0F;
    return;
  }

  // P = F P F^T + Q
  Covariance fp{};
  for (int row = 0; row < 8; ++row) {
    for (int col = 0; col < 8; ++col) {
      double sum = 0.0;
      for (int k = 0; k < 8; ++k) {
        sum += at(transition, row, k) * at(covariance_, k, col);
      }
      at(fp, row, col) = sum;
    }
  }
  Covariance next{};
  for (int row = 0; row < 8; ++row) {
    for (int col = 0; col < 8; ++col) {
      double sum = 0.0;
      for (int k = 0; k < 8; ++k) {
        sum += at(fp, row, k) * at(transition, col, k);
      }
      at(next, row, col) = sum;
    }
  }
  const double q = static_cast<double>(q_);
  for (int i = 0; i < 4; ++i) {
    at(next, i, i) += q;
  }
  for (int i = 4; i < 8; ++i) {
    at(next, i, i) += 10.0 * q;
  }
  if (!all_finite(next)) {
    last_dt_ = 0.0F;
    return;
  }
  state_ = from_vector(predicted);
  covariance_ = next;
  last_dt_ = dt_seconds;
}

void KalmanFilter::update(float cx, float cy, float width, float height) {
  if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(width) ||
      !std::isfinite(height) || !state_is_finite(state_)) {
    return;
  }
  const std::array<double, 4> measurement{cx, cy, width, height};
  const auto vector = to_vector(state_);
  std::array<double, 4> residual{};
  for (int i = 0; i < 4; ++i) {
    residual[static_cast<std::size_t>(i)] =
        measurement[static_cast<std::size_t>(i)] - vector[static_cast<std::size_t>(i)];
  }
  // S = H P H^T + R  (H selects the first four states)
  std::array<double, 16> s{};
  for (int row = 0; row < 4; ++row) {
    for (int col = 0; col < 4; ++col) {
      s[static_cast<std::size_t>(row * 4 + col)] = at(covariance_, row, col);
    }
  }
  const double r = static_cast<double>(r_);
  for (int i = 0; i < 4; ++i) {
    s[static_cast<std::size_t>(i * 4 + i)] += r;
  }
  std::array<double, 16> s_inverse{};
  if (!invert_4x4(s, s_inverse)) {
    return;
  }
  // K = P H^T S^-1  (8x4)
  std::array<double, 32> gain{};
  for (int row = 0; row < 8; ++row) {
    for (int col = 0; col < 4; ++col) {
      double sum = 0.0;
      for (int k = 0; k < 4; ++k) {
        sum += at(covariance_, row, k) * s_inverse[static_cast<std::size_t>(k * 4 + col)];
      }
      gain[static_cast<std::size_t>(row * 4 + col)] = sum;
    }
  }
  if (!all_finite(gain)) {
    return;
  }
  std::array<double, 8> updated = vector;
  for (int row = 0; row < 8; ++row) {
    double sum = 0.0;
    for (int col = 0; col < 4; ++col) {
      sum += gain[static_cast<std::size_t>(row * 4 + col)] *
             residual[static_cast<std::size_t>(col)];
    }
    updated[static_cast<std::size_t>(row)] += sum;
  }
  if (!all_finite(updated)) {
    return;
  }

  // Joseph-form covariance update for numerical stability and symmetry:
  //   P = (I - K H) P (I - K H)^T + K R K^T
  Covariance ah{};
  for (int i = 0; i < 8; ++i) {
    at(ah, i, i) = 1.0;
  }
  for (int row = 0; row < 8; ++row) {
    for (int col = 0; col < 4; ++col) {
      at(ah, row, col) -= gain[static_cast<std::size_t>(row * 4 + col)];
    }
  }
  Covariance ap{};
  for (int row = 0; row < 8; ++row) {
    for (int col = 0; col < 8; ++col) {
      double sum = 0.0;
      for (int k = 0; k < 8; ++k) {
        sum += at(ah, row, k) * at(covariance_, k, col);
      }
      at(ap, row, col) = sum;
    }
  }
  Covariance next{};
  for (int row = 0; row < 8; ++row) {
    for (int col = 0; col < 8; ++col) {
      double sum = 0.0;
      for (int k = 0; k < 8; ++k) {
        sum += at(ap, row, k) * at(ah, col, k);
      }
      for (int k = 0; k < 4; ++k) {
        const double k_row = gain[static_cast<std::size_t>(row * 4 + k)];
        const double k_col = gain[static_cast<std::size_t>(col * 4 + k)];
        sum += k_row * r * k_col;
      }
      at(next, row, col) = sum;
    }
  }
  if (!all_finite(next)) {
    return;
  }
  state_ = from_vector(updated);
  covariance_ = next;
}

}  // namespace sentinel::track
