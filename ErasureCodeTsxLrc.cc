// SPDX-License-Identifier: LGPL-2.1-or-later
#include "ErasureCodeTsxLrc.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>
#include <span>
#include <hiredis/hiredis.h>
#include <immintrin.h>
#include "common/code_environment.h"
#include "include/buffer.h"

using namespace std;
using namespace ceph;

namespace {
constexpr unsigned shift_bytes = 32;
static_assert(shift_bytes == sizeof(__m256i));
constexpr size_t window_bytes = 16 * shift_bytes;

using Polynomial = uint64_t;
constexpr int max_data_chunks = (numeric_limits<Polynomial>::digits + 1) / 2;
struct Layout {
  int k;

  int group_size() const { return k / 2; }
  int group_of(int data) const { return data < group_size() ? 0 : 1; }
  int local_id(int group) const { return k + 2 + group; }
  bool is_global(int id) const { return id == k || id == k + 1; }
  unsigned tail_size() const { return (k - 1) * shift_bytes; }
  unsigned shard_size(int id, unsigned data_size) const
  {
    return data_size + (is_global(id) ? tail_size() : 0);
  }

  int parity_shift(int parity, int data) const
  {
    if (parity == k) {
      return data;
    }
    if (parity == k + 1) {
      return k - 1 - data;
    }
    return local_id(group_of(data)) == parity ? 0 : -1;
  }
};

string tail_key(int id, const char* shard)
{
  string key = "fasttt:lrc:raw-tail:v1:" + to_string(id) + ":";
  key.append(shard, shift_bytes);
  return key;
}

using RedisReply = unique_ptr<redisReply, decltype(&freeReplyObject)>;

class RedisTails {
  const int port;
  const Layout layout;
  unique_ptr<redisContext, decltype(&redisFree)> connection{nullptr, redisFree};

  RedisReply command(const vector<string>& args)
  {
    if (!connection) {
      constexpr timeval timeout{1, 0};
      connection.reset(redisConnectWithTimeout("127.0.0.1", port, timeout));
      if (!connection || connection->err || redisSetTimeout(connection.get(), timeout) != REDIS_OK) {
        return {nullptr, freeReplyObject};
      }
    }
    vector<const char*> argv;
    vector<size_t> lengths;
    for (const auto& arg : args) {
      argv.push_back(arg.data());
      lengths.push_back(arg.size());
    }
    return {static_cast<redisReply*>(
              redisCommandArgv(connection.get(), argv.size(), argv.data(), lengths.data())),
            freeReplyObject};
  }

public:
  RedisTails(int port, Layout layout) : port(port), layout(layout) {}
  bool enabled() const { return port != 0; }

  int load(int id, const char* shard, RedisReply* tail)
  {
    auto reply = command({"GET", tail_key(id, shard)});
    if (!reply) {
      return -EIO;
    }
    if (reply->type == REDIS_REPLY_NIL) {
      return -ENOENT;
    }
    if (reply->type != REDIS_REPLY_STRING || reply->len != layout.tail_size()) {
      return -EIO;
    }
    *tail = std::move(reply);
    return 0;
  }

  int store(const set<int>& ids, unsigned size, map<int, bufferlist>& work)
  {
    if (ids.empty()) {
      return 0;
    }
    const auto tail_size = layout.tail_size();
    vector<string> args{"MSET"};
    for (int id : ids) {
      const char* full = work.at(id).c_str();
      args.push_back(tail_key(id, full));
      args.emplace_back(full + size, tail_size);
    }
    const auto reply = command(args);
    if (!reply || reply->type != REDIS_REPLY_STATUS || strcmp(reply->str, "OK") != 0) {
      return -EIO;
    }
    for (int id : ids) {
      work.at(id).splice(size, tail_size);
    }
    return 0;
  }
};

__m256i load_symbol(const char* data)
{
  return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data));
}

void store_symbol(char* data, __m256i value)
{
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(data), value);
}

void xor_symbol(char* output, __m256i value)
{
  store_symbol(output, _mm256_xor_si256(load_symbol(output), value));
}

char* prepare_global(Layout layout, int id, unsigned size, map<int, bufferlist>& work)
{
  auto& output = work.at(id);
  const auto length = layout.shard_size(id, size);
  if (output.length() != length) {
    output.clear();
    output.push_back(buffer::create_aligned(length, shift_bytes));
  }
  return output.c_str();
}

struct ShiftedInput {
  const char* data;
  size_t offset;
};

__m256i sum_shifted_at(span<const ShiftedInput> inputs, size_t size, size_t offset)
{
  auto sum = _mm256_setzero_si256();
  for (const auto& input : inputs) {
    if (offset >= input.offset && offset - input.offset < size) {
      sum = _mm256_xor_si256(sum, load_symbol(input.data + (offset - input.offset)));
    }
  }
  return sum;
}

