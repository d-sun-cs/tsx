// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab
// TSX experiment variant of the Ceph v18.2.7 erasure-code benchmark.
/*
 * Ceph distributed storage system
 *
 * Copyright (C) 2013,2014 Cloudwatt <libre.licensing@cloudwatt.com>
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

#include <algorithm>
#include <random>
#include <sstream>

#include <boost/scoped_ptr.hpp>
#include <boost/lexical_cast.hpp>
#include <boost/program_options/option.hpp>
#include <boost/program_options/options_description.hpp>
#include <boost/program_options/variables_map.hpp>
#include <boost/program_options/cmdline.hpp>
#include <boost/program_options/parsers.hpp>
#include <boost/algorithm/string.hpp>

#include "global/global_context.h"
#include "global/global_init.h"
#include "common/ceph_argparse.h"
#include "common/ceph_context.h"
#include "common/config.h"
#include "common/Clock.h"
#include "include/utime.h"
#include "erasure-code/ErasureCodePlugin.h"
#include "erasure-code/ErasureCode.h"
#include "ceph_erasure_code_benchmark.h"

using std::endl;
using std::cerr;
using std::cout;
using std::map;
using std::set;
using std::string;
using std::stringstream;
using std::vector;

namespace po = boost::program_options;

int ErasureCodeBench::setup(int argc, char** argv) {

  po::options_description desc("Allowed options");
  desc.add_options()
    ("help,h", "produce help message")
    ("verbose,v", "explain what happens")
    ("size,s", po::value<int>()->default_value(1024 * 1024),
     "size of the buffer to be encoded")
    ("iterations,i", po::value<int>()->default_value(1),
     "number of encode/decode runs")
    ("plugin,p", po::value<string>()->default_value("jerasure"),
     "erasure code plugin name")
    ("native-isa", po::bool_switch(),
     "use the original Ceph ISA plugin instead of the benchmark's 256-bit ISA-L kernels")
    ("workload,w", po::value<string>()->default_value("encode"),
     "run either encode or decode")
    ("input-pattern", po::value<string>()->default_value("constant"),
     "input bytes: constant X (default) or deterministic random")
    ("input-seed", po::value<std::uint32_t>()->default_value(1),
     "seed for deterministic random input bytes")
    ("use-minimum", po::bool_switch()->default_value(false),
     "select inputs with minimum_to_decode before each decode (whole shards)")
    ("decode-only-erased", po::bool_switch()->default_value(false),
     "request only erased shards; exhaustive mode already does this")
    ("public", po::bool_switch(),
     "time public encode/decode, including Ceph allocation and output growth")
    ("preallocate", po::bool_switch(),
     "require reusable outputs (default for inline TSX, TSX-LRC, ISA and Jerasure encode or fixed --erased)")
    ("verify", po::bool_switch()->default_value(false),
     "check recovered bytes during public decode, or output bytes and reuse after preallocated timing")
    ("erasures,e", po::value<int>()->default_value(1),
     "number of erasures when decoding")
    ("erased", po::value<vector<int> >(),
     "erased chunk (repeat if more than one chunk is erased)")
    ("erasures-generation,E", po::value<string>()->default_value("random"),
     "If set to 'random', pick the number of chunks to recover (as specified by "
     " --erasures) at random. If set to 'exhaustive' try all combinations of erasures "
     " (i.e. k=4,m=3 with one erasure will try to recover from the erasure of "
     " the first chunk, then the second etc.)")
    ("parameter,P", po::value<vector<string> >(),
     "add a parameter to the erasure code profile")
    ;

  po::variables_map vm;
  po::parsed_options parsed =
    po::command_line_parser(argc, argv).options(desc).allow_unregistered().run();
  po::store(
    parsed,
    vm);
  po::notify(vm);

  vector<const char *> ceph_options;
  vector<string> ceph_option_strings = po::collect_unrecognized(
    parsed.options, po::include_positional);
  ceph_options.reserve(ceph_option_strings.size());
  for (vector<string>::iterator i = ceph_option_strings.begin();
       i != ceph_option_strings.end();
       ++i) {
    ceph_options.push_back(i->c_str());
  }

  cct = global_init(
    NULL, ceph_options, CEPH_ENTITY_TYPE_CLIENT,
    CODE_ENVIRONMENT_UTILITY,
    CINIT_FLAG_NO_DEFAULT_CONFIG_FILE);
  common_init_finish(g_ceph_context);
  g_ceph_context->_conf.apply_changes(nullptr);

  if (vm.count("help")) {
    cout << desc << std::endl;
    return 1;
  }

  if (vm.count("parameter")) {
    const vector<string> &p = vm["parameter"].as< vector<string> >();
    for (vector<string>::const_iterator i = p.begin();
	 i != p.end();
	 ++i) {
      std::vector<std::string> strs;
      boost::split(strs, *i, boost::is_any_of("="));
      if (strs.size() != 2) {
	cerr << "--parameter " << *i << " ignored because it does not contain exactly one =" << endl;
      } else {
	profile[strs[0]] = strs[1];
      }
    }
  }

  in_size = vm["size"].as<int>();
  max_iterations = vm["iterations"].as<int>();
  plugin = vm["plugin"].as<string>();
  workload = vm["workload"].as<string>();
  input_pattern = vm["input-pattern"].as<string>();
  input_seed = vm["input-seed"].as<std::uint32_t>();
  use_minimum = vm["use-minimum"].as<bool>();
  decode_only_erased = vm["decode-only-erased"].as<bool>();
  verify = vm["verify"].as<bool>();
  if (input_pattern != "constant" && input_pattern != "random") {
    cerr << "input-pattern must be constant or random" << endl;
    return -EINVAL;
  }
  erasures = vm["erasures"].as<int>();
  if (vm.count("erasures-generation") > 0 &&
      vm["erasures-generation"].as<string>() == "exhaustive")
    exhaustive_erasures = true;
  else
    exhaustive_erasures = false;
  if (vm.count("erased") > 0)
    erased = vm["erased"].as<vector<int> >();
  if (in_size <= 0 || max_iterations <= 0 || erasures < 0 ||
      (workload != "encode" && workload != "decode") ||
      (exhaustive_erasures && !erased.empty())) {
    cerr << "require positive size/iterations, nonnegative erasures, "
         << "encode/decode workload and no --erased with exhaustive mode" << endl;
    return -EINVAL;
  }

  try {
    k = stoi(profile["k"]);
    m = stoi(profile["m"]);
  } catch (const std::logic_error& e) {
    cout << "Invalid k and/or m: k=" << profile["k"] << ", m=" << profile["m"]
         << " (" << e.what() << ")" << endl;
    return -EINVAL;
  }
  if (k <= 0) {
    cout << "parameter k is " << k << ". But k needs to be > 0." << endl;
    return -EINVAL;
  } else if ( m < 0 ) {
    cout << "parameter m is " << m << ". But m needs to be >= 0." << endl;
    return -EINVAL;
  }

  // Only fixed inputs and outputs can be reused throughout a timed run.
  const bool fasttt = plugin == "tsx" || plugin == "tsx_lrc";
  const bool redis = fasttt && profile.count("mode") && profile.at("mode") == "fasttt-redis";
  const bool fixed = workload == "encode" || !erased.empty();
  const bool require_preallocated = vm["preallocate"].as<bool>();
  preallocate = !vm["public"].as<bool>() && !redis && fixed &&
                !use_minimum && !exhaustive_erasures &&
                (fasttt || plugin == "isa" || plugin == "jerasure" || require_preallocated);
  if (require_preallocated && !preallocate) {
    cerr << "--preallocate requires encode or fixed --erased, without --public, Redis, selection or exhaustive mode" << endl;
    return -EINVAL;
  }
  verbose = vm.count("verbose") > 0 ? true : false;
  if (verbose)
    cout << "timing=" << (preallocate ? "preallocated" : "public") << endl;

  // Preload under the name "isa" so LRC subcodes use the same kernels as -p isa.
  if (plugin == "isa" || plugin == "lrc" ||
      (plugin == "tsx_lrc" && profile.count("mode") && profile.at("mode") == "scaffold")) {
    if (vm["native-isa"].as<bool>()) {
      if (verbose)
        cout << "isa_policy=ceph-native" << endl;
    } else {
#ifdef TSX_ISA_AVX2_DIR
      stringstream messages;
      int r = ErasureCodePluginRegistry::instance().preload("isa", TSX_ISA_AVX2_DIR, &messages);
      if (r) {
        cerr << messages.str() << endl;
        return r;
      }
      if (verbose)
        cout << "isa_policy=256 matrix=ec_encode_data_avx2 xor=xor_gen_avx" << endl;
#else
      cerr << "Build with WITH_EC_ISA_PLUGIN=ON for 256-bit ISA comparisons" << endl;
      return -EINVAL;
#endif
    }
  }

  return 0;
}

int ErasureCodeBench::run() {
  ErasureCodePluginRegistry &instance = ErasureCodePluginRegistry::instance();
  instance.disable_dlclose = true;

  if (workload == "encode")
    return encode();
  else
    return decode();
}

static void prepare_input(bufferlist& in, int size, const string& pattern,
                          std::uint32_t seed)
{
  string data(size, 'X');
  if (pattern == "random") {
    // Input preparation is outside the timed loop. Taking the low byte of
    // mt19937 output avoids implementation-dependent distribution mappings.
    std::mt19937 rng(seed);
    for (char& byte : data) {
      byte = static_cast<char>(rng() & 0xff);
    }
  }
  in.append(data);
  in.rebuild_aligned(ErasureCode::SIMD_ALIGN);
}

// Use the actual encoded lengths, including any Shift-XOR tails. Only the
// output buffers are new. No reference parity or lost data is passed as input.
int ErasureCodeBench::run_preallocated(ErasureCodeInterfaceRef code,
                                      const map<int, bufferlist>& encoded)
{
  const bool encoding = workload == "encode";
  set<int> targets, want;
  if (!encoding)
    targets.insert(erased.begin(), erased.end());
  map<int, bufferlist> inputs, work;
  map<int, const char*> output_addresses;
  for (const auto& [id, shard] : encoded) {
    if (encoding)
      want.insert(id);
    if (encoding && id >= static_cast<int>(code->get_data_chunk_count()))
      targets.insert(id);
    if (targets.count(id)) {
      work[id].push_back(ceph::buffer::create_aligned(shard.length(), ErasureCode::SIMD_ALIGN));
      if (verify)
        output_addresses[id] = work.at(id).c_str();
      if (verbose)
        cout << "preallocated id=" << id << " bytes=" << shard.length() << endl;
    } else {
      work[id] = shard;
      inputs[id] = shard;
    }
  }

  // Prime the same buffers used for timing. Verification remains outside the timer.
  auto run_once = [&]() {
    return encoding ? code->encode_chunks(want, &work)
                    : code->decode_chunks(targets, inputs, &work);
  };
  int r = run_once();
  if (r)
    return r;
  const auto start = ceph_clock_now();
  for (int i = 0; i < max_iterations; ++i) {
    r = run_once();
    if (r)
      return r;
  }
  const auto elapsed = ceph_clock_now() - start;
  if (verify) {
    for (int id : targets) {
      if (!work.count(id) || !work.at(id).contents_equal(encoded.at(id))) {
        cerr << "preallocated output mismatch for shard " << id << endl;
        return -EIO;
      }
      if (work.at(id).c_str() != output_addresses.at(id)) {
        cerr << "preallocated output replaced for shard " << id << endl;
        return -EIO;
      }
    }
  }
  cout << elapsed << "\t" << (max_iterations * (in_size / 1024)) << endl;
  return 0;
}

int ErasureCodeBench::encode()
{
  ErasureCodePluginRegistry &instance = ErasureCodePluginRegistry::instance();
  ErasureCodeInterfaceRef erasure_code;
  stringstream messages;
  int code = instance.factory(plugin,
			      g_conf().get_val<std::string>("erasure_code_dir"),
			      profile, &erasure_code, &messages);
  if (code) {
    cerr << messages.str() << endl;
    return code;
  }

  bufferlist in;
  prepare_input(in, in_size, input_pattern, input_seed);
  set<int> want_to_encode;
  for (unsigned int i = 0; i < erasure_code->get_chunk_count(); i++) {
    want_to_encode.insert(i);
  }
  if (verbose) {
    cout << "layout data_chunks=" << erasure_code->get_data_chunk_count()
         << " coding_chunks=" << erasure_code->get_coding_chunk_count()
         << " total_chunks=" << erasure_code->get_chunk_count() << endl;
  }
  if (preallocate) {
    map<int, bufferlist> reference;
    code = erasure_code->encode(want_to_encode, in, &reference);
    if (code)
      return code;
    return run_preallocated(erasure_code, reference);
  }
  utime_t begin_time = ceph_clock_now();
  for (int i = 0; i < max_iterations; i++) {
    std::map<int,bufferlist> encoded;
    code = erasure_code->encode(want_to_encode, in, &encoded);
    if (code)
      return code;
  }
  utime_t end_time = ceph_clock_now();
  cout << (end_time - begin_time) << "\t" << (max_iterations * (in_size / 1024)) << endl;
  return 0;
}

static void display_chunks(const map<int,bufferlist> &chunks,
			   unsigned int chunk_count) {
  cout << "chunks ";
  for (unsigned int chunk = 0; chunk < chunk_count; chunk++) {
    if (chunks.count(chunk) == 0) {
      cout << "(" << chunk << ")";
    } else {
      cout << " " << chunk << " ";
    }
    cout << " ";
  }
  cout << "(X) is an erased chunk" << endl;
}

int ErasureCodeBench::decode_once(const map<int,bufferlist>& all_chunks,
                                  const map<int,bufferlist>& chunks,
                                  const set<int>& want,
                                  ErasureCodeInterfaceRef erasure_code,
                                  bool check)
{
  set<int> erased_targets;
  if (decode_only_erased) {
    for (const auto& chunk : all_chunks) {
      if (!chunks.count(chunk.first)) {
        erased_targets.insert(chunk.first);
      }
    }
  }
  const auto& targets = decode_only_erased ? erased_targets : want;
  map<int,bufferlist> selected;
  const auto* inputs = &chunks;
  if (use_minimum) {
    set<int> available;
    for (const auto& chunk : chunks) {
      available.insert(chunk.first);
    }
    map<int, vector<std::pair<int, int>>> minimum;
    int r = erasure_code->minimum_to_decode(targets, available, &minimum);
    if (r) {
      cerr << "minimum_to_decode failed: " << r << endl;
      return r;
    }
    for (const auto& entry : minimum) {
      auto chunk = chunks.find(entry.first);
      if (chunk == chunks.end()) {
        cerr << "minimum_to_decode selected an unavailable shard" << endl;
        return -EINVAL;
      }
      // This benchmark supplies whole shards, even if fewer subchunks suffice.
      selected.emplace(chunk->first, chunk->second);
    }
    inputs = &selected;
  }
  if (verbose) {
    cout << "decode want=";
    for (int id : targets) {
      cout << id << ',';
    }
    cout << " helpers=";
    uint64_t bytes = 0;
    for (const auto& chunk : *inputs) {
      cout << chunk.first << ',';
      bytes += chunk.second.length();
    }
    cout << " helper_count=" << inputs->size() << " helper_bytes=" << bytes << endl;
  }
  map<int,bufferlist> decoded;
  int r = erasure_code->decode(targets, *inputs, &decoded, 0);
  if (r) {
    cerr << "decode failed: " << r << endl;
    return r;
  }
  if (check) {
    for (int id : targets) {
      auto expected_chunk = all_chunks.find(id);
      auto actual_chunk = decoded.find(id);
      if (expected_chunk == all_chunks.end() || actual_chunk == decoded.end() ||
          expected_chunk->second.length() != actual_chunk->second.length()) {
        cerr << "chunk " << id << " missing or decoded with incorrect length" << endl;
        return -EIO;
      }
      if (!expected_chunk->second.contents_equal(actual_chunk->second)) {
        const string expected = expected_chunk->second.to_str();
        const string actual = actual_chunk->second.to_str();
        auto mismatch = std::mismatch(expected.begin(), expected.end(), actual.begin());
        cerr << "chunk " << id
             << " content and recovered content are different at byte "
             << (mismatch.first - expected.begin()) << endl;
        return -EIO;
      }
    }
  }
  return 0;
}

int ErasureCodeBench::decode_erasures(const map<int,bufferlist> &all_chunks,
				      const map<int,bufferlist> &chunks,
				      unsigned i,
				      unsigned want_erasures,
				      ErasureCodeInterfaceRef erasure_code)
{
  int code = 0;

  if (want_erasures == 0) {
    if (verbose)
      display_chunks(chunks, erasure_code->get_chunk_count());
    set<int> want_to_read;
    for (unsigned int chunk = 0; chunk < erasure_code->get_chunk_count(); chunk++)
      if (chunks.count(chunk) == 0)
	want_to_read.insert(chunk);

    return decode_once(all_chunks, chunks, want_to_read, erasure_code, true);
  }

  for (; i < erasure_code->get_chunk_count(); i++) {
    map<int,bufferlist> one_less = chunks;
    one_less.erase(i);
    code = decode_erasures(all_chunks, one_less, i + 1, want_erasures - 1, erasure_code);
    if (code)
      return code;
  }

  return 0;
}

int ErasureCodeBench::decode()
{
  ErasureCodePluginRegistry &instance = ErasureCodePluginRegistry::instance();
  ErasureCodeInterfaceRef erasure_code;
  stringstream messages;
  int code = instance.factory(plugin,
			      g_conf().get_val<std::string>("erasure_code_dir"),
			      profile, &erasure_code, &messages);
  if (code) {
    cerr << messages.str() << endl;
    return code;
  }

  const unsigned int chunk_count = erasure_code->get_chunk_count();
  if (static_cast<unsigned int>(erasures) > chunk_count) {
    cerr << "erasures exceeds the plugin's chunk count" << endl;
    return -EINVAL;
  }
  for (int id : erased) {
    if (id < 0 || static_cast<unsigned int>(id) >= chunk_count) {
      cerr << "invalid erased shard: " << id << endl;
      return -EINVAL;
    }
  }
  if (verbose) {
    cout << "layout data_chunks=" << erasure_code->get_data_chunk_count()
         << " coding_chunks=" << erasure_code->get_coding_chunk_count()
         << " total_chunks=" << chunk_count << endl;
  }
  bufferlist in;
  prepare_input(in, in_size, input_pattern, input_seed);

  set<int> want_to_encode;
  for (unsigned int i = 0; i < chunk_count; i++) {
    want_to_encode.insert(i);
  }

  map<int,bufferlist> encoded;
  code = erasure_code->encode(want_to_encode, in, &encoded);
  if (code)
    return code;
  if (encoded.size() != chunk_count) {
    cerr << "encode did not return every requested shard" << endl;
    return -EIO;
  }

  if (preallocate)
    return run_preallocated(erasure_code, encoded);

  set<int> want_to_read = want_to_encode;

  map<int,bufferlist> available = encoded;
  if (erased.size() > 0) {
    for (vector<int>::const_iterator i = erased.begin();
	 i != erased.end();
	 ++i)
      available.erase(*i);
    display_chunks(available, chunk_count);
  }

  utime_t begin_time = ceph_clock_now();
  for (int i = 0; i < max_iterations; i++) {
    if (exhaustive_erasures) {
      code = decode_erasures(encoded, encoded, 0, erasures, erasure_code);
      if (code)
	return code;
    } else if (erased.size() > 0) {
      code = decode_once(encoded, available, want_to_read, erasure_code, verify);
      if (code)
	return code;
    } else {
      map<int,bufferlist> chunks = encoded;
      for (int j = 0; j < erasures; j++) {
	int erasure;
	do {
	  erasure = rand() % chunk_count;
	} while(chunks.count(erasure) == 0);
	chunks.erase(erasure);
      }
      code = decode_once(encoded, chunks, want_to_read, erasure_code, verify);
      if (code)
	return code;
    }
  }
  utime_t end_time = ceph_clock_now();
  cout << (end_time - begin_time) << "\t" << (max_iterations * (in_size / 1024)) << endl;
  return 0;
}

int main(int argc, char** argv) {
  ErasureCodeBench ecbench;
  try {
    int err = ecbench.setup(argc, argv);
    if (err)
      return err;
    return ecbench.run();
  } catch(po::error &e) {
    cerr << e.what() << endl;
    return 1;
  }
}
