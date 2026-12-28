// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab
/*
 * Ceph - scalable distributed file system
 *
 * Copyright (C) 2014 Cloudwatt <libre.licensing@cloudwatt.com>
 * Copyright (C) 2014 Red Hat <contact@redhat.com>
 *
 * Author: Loic Dachary <loic@dachary.org>
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2.1 of the License, or (at your option) any later version.
 *
 */

#include <cerrno>
#include "common/code_environment.h"
// #include <algorithm>
// #include <unordered_map>
#include <immintrin.h>
// #include <array>
// #include <optional>
// #include <vector>

#include "common/debug.h"
#include "include/stringify.h"
#include "erasure-code/ErasureCodePlugin.h"

#include "ErasureCodeTsx.h"
#include "FastTTEncode.h"

#define dout_context g_ceph_context
#define dout_subsys ceph_subsys_osd
#undef dout_prefix
#define dout_prefix _prefix(_dout)

#define Kval 8 // to be standardized
#define Mval 3 // to be standardized
#define SLICE 32
#define EXTRA_DATA_SIZE 224 // (Kval - 1) * SLICE
#define ENABLE_LOG 0

#if ENABLE_LOG
#include <fstream>
#include <chrono>
#endif

using namespace std;
using namespace ceph;

static ostream &_prefix(std::ostream *_dout)
{
  return *_dout << "ErasureCodeTsx: ";
}

int ErasureCodeTsx::init(ErasureCodeProfile &profile, ostream *ss)
{
  int err = 0;
  err |= parse(profile, ss);
  // err |= to_int("k", profile, &k, "8", ss);
  err |= to_int("k", profile, &k, "8", ss);
  err |= to_int("m", profile, &m, "3", ss);
  // chunk_count = k + m;
  if (err)
    return err;

  const auto& mode = profile.try_emplace("mode", "fasttt").first->second;
  inline_tails = mode == "fasttt";
  if (inline_tails) {
    if (g_code_env != CODE_ENVIRONMENT_UTILITY && g_code_env != CODE_ENVIRONMENT_UTILITY_NODOUT)
      return -EOPNOTSUPP;
    if (m != 3 || k < 4 || k > fasttt::window_symbols || k % 2)
      return -EINVAL;
  } else {
    if (mode != "fasttt-redis" || m != Mval || k > Kval || k < 4 || k % 2)
      return -EINVAL;
    rctx = redisConnect("127.0.0.1", 6379);
    if (!rctx || rctx->err) {
      dout(0) << "Redis connection failed" << dendl;
      return -EIO;
    }
  }

  return ErasureCode::init(profile, ss);
}

unsigned int ErasureCodeTsx::get_chunk_size(unsigned int object_size) const
{
  const unsigned bytes = (object_size + k - 1) / k;
  if (!inline_tails)
    return ((bytes + SLICE - 1) / SLICE) * SLICE;
  // Preserve the original full-window stripe layout.
  constexpr unsigned window = fasttt::window_bytes;
  return ((bytes + window - 1) / window) * window;
}

// Only for a parity output. Never replace or extend a surviving input.
static uint8_t *global_output(bufferlist& out, unsigned length)
{
  return reinterpret_cast<uint8_t *>(fasttt::prepare_output(out, length));
}

int ErasureCodeTsx::encode_chunks(const set<int>&, Chunks* encoded)
{
  return write_parities(*encoded, true, true, true);
}