template<typename Store>
void visit_shifted_sum(span<const ShiftedInput> inputs, size_t size,
                       size_t length, Store&& store)
{
  size_t interior_begin = 0;
  for (const auto& input : inputs) {
    interior_begin = max(interior_begin, input.offset);
  }
  const auto visit_edge = [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; i += shift_bytes) {
      store(i, sum_shifted_at(inputs, size, i));
    }
  };
  visit_edge(0, interior_begin);
  size_t i = interior_begin;
  constexpr unsigned unroll = 4;
  for (; i + unroll * shift_bytes <= size; i += unroll * shift_bytes) {
    __m256i sums[unroll]{};
    for (const auto& input : inputs) {
      const char* source = input.data + (i - input.offset);
      #pragma GCC unroll 4
      for (unsigned s = 0; s < unroll; ++s) {
        sums[s] = _mm256_xor_si256(sums[s], load_symbol(source + s * shift_bytes));
      }
    }
    #pragma GCC unroll 4
    for (unsigned s = 0; s < unroll; ++s) {
      store(i + s * shift_bytes, sums[s]);
    }
  }
  for (; i < size; i += shift_bytes) {
    auto sum = _mm256_setzero_si256();
    for (const auto& input : inputs) {
      sum = _mm256_xor_si256(sum, load_symbol(input.data + (i - input.offset)));
    }
    store(i, sum);
  }
  visit_edge(max(interior_begin, size), length);
}

void write_local(int target, const set<int>& helpers, unsigned size,
                 map<int, bufferlist>& work)
{
  char* output = work.at(target).c_str();
  array<ShiftedInput, max_data_chunks / 2> inputs;
  unsigned index = 0;
  for (int id : helpers) {
    inputs[index++] = {work.at(id).c_str(), 0};
  }
  if (index != 4) {
    visit_shifted_sum(span(inputs.data(), index), size, size,
                      [output](size_t i, __m256i value) { store_symbol(output + i, value); });
    return;
  }
  #pragma GCC unroll 4
  for (size_t i = 0; i < size; i += shift_bytes) {
    const auto left = _mm256_xor_si256(load_symbol(inputs[0].data + i), load_symbol(inputs[1].data + i));
    const auto right = _mm256_xor_si256(load_symbol(inputs[2].data + i), load_symbol(inputs[3].data + i));
    store_symbol(output + i, _mm256_xor_si256(left, right));
  }
}

void write_global(Layout layout, int id, unsigned size, map<int, bufferlist>& work)
{
  char* output = prepare_global(layout, id, size, work);
  array<ShiftedInput, max_data_chunks> inputs;
  for (int data = 0; data < layout.k; ++data) {
    inputs[data] = {work.at(data).c_str(), size_t(layout.parity_shift(id, data)) * shift_bytes};
  }
  visit_shifted_sum(span(inputs.data(), layout.k), size, layout.shard_size(id, size),
                    [output](size_t i, __m256i value) { store_symbol(output + i, value); });
}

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
      clamp(begin, start, stop) - start,
      clamp(end, start, stop) - start,
    };
    begin = begin == end ? start : min(begin, start);
    end = max(end, stop);
    return window;
  }
};

template<bool WriteLocals>
void write_parities(Layout layout, unsigned size, map<int, bufferlist>& work)
{
  WrittenParity forward{prepare_global(layout, layout.k, size, work)};
  WrittenParity reverse{prepare_global(layout, layout.k + 1, size, work)};
  array<char*, 2> locals{};
  if constexpr (WriteLocals) {
    locals = {work.at(layout.local_id(0)).c_str(), work.at(layout.local_id(1)).c_str()};
  }
  array<const char*, max_data_chunks> inputs;
  for (int data = 0; data < layout.k; ++data) {
    inputs[data] = work.at(data).c_str();
  }
  for (size_t begin = 0; begin < size; begin += window_bytes) {
    const size_t length = min(window_bytes, size - begin);
    const size_t pair_length = length + shift_bytes;
    for (int data = 0; data < layout.k; data += 2) {
      const size_t plus_offset = begin + layout.parity_shift(layout.k, data) * shift_bytes;
      const size_t minus_offset = begin + layout.parity_shift(layout.k + 1, data + 1) * shift_bytes;
      const auto plus = forward.add_window(plus_offset, plus_offset + pair_length);
      const auto minus = reverse.add_window(minus_offset, minus_offset + pair_length);
      const char* even = inputs[data] + begin;
      const char* odd = inputs[data + 1] + begin;
      char* local = nullptr;
      char* next_local = nullptr;
      bool first_pair = false;
      if constexpr (WriteLocals) {
        const int group = layout.group_of(data);
        local = locals[group] + begin;
        first_pair = data == group * layout.group_size();
        if (group != layout.group_of(data + 1)) {
          next_local = locals[group + 1] + begin;
        }
      }
      auto prev_even = _mm256_setzero_si256();
      auto prev_odd = _mm256_setzero_si256();
      for (size_t i = 0; i < length; i += shift_bytes) {
        const auto current_even = load_symbol(even + i);
        const auto current_odd = load_symbol(odd + i);
        plus.add(i, _mm256_xor_si256(current_even, prev_odd));
        minus.add(i, _mm256_xor_si256(current_odd, prev_even));
        if constexpr (WriteLocals) {
          if (next_local) {
            xor_symbol(local + i, current_even);
            store_symbol(next_local + i, current_odd);
          } else {
            const auto pair_sum = _mm256_xor_si256(current_even, current_odd);
            if (first_pair) {
              store_symbol(local + i, pair_sum);
            } else {
              xor_symbol(local + i, pair_sum);
            }
          }
        }
        prev_even = current_even;
        prev_odd = current_odd;
      }
      plus.add(length, prev_odd);
      minus.add(length, prev_even);
    }
  }
}

using Matrix = array<array<Polynomial, 3>, 3>;

unsigned first_term(Polynomial p)
{
  return __builtin_ctzll(p);
}

Polynomial multiply(Polynomial a, Polynomial b)
{
  Polynomial product = 0;
  for (; b; b &= b - 1) {
    product ^= a << first_term(b);
  }
  return product;
}

