// SPDX-License-Identifier: LGPL-2.1-or-later
// Whole-shard coverage and paired data repairs through installed Ceph plugins.
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <vector>
#include "common/ceph_context.h"
#include "common/config.h"
#include "erasure-code/ErasureCodePlugin.h"
#include "global/global_context.h"
#include "global/global_init.h"

using namespace std;
using namespace ceph;
using Chunks = map<int, bufferlist>;
constexpr unsigned B = 2 << 20;
constexpr unsigned local_parities = (1u << 10) | (1u << 11);

static set<int> ids(unsigned mask)
{
  set<int> out;
  for (; mask; mask &= mask - 1) out.insert(countr_zero(mask));
  return out;
}

struct Peer {
  string name;
  ErasureCodeInterfaceRef ec;
  unsigned full;
  Chunks encoded, slots;
  set<unsigned> supported;

  Peer(string label, string plugin, ErasureCodeProfile profile,
       const string& directory, const bufferlist& raw) : name(label)
  {
    ostringstream error;
    int rc = ErasureCodePluginRegistry::instance().factory(
        plugin, directory, profile, &ec, &error);
    if (rc) throw runtime_error(name + ": " + error.str());
    full = (1u << ec->get_chunk_count()) - 1;
    if (ec->encode(ids(full), raw, &encoded)) throw runtime_error(name + " encode");
    for (const auto& [id, buf] : encoded) {
      slots[id].push_back(ceph::buffer::create_aligned(buf.length(), 64));
    }
  }

  void check(const set<int>& want, const Chunks& work) const
  {
    for (int id : want) {
      if (!work.at(id).contents_equal(encoded.at(id)))
        throw runtime_error(name + " incorrect shard " + to_string(id));
    }
  }

  // Only verified requested outputs may feed a subsequent public request.
  bool repair(unsigned target, Chunks& healthy)
  {
    if (!target) return true;
    auto want = ids(target);
    set<int> available;
    for (const auto& [id, buf] : healthy) available.insert(id);
    map<int, vector<pair<int,int>>> needed;
    if (ec->minimum_to_decode(want, available, &needed) < 0) return false;
    Chunks input, decoded;
    for (const auto& [id, ranges] : needed) input[id] = healthy.at(id);
    if (ec->decode(want, input, &decoded, 0)) throw runtime_error(name + " decode");
    check(want, decoded);
    for (int id : want) healthy[id] = decoded.at(id);
    return true;
  }

  void coverage(bool layered)
  {
    for (unsigned e = 1; e <= full; ++e) {
      if (popcount(e) > 4) continue;
      Chunks healthy;
      for (int id : ids(full ^ e)) healthy[id] = encoded.at(id);
      int calls = repair(e, healthy) ? 1 : 0;
      // lrc visits each local layer before RS. After RS recovers D/G,
      // a second request can recreate local parity that was skipped.
      if (!calls && layered && (e & local_parities) &&
          repair(e & ~local_parities, healthy) && repair(e & local_parities, healthy))
        calls = 2;
      if (calls) supported.insert(e);
      cout << "check," << name << ',' << e << ',' << calls << ",,\n";
    }
    cout.flush();
  }

  // Time only encode or pure data loss. These cases never need a second
  // request. All plugins get all survivors and preallocated output buffers.
  void measure(unsigned mask, int round, int iterations)
  {
    const bool encode = mask == 0;
    auto targets = ids(encode ? full & ~255u : mask);
    auto want = encode ? ids(full) : targets;
    Chunks input, work;
    for (const auto& [id, buf] : encoded) {
      if (targets.count(id)) {
        work[id] = slots.at(id);
        memset(work[id].c_str(), 0x5a, work[id].length());
      } else {
        work[id] = input[id] = buf;
      }
    }
    auto run = [&]() {
      return encode ? ec->encode_chunks(want, &work) : ec->decode_chunks(want, input, &work);
    };
    if (run() || run()) throw runtime_error(name + " warmup");
    int rc = 0;
    auto start = chrono::steady_clock::now();
    for (int j = 0; j < iterations; ++j) rc |= run();
    double us = chrono::duration<double, micro>(chrono::steady_clock::now()-start).count();
    if (rc) throw runtime_error(name + " timing");
    check(targets, work);
    for (int id : targets)
      if (work.at(id).c_str() != slots.at(id).c_str())
        throw runtime_error(name + " output replaced");
    cout << (encode ? "encode," : "decode,") << name << ',' << mask
         << ",1," << round << ',' << us / iterations << '\n';
  }
};