int ErasureCodeTsx::write_parities(Chunks& work, bool plus, bool sum, bool minus)
{
  const unsigned size = work.at(0).length();
  const unsigned tail = (k - 1) * SLICE;
  const fasttt::ParityOutputs out{
    plus ? fasttt::prepare_output(work.at(k), size + tail) : nullptr,
    minus ? fasttt::prepare_output(work.at(k + 2), size + tail) : nullptr,
    {sum ? work.at(k + 1).c_str() : nullptr, nullptr}
  };
  fasttt::encode_parities(work, k, k, size, out);
  if (inline_tails) {
    return 0;
  }

  // Legacy Redis packs both tails under P0[0]. A single G repair leaves
  // the existing pair intact. Only complete encoding replaces the pair.
  if (plus && sum && minus) {
    char packed[2 * EXTRA_DATA_SIZE]{};
    memcpy(packed, out.plus + size, tail);
    memcpy(packed + EXTRA_DATA_SIZE, out.minus + size, tail);
    freeReplyObject(redisCommand(rctx, "SET %b %b", out.sums[0], size_t{SLICE}, packed, sizeof(packed)));
  }
  if (plus) work.at(k).splice(size, tail);
  if (minus) work.at(k + 2).splice(size, tail);
  return 0;
}

// The legacy key is P0[0]. If P0 was erased, each missing D is an
// endpoint. Its first symbol depends only on surviving data and G's main
// region, so we can fetch both tails before starting even a short stripe.
static int load_legacy_tails(redisContext* ctx, const uint8_t* p0,
                             const fasttt::MappedParity& sum, fasttt::MappedParity& plus,
                             fasttt::MappedParity& minus, std::span<const fasttt::Survivor> inputs,
                             char* tails)
{
  using namespace fasttt;
  __m256i key;
  if (!sum.output || sum.solves_joint_data()) {
    key = load_symbol(reinterpret_cast<const char*>(p0));
  } else {
    key = _mm256_setzero_si256();
    for (auto* row : {&plus, &minus}) {
      if (row->solves_joint_data()) {
        key = _mm256_xor_si256(key, load_symbol(row->input.main + row->pivot));
      }
    }
    for (const auto& src : inputs) {
      key = _mm256_xor_si256(key, load_symbol(src.data));
      if (plus.solves_joint_data() && src.to.plus < 0)
        key = _mm256_xor_si256(key, load_symbol(src.data - src.to.plus));
      if (minus.solves_joint_data() && src.to.minus < 0)
        key = _mm256_xor_si256(key, load_symbol(src.data - src.to.minus));
    }
  }
  auto* reply = static_cast<redisReply*>(redisCommand(ctx, "GET %b", &key, size_t{SLICE}));
  if (!reply || reply->type != REDIS_REPLY_STRING || reply->len != 2 * EXTRA_DATA_SIZE) {
    freeReplyObject(reply);
    return -EIO;
  }
  memcpy(tails, reply->str, reply->len);
  freeReplyObject(reply);
  plus.input.tail = tails;
  minus.input.tail = tails + EXTRA_DATA_SIZE;
  return 0;
}