Polynomial determinant(const Matrix& matrix, unsigned count)
{
  array<unsigned, 3> columns{0, 1, 2};
  Polynomial result = 0;
  do {
    Polynomial term = 1;
    for (unsigned row = 0; row < count; ++row) {
      term = multiply(term, matrix[row][columns[row]]);
    }
    result ^= term;
  } while (next_permutation(columns.begin(), columns.begin() + count));
  return result;
}

Matrix make_matrix(Layout layout, const vector<int>& equations, const vector<int>& missing)
{
  Matrix matrix{};
  for (unsigned row = 0; row < equations.size(); ++row) {
    for (unsigned col = 0; col < missing.size(); ++col) {
      const int shift = layout.parity_shift(equations[row], missing[col]);
      if (shift >= 0) {
        matrix[row][col] = Polynomial{1} << shift;
      }
    }
  }
  return matrix;
}

vector<int> choose_equations(Layout layout, const set<int>& known, const vector<int>& missing)
{
  const array<int, 4> parity_ids{layout.local_id(0), layout.local_id(1), layout.k, layout.k + 1};
  unsigned available = 0;
  for (unsigned i = 0; i < parity_ids.size(); ++i) {
    if (known.count(parity_ids[i])) {
      available |= 1u << i;
    }
  }
  for (unsigned mask = 1; mask < (1u << parity_ids.size()); ++mask) {
    if ((mask & available) != mask ||
        static_cast<size_t>(__builtin_popcount(mask)) != missing.size()) {
      continue;
    }
    vector<int> equations;
    for (unsigned i = 0; i < parity_ids.size(); ++i) {
      if (mask & (1u << i)) {
        equations.push_back(parity_ids[i]);
      }
    }
    if (determinant(make_matrix(layout, equations, missing), missing.size())) {
      return equations;
    }
  }
  return {};
}

struct ParityInput {
  const char* main;
  size_t main_size;
  RedisReply tail{nullptr, freeReplyObject};

  size_t size() const { return main_size + (tail ? tail->len : 0); }
  const char* symbol_at(size_t offset) const
  {
    return offset < main_size ? main + offset : tail->str + (offset - main_size);
  }

  void copy_window(char* dest, size_t offset, size_t length) const
  {
    const size_t main_bytes = offset < main_size ? min(length, main_size - offset) : 0;
    if (main_bytes) {
      memcpy(dest, main + offset, main_bytes);
    }
    if (main_bytes != length) {
      memcpy(dest + main_bytes, symbol_at(offset + main_bytes), length - main_bytes);
    }
  }
};

bool recover_single(const ParityInput& parity, span<const ShiftedInput> inputs,
                    size_t size, size_t shift, char* output)
{
  bool consistent = true;
  visit_shifted_sum(inputs, size, parity.size(), [&](size_t i, __m256i known) {
    const auto value = _mm256_xor_si256(load_symbol(parity.symbol_at(i)), known);
    if (i < shift || i >= shift + size) {
      consistent &= _mm256_testz_si256(value, value);
    } else {
      store_symbol(output + (i - shift), value);
    }
  });
  return consistent;
}

template<typename Solve>
void solve_data_range(Layout layout, size_t size, Solve&& solve)
{
  // Within this interval all data accesses remain in bounds after any shift.
  const size_t tail = layout.tail_size();
  const size_t begin = min(size, tail);
  const size_t end = size - min(tail, size - begin);
  solve.template operator()<true>(0, begin);
  solve.template operator()<false>(begin, end);
  solve.template operator()<true>(end, size);
}

template<bool CheckEdges>
void subtract_shifted_pair(const vector<pair<int, const char*>>& known_data,
                           size_t t, size_t size, size_t first, size_t last,
                           __m256i& forward, __m256i& reverse)
{
  for (const auto& [id, data] : known_data) {
    const size_t shift = id * shift_bytes;
    // The size check also excludes positions that wrapped below zero.
    const size_t plus = t + first - shift;
    const size_t minus = t + shift - last;
    if (!CheckEdges || plus < size) {
      forward = _mm256_xor_si256(forward, load_symbol(data + plus));
    }
    if (!CheckEdges || minus < size) {
      reverse = _mm256_xor_si256(reverse, load_symbol(data + minus));
    }
  }
}

template<typename Check>
bool visit_global_edges(Layout layout, int id, int pivot, size_t size,
                        map<int, bufferlist>& work, Check&& check)
{
  array<ShiftedInput, max_data_chunks> data;
  for (int j = 0; j < layout.k; ++j) {
    data[j] = {work.at(j).c_str(), size_t(layout.parity_shift(id, j)) * shift_bytes};
  }
  const auto inputs = span(data.data(), layout.k);
  const auto visit = [&](size_t start, size_t stop) {
    for (size_t t = start; t < stop; t += shift_bytes) {
      if (!check(t, sum_shifted_at(inputs, size, t))) {
        return false;
      }
    }
    return true;
  };
  const size_t first = layout.parity_shift(id, pivot) * shift_bytes;
  return visit(0, first) && visit(first + size, layout.shard_size(id, size));
}

bool check_global_edges(Layout layout, int id, int pivot, size_t size,
                        map<int, bufferlist>& work, const ParityInput& parity)
{
  return visit_global_edges(layout, id, pivot, size, work, [&](size_t t, __m256i expected) {
    const auto difference = _mm256_xor_si256(expected, load_symbol(parity.symbol_at(t)));
    return _mm256_testz_si256(difference, difference);
  });
}

