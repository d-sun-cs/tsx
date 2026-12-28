// SPDX-License-Identifier: LGPL-2.1-or-later
// Standalone plugin-contract test: load the installed .so through the registry.
#include <algorithm>
#include <cerrno>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <hiredis/hiredis.h>
#include "common/ceph_context.h"
#include "common/config.h"
#include "erasure-code/ErasureCodePlugin.h"
#include "global/global_context.h"
#include "global/global_init.h"

using namespace std;
using namespace ceph;
using Chunks = map<int, bufferlist>;
using Ranges = map<int, vector<pair<int, int>>>;

static void check(bool ok, const string& message)
{
  if (!ok) {
    throw runtime_error(message);
  }
}

static set<int> all_ids(int count = 12)
{
  set<int> ids;
  for (int id = 0; id < count; ++id) {
    ids.insert(id);
  }
  return ids;
}

static ErasureCodeInterfaceRef load(const string& directory,
                                   ErasureCodeProfile profile, int expected = 0)
{
  ErasureCodeInterfaceRef code;
  ostringstream errors;
  int r = ErasureCodePluginRegistry::instance().factory(
    "tsx_lrc", directory, profile, &code, &errors);
  check(r == expected, "factory: " + std::to_string(r) + " " + errors.str());
  check(bool(code) == (expected == 0), "factory published an invalid object");
  return code;
}

// Supply every survivor, unlike repair() which calls minimum_to_decode first.
static void test_single_repairs(ErasureCodeInterfaceRef code, const Chunks& all)
{
  for (const auto& [id, expected] : all) {
    Chunks inputs = all, work;
    inputs.erase(id);
    check(code->decode({id}, inputs, &work, 0) == 0 &&
          work.at(id).contents_equal(expected), "single repair or tail mismatch");

    // Reuse the exact output slot as the preallocated benchmark does.
    char* slot = work.at(id).c_str();
    memset(slot, 0x5a, expected.length());
    check(code->decode_chunks({id}, inputs, &work) == 0 &&
          work.at(id).c_str() == slot && work.at(id).contents_equal(expected),
          "single repair replaced or incompletely filled the output");
  }
}

static void repair(ErasureCodeInterfaceRef code, const Chunks& all,
                   const set<int>& erased, bool supported,
                   const set<int>& expected_helpers = {}, const set<int>& also_read = {})
{
  set<int> want = erased;
  want.insert(also_read.begin(), also_read.end());
  set<int> available = all_ids(all.size());
  Chunks healthy;
  for (int id : erased) {
    available.erase(id);
  }
  for (int id : available) {
    healthy[id] = all.at(id);
  }
  Ranges minimum;
  int r = code->minimum_to_decode(want, available, &minimum);
  Chunks decoded;
  if (!supported) {
    check(r == -EIO, "unsupported plan must return -EIO");
    check(code->decode(want, healthy, &decoded, 0) == -EIO,
          "unsupported decode must return -EIO");
    check(decoded.empty(), "failed decode published output");
    return;
  }
  check(r == 0, "supported recovery plan failed");
  Chunks selected;
  set<int> helpers;
  for (const auto& entry : minimum) {
    check(available.count(entry.first), "planner selected an unavailable shard");
    check(entry.second == vector<pair<int, int>>{{0,1}}, "invalid subchunk range");
    helpers.insert(entry.first);
    selected[entry.first] = all.at(entry.first);
  }
  if (!expected_helpers.empty()) {
    check(helpers == expected_helpers, "unexpected local/global helper set");
  }
  // Deliberately pass ONLY planned inputs, not the full healthy codeword.
  r = code->decode(want, selected, &decoded, 0);
  check(r == 0, "decode failed with its own planned inputs");
  for (int id : want) {
    check(decoded.count(id) && decoded.at(id).contents_equal(all.at(id)),
          "recovered bytes differ for shard " + std::to_string(id));
  }
  // Only the selected inputs and requested outputs have valid contents.
  for (const auto& entry : decoded) {
    check(helpers.contains(entry.first) || want.contains(entry.first),
          "published an unrequested shard skipped by minimum_to_decode");
    check(all.count(entry.first) && entry.second.contents_equal(all.at(entry.first)),
          "published an invalid/uninitialised extra shard");
  }
}

