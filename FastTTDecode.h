// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <immintrin.h>
#include <span>
#include "include/buffer.h"

namespace fasttt {
using std::size_t;
using std::ptrdiff_t;
constexpr unsigned shift_bytes = 32;
static_assert(shift_bytes == sizeof(__m256i));
constexpr int window_symbols = 16;
constexpr std::size_t window_bytes = window_symbols * shift_bytes;

inline __m256i load_symbol(const char* data)
{
  return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data));
}

inline void store_symbol(char* data, __m256i value)
{
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(data), value);
}

inline void xor_symbol(char* output, __m256i value)
{
  store_symbol(output, _mm256_xor_si256(load_symbol(output), value));
}

// Allocate only when Ceph supplied a short output. The benchmark can
// preallocate this exact length and reuse it across all timed iterations.
inline char* prepare_output(ceph::bufferlist& output, unsigned length)
{
  if (output.length() != length) {
    output.clear();
    output.push_back(ceph::buffer::create_aligned(length, shift_bytes));
  }
  return output.c_str();
}

// These views borrow the current decode's buffers only.
struct ParityInput {
  const char* main = nullptr;
  std::size_t main_size = 0;
  const char* tail = nullptr; // Only used with external tails.
};

// D[j][t] reaches at most two shifted global rows and one unshifted row (P0 or L).
struct Contribution {
  std::ptrdiff_t plus = 0;
  std::ptrdiff_t minus = 0;
  char* local = nullptr;  // P0 in FastTT, L0 or L1 in FastTT-LRC.
};

// A row writes directly into the missing data or parity shard.
struct MappedParity {
  ParityInput input;
  Contribution feedback;        // Where a solved data symbol must go next.
  char* output = nullptr;
  std::size_t pivot = 0;         // Shift of the target data in this parity.
  std::size_t length = 0;
  bool solves_joint_data() const { return input.main != nullptr; }
  void initialize(std::size_t begin, std::size_t end) const;
  template<bool CheckEdges>
  void add(std::size_t t, std::ptrdiff_t shift, __m256i value) const;
};

inline void MappedParity::initialize(size_t begin, size_t end) const
{
  if (!output || begin >= length) {
    return;
  }
  end = std::min(end, length);
  if (!input.main) {
    memset(output + begin, 0, end - begin);
    return;
  }
  size_t pos = begin;
  const size_t main_end = std::min(end, input.main_size > pivot ? input.main_size - pivot : 0);
  #pragma GCC unroll 4
  for (; pos < main_end; pos += shift_bytes) {
    store_symbol(output + pos, load_symbol(input.main + pivot + pos));
  }
  for (; pos < end; pos += shift_bytes) {
    store_symbol(output + pos, load_symbol(input.tail + (pivot + pos - input.main_size)));
  }
}

template<bool CheckEdges>
inline void MappedParity::add(size_t t, ptrdiff_t shift, __m256i value) const
{
  const size_t pos = size_t(ptrdiff_t(t) + shift);
  if (output && (!CheckEdges || pos < length)) {
    xor_symbol(output + pos, value);
  }
}

// Subs: read one surviving data shard once. The unshifted destination is
// P0 in ordinary FastTT, or the current group's active L in FastTT-LRC.
[[gnu::always_inline]] inline void substitute(
    const MappedParity& plus, const MappedParity& minus, const Contribution& to,
    const char* src, size_t begin, size_t end, bool interior)
{
  char* sum = to.local;
  if (!interior) {
    for (size_t t = begin; t < end; t += shift_bytes) {
      const auto value = load_symbol(src + t);
      plus.add<true>(t, to.plus, value);
      minus.add<true>(t, to.minus, value);
      if (sum) {
        xor_symbol(sum + t, value);
      }
    }
    return;
  }

  // Choose the active rows once per shard. There is always at least one G.
  char* primary = plus.output ? plus.output + begin + to.plus : minus.output + begin + to.minus;
  char* secondary = plus.output && minus.output ? minus.output + begin + to.minus : nullptr;
  const auto update = [&](auto*... rows) {
    for (size_t i = 0; i < end - begin; i += shift_bytes) {
      const auto value = load_symbol(src + begin + i);
      xor_symbol(primary + i, value);
      (xor_symbol(rows + i, value), ...);
    }
  };
  if (secondary && sum) {
    update(secondary, sum + begin);
  } else if (secondary || sum) {
    update(secondary ? secondary : sum + begin);
  } else {
    update();
  }
}