template<bool RebuildGlobal>
bool recover_same_group_pair(Layout layout, int input_id, int output_id,
                             const ParityInput& parity, const char* local,
                             const vector<pair<int, const char*>>& known_data,
                             const vector<int>& missing, unsigned size,
                             map<int, bufferlist>& work)
{
  int first = missing[0], second = missing[1];
  if (layout.parity_shift(input_id, first) > layout.parity_shift(input_id, second)) {
    swap(first, second);
  }
  const size_t pivot = layout.parity_shift(input_id, first) * shift_bytes;
  const size_t distance = layout.parity_shift(input_id, second) * shift_bytes - pivot;
  const size_t tail = layout.tail_size();
  const size_t data_size = size;
  char* a = work.at(first).c_str();
  char* b = work.at(second).c_str();
  char* rebuilt = RebuildGlobal ? prepare_global(layout, output_id, size, work) : nullptr;
  const size_t rebuilt_a = RebuildGlobal ? layout.parity_shift(output_id, first) * shift_bytes : 0;
  const size_t rebuilt_b = RebuildGlobal ? layout.parity_shift(output_id, second) * shift_bytes : 0;

  struct Contribution {
    const char* data;
    ptrdiff_t to_a;
    size_t a_begin;
    size_t a_end;
    size_t to_global;
    bool in_group;
  };
  const int group = layout.group_of(first);
  array<Contribution, max_data_chunks> inputs;
  size_t input_count = 0;
  for (const auto& [id, data] : known_data) {
    const auto to_a = ptrdiff_t(layout.parity_shift(input_id, id) * shift_bytes) - ptrdiff_t(pivot);
    const size_t a_begin = to_a < 0 ? min(data_size, size_t(-to_a)) : 0;
    const size_t a_end = to_a > 0 ? data_size - min(data_size, size_t(to_a)) : data_size;
    const size_t to_global = RebuildGlobal ? layout.parity_shift(output_id, id) * shift_bytes : 0;
    inputs[input_count++] = {data, to_a, a_begin, a_end, to_global, layout.group_of(id) == group};
  }

  const auto substitute = [&]<bool InGroup>(const Contribution& input, size_t begin, size_t end) {
    const size_t first_mapped = clamp(input.a_begin, begin, end);
    const size_t last_mapped = clamp(input.a_end, first_mapped, end);
    const auto apply = [&]<bool IntoA>(size_t start, size_t stop) {
      if constexpr (IntoA || InGroup || RebuildGlobal) {
        for (size_t t = start; t < stop; t += shift_bytes) {
          const auto value = load_symbol(input.data + t);
          if constexpr (IntoA) {
            xor_symbol(a + (ptrdiff_t(t) + input.to_a), value);
          }
          if constexpr (InGroup) {
            xor_symbol(b + t, value);
          }
          if constexpr (RebuildGlobal) {
            xor_symbol(rebuilt + t + input.to_global, value);
          }
        }
      }
    };
    apply.template operator()<false>(begin, first_mapped);
    apply.template operator()<true>(first_mapped, last_mapped);
    apply.template operator()<false>(last_mapped, end);
  };

  size_t copied_a = 0;
  size_t cleared_global = 0;
  size_t solved = 0;
  for (size_t begin = 0; begin < data_size; begin += window_bytes) {
    const size_t end = min(begin + window_bytes, data_size);
    // Initialize the mapped parity through every position touched by this window.
    const size_t copy_end = min(end + tail - pivot, data_size);
    parity.copy_window(a + copied_a, pivot + copied_a, copy_end - copied_a);
    copied_a = copy_end;
    memcpy(b + begin, local + begin, end - begin);
    if constexpr (RebuildGlobal) {
      memset(rebuilt + cleared_global, 0, end + tail - cleared_global);
      cleared_global = end + tail;
    }

    for (const auto& input : span(inputs.data(), input_count)) {
      if (input.in_group) {
        substitute.template operator()<true>(input, begin, end);
      } else {
        substitute.template operator()<false>(input, begin, end);
      }
    }

    // Future known symbols can still reach end - pivot in A. Solve only complete
    // windows until the final input window lets us flush all remaining symbols.
    const size_t ready = end == data_size ? data_size :
      (end > pivot ? (end - pivot) / window_bytes * window_bytes : 0);
    for (size_t t = solved; t < ready; t += shift_bytes) {
      // Earlier B symbols have already canceled their contributions to A[t].
      const auto value_a = load_symbol(a + t);
      const auto value_b = _mm256_xor_si256(load_symbol(b + t), value_a);
      store_symbol(b + t, value_b);
      // The feedback position is already initialized, even across a window edge.
      if (t + distance < data_size) {
        xor_symbol(a + t + distance, value_b);
      }
      if constexpr (RebuildGlobal) {
        xor_symbol(rebuilt + t + rebuilt_a, value_a);
        xor_symbol(rebuilt + t + rebuilt_b, value_b);
      }
    }
    solved = ready;
  }
  return check_global_edges(layout, input_id, first, size, work, parity);
}