static void test_changed_selection(ErasureCodeInterfaceRef code, const Chunks& all)
{
  const set<int> available{2,3,4,5,6,7,8,9,10,11};
  const auto select_pair = [&] {
    Ranges minimum;
    check(code->minimum_to_decode({0,1}, available, &minimum) == 0,
          "could not select inputs for D0 and D1");
    Chunks inputs;
    for (const auto& [id, ranges] : minimum) {
      inputs[id] = all.at(id);
    }
    return inputs;
  };

  // The same helpers must also produce L1 if the target set changed.
  Chunks decoded;
  auto inputs = select_pair();
  check(code->decode({0,1,11}, inputs, &decoded, 0) == 0 &&
        decoded.at(11).contents_equal(all.at(11)), "reused stale targets");

  // With the same targets, replacing G+ by G- reverses the parity mapping.
  decoded.clear();
  inputs = select_pair();
  inputs.erase(8);
  inputs[9] = all.at(9);
  check(code->decode({0,1}, inputs, &decoded, 0) == 0 &&
        decoded.at(0).contents_equal(all.at(0)) &&
        decoded.at(1).contents_equal(all.at(1)), "reused stale helpers");
}

static string reference_parity(const string& bytes, unsigned size, int k, int parity)
{
  string expected(size + (parity < k + 2 ? (k - 1) * 32 : 0), '\0');
  for (int data = 0; data < k; ++data) {
    if (parity >= k + 2 && data / (k / 2) != parity - k - 2) {
      continue;
    }
    const unsigned shift = parity == k ? data * 32 : (parity == k + 1 ? (k - 1 - data) * 32 : 0);
    for (unsigned offset = 0; offset < size; ++offset) {
      expected[shift + offset] ^= bytes[data * size + offset];
    }
  }
  return expected;
}

// Count available equations independently of their mapping and execution order.
// Each surviving L can supply at most one equation for its own missing data.
static bool enough_equations(const set<int>& erased)
{
  int global_needed = 0;
  for (int group = 0; group < 2; ++group) {
    int missing = 0;
    for (int id = 4 * group; id < 4 * (group + 1); ++id) {
      missing += erased.contains(id);
    }
    global_needed += max(0, missing - int(!erased.contains(10 + group)));
  }
  return global_needed <= int(!erased.contains(8)) + int(!erased.contains(9));
}

