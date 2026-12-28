// SPDX-License-Identifier: LGPL-2.1-or-later
#include "ErasureCodeTsxLrc.h"
#include "FastTTVertical.h"

#include <cerrno>
#include <cstring>
#include <ranges>
#include "include/buffer.h"

using namespace std;
using namespace fasttt;

ErasureCodeTsxLrc::ShardIds ErasureCodeTsxLrc::shard_ids(const auto& ids)
{
  ShardIds result;
  for (int id : ids) {
    result[id] = true;
  }
  return result;
}

// Selection: first let L0 and L1 handle their own groups. Then assign the
// remaining data IDs in order to G+, their own unused L, and finally G-.
int ErasureCodeTsxLrc::map_erasures(ShardIds want, ShardIds inputs)
{
  recovery = {};
  recovery.want = want;
  auto& target = recovery.target;
  const auto erased = want & ~inputs;
  array<int, max_data_chunks> pending;
  unsigned count = 0;

  for (int group = 0; group < 2; ++group) {
    const int row = L0 + group;
    const int parity = layout.local_id(group);
    const unsigned start = count;
    const int stop = layout.group_begin(group + 1);
    for (int data = layout.group_begin(group); data < stop; ++data) {
      if (erased[data]) {
        pending[count++] = data;
      }
    }
    if (erased[parity]) {
      target[row] = parity;
      recovery.vertical[group] = count == start;
    } else if (inputs[parity] && count == start + 1) {
      target[row] = pending[--count];
      recovery.vertical[group] = true;
    }
  }

  unsigned next = 0;
  for (int row : {GPlus, L0, L1, GMinus}) {
    const int parity = layout.k + row;
    if (target[row] != -1) {
      continue;
    }
    if (erased[parity]) {
      target[row] = parity;
      continue;
    }
    if (next == count || !inputs[parity]) {
      continue;
    }
    const int data = pending[next];
    if (row >= L0 && row != L0 + layout.group_of(data)) {
      continue;
    }
    target[row] = data;
    ++next;
  }
  return next == count ? 0 : -EIO;
}

void ErasureCodeTsxLrc::collect_helpers(ShardIds inputs, set<int>* minimum) const
{
  auto needed = recovery.want & inputs;
  const auto& target = recovery.target;
  const bool global = target[GPlus] >= 0 || target[GMinus] >= 0;
  for (int data = 0; data < layout.k; ++data) {
    const int row = L0 + layout.group_of(data);
    if (global || target[row] >= 0) {
      needed[data] = inputs[data];
    }
  }
  for (int row : {L0, L1, GPlus, GMinus}) {
    if (target[row] >= 0) {
      const int parity = layout.k + row;
      needed[parity] = inputs[parity];
    }
  }
  for (int id = 0; id < layout.k + 4; ++id) {
    if (needed[id]) {
      minimum->insert(id);
    }
  }
}

int ErasureCodeTsxLrc::_minimum_to_decode(const set<int>& want,
                                         const set<int>& available,
                                         set<int>* minimum)
{
  minimum->clear();
  const auto inputs = shard_ids(available);
  const int r = map_erasures(shard_ids(want), inputs);
  if (r) {
    return r;
  }
  collect_helpers(inputs, minimum);
  recovery.helpers = shard_ids(*minimum);
  return 0;
}

int ErasureCodeTsxLrc::decode_chunks(const set<int>& want, const Chunks& chunks, Chunks* decoded)
{
  // With all survivors present no temporary output slots need pruning.
  if (want.size() == 1 && chunks.size() + 1 == get_chunk_count() &&
      !tails.enabled() && !chunks.contains(*want.begin())) {
    recovery.helpers.reset();
    chunk_bytes = chunks.begin()->second.length();
    const int id = *want.begin();
    if (layout.parities[id]) {
      ShardIds target;
      target.set(id);
      return write_parities(*decoded, target);
    }
    repair_one_data(id, *decoded);
    return 0;
  }

  const auto targets = shard_ids(want);
  const auto inputs = shard_ids(chunks | std::views::keys);
  const bool reuse = recovery.helpers.any() &&
                     recovery.want == targets && recovery.helpers == inputs;
  recovery.helpers.reset();
  const auto& first = *chunks.begin();
  const unsigned tail = !tails.enabled() && layout.is_global(first.first) ? layout.tail_bytes : 0;
  chunk_bytes = first.second.length() - tail;

  // Unread helpers also have empty slots in decoded. Only rebuild requested rows.
  const auto erased = targets & ~inputs;
  int r;
  if ((erased & ~layout.parities).none()) {
    r = write_parities(*decoded, erased);
  } else {
    r = reuse ? 0 : map_erasures(targets, inputs);
    if (!r) {
      r = repair_data(inputs, *decoded);
    }
  }
  if (r) {
    decoded->clear();
    return r;
  }
  erase_if(*decoded, [&](const auto& entry) {
    return !inputs[entry.first] && !targets[entry.first];
  });
  return 0;
}