bool recover_single_and_global(Layout layout, int missing, int input_id, size_t size,
                               const ParityInput& parity,
                               const vector<pair<int, const char*>>& known_data,
                               map<int, bufferlist>& work)
{
  const bool from_forward = input_id == layout.k;
  const int output_id = from_forward ? layout.k + 1 : layout.k;
  const size_t input_shift = layout.parity_shift(input_id, missing) * shift_bytes;
  const size_t output_shift = layout.parity_shift(output_id, missing) * shift_bytes;
  const size_t pivot = missing * shift_bytes;
  char* data = work.at(missing).c_str();
  char* output = prepare_global(layout, output_id, size, work);
  solve_data_range(layout, size, [&]<bool CheckEdges>(size_t begin, size_t end) {
    for (size_t t = begin; t < end; t += shift_bytes) {
      auto forward = _mm256_setzero_si256();
      auto reverse = _mm256_setzero_si256();
      subtract_shifted_pair<CheckEdges>(known_data, t, size, pivot, pivot, forward, reverse);
      const auto value = _mm256_xor_si256(load_symbol(parity.symbol_at(t + input_shift)),
                                          from_forward ? forward : reverse);
      store_symbol(data + t, value);
      store_symbol(output + t + output_shift, _mm256_xor_si256(value, from_forward ? reverse : forward));
    }
  });
  if (!check_global_edges(layout, input_id, missing, size, work, parity)) {
    return false;
  }
  return visit_global_edges(layout, output_id, missing, size, work, [&](size_t t, __m256i value) {
    store_symbol(output + t, value);
    return true;
  });
}

bool recover_pair_with_both_globals(Layout layout, const ParityInput& forward,
                                    const ParityInput& reverse,
                                    const vector<pair<int, const char*>>& known_data,
                                    const vector<int>& missing, size_t size,
                                    map<int, bufferlist>& work)
{
  const int first = missing.front(), last = missing.back();
  const size_t first_shift = first * shift_bytes;
  const size_t last_shift = layout.parity_shift(layout.k + 1, last) * shift_bytes;
  const size_t distance = (last - first) * shift_bytes;
  char* a = work.at(first).c_str();
  char* c = work.at(last).c_str();

  solve_data_range(layout, size, [&]<bool CheckEdges>(size_t begin, size_t end) {
    for (size_t t = begin; t < end; t += shift_bytes) {
      auto value_a = load_symbol(forward.symbol_at(t + first_shift));
      auto value_c = load_symbol(reverse.symbol_at(t + last_shift));
      subtract_shifted_pair<CheckEdges>(known_data, t, size, first_shift,
                                       last * shift_bytes, value_a, value_c);
      if (!CheckEdges || t >= distance) {
        value_a = _mm256_xor_si256(value_a, load_symbol(c + (t - distance)));
        value_c = _mm256_xor_si256(value_c, load_symbol(a + (t - distance)));
      }
      store_symbol(a + t, value_a);
      store_symbol(c + t, value_c);
    }
  });
  return check_global_edges(layout, layout.k, first, size, work, forward) &&
         check_global_edges(layout, layout.k + 1, last, size, work, reverse);
}