static void test_fasttt(const string& directory)
{
  auto code = load(directory, {});
  check(code->get_profile().at("mode") == "fasttt", "mode identity lost");
  check(code->get_data_chunk_count() == 8 && code->get_chunk_count() == 12 &&
        code->get_coding_chunk_count() == 4, "incorrect 8+2+2 layout");
  unsigned recovered = 0, rejected = 0;
  for (unsigned length : {0, 257, 8 * 17 * 32, 8 * 4096, 8 * 65536}) {
    const unsigned size = code->get_chunk_size(length);
    const unsigned expected_size = 32 * max(1u, (length + 255) / 256);
    check(size == expected_size, "incorrect FastTT data alignment");
    mt19937 rng(29 + length);
    string bytes(length, '\0');
    for (char& byte : bytes) {
      byte = static_cast<char>(rng() & 0xff);
    }
    bufferlist raw;
    raw.append(bytes);
    Chunks all;
    check(code->encode(all_ids(), raw, &all) == 0 && all.size() == 12,
          "FastTT encode did not produce twelve shards");
    bytes.resize(8 * size, '\0');
    vector<string> original;
    for (int id : all_ids()) {
      original.push_back(all.at(id).to_str());
    }
    for (int id = 0; id < 8; ++id) {
      check(original[id] == bytes.substr(id * size, size), "FastTT data layout changed");
    }
    // Compare all parity bytes, including both tails, using the raw input
    // as the reference rather than trusting the plugin's data chunks.
    for (int parity = 8; parity < 12; ++parity) {
      check(original[parity] == reference_parity(bytes, size, 8, parity),
            "FastTT parity or tail differs at shard " + to_string(parity));
    }
    test_single_repairs(code, all);
    repair(code, all, {}, true, {2}, {2});
    repair(code, all, {2}, true, {0,1,3,4,5,6,7,10}, all_ids(8));
    repair(code, all, {2,11}, true, {0,1,3,4,5,6,7,10});
    repair(code, all, {2,8}, true, {0,1,3,4,5,6,7,10});
    repair(code, all, {2,8,9}, true, {0,1,3,4,5,6,7,10});
    repair(code, all, {8,9,10,11}, true, all_ids(8));
    repair(code, all, {2,4,8,9}, true, {0,1,3,5,6,7,10,11});
    Chunks local_inputs{{0, all.at(0)}, {1, all.at(1)}, {3, all.at(3)}, {10, all.at(10)}};
    Chunks local_outputs;
    check(code->decode({2}, local_inputs, &local_outputs, 0) == 0 &&
          local_outputs.size() == 5 && local_outputs.at(2).contents_equal(all.at(2)),
          "invalid local output or unfilled slots retained");
    repair(code, all, {10}, true, {0,1,2,3});
    // Identical helpers. Only the second request must also reconstruct L1.
    const set<int> pair_helpers{2,3,4,5,6,7,8,10};
    repair(code, all, {0,1}, true, pair_helpers);
    repair(code, all, {0,1,11}, true, pair_helpers);
    test_changed_selection(code, all);
    repair(code, all, {0,10}, true, {1,2,3,4,5,6,7,8});
    repair(code, all, {0,1,8}, true, {2,3,4,5,6,7,9,10});
    repair(code, all, {0,1,2}, true, {3,4,5,6,7,8,9,10});
    repair(code, all, {0,1,2,4}, true, {3,5,6,7,8,9,10,11});
    repair(code, all, {0,1,4,5}, true, {2,3,6,7,8,9,10,11});
    // A 2+1 repair uses both locals and one G. The other G must not be read.
    repair(code, all, {0,1,4}, true, {2,3,5,6,7,8,10,11});
    repair(code, all, {0,6,7}, true, {1,2,3,4,5,8,10,11});
    // L1 -> D4 must feed the mapped G+ and the missing G- in the same window.
    repair(code, all, {0,1,4,9}, true, {2,3,5,6,7,8,10,11});
    // Reverse the direction. D0 must reach the G- equation before elimination.
    repair(code, all, {0,6,7,8}, true, {1,2,3,4,5,9,10,11});
    repair(code, all, {0,1,8,9}, false);
    Chunks parity_only;
    check(code->encode({8,9,10,11}, raw, &parity_only) == 0 &&
          parity_only.size() == 4, "inherited encode did not filter outputs");
    for (const auto& entry : parity_only) {
      check(entry.second.contents_equal(all.at(entry.first)), "parity-only bytes differ");
    }
    for (unsigned mask = 1; mask < (1u << 12); ++mask) {
      if (__builtin_popcount(mask) > 4) {
        continue;
      }
      set<int> erased;
      for (int id = 0; id < 12; ++id) {
        if (mask & (1u << id)) {
          erased.insert(id);
        }
      }
      try {
        const bool supported = enough_equations(erased);
        repair(code, all, erased, supported);
        if (supported) {
          ++recovered;
        } else {
          ++rejected;
        }
      } catch (const exception& error) {
        throw runtime_error("FastTT input length " + to_string(length) +
                            " erasure mask " + to_string(mask) + ": " + error.what());
      }
    }
    Chunks selected = all;
    selected.erase(0);
    selected.erase(1);
    selected.erase(9); // Force the G+ and L0 reconstruction path.
    bufferlist concatenated;
    check(code->decode_concat(selected, &concatenated) == 0 &&
          concatenated.to_str() == bytes, "FastTT decode_concat returned wrong padded data");

    Chunks decoded;
    check(code->decode({}, {}, &decoded, 0) == 0 && decoded.empty(), "empty want failed");

    for (int id : all_ids()) {
      check(all.at(id).to_str() == original[id], "FastTT decoder modified an input shard");
    }
  }
  check(recovered == 5 * 723 && rejected == 5 * 70, "unexpected recovery coverage");
  cout << "PASS tsx_lrc fasttt: 723 repairs and 70 rejections at each of 5 lengths, reference G+/G- and XOR, "
       << "changed targets/helpers, joint repair, decode_concat and immutable inputs" << endl;
}