int ErasureCodeTsxLrc::repair_data(ShardIds inputs, Chunks& work)
{
  bind_local_repairs(inputs, work);
  // Keep optional Redis tails alive until the last window has been read.
  RedisReply replies[2]{{nullptr, freeReplyObject}, {nullptr, freeReplyObject}};
  int r = bind_maperasure(work, replies);
  if (!r) {
    decode_windows();
    if (tails.enabled()) {
      r = store_rebuilt_tails(work);
    }
  }
  maperasure = {};
  local = {};
  sources = {};
  tails.connection.reset();
  return r;
}

void ErasureCodeTsxLrc::repair_one_data(int id, Chunks& work) const
{
  array<const char*, max_data_chunks> input;
  char* output = prepare_output(id, work);
  const int symbols = chunk_bytes / shift_bytes;
  const int group = layout.group_of(id);
  const int first = layout.group_begin(group);
  for (int i = 0; i < layout.group_size(); ++i) {
    const int data = first + i;
    input[i] = work.at(data == id ? layout.local_id(group) : data).c_str();
  }
  fasttt::xor_columns(input.data(), layout.group_size(), symbols, output);
}

void ErasureCodeTsxLrc::bind_local_repairs(ShardIds inputs, Chunks& work)
{
  for (int data = 0; data < layout.k; ++data) {
    if (inputs[data]) {
      sources[data] = work.at(data).c_str();
    }
  }
  for (int group = 0; group < 2; ++group) {
    if (!recovery.vertical[group]) {
      continue;
    }
    auto& repair = local[group];
    const int target = recovery.target[L0 + group];
    repair.output = prepare_output(target, work);
    if (target < layout.k) {
      repair.missing = target - layout.group_begin(group);
      sources[target] = work.at(layout.local_id(group)).c_str();
    }
  }
}

// Independent repairs never occupy mapped slots. Missing parity starts
// with zero, surviving parity starts at the target's shift.
int ErasureCodeTsxLrc::bind_maperasure(Chunks& work, RedisReply* replies)
{
  for (int row : {L0, L1, GPlus, GMinus}) {
    const int target = recovery.target[row];
    if (target < 0 || (row >= L0 && local[row - L0].output)) {
      continue;
    }
    auto& mapped = maperasure[row];
    mapped.output = prepare_output(target, work);
    mapped.length = layout.shard_size(target, chunk_bytes);

    const int parity = layout.k + row;
    if (target == parity) {
      continue;
    }
    mapped.pivot = layout.parity_shift(parity, target) * shift_bytes;
    auto& input = mapped.input;
    input.main = work.at(parity).c_str();
    input.main_size = layout.shard_size(parity, chunk_bytes);
    if (tails.enabled() && row < L0) {
      input.main_size = chunk_bytes;
      const int r = tails.load(parity, input.main, &replies[row]);
      if (r) {
        return r;
      }
      input.tail = replies[row]->str;
    }
  }

  // Bind destinations after every row has its output address and pivot.
  for (int row : {GPlus, GMinus, L0, L1}) {
    const int data = recovery.target[row];
    if (maperasure[row].solves_joint_data()) {
      maperasure[row].feedback = destinations(data);
    }
  }
  return 0;
}

inline ErasureCodeTsxLrc::Contribution ErasureCodeTsxLrc::destinations(int data) const
{
  const int row = L0 + layout.group_of(data);
  return {
    ptrdiff_t(data * shift_bytes) - ptrdiff_t(maperasure[GPlus].pivot),
    ptrdiff_t((layout.k - 1 - data) * shift_bytes) - ptrdiff_t(maperasure[GMinus].pivot),
    recovery.target[row] != data ? maperasure[row].output : nullptr
  };
}

int ErasureCodeTsxLrc::store_rebuilt_tails(Chunks& work)
{
  set<int> rebuilt;
  for (int row : {GPlus, GMinus}) {
    if (recovery.target[row] == layout.k + row) {
      rebuilt.insert(layout.k + row);
    }
  }
  return tails.store(rebuilt, chunk_bytes, work);
}

// One independent group XOR per column when no global row is needed.
void ErasureCodeTsxLrc::solve_local_vertical(int group) const
{
  const auto* src = sources.data() + layout.group_begin(group);
  char* output = local[group].output;
  const int count = layout.group_size();
  const size_t size = chunk_bytes;
  fasttt::xor_columns(src, count, size / shift_bytes, output);
}

// Joint or intact group: stream one surviving shard through all its rows.
inline void ErasureCodeTsxLrc::substitute_horizontal(int group, size_t begin, size_t end) const
{
  const auto& plus = maperasure[GPlus];
  const auto& minus = maperasure[GMinus];
  const int first = layout.group_begin(group);
  const int stop = layout.group_begin(group + 1);
  const bool interior = begin >= layout.tail_bytes && end + layout.tail_bytes <= chunk_bytes;
  for (int data = first; data < stop; ++data) {
    const char* src = sources[data];
    if (!src) {
      continue;
    }
    const auto to = destinations(data);
    substitute(plus, minus, to, src, begin, end, interior);
  }
}