bool recover_three_data(Layout layout, const ParityInput& forward, const char* local,
                        const ParityInput& reverse,
                        const vector<pair<int, const char*>>& known_data,
                        const vector<int>& missing, size_t size,
                        map<int, bufferlist>& work)
{
  // The sorted missing IDs map to G+, the middle shard's local check, and G-.
  const int first = missing[0], middle = missing[1], last = missing[2];
  const size_t plus_shift = layout.parity_shift(layout.k, first) * shift_bytes;
  const size_t minus_shift = layout.parity_shift(layout.k + 1, last) * shift_bytes;
  const size_t tail = layout.tail_size();
  const size_t distance = (last - first) * shift_bytes;
  const size_t middle_to_a = (middle - first) * shift_bytes;
  const size_t middle_to_c = (last - middle) * shift_bytes;
  char* a = work.at(first).c_str();
  char* b = work.at(middle).c_str();
  char* c = work.at(last).c_str();
  const int group = layout.group_of(middle);
  const bool local_has_first = layout.group_of(first) == group;
  const bool local_has_last = layout.group_of(last) == group;

  struct Contribution {
    const char* data;
    ptrdiff_t to_a;
    ptrdiff_t to_c;
    size_t inside_begin;
    size_t inside_end;
    bool in_group;
  };
  array<Contribution, max_data_chunks> inputs;
  size_t input_count = 0;
  for (const auto& [id, data] : known_data) {
    const ptrdiff_t to_a = (id - first) * ptrdiff_t(shift_bytes);
    const ptrdiff_t to_c = (last - id) * ptrdiff_t(shift_bytes);
    const size_t inside_begin = min(size, size_t(max({ptrdiff_t{0}, -to_a, -to_c})));
    const size_t inside_end = size - min(size, size_t(max({ptrdiff_t{0}, to_a, to_c})));
    inputs[input_count++] = {data, to_a, to_c, inside_begin, inside_end,
                             layout.group_of(id) == group};
  }

  const auto substitute = [&]<bool InGroup>(const Contribution& input, size_t begin, size_t end) {
    const size_t inside_begin = clamp(input.inside_begin, begin, end);
    const size_t inside_end = clamp(input.inside_end, inside_begin, end);
    const auto apply = [&]<bool CheckEdges>(size_t start, size_t stop) {
      for (size_t t = start; t < stop; t += shift_bytes) {
        // Negative offsets become out of range when converted to size_t.
        const size_t to_a = size_t(ptrdiff_t(t) + input.to_a);
        const size_t to_c = size_t(ptrdiff_t(t) + input.to_c);
        const auto value = load_symbol(input.data + t);
        if (!CheckEdges || to_a < size) {
          xor_symbol(a + to_a, value);
        }
        if constexpr (InGroup) {
          xor_symbol(b + t, value);
        }
        if (!CheckEdges || to_c < size) {
          xor_symbol(c + to_c, value);
        }
      }
    };
    apply.template operator()<true>(begin, inside_begin);
    apply.template operator()<false>(inside_begin, inside_end);
    apply.template operator()<true>(inside_end, end);
  };

  const auto eliminate = [&]<bool CheckEdges>(size_t begin, size_t end) {
    for (size_t t = begin; t < end; t += shift_bytes) {
      // Previous iterations have already removed the older terms from A and C.
      const auto value_a = load_symbol(a + t);
      const auto value_c = load_symbol(c + t);
      auto value_b = load_symbol(b + t);
      if (local_has_first) {
        value_b = _mm256_xor_si256(value_b, value_a);
      }
      if (local_has_last) {
        value_b = _mm256_xor_si256(value_b, value_c);
      }
      store_symbol(b + t, value_b);
      if (!CheckEdges || t + distance < size) {
        xor_symbol(a + t + distance, value_c);
        xor_symbol(c + t + distance, value_a);
      }
      if (!CheckEdges || t + middle_to_a < size) {
        xor_symbol(a + t + middle_to_a, value_b);
      }
      if (!CheckEdges || t + middle_to_c < size) {
        xor_symbol(c + t + middle_to_c, value_b);
      }
    }
  };

  size_t copied_a = 0;
  size_t copied_c = 0;
  size_t solved = 0;
  const size_t lookahead = max(plus_shift, minus_shift);
  const size_t feedback_end = size - min(size, distance);
  for (size_t begin = 0; begin < size; begin += window_bytes) {
    const size_t end = min(begin + window_bytes, size);
    // Copy far enough for this window's shifted substitution and feedback.
    const size_t copy_a_end = min(end + tail - plus_shift, size);
    const size_t copy_c_end = min(end + tail - minus_shift, size);
    forward.copy_window(a + copied_a, plus_shift + copied_a, copy_a_end - copied_a);
    memcpy(b + begin, local + begin, end - begin);
    reverse.copy_window(c + copied_c, minus_shift + copied_c, copy_c_end - copied_c);
    copied_a = copy_a_end;
    copied_c = copy_c_end;

    for (const auto& input : span(inputs.data(), input_count)) {
      if (input.in_group) {
        substitute.template operator()<true>(input, begin, end);
      } else {
        substitute.template operator()<false>(input, begin, end);
      }
    }

    // A future input can reach back by either pivot shift. Finish only windows
    // whose known contributions have all arrived, then flush at the shard end.
    const size_t ready = end == size ? size :
      (end > lookahead ? (end - lookahead) / window_bytes * window_bytes : 0);
    const size_t interior_end = clamp(feedback_end, solved, ready);
    eliminate.template operator()<false>(solved, interior_end);
    eliminate.template operator()<true>(interior_end, ready);
    solved = ready;
  }
  return check_global_edges(layout, layout.k, first, size, work, forward) &&
         check_global_edges(layout, layout.k + 1, last, size, work, reverse);
}

int recover_fasttt(Layout layout, const vector<int>& equations, const set<int>& helpers,
                   const set<int>& targets, unsigned size,
                   map<int, bufferlist>& work, RedisTails& tails)
{
  vector<int> missing;
  for (int id : targets) {
    if (id < layout.k) {
      missing.push_back(id);
    }
  }
  const auto count = missing.size();
  if (!count) {
    if (targets.count(layout.k) && targets.count(layout.k + 1)) {
      write_parities<false>(layout, size, work);
      return 0;
    }
    for (int id : targets) {
      if (layout.is_global(id)) {
        write_global(layout, id, size, work);
      }
    }
    return 0;
  }
  array<ParityInput, 3> parities;
  for (unsigned row = 0; row < count; ++row) {
    const int parity = equations[row];
    auto& input = parities[row];
    input.main = work.at(parity).c_str();
    input.main_size = layout.shard_size(parity, size);
    if (tails.enabled() && layout.is_global(parity)) {
      input.main_size = size;
      const int r = tails.load(parity, input.main, &input.tail);
      if (r) {
        return r;
      }
    }
  }
  vector<pair<int, const char*>> known_data;
  for (int id : helpers) {
    if (id < layout.k) {
      known_data.emplace_back(id, work.at(id).c_str());
    }
  }
  if (count == 1 && targets.size() == 2 && layout.is_global(equations.front())) {
    return recover_single_and_global(layout, missing.front(), equations.front(), size,
                                     parities.front(), known_data, work) ? 0 : -EIO;
  }
  if (count == 1 && targets.size() == count) {
    const int shift = layout.parity_shift(equations.front(), missing.front());
    if (shift < 0) {
      return -EIO;
    }
    vector<ShiftedInput> residual_inputs;
    for (const auto& [id, data] : known_data) {
      const int input_shift = layout.parity_shift(equations.front(), id);
      if (input_shift >= 0) {
        residual_inputs.push_back({data, size_t(input_shift) * shift_bytes});
      }
    }
    return recover_single(parities.front(), residual_inputs, size,
                          size_t(shift) * shift_bytes, work.at(missing.front()).c_str()) ? 0 : -EIO;
  }
  if (count == 2 && !layout.is_global(equations[0]) &&
      layout.is_global(equations[1]) && layout.group_of(missing[0]) == layout.group_of(missing[1])) {
    const int input_id = equations[1];
    const int output_id = input_id == layout.k ? layout.k + 1 : layout.k;
    if (targets.count(output_id)) {
      return recover_same_group_pair<true>(layout, input_id, output_id, parities[1], parities[0].main,
                                          known_data, missing, size, work) ? 0 : -EIO;
    }
    return recover_same_group_pair<false>(layout, input_id, output_id, parities[1], parities[0].main,
                                         known_data, missing, size, work) ? 0 : -EIO;
  }
  if (count >= 2 && equations[count - 2] == layout.k && equations.back() == layout.k + 1) {
    if (count == 3) {
      return recover_three_data(layout, parities[1], parities[0].main, parities[2],
                                known_data, missing, size, work) ? 0 : -EIO;
    }
    return recover_pair_with_both_globals(layout, parities[0], parities[1],
                                         known_data, missing, size, work) ? 0 : -EIO;
  }
  return -EIO;
}