static void test_fasttt_redis(const string& directory, const string& port)
{
  auto code = load(directory, {{"mode", "fasttt-redis"}, {"redis-port", port}});
  auto reference = load(directory, {{"mode", "fasttt"}});
  unique_ptr<redisContext, decltype(&redisFree)> redis(
    redisConnectWithTimeout("127.0.0.1", stoi(port), {1, 0}), redisFree);
  check(redis && !redis->err && redisSetTimeout(redis.get(), {1, 0}) == REDIS_OK,
        "could not connect to the Redis test instance");
  using Reply = unique_ptr<redisReply, decltype(&freeReplyObject)>;
  auto key_for = [](int id, const string& shard) {
    return "fasttt:lrc:raw-tail:v1:" + to_string(id) + ":" + shard.substr(0, 32);
  };
  auto store_value = [&](const string& key, const string& value) {
    Reply reply(static_cast<redisReply*>(redisCommand(redis.get(), "SET %b %b", key.data(), key.size(),
                                                     value.data(), value.size())), freeReplyObject);
    check(reply && reply->type == REDIS_REPLY_STATUS, "could not write Redis test fixture");
  };

  constexpr unsigned size = 64;
  mt19937 rng(91);
  string bytes(8 * size, '\0');
  for (char& byte : bytes) {
    byte = static_cast<char>(rng() & 0xff);
  }
  // Both global keys contain the same binary symbol, including a NUL.
  bytes.front() = '\0';
  bytes.replace(7 * size, 32, bytes.substr(0, 32));
  bufferlist raw;
  raw.append(bytes);
  Chunks packed, inline_shards;
  check(code->encode(all_ids(), raw, &packed) == 0 && packed.size() == 12,
        "Redis encode did not produce all shards");
  check(reference->encode(all_ids(), raw, &inline_shards) == 0, "inline reference encode failed");
  string saved;
  for (int id : all_ids()) {
    const auto shard = packed.at(id).to_str();
    const auto full = inline_shards.at(id).to_str();
    check(shard.size() == size, "Redis mode produced unequal shards");
    if (id == 8 || id == 9) {
      check(shard == full.substr(0, size), "global main bytes differ");
      const auto key = key_for(id, shard);
      Reply reply(static_cast<redisReply*>(redisCommand(redis.get(), "GET %b", key.data(), key.size())),
                  freeReplyObject);
      check(reply && reply->type == REDIS_REPLY_STRING, "global metadata not found in Redis");
      const string value(reply->str, reply->len);
      check(value == full.substr(size), "Redis tail differs from inline parity");
      if (id == 8) {
        saved = value;
      }
    } else {
      check(shard == full, "data or local parity changed in Redis mode");
    }
  }

  const set<int> helpers{2,3,4,5,6,7,8,10};
  repair(code, packed, {0,1}, true, helpers);
  test_changed_selection(code, packed);

  const auto key = key_for(8, packed.at(8).to_str());
  Reply removed(static_cast<redisReply*>(redisCommand(redis.get(), "DEL %b", key.data(), key.size())),
                freeReplyObject);
  check(removed && removed->type == REDIS_REPLY_INTEGER && removed->integer == 1,
        "could not remove Redis fixture");
  Chunks selected, decoded;
  for (int id : helpers) {
    selected[id] = packed.at(id);
  }
  check(code->decode({0,1}, selected, &decoded, 0) == -ENOENT && decoded.empty(),
        "missing tail did not fail joint repair");
  repair(code, packed, {2}, true, {0,1,3,10});
  repair(code, packed, {8}, true, {0,1,2,3,4,5,6,7});
  repair(code, packed, {0,1}, true, helpers);
  store_value(key, "short");
  check(code->decode({0,1}, selected, &decoded, 0) == -EIO && decoded.empty(),
        "short tail did not fail joint repair");
  store_value(key, saved);
  repair(code, packed, {0,1}, true, helpers);
  for (int id : {8,9}) {
    const auto rebuilt_key = key_for(id, packed.at(id).to_str());
    for (const auto& erased : {set<int>{0,1,id}, set<int>{2,id}, set<int>{2,4,8,9}}) {
      Reply deleted(static_cast<redisReply*>(redisCommand(redis.get(), "DEL %b",
                         rebuilt_key.data(), rebuilt_key.size())), freeReplyObject);
      check(deleted && deleted->type == REDIS_REPLY_INTEGER && deleted->integer == 1,
            "could not erase a tail before joint data and parity repair");
      repair(code, packed, erased, true);
      Reply rebuilt(static_cast<redisReply*>(redisCommand(redis.get(), "GET %b",
                         rebuilt_key.data(), rebuilt_key.size())), freeReplyObject);
      const auto expected = inline_shards.at(id).to_str().substr(size);
      check(rebuilt && rebuilt->type == REDIS_REPLY_STRING &&
            string_view(rebuilt->str, rebuilt->len) == expected,
            "joint data and parity repair did not restore the exact Redis tail");
    }
  }
  cout << "PASS tsx_lrc fasttt-redis: equal shard sizes, binary keys, exact Redis tails, "
       << "missing/short tails, local repair and metadata regeneration" << endl;
}

