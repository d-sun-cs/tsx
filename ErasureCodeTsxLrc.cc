// SPDX-License-Identifier: LGPL-2.1-or-later
#include "ErasureCodeTsxLrc.h"
#include "FastTTEncode.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include "common/code_environment.h"
#include "include/buffer.h"

using namespace std;
using namespace ceph;

using namespace fasttt;

namespace {
string tail_key(int id, const char* shard)
{
  string key = "fasttt:lrc:raw-tail:v1:" + to_string(id) + ":";
  key.append(shard, shift_bytes);
  return key;
}

} // anonymous namespace

void ErasureCodeTsxLrc::Layout::init(int data_chunks)
{
  k = data_chunks;
  tail_bytes = (k - 1) * shift_bytes;
  parities.reset();
  for (int id = k; id < k + 4; ++id) {
    parities.set(id);
  }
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
  return fasttt::prepare_output(work.at(id), layout.shard_size(id, chunk_bytes));
}

int ErasureCodeTsxLrc::write_parities(Chunks& work, ShardIds targets)
{
  const auto output = [&](int id) {
    return targets[id] ? prepare_output(id, work) : nullptr;
  };
  const ParityOutputs out{
    output(layout.k), output(layout.k + 1),
    {output(layout.local_id(0)), output(layout.local_id(1))}
  };
  encode_parities(work, layout.k, layout.group_size(), chunk_bytes, out);
  if (!tails.enabled()) {
    return 0;
  }
  set<int> rebuilt;
  if (out.plus) rebuilt.insert(layout.k);
  if (out.minus) rebuilt.insert(layout.k + 1);
  const int r = tails.store(rebuilt, chunk_bytes, work);
  tails.connection.reset();
  return r;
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
  return write_parities(*encoded, layout.parities);
}