// Elim: cancel the recovered endpoints in P0 or the corresponding local
// equations. Feed each result back to G+/G- directly from its register.
[[gnu::always_inline]] inline void two_tone_elimination(
    const MappedParity& plus, const MappedParity& minus,
    const MappedParity& first, const MappedParity* second,
    size_t begin, size_t end, bool interior)
{
  const bool solve_plus = plus.solves_joint_data();
  const bool solve_minus = minus.solves_joint_data();
  const bool update_first = first.output;
  const bool update_second = second && second->output;
  const auto eliminate = [&]<bool CheckEdges>() __attribute__((always_inline)) {
    for (size_t t = begin; t < end; t += shift_bytes) {
      // G+ and G- give the two ends first. Keep both values in registers
      // until they have also canceled their terms in the unshifted equations.
      const auto left = solve_plus ? load_symbol(plus.output + t) : _mm256_setzero_si256();
      const auto right = solve_minus ? load_symbol(minus.output + t) : _mm256_setzero_si256();
      if (solve_plus) {
        minus.add<CheckEdges>(t, plus.feedback.minus, left);
      }
      if (solve_minus) {
        plus.add<CheckEdges>(t, minus.feedback.plus, right);
      }
      const auto finish_sum = [&](const MappedParity& equation) {
        auto value = load_symbol(equation.output + t);
        if (plus.feedback.local == equation.output) {
          value = _mm256_xor_si256(value, left);
        }
        if (minus.feedback.local == equation.output) {
          value = _mm256_xor_si256(value, right);
        }
        store_symbol(equation.output + t, value);
        if (equation.solves_joint_data()) {
          plus.add<CheckEdges>(t, equation.feedback.plus, value);
          minus.add<CheckEdges>(t, equation.feedback.minus, value);
        }
      };
      if (update_first) {
        finish_sum(first);
      }
      if (update_second) {
        finish_sum(*second);
      }
    }
  };
  if (interior) {
    eliminate.template operator()<false>();
  } else {
    eliminate.template operator()<true>();
  }
}

// Bind offsets once per repair, not once per window. A null to.local
// means that this source contributes to G only (outside the active L).
struct Survivor {
  const char* data;
  Contribution to;
};

// Ordinary FastTT and joint LRC with at most one unshifted row use the
// same window loop. Independent groups and two active L rows stay in LRC.
inline void decode_horizontal(const MappedParity& plus, const MappedParity& minus,
                              const MappedParity& sum, std::span<const Survivor> inputs,
                              size_t size, size_t tail)
{
  const bool joint = plus.solves_joint_data() || minus.solves_joint_data() ||
                     sum.solves_joint_data();
  for (size_t begin = 0; begin < size + window_bytes; begin += window_bytes) {
    if (begin < size) {
      const size_t end = std::min(begin + window_bytes, size);
      // Init: the previous window already seeded both overlapping G ranges.
      const size_t global_begin = begin == 0 ? 0 : begin + tail;
      plus.initialize(global_begin, end + tail);
      minus.initialize(global_begin, end + tail);
      sum.initialize(begin, end);

      // Subs: one pass over each surviving input feeds every active row.
      const bool interior = begin >= tail && end + tail <= size;
      for (const auto& src : inputs) {
        substitute(plus, minus, src.to, src.data, begin, end, interior);
      }
    }
    // Elim: the following window has supplied all backward contributions.
    if (joint && begin > 0) {
      two_tone_elimination(plus, minus, sum, nullptr, begin - window_bytes,
                           std::min(begin, size), begin + tail <= size);
    }
  }
}

} // namespace fasttt