static void test_variable_layout(const string& directory, const string& mode, const string& port = {})
{
  for (int k = 4; k <= 16; k += 2) {
    ErasureCodeProfile profile{{"mode",mode}, {"k",to_string(k)}};
    if (!port.empty()) {
      profile["redis-port"] = port;
    }
    auto code = load(directory, profile);
    try {
      check(code->get_data_chunk_count() == unsigned(k) &&
            code->get_chunk_count() == unsigned(k + 4) &&
            code->get_profile().at("locality") == to_string(k / 2), "wrong layout");
      const unsigned size = 65 * 32;
      string bytes(k * size, '\0');
      mt19937 rng(k);
      for (char& byte : bytes) {
        byte = static_cast<char>(rng() & 0xff);
      }
      bufferlist raw;
      raw.append(bytes);
      Chunks encoded;
      check(code->get_chunk_size(raw.length()) == size, "incorrect shard length");
      check(code->encode(all_ids(k + 4), raw, &encoded) == 0 &&
            encoded.size() == unsigned(k + 4), "incorrect encoded map");
      for (int id = 0; id < k; ++id) {
        check(encoded.at(id).to_str() == bytes.substr(id * size, size), "incorrect data");
      }
      for (int id = k; id < k + 4; ++id) {
        const auto actual = encoded.at(id).to_str();
        const auto expected = reference_parity(bytes, size, k, id);
        const bool stores_tail = id < k + 2 && mode == "fasttt-redis";
        check(actual == (stores_tail ? expected.substr(0, size) : expected),
              "incorrect parity or physical length");
      }
      auto helpers = all_ids(k);
      helpers.erase(0);
      helpers.erase(1);
      helpers.insert(k);
      helpers.insert(k + 2);
      repair(code, encoded, {0,1}, true, helpers);
      repair(code, encoded, {k-2,k-1}, true);
      repair(code, encoded, {k/2,k-1,k}, true);
      repair(code, encoded, {0,1,k+2}, true);
      repair(code, encoded, {0,k/2,k-1,k+2}, true);
      repair(code, encoded, {0,k,k+2}, true);
      repair(code, encoded, {k-1}, true);
      repair(code, encoded, {k-1,k+1}, true);
      repair(code, encoded, {0,k/2,k,k+1}, true);
      repair(code, encoded, {1,k,k+3}, true);
      repair(code, encoded, {k-2,k-1,k}, true);
      repair(code, encoded, {k-2,k-1,k+1}, true);
      repair(code, encoded, {0,1,k-2,k-1}, true);
      // Move the L input through every slot on both sides of a joint repair.
      // 65 symbols exercises the fast interior, both edges and a one-symbol tail.
      for (int i = 0; i < k / 2; ++i) {
        repair(code, encoded, {0, 1, k/2+i, k+1}, true);
        repair(code, encoded, {i, k-2, k-1, k}, true);
      }
      // Rebuilding L itself must contribute all data to G, never the local XOR.
      repair(code, encoded, {0, 1, k+1, k+3}, true);
      repair(code, encoded, {k-2, k-1, k, k+2}, true);
      if (k >= 6) {
        repair(code, encoded, {k-3,k-2,k-1}, true);
      }
      repair(code, encoded, {k,k+1,k+2,k+3}, true, all_ids(k));

      // Short shards, shifted boundaries, and partial 16-symbol windows.
      for (int symbols : {1, 3, 4, 5, 15, 16, 17, 31, 32, 33, 129, k-1, k, k+3, k+4}) {
        string sample(k * symbols * 32, '\0');
        for (char& byte : sample) {
          byte = static_cast<char>(rng());
        }
        bufferlist input;
        input.append(sample);
        Chunks stripe;
        check(code->encode(all_ids(k+4), input, &stripe) == 0, "mixed repair setup");
        if (mode == "fasttt") {
          test_single_repairs(code, stripe);
        }
        // 0, 1, 4 and 5 full columns exercise both edges and the unrolled loop.
        repair(code, stripe, {k}, true, all_ids(k));
        repair(code, stripe, {k+1}, true, all_ids(k));
        const int half = k / 2;
        repair(code, stripe, {0, 1}, true);
        repair(code, stripe, {k-2, k-1}, true);
        if (k >= 6) {
          repair(code, stripe, {0, 1, 2}, true);
          repair(code, stripe, {k-3, k-2, k-1}, true);
        }
        repair(code, stripe, {half-1, k}, true);
        repair(code, stripe, {half, k+1}, true);
        repair(code, stripe, {0, k-1, k, k+1}, true);
        repair(code, stripe, {k, k+1, k+2}, true);
        repair(code, stripe, {0, 1, half, k+1}, true);
        repair(code, stripe, {0, k-2, k-1, k}, true);
        repair(code, stripe, {0, 1, k+3}, true);
        repair(code, stripe, {0, 1, k-2, k-1}, true);
      }
    } catch (const exception& error) {
      throw runtime_error(mode + " k=" + to_string(k) + ": " + error.what());
    }
  }
  cout << "PASS tsx_lrc " << mode << ": even k=4..16, half-stripe local groups, "
       << "independent parity reference and repair paths" << endl;
}

