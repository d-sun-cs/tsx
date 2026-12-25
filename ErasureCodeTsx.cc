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
#include "FastTTVertical.h"

#define dout_context g_ceph_context
#define dout_subsys ceph_subsys_osd
#undef dout_prefix
#define dout_prefix _prefix(_dout)

#define Kval 8 // to be standardized
#define Mval 3 // to be standardized
#define SLICE 32
#define EXTRA_DATA_SIZE 224 // (Kval - 1) * SLICE
#define EXTRA_SLICE_CNT 7
#define PARITY_CHUNKS 3
#define ENABLE_ENCODE 1
#define ENABLE_DECODE 1
#define ENABLE_LOG 0
// !important: window_size >= k - 1 = 7
#define ENCODE_WINDOW_SIZE 16
#define DECODE_WINDOW_SIZE 16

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

template<bool Inline = false>
class ParityChunkPtr
{
public:
  unsigned blocksize;
  uint8_t *chunk_ptr;
  uint8_t *extradata;

  ParityChunkPtr(long blocksize, uint8_t *chunk_ptr, uint8_t *extradata = nullptr)
      : blocksize(blocksize), chunk_ptr(chunk_ptr), extradata(extradata) {}

  uint8_t *operator[](size_t idx)
  {
    if (chunk_ptr == nullptr)
    {
      return zeros;
    }
    if constexpr (!Inline) {
      if (idx >= blocksize)
        return &extradata[idx - blocksize];
    }
    return &chunk_ptr[idx];
  }

  void set_extradata(uint8_t *extradata)
  {
    this->extradata = extradata;
  }

private:
  alignas(SLICE) uint8_t zeros[SLICE] = {};
};

class PadChunkPtr
{
public:
  int blocksize;
  uint8_t *chunk_ptr;

  PadChunkPtr(int blocksize, uint8_t *chunk_ptr, uint8_t *pad)
      : blocksize(blocksize), chunk_ptr(chunk_ptr), pad(pad)
  {}

  uint8_t *operator[](int idx)
  {
    if (idx < 0 || idx >= blocksize)
    {
      return pad;
    }
    else
    {
      return &chunk_ptr[idx];
    }
  }

private:
  uint8_t *pad;
};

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
    if (m != 3 || k < 4 || k > DECODE_WINDOW_SIZE || k % 2)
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
    return bytes;
  // The original FastTT loops consume complete windows.
  constexpr unsigned window = ENCODE_WINDOW_SIZE * SLICE;
  return ((bytes + window - 1) / window) * window;
}

// Only for a parity output. Never replace or extend a surviving input.
static uint8_t *global_output(bufferlist& out, unsigned length)
{
  if (out.length() != length) {
    out.clear();
    out.push_back(buffer::create_aligned(length, SLICE));
  }
  return reinterpret_cast<uint8_t *>(out.c_str());
}

int ErasureCodeTsx::encode_chunks(const set<int> &want_to_encode,
                                  map<int, bufferlist> *encoded)
{
  // Select the layout once. The contiguous G path has no per-symbol tail test.
  return inline_tails ? encode_windows<true>(encoded) : encode_windows<false>(encoded);
}