bool contains(const set<int>& available, const set<int>& want)
{
  return includes(available.begin(), available.end(), want.begin(), want.end());
}
set<int> ids_of(const map<int, bufferlist>& chunks)
{
  set<int> ids;
  for (const auto& chunk : chunks) {
    ids.insert(chunk.first);
  }
  return ids;
}
}

int ErasureCodeTsxLrc::init(ErasureCodeProfile& profile, ostream* ss)
{
  const auto& mode = profile["mode"];
  if (mode != "fasttt" && mode != "fasttt-redis") {
    *ss << "tsx_lrc requires mode=fasttt or mode=fasttt-redis";
    return -EINVAL;
  }
  int k, m, locality;
  int r = to_int("k", profile, &k, "8", ss);
  r |= to_int("m", profile, &m, "2", ss);
  r |= to_int("locality", profile, &locality, std::to_string(k / 2), ss);
  if (r) {
    return r;
  }
  if (k < 4 || k > max_data_chunks || k % 2 || m != 2 || locality != k / 2 ||
      profile.count("l") ||
      profile.count("mapping") || profile.count("layers") ||
      profile.count("crush-locality") || profile.count("crush-steps")) {
    *ss << "tsx_lrc requires even k in [4," << max_data_chunks
        << "], m=2 and locality=k/2 with two equal local groups";
    return -EINVAL;
  }
  data_chunks = k;
  if (g_code_env != CODE_ENVIRONMENT_UTILITY &&
      g_code_env != CODE_ENVIRONMENT_UTILITY_NODOUT) {
    *ss << "tsx_lrc FastTT modes are experimental and require an in-memory utility";
    return -EOPNOTSUPP;
  }
  redis_port = 0;
  if (mode == "fasttt-redis") {
    r = to_int("redis-port", profile, &redis_port, "6379", ss);
    if (r || redis_port < 1 || redis_port > 65535) {
      *ss << "redis-port must be between 1 and 65535";
      return -EINVAL;
    }
  } else if (profile.count("redis-port")) {
    *ss << "redis-port requires mode=fasttt-redis";
    return -EINVAL;
  }
  layers_init();
  return ErasureCode::init(profile, ss);
}

void ErasureCodeTsxLrc::layers_init()
{
  const Layout layout{data_chunks};
  vector<int> data(layout.k);
  iota(data.begin(), data.end(), 0);
  const auto middle = data.begin() + layout.group_size();
  layers = {
    {data, {layout.k, layout.k + 1}},
    {{data.begin(), middle}, {layout.local_id(0)}},
    {{middle, data.end()}, {layout.local_id(1)}},
  };
}

unsigned int ErasureCodeTsxLrc::get_chunk_size(unsigned int object_size) const
{
  const unsigned stripe_alignment = data_chunks * shift_bytes;
  const auto stripes = (uint64_t{object_size} + stripe_alignment - 1) / stripe_alignment;
  return max<uint64_t>(1, stripes) * shift_bytes;
}

bool ErasureCodeTsxLrc::valid_ids(const set<int>& ids) const
{
  return ids.empty() || (*ids.begin() >= 0 && static_cast<unsigned>(*ids.rbegin()) < get_chunk_count());
}

int ErasureCodeTsxLrc::make_repair_plan(const set<int>& want,
                                      const set<int>& available,
                                      RepairPlan* plan) const
{
  *plan = {};
  if (layers.size() != 3 || !valid_ids(want) || !valid_ids(available)) {
    return -EINVAL;
  }
  const Layout layout{data_chunks};
  set<int> known = available;
  vector<RepairStep> candidates;
  while (!contains(known, want)) {
    bool progress = false;
    for (int i = static_cast<int>(layers.size()) - 1; i >= 0; --i) {
      RepairStep step{static_cast<unsigned int>(i), {}, {}, {}};
      const auto& layer = layers[i];
      if (i == 0) {
        vector<int> missing;
        for (int id : layer.data) {
          if (known.count(id)) {
            step.helpers.insert(id);
          } else {
            missing.push_back(id);
          }
        }
        if (!missing.empty()) {
          if (missing.size() > 3) {
            continue;
          }
          step.equations = choose_equations(layout, known, missing);
          if (step.equations.empty()) {
            continue;
          }
          step.helpers.insert(step.equations.begin(), step.equations.end());
          step.targets.insert(missing.begin(), missing.end());
        }
        for (int id : layer.coding) {
          if (want.count(id) && !known.count(id)) {
            step.targets.insert(id);
          }
        }
        if (step.targets.empty()) {
          continue;
        }
      } else {
        for (int id : layer.data) {
          (known.count(id) ? step.helpers : step.targets).insert(id);
        }
        const int parity = layer.coding.front();
        (known.count(parity) ? step.helpers : step.targets).insert(parity);
        if (step.targets.size() != 1) {
          continue;
        }
      }
      candidates.push_back(step);
      known.insert(step.targets.begin(), step.targets.end());
      progress = true;
      if (contains(known, want)) {
        break;
      }
    }
    if (!progress) {
      return -EIO;
    }
  }
  set<int> needed = want;
  for (auto i = candidates.rbegin(); i != candidates.rend(); ++i) {
    bool used = any_of(i->targets.begin(), i->targets.end(),
                       [&](int id) { return needed.count(id); });
    if (!used) {
      continue;
    }
    plan->steps.push_back(*i);
    for (int id : i->targets) {
      needed.erase(id);
    }
    needed.insert(i->helpers.begin(), i->helpers.end());
  }
  reverse(plan->steps.begin(), plan->steps.end());
  plan->inputs = std::move(needed);
  return contains(available, plan->inputs) ? 0 : -EIO;
}