int main(int argc, char** argv)
{
  if (argc > 3 || (argc > 1 && string(argv[1]) == "--help")) {
    cerr << "Usage: " << argv[0] << " [rounds=5, 0 for coverage only] [iterations=24]\n";
    return 0;
  }
  int rounds = argc > 1 ? stoi(argv[1]) : 5;
  int iterations = argc > 2 ? stoi(argv[2]) : 24;
  if (rounds < 0 || iterations < 1) return 2;
  vector<const char*> args;
  auto cct = global_init(nullptr, args, CEPH_ENTITY_TYPE_CLIENT, CODE_ENVIRONMENT_UTILITY,
                         CINIT_FLAG_NO_DEFAULT_CONFIG_FILE | CINIT_FLAG_NO_DAEMON_ACTIONS);
  common_init_finish(g_ceph_context);
  g_ceph_context->_conf.apply_changes(nullptr);
  ErasureCodePluginRegistry::instance().disable_dlclose = true;
  const char* dir = getenv("PLUGIN_DIR");
  string directory = dir ? dir : g_conf().get_val<string>("erasure_code_dir");
  mt19937 rng(1231);
  string data(8*B, 0);
  for (auto& c : data) c = char(rng() & 255);
  bufferlist raw;
  raw.append(data);
  raw.rebuild_aligned(64);
  cout << "kind,codec,mask,calls,round,us\n";
  vector<Peer> peers;
  peers.reserve(9);
  auto add = [&](string label, string plugin, ErasureCodeProfile p) {
    peers.emplace_back(label, plugin, p, directory, raw);
    peers.back().coverage(plugin == "lrc");
  };
  add("fasttt", "tsx_lrc", {{"k","8"},{"m","2"},{"locality","4"}});
  for (string type : {"reed_sol_van", "cauchy"}) {
    string suffix = type == "cauchy" ? "-C" : "-V";
    for (string m : {"3","4"})
      add("rs" + m + suffix, "isa", {{"k","8"},{"m",m},{"technique",type}});
    // Same IDs in both profiles: D0..D7, G0, G1, L0, L1.
    auto row = [&](string layout) {
      return "[\"" + layout + "\",{\"plugin\":\"isa\",\"technique\":\"" + type + "\"}]";
    };
    for (bool local_data : {false, true}) {
      string layers = "[" + row("DDDDDDDDcc__") + "," +
          row(local_data ? "DDDD______c_" : "DDDD____D_c_") + "," +
          row(local_data ? "____DDDD___c" : "____DDDD_D_c") + "]";
      add((local_data ? "data" : "regular") + suffix, "lrc",
          {{"mapping","DDDDDDDD____"},{"layers",layers}});
    }
  }
  // Compare identical data IDs; never equate an RS parity ID with an L.
  vector<unsigned> cases{0};
  for (auto e : peers.front().supported) if (e < 256) cases.push_back(e);
  for (int round = 1; round <= rounds; ++round) {
    shuffle(cases.begin(), cases.end(), rng);
    for (auto e : cases) {
      vector<Peer*> candidates;
      for (auto& p : peers)
        if (!e || p.supported.count(e)) candidates.push_back(&p);
      shuffle(candidates.begin(), candidates.end(), rng);
      for (auto* p : candidates) p->measure(e, round, iterations);
    }
    cout.flush();
  }
}