int ErasureCodeTsx::decode_chunks(const set<int> &want_to_read,
                                  const map<int, bufferlist> &chunks,
                                  map<int, bufferlist> *decoded)
{

#if ENABLE_LOG
  std::ofstream decode_log("tsx-decode.log", std::ios::app);
  static int decode_call_count = -1;
  decode_call_count++;
  static double total_decode_time_ms = 0;
  auto decode_start = std::chrono::high_resolution_clock::now();
#endif

  const int kval = k;
  if (chunks.size() < get_data_chunk_count())
    return -EIO;
  const int blocksize = chunks.begin()->second.length();
  const int global_size = blocksize + (inline_tails ? (kval - 1) * SLICE : 0);
  enum Row { GPlus, P0, GMinus };
  int missing[Mval];
  int missing_count = 0;
  bool present_data[fasttt::window_symbols];
  int surviving_parities = 0;
  uint8_t *data[kval];
  uint8_t *coding[Mval];
  const size_t tail = (kval - 1) * SLICE;
  const size_t size = blocksize;

  for (int i = 0; i < kval; ++i) {
    present_data[i] = chunks.contains(i);
    if (!present_data[i]) {
      missing[missing_count++] = i;
    }
  }

  // minimum_to_decode can supply just the k data shards. A parity omitted
  // from that read is only an output when the caller requested it.
  if (missing_count == 0) {
    const auto rebuild = [&](int row) {
      const int id = kval + row;
      return want_to_read.contains(id) && !chunks.contains(id);
    };
    const int r = write_parities(*decoded, rebuild(GPlus), rebuild(P0), rebuild(GMinus));
    erase_if(*decoded, [&](const auto& entry) {
      return !chunks.contains(entry.first) && !want_to_read.contains(entry.first);
    });
    return r;
  }

  for (int i = 0; i < kval; ++i) {
    data[i] = reinterpret_cast<uint8_t*>(decoded->at(i).c_str());
  }

  // EPM: assign missing data in ID order to the surviving G+, P0, G-.
  // A missing parity maps to its own output and starts at zero.
  fasttt::MappedParity maperasure[Mval];
  for (int i = 0; i < Mval; ++i) {
    auto& chunk = decoded->at(kval + i);
    const bool present = chunks.contains(kval + i);
    const unsigned length = i == P0 ? blocksize : global_size;
    auto& row = maperasure[i];
    coding[i] = present ? reinterpret_cast<uint8_t*>(chunk.c_str()) : global_output(chunk, length);
    if (!present) {
      row.output = reinterpret_cast<char*>(coding[i]);
      row.length = length;
      continue;
    }
    const int target = surviving_parities++;
    if (target < missing_count) {
      const int id = missing[target];
      row.input.main = reinterpret_cast<const char*>(coding[i]);
      row.input.main_size = length;
      row.output = reinterpret_cast<char*>(data[id]);
      row.length = size;
      if (i != P0) {
        row.pivot = (i == GPlus ? id : kval - 1 - id) * SLICE;
      }
    }
  }

  if (missing_count == 1 && surviving_parities == Mval) {
    return decode_one_data_chunk(data, coding[P0], blocksize, missing[0]);
  }
  auto& plus = maperasure[GPlus];
  auto& sum = maperasure[P0];
  auto& minus = maperasure[GMinus];
  const auto destinations = [&](int id) -> fasttt::Contribution {
    return {id * SLICE - ptrdiff_t(plus.pivot),
            (kval - 1 - id) * SLICE - ptrdiff_t(minus.pivot), sum.output};
  };
  int next = 0;
  for (auto& row : maperasure) {
    if (row.solves_joint_data()) {
      row.feedback = destinations(missing[next++]);
    }
  }

  fasttt::Survivor inputs[fasttt::window_symbols];
  size_t count = 0;
  for (int id = 0; id < kval; ++id) {
    if (present_data[id]) {
      inputs[count++] = {reinterpret_cast<const char*>(data[id]), destinations(id)};
    }
  }
  const std::span<const fasttt::Survivor> survivors(inputs, count);

  // Only the legacy profile keeps the two G tails outside the shards.
  alignas(SLICE) char parity_buffer[2 * EXTRA_DATA_SIZE];
  if (!inline_tails && (plus.pivot || minus.pivot)) {
    const int r = load_legacy_tails(rctx, coding[P0], sum, plus, minus, survivors, parity_buffer);
    if (r) {
      return r;
    }
  }
  fasttt::decode_horizontal(plus, minus, sum, survivors, size, tail);

#if ENABLE_LOG
  auto decode_end = std::chrono::high_resolution_clock::now();
  double decode_duration = std::chrono::duration_cast<std::chrono::microseconds>(decode_end - decode_start).count() / 1000.0;
  total_decode_time_ms += decode_duration;

  decode_log << "decode_call_count: " << decode_call_count
             << ", blocksize: " << blocksize
             << ", total_time_ms: " << total_decode_time_ms << "\n";

  decode_log.close();

#endif

  return 0;
}

int ErasureCodeTsx::decode_one_data_chunk(uint8_t **data, uint8_t *coding, int blocksize, int erasure_idx)
{
  auto* output = data[erasure_idx];
  data[erasure_idx] = coding;
  fasttt::xor_columns(data, k, blocksize / SLICE, output);
  return 0;
}