template<bool Inline>
int ErasureCodeTsx::encode_windows(map<int, bufferlist> *encoded)
{
  const int kval = k;
  const int blocksize = encoded->at(0).length();
  const int global_size = blocksize + (Inline ? (kval - 1) * SLICE : 0);
  uint8_t *chunks[kval];
  for (int i = 0; i < kval; ++i)
    chunks[i] = reinterpret_cast<uint8_t *>(encoded->at(i).c_str());

#if ENABLE_ENCODE

#if ENABLE_LOG
  std::ofstream encode_log("tsx-encode.log", std::ios::app);
  static int encode_call_count = -1;
  encode_call_count++;
  static double total_encode_time_ms = 0;
  auto encode_start = std::chrono::high_resolution_clock::now();
#endif

  // const int SLICE = 32;
  const int TOTAL_SLICE_NUM = blocksize / SLICE;
  const int window_size = ENCODE_WINDOW_SIZE;
  const int windows_num = TOTAL_SLICE_NUM / window_size;

  alignas(SLICE) uint8_t parity_buffer[2 * EXTRA_DATA_SIZE];
  if (!Inline && kval < Kval)
    memset(parity_buffer, 0, sizeof(parity_buffer));
  ParityChunkPtr<Inline> parity1(global_size, global_output(encoded->at(kval), global_size), parity_buffer);
  ParityChunkPtr<true> parity2(blocksize, reinterpret_cast<uint8_t *>(encoded->at(kval + 1).c_str()));
  ParityChunkPtr<Inline> parity3(global_size, global_output(encoded->at(kval + 2), global_size),
                                parity_buffer + EXTRA_DATA_SIZE);

  uint64_t slice_offset_1;
  uint64_t slice_offset_2;
  uint64_t slice_offset_3;
  __m256i mxx1, mxx2, mxx3, mxx4, res1, res3, tmp;

  for (int window_id = 0; window_id < windows_num; window_id++)
  {
    const int slice_id_start = window_id * window_size;
    const int slice_id_end = slice_id_start + window_size;

    for (int slice_id = slice_id_start; slice_id < slice_id_end; slice_id++)
    {
      slice_offset_1 = slice_id * SLICE;
      slice_offset_2 = slice_id * SLICE;
      slice_offset_3 = (slice_id + kval - 2) * SLICE; // 7 - 1

      // Load two data chunks into registers and XOR them
      mxx1 = _mm256_load_si256((__m256i *)&chunks[0][slice_offset_2]);
      mxx2 = _mm256_load_si256((__m256i *)&chunks[1][slice_offset_2]);
      res1 = _mm256_xor_si256(mxx1, mxx2);

      // Store the result into parity chunks
      _mm256_store_si256((__m256i *)parity2[slice_offset_2], res1);
      if (slice_id == slice_id_start)
      {
        res1 = mxx1;
        res3 = mxx2;
      }
      else
      {
        res1 = _mm256_xor_si256(mxx1, mxx4);
        res3 = _mm256_xor_si256(mxx2, mxx3);
      }
      if (window_id != 0)
      {
        if ((slice_id % window_size) < kval - 1)
        {
          tmp = _mm256_load_si256((__m256i *)parity1[slice_offset_1]);
          res1 = _mm256_xor_si256(res1, tmp);
        }
        if (slice_id == slice_id_start)
        {
          tmp = _mm256_load_si256((__m256i *)parity3[slice_offset_3]);
          res3 = _mm256_xor_si256(res3, tmp);
        }
      }
      _mm256_store_si256((__m256i *)parity1[slice_offset_1], res1);
      _mm256_store_si256((__m256i *)parity3[slice_offset_3], res3);
      if (slice_id != slice_id_end - 1)
      {
        mxx3 = mxx1;
        mxx4 = mxx2;
      }
      else
      {
        // [!] Assert window_size >= k - 1, or overwriting occurs
        _mm256_store_si256((__m256i *)parity1[slice_offset_1 + SLICE], mxx2);
        _mm256_store_si256((__m256i *)parity3[slice_offset_3 + SLICE], mxx1);
      }
    }

    for (int chunk_idx = 2; chunk_idx < k; chunk_idx += 2)
    {
      for (int slice_id = slice_id_start; slice_id < slice_id_end; slice_id++)
      {
        slice_offset_2 = slice_id * SLICE;
        slice_offset_1 = (slice_id + chunk_idx) * SLICE;
        slice_offset_3 = (slice_id + (kval - 2 - chunk_idx)) * SLICE; // 7 - 1

        // Load two data chunks into registers and XOR them
        mxx1 = _mm256_load_si256((__m256i *)&chunks[chunk_idx][slice_offset_2]);
        mxx2 = _mm256_load_si256((__m256i *)&chunks[chunk_idx + 1][slice_offset_2]);
        res1 = _mm256_xor_si256(mxx1, mxx2);

        // Store the result into parity chunks
        tmp = _mm256_load_si256((__m256i *)parity2[slice_offset_2]);
        res1 = _mm256_xor_si256(res1, tmp);
        _mm256_store_si256((__m256i *)parity2[slice_offset_2], res1);

        if (slice_id == slice_id_start)
        {
          res1 = mxx1;
          res3 = mxx2;
        }
        else
        {
          res1 = _mm256_xor_si256(mxx1, mxx4);
          res3 = _mm256_xor_si256(mxx2, mxx3);
        }

        if (slice_id > 1)
        {
          tmp = _mm256_load_si256((__m256i *)parity3[slice_offset_3]);
          res3 = _mm256_xor_si256(res3, tmp);
        }
        _mm256_store_si256((__m256i *)parity3[slice_offset_3], res3);

        if (slice_id != slice_id_end - 1)
        {
          tmp = _mm256_load_si256((__m256i *)parity1[slice_offset_1]);
          res1 = _mm256_xor_si256(res1, tmp);
          _mm256_store_si256((__m256i *)parity1[slice_offset_1], res1);
          mxx3 = mxx1;
          mxx4 = mxx2;
        }
        else
        {
          _mm256_store_si256((__m256i *)parity1[slice_offset_1], res1);
          // the slice of shift end
          _mm256_store_si256((__m256i *)parity1[slice_offset_1 + SLICE], mxx2);
          tmp = _mm256_load_si256((__m256i *)parity3[slice_offset_3 + SLICE]);
          res3 = _mm256_xor_si256(mxx1, tmp);
          _mm256_store_si256((__m256i *)parity3[slice_offset_3 + SLICE], res3);
        }
      }
    }

    // if (window_id == 0) {}
  }

  if constexpr (!Inline) {
    redisReply *reply = (redisReply *)redisCommand(
        rctx, "SET %b %b", parity2[0], SLICE, parity_buffer, sizeof(parity_buffer));
    freeReplyObject(reply);
  }

#if ENABLE_LOG
  auto encode_end = std::chrono::high_resolution_clock::now();
  double encode_duration = std::chrono::duration_cast<std::chrono::microseconds>(encode_end - encode_start).count() / 1000.0;
  total_encode_time_ms += encode_duration;

  encode_log << "encode_call_count: " << encode_call_count
             << ", blocksize: " << blocksize
             << ", total_time_ms: " << total_encode_time_ms << "\n";

  // encode_log << "chunks[0][i] after encoding at: " << encode_call_count << "\n";
  // for (unsigned i = 0; i < blocksize; ++i)
  // {
  //   encode_log << std::hex << std::setw(2) << std::setfill('0') << (int)chunks[0][i] << " ";
  // }
  // encode_log << "\n";
  // encode_log << std::dec << "blocksize: " << blocksize << std::endl;
  encode_log << std::dec << "parity1 after encoding at: " << encode_call_count << "\n";
  for (int i = 0; i < blocksize + EXTRA_DATA_SIZE; ++i)
  {
    encode_log << std::hex
               << std::setw(2) << std::setfill('0')
               << static_cast<int>(*(parity1[i])) << " ";
  }
  encode_log << "\n";

  encode_log.close();

#endif

  return 0;

#else // ENABLE_ENCODE

  return 0;

#endif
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
  int coding_data_map[Mval] = {0, 0, kval - 1};
  int need_decoded[Mval] = {-1, -1, -1};
  int erasure_data[Mval];
  int erasure_data_count = 0;
  int retension_data[kval];
  int retension_data_count = 0;
  int retension_coding_count = 0;
  uint8_t *data[kval];
  uint8_t *coding[Mval];
  int last_erasure_coding_idx = -1; // for specilized erasure

  uint8_t *maperasure_ptr[Mval] = {nullptr, nullptr, nullptr};
  uint8_t *parity_ptr[Mval] = {nullptr, nullptr, nullptr};

  for (int i = 0; i < kval + Mval; i++)
  {

    if (i < kval)
    {
      if (chunks.find(i) == chunks.end())
      {
        erasure_data[erasure_data_count] = i;
        erasure_data_count++;
      }
      else
      {
        retension_data[retension_data_count] = i;
        retension_data_count++;
      }
      data[i] = (uint8_t *)(*decoded)[i].c_str();
    }
    else
    {
      int parity_idx = i - kval;
      auto& chunk = decoded->at(i);
      const bool present = chunks.count(i);
      coding[parity_idx] = (parity_idx != 1 && !present)
          ? global_output(chunk, global_size) : reinterpret_cast<uint8_t *>(chunk.c_str());
      if (present)
      {
        if (retension_coding_count < erasure_data_count)
        {
          need_decoded[parity_idx] = (coding_data_map[parity_idx] = erasure_data[retension_coding_count]);
          maperasure_ptr[parity_idx] = data[coding_data_map[parity_idx]];
          parity_ptr[parity_idx] = coding[parity_idx];
        }
        retension_coding_count++;
      }
      else
      {
        maperasure_ptr[parity_idx] = coding[parity_idx];
        last_erasure_coding_idx = parity_idx;
      }
    }
  }

  if (erasure_data_count == 1 && retension_coding_count == Mval)
  {
    return decode_one_data_chunk(data, coding[1], blocksize, erasure_data[0]);
  }
  else if (erasure_data_count == 0 && retension_coding_count == Mval - 1)
  {
    return reencode_one_coding_chunk(data, coding[last_erasure_coding_idx], blocksize, last_erasure_coding_idx - 1);
  }
  else if (erasure_data_count == 0 && retension_coding_count == 0)
  {
    // reencode_one_coding_chunk(data, coding[0], blocksize, -1);
    // reencode_one_coding_chunk(data, coding[1], blocksize, 0);
    // return reencode_one_coding_chunk(data, coding[2], blocksize, 1);
    return encode_chunks(want_to_read, decoded);
  }

#if ENABLE_DECODE

  // A G solving data maps to a B-byte D. A missing G maps to its full output.
  // Off-destination shifts discard their result. One scratch symbol suffices.
  alignas(SLICE) uint8_t pad[SLICE] = {};
  PadChunkPtr maperasure[3] = {
      PadChunkPtr(parity_ptr[0] ? blocksize : global_size, maperasure_ptr[0], pad),
      PadChunkPtr(blocksize, maperasure_ptr[1], pad),
      PadChunkPtr(parity_ptr[2] ? blocksize : global_size, maperasure_ptr[2], pad)};
  ParityChunkPtr<> parity[3]{
      {global_size, parity_ptr[0]},
      {blocksize, parity_ptr[1]},
      {global_size, parity_ptr[2]},
  };
  alignas(SLICE) uint8_t parity_buffer[2 * EXTRA_DATA_SIZE];

  const int TOTAL_SLICE_NUM = blocksize / SLICE;
  const int window_size = DECODE_WINDOW_SIZE;
  const int windows_num = TOTAL_SLICE_NUM / window_size;

  long slice_offset[3];
  __m256i mxx1, mxx2, tmp;

#if ENABLE_LOG
  // decode_log << std::dec << "parity[0] before decoding at: " << decode_call_count << "\n";
  // for (int i = 0; i < blocksize; ++i)
  // {
  //   decode_log << std::hex
  //              << std::setw(2) << std::setfill('0')
  //              << static_cast<int>(*(parity[0][i])) << " ";
  // }
  // decode_log << "\n";
  // decode_log << std::dec << "coding_data_map before decoding at: " << decode_call_count << "\n";
  // for (int i = 0; i < Mval; ++i)
  // {
  //   decode_log << std::dec << coding_data_map[i] << " ";
  // }
  // decode_log << "\n";
  // decode_log << std::dec << "need_decoded before decoding at: " << decode_call_count << "\n";
  // for (int i = 0; i < Mval; ++i)
  // {
  //   decode_log << std::dec << need_decoded[i] << " ";
  // }
  // decode_log << "\n";
  // decode_log << std::dec << "maperasure_ptr == nullptr before decoding at: " << decode_call_count << "\n";
  // for (int i = 0; i < Mval; ++i)
  // {
  //   decode_log << std::dec << (maperasure_ptr[i] == nullptr) << " ";
  // }
  // decode_log << "\n";
  // decode_log << std::dec << "retension_data before decoding at: " << decode_call_count << "\n";
  // for (unsigned i = 0; i < retension_data_count; ++i)
  // {
  //   decode_log << std::dec << retension_data[i] << " ";
  // }
  // decode_log << "\n";
  // decode_log << std::dec << "retension_coding before decoding at: " << decode_call_count << "\n";
  // for (unsigned i = 0; i < chunk_count - k; ++i)
  // {
  //   decode_log << std::dec << retension_coding[i] << " ";
  // }
  // decode_log << "\n";
#endif

  // compute fusion init by parity
  if (maperasure_ptr[0] != nullptr)
  {
    for (int slice_id = 0; slice_id < k; slice_id++)
    {
      tmp = _mm256_load_si256((__m256i *)parity[0][slice_id * SLICE]);
      _mm256_store_si256((__m256i *)(maperasure[0])[(slice_id - coding_data_map[0]) * SLICE], tmp);
    }
  }
  if (maperasure_ptr[2] != nullptr)
  {
    for (int slice_id = 0; slice_id < k; slice_id++)
    {
      tmp = _mm256_load_si256((__m256i *)parity[2][slice_id * SLICE]);
      _mm256_store_si256((__m256i *)(maperasure[2])[(slice_id - (kval - 1) + coding_data_map[2]) * SLICE], tmp);
    }
  }

  for (int window_id = 0; window_id <= windows_num; window_id++)
  {
    if (window_id < windows_num)
    {
      const int slice_id_start = window_id * window_size;
      const int slice_id_end = slice_id_start + window_size;

      // The last valid G symbol is n+k-2, even when its output is a shorter D.
      const int global_end = min(slice_id_end + kval, TOTAL_SLICE_NUM + kval - 1);
      if (maperasure_ptr[0] != nullptr)
      {
        for (int slice_id = slice_id_start + kval; slice_id < global_end; slice_id++)
        {

          tmp = _mm256_load_si256((__m256i *)parity[0][slice_id * SLICE]);
          _mm256_store_si256((__m256i *)(maperasure[0])[(slice_id - coding_data_map[0]) * SLICE], tmp);
        }
      }
      if (maperasure_ptr[1] != nullptr)
      {
        for (int slice_id = slice_id_start; slice_id < slice_id_end; slice_id++)
        {

          tmp = _mm256_load_si256((__m256i *)parity[1][(slice_id)*SLICE]);
          _mm256_store_si256((__m256i *)(maperasure[1])[(slice_id)*SLICE], tmp);
        }
      }
      if (maperasure_ptr[2] != nullptr)
      {
        for (int slice_id = slice_id_start + kval; slice_id < global_end; slice_id++)
        {

          tmp = _mm256_load_si256((__m256i *)parity[2][slice_id * SLICE]);
          _mm256_store_si256((__m256i *)(maperasure[2])[(slice_id - (kval - 1) + coding_data_map[2]) * SLICE], tmp);
        }
      }

      for (int retension_data_idx = 0; retension_data_idx < retension_data_count; retension_data_idx++)
      {
        int retension_data_chunk_idx = retension_data[retension_data_idx];
        for (int slice_id = slice_id_start; slice_id < slice_id_end; slice_id++)
        {
          slice_offset[1] = slice_id * SLICE;

          mxx1 = _mm256_load_si256((__m256i *)&data[retension_data_chunk_idx][slice_offset[1]]);

          slice_offset[0] = (slice_id + retension_data_chunk_idx - coding_data_map[0]) * SLICE;
          slice_offset[2] = (slice_id + coding_data_map[2] - retension_data_chunk_idx) * SLICE;

          // for (int i = 0; i < 3; i++) {
          //   if (maperasure_ptr[i] != nullptr)
          //   {
          //     tmp = _mm256_load_si256((__m256i *)(maperasure[i])[slice_offset[i]]);
          //     mxx2 = _mm256_xor_si256(mxx1, tmp);
          //     _mm256_store_si256((__m256i *)(maperasure[i])[slice_offset[i]], mxx2);
          //   }
          // }

          // i == 0
          if (maperasure_ptr[0] != nullptr)
          {
            slice_offset[0] = (slice_id + retension_data_chunk_idx - coding_data_map[0]) * SLICE;
            tmp = _mm256_load_si256((__m256i *)(maperasure[0])[slice_offset[0]]);
            mxx2 = _mm256_xor_si256(mxx1, tmp);
            _mm256_store_si256((__m256i *)(maperasure[0])[slice_offset[0]], mxx2);
          }
          // i == 1
          if (maperasure_ptr[1] != nullptr)
          {
            tmp = _mm256_load_si256((__m256i *)(maperasure[1])[slice_offset[1]]);
            mxx2 = _mm256_xor_si256(mxx1, tmp);
            _mm256_store_si256((__m256i *)(maperasure[1])[slice_offset[1]], mxx2);
          }
          // i == 2
          if (maperasure_ptr[2] != nullptr)
          {
            slice_offset[2] = (slice_id + coding_data_map[2] - retension_data_chunk_idx) * SLICE;
            tmp = _mm256_load_si256((__m256i *)(maperasure[2])[slice_offset[2]]);
            mxx2 = _mm256_xor_si256(mxx1, tmp);
            _mm256_store_si256((__m256i *)(maperasure[2])[slice_offset[2]], mxx2);
          }
        }
      }
    }

    if (window_id > 0)
    {
      const int solve_slice_id_start = (window_id - 1) * window_size;
      const int solve_slice_id_end = solve_slice_id_start + window_size;

      for (int slice_id = solve_slice_id_start; slice_id < solve_slice_id_end; slice_id++)
      {

        // constexpr int two_tone_idx[5] = {0, 2, 1, 0, 2};

        // for (int i = 0; i < 3; i++) {

        //   int maperasure_idx = two_tone_idx[i];
        //   if (need_decoded[maperasure_idx] != -1) {

        //     slice_offset[1] = slice_id * SLICE;
        //     mxx1 = _mm256_load_si256((__m256i *)&data[need_decoded[maperasure_idx]][slice_offset[1]]);

        //     slice_offset[0] = (slice_id + need_decoded[maperasure_idx] - coding_data_map[0]) * SLICE;
        //     slice_offset[2] = (slice_id + coding_data_map[2] - need_decoded[maperasure_idx]) * SLICE;

        //     for (int j = 1; j < 3; j++) {

        //       int other_idx = two_tone_idx[i + j];
        //       if (maperasure_ptr[other_idx] != nullptr) {

        //         tmp = _mm256_load_si256((__m256i *)(maperasure[other_idx])[slice_offset[other_idx]]);
        //         mxx2 = _mm256_xor_si256(mxx1, tmp);
        //         _mm256_store_si256((__m256i *)(maperasure[other_idx])[slice_offset[other_idx]], mxx2);

        //       }

        //     }

        //   }

        // }

        if (need_decoded[0] != -1)
        {
          slice_offset[1] = slice_id * SLICE;
          mxx1 = _mm256_load_si256((__m256i *)&data[need_decoded[0]][slice_offset[1]]);
          if (maperasure_ptr[1] != nullptr)
          {
            tmp = _mm256_load_si256((__m256i *)(maperasure[1])[slice_offset[1]]);
            mxx2 = _mm256_xor_si256(mxx1, tmp);
            _mm256_store_si256((__m256i *)(maperasure[1])[slice_offset[1]], mxx2);
          }
          if (maperasure_ptr[2] != nullptr)
          {
            slice_offset[2] = (slice_id + coding_data_map[2] - need_decoded[0]) * SLICE;
            tmp = _mm256_load_si256((__m256i *)(maperasure[2])[slice_offset[2]]);
            mxx2 = _mm256_xor_si256(mxx1, tmp);
            _mm256_store_si256((__m256i *)(maperasure[2])[slice_offset[2]], mxx2);
          }
        }
        if (need_decoded[2] != -1)
        {
          slice_offset[1] = slice_id * SLICE;

          mxx1 = _mm256_load_si256((__m256i *)&data[need_decoded[2]][slice_offset[1]]);
          if (maperasure_ptr[0] != nullptr)
          {
            slice_offset[0] = (slice_id + need_decoded[2] - coding_data_map[0]) * SLICE;
            tmp = _mm256_load_si256((__m256i *)(maperasure[0])[slice_offset[0]]);
            mxx2 = _mm256_xor_si256(mxx1, tmp);
            _mm256_store_si256((__m256i *)(maperasure[0])[slice_offset[0]], mxx2);
          }
          if (maperasure_ptr[1] != nullptr)
          {
            tmp = _mm256_load_si256((__m256i *)(maperasure[1])[slice_offset[1]]);
            mxx2 = _mm256_xor_si256(mxx1, tmp);
            _mm256_store_si256((__m256i *)(maperasure[1])[slice_offset[1]], mxx2);
          }
        }
        if (need_decoded[1] != -1)
        {
          slice_offset[1] = slice_id * SLICE;

          mxx1 = _mm256_load_si256((__m256i *)&data[need_decoded[1]][slice_offset[1]]);
          if (maperasure_ptr[0] != nullptr)
          {
            slice_offset[0] = (slice_id + need_decoded[1] - coding_data_map[0]) * SLICE;
            tmp = _mm256_load_si256((__m256i *)(maperasure[0])[slice_offset[0]]);
            mxx2 = _mm256_xor_si256(mxx1, tmp);
            _mm256_store_si256((__m256i *)(maperasure[0])[slice_offset[0]], mxx2);
          }
          if (maperasure_ptr[2] != nullptr)
          {
            slice_offset[2] = (slice_id + coding_data_map[2] - need_decoded[1]) * SLICE;
            tmp = _mm256_load_si256((__m256i *)(maperasure[2])[slice_offset[2]]);
            mxx2 = _mm256_xor_si256(mxx1, tmp);
            _mm256_store_si256((__m256i *)(maperasure[2])[slice_offset[2]], mxx2);
          }
        }
      }
    }

    if (!inline_tails && window_id == 1)
    {
      redisReply *reply = (redisReply *)redisCommand(
          rctx, "GET %b", &coding[1][0], SLICE);
      memcpy(parity_buffer, reply->str, reply->len);
      parity[0].set_extradata(parity_buffer);
      parity[2].set_extradata(parity_buffer + EXTRA_DATA_SIZE);
      freeReplyObject(reply);
    }
  }

#if ENABLE_LOG
  auto decode_end = std::chrono::high_resolution_clock::now();
  double decode_duration = std::chrono::duration_cast<std::chrono::microseconds>(decode_end - decode_start).count() / 1000.0;
  total_decode_time_ms += decode_duration;

  decode_log << "decode_call_count: " << decode_call_count
             << ", blocksize: " << blocksize
             << ", total_time_ms: " << total_decode_time_ms << "\n";

  // 输出data[0]数据到文件（十六进制编码）
  // decode_log << "data[0][i] after decoding at: " << decode_call_count << "\n";
  // for (int i = 0; i < blocksize; ++i)
  // {
  //   decode_log << std::hex << std::setw(2) << std::setfill('0') << (int)data[0][i] << " ";
  // }
  // decode_log << "\n";
  // decode_log << "data[1][i] after decoding at: " << decode_call_count << "\n";
  // for (int i = 0; i < blocksize; ++i)
  // {
  //   decode_log << std::hex << std::setw(2) << std::setfill('0') << (int)data[1][i] << " ";
  // }
  // decode_log << "\n";
  // decode_log << std::dec << "parity[0] after decoding at: " << decode_call_count << "\n";
  // for (int i = 0; i < blocksize + EXTRA_DATA_SIZE; ++i)
  // {
  //   decode_log << std::hex
  //              << std::setw(2) << std::setfill('0')
  //              << static_cast<int>(*(parity[0][i])) << " ";
  // }
  // decode_log << "\n";
  // decode_log << std::dec << "parity[1] after decoding at: " << decode_call_count << "\n";
  // for (unsigned i = 0; i < blocksize + EXTRA_DATA_SIZE; ++i)
  // {
  //   decode_log << std::hex
  //              << std::setw(2) << std::setfill('0')
  //              << static_cast<int>(*(parity[1][i])) << " ";
  // }
  // decode_log << "\n";

  decode_log.close();

#endif

  return 0;

#else // ENABLE_DECODE

  return 0;

#endif
}

int ErasureCodeTsx::decode_one_data_chunk(uint8_t **data, uint8_t *coding, int blocksize, int erasure_idx)
{
  auto* output = data[erasure_idx];
  data[erasure_idx] = coding;
  fasttt::xor_columns(data, k, blocksize / SLICE, output);
  return 0;
}

int ErasureCodeTsx::reencode_one_coding_chunk(uint8_t **data, uint8_t *coding, int blocksize, int slice_delta)
{
  const int n = blocksize / SLICE;
  if (slice_delta == 0)
    fasttt::xor_columns(data, k, n, coding);
  else
    fasttt::rebuild_global(data, k, n, slice_delta < 0, coding, inline_tails);
  return 0;
}
