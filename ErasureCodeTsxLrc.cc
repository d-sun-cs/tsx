// SPDX-License-Identifier: LGPL-2.1-or-later
#include "ErasureCodeTsxLrc.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include "common/code_environment.h"
#include "include/buffer.h"

using namespace std;
using namespace ceph;

using namespace fasttt_lrc;

namespace {
string tail_key(int id, const char* shard)
{
  string key = "fasttt:lrc:raw-tail:v1:" + to_string(id) + ":";
  key.append(shard, shift_bytes);
  return key;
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

} // anonymous namespace

void ErasureCodeTsxLrc::Layout::init(int data_chunks)
{
  k = data_chunks;
  tail_bytes = (k - 1) * shift_bytes;
  globals = {k, k + 1};
}

ErasureCodeTsxLrc::RedisReply
ErasureCodeTsxLrc::RedisTails::command(const vector<string>& args)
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

int ErasureCodeTsxLrc::RedisTails::load(int id, const char* shard, RedisReply* tail)
{
  auto reply = command({"GET", tail_key(id, shard)});
  if (!reply) {
    return -EIO;
  }
  if (reply->type == REDIS_REPLY_NIL) {
    return -ENOENT;
  }
  if (reply->type != REDIS_REPLY_STRING || reply->len != layout.tail_bytes) {
    return -EIO;
  }
  *tail = std::move(reply);
  return 0;
}

int ErasureCodeTsxLrc::RedisTails::store(const set<int>& ids, unsigned size, Chunks& work)
{
  if (ids.empty()) {
    return 0;
  }
  const auto tail_size = layout.tail_bytes;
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

char* ErasureCodeTsxLrc::prepare_output(int id, Chunks& work) const
{
  auto& output = work.at(id);
  const auto length = layout.shard_size(id, chunk_bytes);
  if (output.length() != length) {
    output.clear();
    output.push_back(buffer::create_aligned(length, shift_bytes));
  }
  return output.c_str();
}

void ErasureCodeTsxLrc::write_parities(Chunks& work) const
{
  const size_t size = chunk_bytes;
  WrittenParity forward{prepare_output(layout.k, work)};
  WrittenParity reverse{prepare_output(layout.k + 1, work)};
  const array<char*, 2> locals{
    work.at(layout.local_id(0)).c_str(), work.at(layout.local_id(1)).c_str()
  };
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
      const int group = layout.group_of(data);
      char* local = locals[group] + begin;
      const bool first_pair = data == layout.group_begin(group);
      char* next_local = group != layout.group_of(data + 1) ? locals[group + 1] + begin : nullptr;
      auto prev_even = _mm256_setzero_si256();
      auto prev_odd = _mm256_setzero_si256();
      for (size_t i = 0; i < length; i += shift_bytes) {
        const auto current_even = load_symbol(even + i);
        const auto current_odd = load_symbol(odd + i);
        plus.add(i, _mm256_xor_si256(current_even, prev_odd));
        minus.add(i, _mm256_xor_si256(current_odd, prev_even));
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
        prev_even = current_even;
        prev_odd = current_odd;
      }
      plus.add(length, prev_odd);
      minus.add(length, prev_even);
    }
  }
}

int ErasureCodeTsxLrc::init(ErasureCodeProfile& profile, ostream* ss)
{
  const auto& mode = profile.try_emplace("mode", "fasttt").first->second;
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
  if (g_code_env != CODE_ENVIRONMENT_UTILITY &&
      g_code_env != CODE_ENVIRONMENT_UTILITY_NODOUT) {
    *ss << "tsx_lrc FastTT modes are experimental and require an in-memory utility";
    return -EOPNOTSUPP;
  }
  tails.port = 0;
  if (mode == "fasttt-redis") {
    r = to_int("redis-port", profile, &tails.port, "6379", ss);
    if (r || tails.port < 1 || tails.port > 65535) {
      *ss << "redis-port must be between 1 and 65535";
      return -EINVAL;
    }
  } else if (profile.count("redis-port")) {
    *ss << "redis-port requires mode=fasttt-redis";
    return -EINVAL;
  }
  layout.init(k);
  recovery.helpers.reset();
  return ErasureCode::init(profile, ss);
}

unsigned int ErasureCodeTsxLrc::get_chunk_size(unsigned int object_size) const
{
  const unsigned stripe_alignment = layout.k * shift_bytes;
  const auto stripes = (uint64_t{object_size} + stripe_alignment - 1) / stripe_alignment;
  return max<uint64_t>(1, stripes) * shift_bytes;
}

int ErasureCodeTsxLrc::encode_chunks(const set<int>&, Chunks* encoded)
{
  recovery.helpers.reset();
  chunk_bytes = encoded->at(0).length();
  write_parities(*encoded);
  if (!tails.enabled()) {
    return 0;
  }
  const int r = tails.store(layout.globals, chunk_bytes, *encoded);
  tails.connection.reset();
  return r;
}