// Compare every subset with full encoding. Healthy parity is deliberately
// poisoned so an accidental rewrite cannot pass by reproducing the same bytes.
static void test_parity_subsets(const string& directory)
{
  for (int k = 4; k <= 16; k += 2) {
    mt19937 rng(k);
    constexpr int size = 3 * 512;
    string bytes(k * size, '\0');
    for (auto& byte : bytes) byte = static_cast<char>(rng());
    bufferlist raw;
    raw.append(bytes);
    for (int rows : {3, 4}) {
      const bool lrc = rows == 4;
      ErasureCodeProfile profile{{"k", to_string(k)}};
      ErasureCodeInterfaceRef code;
      ostringstream errors;
      const int rc = ErasureCodePluginRegistry::instance().factory(
        lrc ? "tsx_lrc" : "tsx", directory, profile, &code, &errors);
      check(rc == 0, errors.str());
      Chunks all;
      check(code->encode(all_ids(k + rows), raw, &all) == 0, "full encode failed");
      if (!lrc) {
        string p0(size, '\0');
        for (int i = 0; i < k * size; ++i) p0[i % size] ^= bytes[i];
        check(all.at(k).to_str() == reference_parity(bytes, size, k, k) &&
              all.at(k + 1).to_str() == p0 &&
              all.at(k + 2).to_str() == reference_parity(bytes, size, k, k + 1),
              "ordinary FastTT reference mismatch");
      }
      for (int mask = 1; mask < (1 << rows); ++mask) {
        set<int> erased;
        Chunks work, inputs;
        for (int i = 0; i < k; ++i) work[i] = inputs[i] = all.at(i);
        vector<char*> slots;
        for (int row = 0; row < rows; ++row) {
          const int id = k + row;
          auto& slot = work[id];
          slot.push_back(ceph::buffer::create_aligned(all.at(id).length(), 32));
          slots.push_back(slot.c_str());
          memset(slot.c_str(), 0xa5, slot.length());
          if (mask & (1 << row)) erased.insert(id);
          else inputs[id] = slot;
        }
        check(code->decode_chunks(erased, inputs, &work) == 0, "selective encode failed");
        for (int row = 0; row < rows; ++row) {
          const int id = k + row;
          auto& slot = work.at(id);
          check(slot.c_str() == slots[row], "parity slot replaced");
          if (erased.contains(id)) {
            check(slot.contents_equal(all.at(id)), "wrong parity or tail");
          } else {
            check(slot.to_str() == string(all.at(id).length(), char(0xa5)), "healthy parity modified");
          }
        }
        repair(code, all, erased, true);
      }
    }
  }
  cout << "PASS tsx + tsx_lrc: 154 parity subsets, selected inputs and preallocated slots" << endl;
}

