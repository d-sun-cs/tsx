// SPDX-License-Identifier: LGPL-2.1-or-later
#ifndef CEPH_ERASURE_CODE_TSX_LRC_H
#define CEPH_ERASURE_CODE_TSX_LRC_H

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>
#include <memory>
#include <immintrin.h>
#include <vector>
#include <hiredis/hiredis.h>
#include "erasure-code/ErasureCode.h"

namespace fasttt_lrc {
constexpr unsigned shift_bytes = 32;
static_assert(shift_bytes == sizeof(__m256i));
constexpr int window_symbols = 16;
constexpr std::size_t window_bytes = window_symbols * shift_bytes;

inline __m256i load_symbol(const char* data)
{
  return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data));
}

inline void store_symbol(char* data, __m256i value)
{
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(data), value);
}

inline void xor_symbol(char* output, __m256i value)
{
  store_symbol(output, _mm256_xor_si256(load_symbol(output), value));
}
} // namespace fasttt_lrc

class ErasureCodeTsxLrc final : public ceph::ErasureCode {
public:
  int init(ceph::ErasureCodeProfile& profile, std::ostream* ss) override;
  unsigned int get_chunk_count() const override { return layout.k + 4; }
  unsigned int get_data_chunk_count() const override { return layout.k; }
  unsigned int get_chunk_size(unsigned int object_size) const override;

  int _minimum_to_decode(const std::set<int>& want,
                         const std::set<int>& available,
                         std::set<int>* minimum) override;
  int encode_chunks(const std::set<int>& want,
                    std::map<int, ceph::bufferlist>* encoded) override;
  int decode_chunks(const std::set<int>& want,
                    const std::map<int, ceph::bufferlist>& chunks,
                    std::map<int, ceph::bufferlist>* decoded) override;

private:
  // One window of substitution must cover the largest shift (k - 1).
  static constexpr int max_data_chunks = fasttt_lrc::window_symbols;
  using Chunks = std::map<int, ceph::bufferlist>;
  using ShardIds = std::bitset<max_data_chunks + 4>;
  using RedisReply = std::unique_ptr<redisReply, decltype(&freeReplyObject)>;

  // Fixed by init(). Each local group is one contiguous range of data IDs.
  struct Layout {
    int k = 8;
    unsigned tail_bytes = 0;
    std::set<int> globals;

    void init(int data_chunks);
    int group_size() const { return k / 2; }
    int group_begin(int group) const { return group * group_size(); }
    int group_of(int data) const { return data < group_size() ? 0 : 1; }
    int local_id(int group) const { return k + 2 + group; }
    bool is_global(int id) const { return id == k || id == k + 1; }
    unsigned shard_size(int id, unsigned size) const
    {
      return size + (is_global(id) ? tail_bytes : 0);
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
  } layout;

  // The four rows use physical parity order. Their shard IDs are k + row.
  enum Row { GPlus, GMinus, L0, L1 };

  struct Recovery {
    ShardIds want;
    ShardIds helpers;
    // -1: idle. A data ID: solve it. The parity's own ID: rebuild it.
    std::array<int, 4> target{-1, -1, -1, -1};
    std::array<bool, 2> vertical{};  // L0/L1 can finish their own group directly.
  } recovery;

  struct RedisTails {
    const Layout& layout;
    int port = 0;
    std::unique_ptr<redisContext, decltype(&redisFree)> connection{nullptr, redisFree};

    bool enabled() const { return port != 0; }
    RedisReply command(const std::vector<std::string>& args);
    int load(int id, const char* shard, RedisReply* tail);
    int store(const std::set<int>& ids, unsigned size, Chunks& work);
  } tails{layout};

  // These views borrow the current decode's buffers only.
  struct ParityInput {
    const char* main = nullptr;
    std::size_t main_size = 0;
    RedisReply tail{nullptr, freeReplyObject};
  };

  // D[j][t] reaches at most two shifted global rows and one same-group local row.
  struct Contribution {
    std::ptrdiff_t plus = 0;
    std::ptrdiff_t minus = 0;
    char* local = nullptr;
  };

  // Exactly one erasure within a group. The output is either D or L.
  struct LocalRepair {
    char* output = nullptr;
    int missing = -1;  // Relative data index, -1 when rebuilding L itself.
  };
  std::array<LocalRepair, 2> local;
  // Data order. For a vertical repair L takes the place of the missing D.
  // Data still unknown at the joint stage have a null entry.
  std::array<const char*, max_data_chunks> sources{};

  // Only the global stage uses these rows. It may also need L0 or L1.
  struct MappedParity {
    ParityInput input;
    Contribution feedback;        // Where a solved data symbol must go next.
    char* output = nullptr;
    std::size_t pivot = 0;         // Shift of the target data in this parity.
    std::size_t length = 0;
    bool solves_joint_data() const { return input.main != nullptr; }
    void initialize(std::size_t begin, std::size_t end) const;
    template<bool CheckEdges>
    void add(std::size_t t, std::ptrdiff_t shift, __m256i value) const;
  };
  std::array<MappedParity, 4> maperasure;

  unsigned chunk_bytes = 0;

  void write_parities(Chunks& work) const;
  char* prepare_output(int id, Chunks& work) const;

  static ShardIds shard_ids(const auto& ids);
  int map_erasures(ShardIds want, ShardIds inputs);
  void collect_helpers(ShardIds inputs, std::set<int>* minimum) const;

  void repair_one(int id, Chunks& work) const;
  void bind_local_repairs(ShardIds inputs, Chunks& work);
  int bind_maperasure(Chunks& work);
  Contribution destinations(int data) const;
  void decode_windows();
  void solve_local_vertical(int group) const;
  void rebuild_global_vertical(int row);
  void substitute_horizontal(int group, std::size_t begin, std::size_t end) const;
  void substitute_vertical(int group, std::size_t begin, std::size_t end) const;
  void two_tone_elimination(std::size_t begin, std::size_t end) const;
  int store_rebuilt_tails(Chunks& work);
};
#endif