int ErasureCodeTsxLrc::_minimum_to_decode(const set<int>& want,
                                         const set<int>& available,
                                         set<int>* minimum)
{
  minimum->clear();
  RepairPlan plan;
  int r = make_repair_plan(want, available, &plan);
  if (!r) {
    *minimum = std::move(plan.inputs);
  }
  return r;
}

int ErasureCodeTsxLrc::encode_chunks(const set<int>& want,
                                    map<int, bufferlist>* encoded)
{
  if (layers.size() != 3 || !valid_ids(want) || encoded->size() != get_chunk_count()) {
    return -EINVAL;
  }
  const Layout layout{data_chunks};
  const auto size = encoded->begin()->second.length();
  if (size % shift_bytes || size > numeric_limits<unsigned>::max() - layout.tail_size()) {
    return -EINVAL;
  }
  for (const auto& chunk : *encoded) {
    if (size == 0 || chunk.first < 0 || static_cast<unsigned>(chunk.first) >= get_chunk_count() ||
        chunk.second.length() != size || !chunk.second.is_contiguous()) {
      return -EINVAL;
    }
  }
  write_parities<true>(layout, size, *encoded);
  RedisTails tails(redis_port, layout);
  return tails.enabled() ? tails.store({layout.k, layout.k + 1}, size, *encoded) : 0;
}

int ErasureCodeTsxLrc::decode_chunks(const set<int>& want,
                                    const map<int, bufferlist>& chunks,
                                    map<int, bufferlist>* decoded)
{
  auto fail = [decoded](int error) {
    decoded->clear();
    return error;
  };
  set<int> known = ids_of(chunks);
  RepairPlan plan;
  int r = make_repair_plan(want, known, &plan);
  if (r) {
    return fail(r);
  }
  if (chunks.empty() || chunks.begin()->second.length() == 0) {
    return fail(-EINVAL);
  }
  const Layout layout{data_chunks};
  const auto& first = *chunks.begin();
  const auto prepared_size = first.second.length();
  const bool inline_tails = !redis_port;
  const unsigned tail = inline_tails && layout.is_global(first.first) ? layout.tail_size() : 0;
  if (prepared_size <= tail) {
    return fail(-EINVAL);
  }
  const auto size = prepared_size - tail;
  if (size % shift_bytes || size > numeric_limits<unsigned>::max() - layout.tail_size()) {
    return fail(-EINVAL);
  }
  const auto expected_length = [inline_tails, size, layout](int id) {
    return inline_tails ? layout.shard_size(id, size) : size;
  };
  for (const auto& chunk : chunks) {
    if (chunk.second.length() != expected_length(chunk.first)) {
      return fail(-EINVAL);
    }
  }
  for (unsigned id = 0; id < get_chunk_count(); ++id) {
    auto chunk = decoded->find(id);
    const auto length = known.count(id) ? expected_length(id) : prepared_size;
    if (chunk == decoded->end() || chunk->second.length() != length) {
      // Low-level entry requires Ceph's prepared work buffers.
      return fail(-EINVAL);
    }
  }
  RedisTails tails(redis_port, layout);
  set<int> rebuilt_globals;
  for (const auto& step : plan.steps) {
    for (int id : step.targets) {
      auto& output = decoded->at(id);
      const auto length = expected_length(id);
      if (output.length() != length) {
        output.clear();
        output.push_back(buffer::create_aligned(length, shift_bytes));
      }
    }
    if (step.layer == 0) {
      r = recover_fasttt(layout, step.equations, step.helpers, step.targets, size, *decoded, tails);
      if (r) {
        return fail(r);
      }
      if (tails.enabled()) {
        for (int id : step.targets) {
          if (layout.is_global(id)) {
            rebuilt_globals.insert(id);
          }
        }
      }
    } else {
      write_local(*step.targets.begin(), step.helpers, size, *decoded);
    }
    known.insert(step.targets.begin(), step.targets.end());
  }
  r = tails.store(rebuilt_globals, size, *decoded);
  if (r) {
    return fail(r);
  }
  for (auto i = decoded->begin(); i != decoded->end();) {
    if (known.count(i->first)) {
      ++i;
    } else {
      i = decoded->erase(i);
    }
  }
  return 0;
}