int main(int argc, char** argv)
{
  vector<const char*> args(argv + 1, argv + argc);
  const bool check_daemon = !args.empty() && string_view(args.front()) == "--check-daemon-profile";
  constexpr string_view redis_arg = "--check-redis=";
  const bool check_redis = !args.empty() && string_view(args.front()).starts_with(redis_arg);
  const string port = check_redis ? string(args.front() + redis_arg.size()) : string();
  if (check_daemon || check_redis) {
    args.erase(args.begin());
  }
  auto cct = global_init(nullptr, args, CEPH_ENTITY_TYPE_CLIENT,
                         check_daemon ? CODE_ENVIRONMENT_DAEMON : CODE_ENVIRONMENT_UTILITY,
                         CINIT_FLAG_NO_DEFAULT_CONFIG_FILE | CINIT_FLAG_NO_DAEMON_ACTIONS);
  common_init_finish(g_ceph_context);
  g_ceph_context->_conf.apply_changes(nullptr);
  try {
    const string directory = g_conf().get_val<string>("erasure_code_dir");
    if (check_daemon) {
      load(directory, {}, -EOPNOTSUPP);
      load(directory, {{"mode", "fasttt"}}, -EOPNOTSUPP);
      load(directory, {{"mode", "fasttt-redis"}}, -EOPNOTSUPP);
      cout << "PASS tsx_lrc daemon profile: both FastTT modes rejected" << endl;
      return 0;
    }
    if (check_redis) {
      test_fasttt_redis(directory, port);
      test_variable_layout(directory, "fasttt-redis", port);
      return 0;
    }
    load(directory, {{"mode","unknown"}}, -EINVAL);
    load(directory, {{"mode","scaffold"}}, -EINVAL);
    load(directory, {{"mode","fasttt-redis"}, {"redis-port","65536"}}, -EINVAL);
    for (const auto& bad : vector<pair<string,string>>{
           {"k","2"}, {"k","7"}, {"k","18"}, {"m","4"}, {"locality","3"},
           {"l","4"}, {"mapping","DD_"}, {"layers","[]"}}) {
      load(directory, {{"mode","fasttt"}, bad}, -EINVAL);
    }
    test_parity_subsets(directory);
    test_fasttt(directory);
    test_variable_layout(directory, "fasttt");
    return 0;
  } catch (const exception& error) {
    cerr << "FAIL tsx_lrc: " << error.what() << endl;
    return 1;
  }
}
