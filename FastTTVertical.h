// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <algorithm>
#include <immintrin.h>

namespace fasttt {
constexpr int symbol_bytes = sizeof(__m256i);

// FastTT vertical traversal. Each accumulator owns one complete output symbol.
inline void xor_columns(const auto* const* data, int k, int count, auto* output)
{
  constexpr int unroll = 4;
  int t = 0;
  for (; t + unroll <= count; t += unroll) {
    __m256i sum[unroll];
    for (int u = 0; u < unroll; ++u) {
      sum[u] = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(
          data[0] + (t + u) * symbol_bytes));
    }
    for (int j = 1; j < k; ++j) {
      for (int u = 0; u < unroll; ++u) {
        const auto value = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(
            data[j] + (t + u) * symbol_bytes));
        sum[u] = _mm256_xor_si256(sum[u], value);
      }
    }
    for (int u = 0; u < unroll; ++u) {
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + (t + u) * symbol_bytes), sum[u]);
    }
  }
  for (; t < count; ++t) {
    auto sum = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data[0] + t * symbol_bytes));
    for (int j = 1; j < k; ++j) {
      const auto value = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data[j] + t * symbol_bytes));
      sum = _mm256_xor_si256(sum, value);
    }
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + t * symbol_bytes), sum);
  }
}

// Single G repair only. Advances this call's input pointers, never the shard bytes.
inline void rebuild_global(auto** data, int k, int n, bool plus, auto* output, bool with_tail)
{
  const auto edge = [&](int t) {
    auto sum = _mm256_setzero_si256();
    for (int shift = std::max(0, t - n + 1); shift < std::min(k, t + 1); ++shift) {
      const int j = plus ? shift : k - 1 - shift;
      const auto value = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(
          data[j] + (t - shift) * symbol_bytes));
      sum = _mm256_xor_si256(sum, value);
    }
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + t * symbol_bytes), sum);
  };

  // Only legacy TSX with Redis omits the tail. LRC always generates it.
  if (with_tail) {
    for (int t = n; t < n + k - 1; ++t)
      edge(t);
  }
  for (int t = 0; t < std::min(k - 1, n); ++t)
    edge(t);
  if (n < k)
    return;

  // Align each input with G[k-1] once. All k inputs then advance together.
  for (int j = 0; j < k; ++j)
    data[j] += (plus ? k - 1 - j : j) * symbol_bytes;
  xor_columns(data, k, n - k + 1, output + (k - 1) * symbol_bytes);
}
} // namespace fasttt
