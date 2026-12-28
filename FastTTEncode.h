// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <array>
#include <map>
#include "FastTTDecode.h"
#include "FastTTVertical.h"

namespace fasttt {

struct ParityWindow {
  char* output;
  size_t overlap_begin;
  size_t overlap_end;

  void add(size_t offset, __m256i symbol) const
  {
    if (offset >= overlap_begin && offset < overlap_end) {
      xor_symbol(output + offset, symbol);
    } else {
      store_symbol(output + offset, symbol);
    }
  }
};

struct WrittenParity {
  char* output;
  size_t begin = 0;
  size_t end = 0;

  ParityWindow add_window(size_t start, size_t stop)
  {
    const ParityWindow window{
      output + start,
      std::clamp(begin, start, stop) - start,
      std::clamp(end, start, stop) - start,
    };
    begin = begin == end ? start : std::min(begin, start);
    end = std::max(end, stop);
    return window;
  }
};

// A null destination is never read or written. The unshifted rows are
// {P0, nullptr} with width k, or {L0, L1} with width k/2.
struct ParityOutputs {
  char* plus;
  char* minus;
  std::array<char*, 2> sums;
};

// CFWP and NMA require consecutive data IDs. All data are known here,
// even when decode only asks for a subset of the encoded rows.
// Keep each loop out of the plugin-specific setup so both plugins run
// the same code. Skip unused directions and sums at compile time.
template<bool WritePlus, bool WriteMinus, bool WriteSums = true>
[[gnu::noinline]] inline void encode_windows(const char* const* inputs, int k, int width,
                           size_t size, const ParityOutputs& out)
{
  WrittenParity forward{out.plus};
  WrittenParity reverse{out.minus};
  for (size_t begin = 0; begin < size; begin += window_bytes) {
    const size_t length = std::min(window_bytes, size - begin);
    const size_t pair_length = length + shift_bytes;
    for (int data = 0; data < k; data += 2) {
      const size_t plus_offset = begin + data * shift_bytes;
      const size_t minus_offset = begin + (k - 2 - data) * shift_bytes;
      const auto plus = WritePlus
        ? forward.add_window(plus_offset, plus_offset + pair_length) : ParityWindow{};
      const auto minus = WriteMinus
        ? reverse.add_window(minus_offset, minus_offset + pair_length) : ParityWindow{};
      const char* even = inputs[data] + begin;
      const char* odd = inputs[data + 1] + begin;
      const int group = data >= width;
      char* sum = WriteSums && out.sums[group] ? out.sums[group] + begin : nullptr;
      const bool first_pair = data == group * width;
      // With odd local width, e.g. k=6, D2 finishes L0 and D3 starts L1.
      const bool split = WriteSums && data + 1 == width;
      char* next_sum = split && out.sums[1] ? out.sums[1] + begin : nullptr;
      auto prev_even = _mm256_setzero_si256();
      auto prev_odd = _mm256_setzero_si256();
      for (size_t i = 0; i < length; i += shift_bytes) {
        const auto current_even = load_symbol(even + i);
        const auto current_odd = load_symbol(odd + i);
        if constexpr (WritePlus) {
          plus.add(i, _mm256_xor_si256(current_even, prev_odd));
        }
        if constexpr (WriteMinus) {
          minus.add(i, _mm256_xor_si256(current_odd, prev_even));
        }
        if (split) {
          if (sum) xor_symbol(sum + i, current_even);
          if (next_sum) store_symbol(next_sum + i, current_odd);
        } else if (sum) {
          const auto pair_sum = _mm256_xor_si256(current_even, current_odd);
          if (first_pair) {
            store_symbol(sum + i, pair_sum);
          } else {
            xor_symbol(sum + i, pair_sum);
          }
        }
        prev_even = current_even;
        prev_odd = current_odd;
      }
      if constexpr (WritePlus) plus.add(length, prev_odd);
      if constexpr (WriteMinus) minus.add(length, prev_even);
    }
  }
}

// Full encoding and parity-only repair share the same traversal selection.
inline void encode_parities(std::map<int, ceph::bufferlist>& work, int k,
                            int width, size_t size, const ParityOutputs& out)
{
  const char* inputs[window_symbols];
  const int symbols = size / shift_bytes;
  if (!out.plus && !out.minus) {
    // minimum_to_decode may have supplied just one local group.
    for (int group = 0; group < 2; ++group) {
      if (out.sums[group]) {
        for (int i = 0; i < width; ++i) {
          inputs[i] = work.at(group * width + i).c_str();
        }
        xor_columns(inputs, width, symbols, out.sums[group]);
      }
    }
    return;
  }

  for (int id = 0; id < k; ++id) {
    inputs[id] = work.at(id).c_str();
  }
  if (!out.sums[0] && !out.sums[1]) {
    if (!out.plus || !out.minus) {
      rebuild_global(inputs, k, symbols, out.plus != nullptr, out.plus ? out.plus : out.minus);
      return;
    }
    // Two G alone never touch P0 or either local group.
    encode_windows<true, true, false>(inputs, k, width, size, out);
    return;
  }
  // Select the shift directions once, outside the symbol loop.
  if (out.plus && out.minus) {
    encode_windows<true, true>(inputs, k, width, size, out);
  } else if (out.plus) {
    encode_windows<true, false>(inputs, k, width, size, out);
  } else {
    encode_windows<false, true>(inputs, k, width, size, out);
  }
}

} // namespace fasttt