// Independent group: finish one column in registers while feeding the global rows.
inline void ErasureCodeTsxLrc::substitute_vertical(int group, size_t begin, size_t end) const
{
  const auto& repair = local[group];
  const int first = layout.group_begin(group);
  const int count = layout.group_size();
  const auto* src = sources.data() + first;

  // At k=8 the four symbols in one column go to consecutive positions
  // in G+ and the reverse order in G-. Only use direct addresses away from edges.
  if (count == 4 && begin >= layout.tail_bytes && end + layout.tail_bytes <= chunk_bytes) {
    const auto to = destinations(first);
    char* plus = maperasure[GPlus].output;
    char* minus = maperasure[GMinus].output;
    for (size_t t = begin; t < end; t += shift_bytes) {
      auto a = load_symbol(src[0] + t);
      auto b = load_symbol(src[1] + t);
      auto c = load_symbol(src[2] + t);
      auto d = load_symbol(src[3] + t);
      const auto sum = _mm256_xor_si256(_mm256_xor_si256(a, b), _mm256_xor_si256(c, d));
      store_symbol(repair.output + t, sum);

      // Replace the L input with the recovered D before either global update.
      if (repair.missing == 0) {
        a = sum;
      } else if (repair.missing == 1) {
        b = sum;
      } else if (repair.missing == 2) {
        c = sum;
      } else if (repair.missing == 3) {
        d = sum;
      }
      if (plus) {
        char* p = plus + t + to.plus;
        xor_symbol(p, a);
        xor_symbol(p + shift_bytes, b);
        xor_symbol(p + 2 * shift_bytes, c);
        xor_symbol(p + 3 * shift_bytes, d);
      }
      if (minus) {
        char* p = minus + t + to.minus;
        xor_symbol(p, a);
        xor_symbol(p - shift_bytes, b);
        xor_symbol(p - 2 * shift_bytes, c);
        xor_symbol(p - 3 * shift_bytes, d);
      }
    }
    return;
  }

  // Same column traversal for other group sizes and clipped shifts at either edge.
  const auto contribute = [&](int i, size_t t, __m256i value) {
    const auto to = destinations(first + i);
    maperasure[GPlus].add<true>(t, to.plus, value);
    maperasure[GMinus].add<true>(t, to.minus, value);
  };
  for (size_t t = begin; t < end; t += shift_bytes) {
    auto sum = load_symbol(src[0] + t);
    if (repair.missing != 0) {
      contribute(0, t, sum);
    }
    for (int i = 1; i < count; ++i) {
      const auto value = load_symbol(src[i] + t);
      sum = _mm256_xor_si256(sum, value);
      // At the missing data index the input is L, which never contributes to G.
      if (i != repair.missing) {
        contribute(i, t, value);
      }
    }
    store_symbol(repair.output + t, sum);
    if (repair.missing >= 0) {
      contribute(repair.missing, t, sum);
    }
  }
}

void ErasureCodeTsxLrc::decode_windows()
{
  auto& plus = maperasure[GPlus];
  auto& minus = maperasure[GMinus];
  if (!plus.output && !minus.output) {
    for (int group = 0; group < 2; ++group) {
      if (local[group].output) {
        solve_local_vertical(group);
      }
    }
    return;
  }

  const bool joint = plus.solves_joint_data() || minus.solves_joint_data();
  const size_t size = chunk_bytes;
  const size_t tail = layout.tail_bytes;
  // Without an independent repair or a second L, the only difference
  // from FastTT is which survivors contribute to the unshifted equation.
  const auto& l0 = maperasure[L0];
  const auto& l1 = maperasure[L1];
  if (!local[0].output && !local[1].output && !(l0.output && l1.output)) {
    Survivor inputs[max_data_chunks];
    size_t count = 0;
    for (int id = 0; id < layout.k; ++id) {
      if (sources[id]) {
        inputs[count++] = {sources[id], destinations(id)};
      }
    }
    decode_horizontal(plus, minus, l0.output ? l0 : l1, {inputs, count}, size, tail);
    return;
  }

  // Substitute window i, then solve window i - 1. The last pass only solves.
  for (size_t begin = 0; begin < size + window_bytes; begin += window_bytes) {
    if (begin < size) {
      const size_t end = min(begin + window_bytes, size);
      // The previous window already seeded the first 'tail' bytes of this one.
      const size_t global_begin = begin == 0 ? 0 : begin + tail;
      plus.initialize(global_begin, end + tail);
      minus.initialize(global_begin, end + tail);
      for (int group = 0; group < 2; ++group) {
        if (local[group].output) {
          substitute_vertical(group, begin, end);
        } else {
          maperasure[L0 + group].initialize(begin, end);
          substitute_horizontal(group, begin, end);
        }
      }
    }
    if (joint && begin > 0) {
      two_tone_elimination(begin - window_bytes, min(begin, size));
    }
  }
}

[[gnu::always_inline]] inline
void ErasureCodeTsxLrc::two_tone_elimination(size_t begin, size_t end) const
{
  const auto& plus = maperasure[GPlus];
  const auto& minus = maperasure[GMinus];
  fasttt::two_tone_elimination(plus, minus, maperasure[L0], &maperasure[L1],
                               begin, end, end + layout.tail_bytes <= chunk_bytes);
}
