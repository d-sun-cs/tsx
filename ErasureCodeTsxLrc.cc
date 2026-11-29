// SPDX-License-Identifier: LGPL-2.1-or-later
#include "ErasureCodeTsxLrc.h"

#include <algorithm>
#include <array>
#include <bit>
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
#include "erasure-code/ErasureCodePlugin.h"

// 阅读计算路径时先看 Layout 和 layers_init，再从文件下部的 encode_chunks、
// decode_chunks 进入。编码主循环在 write_parities，局部恢复在 write_local，
// 全局恢复在 recover_fasttt。make_repair_plan 决定解码实际走哪条路径。
//
// 代码来源集中在三处。Ceph 的头文件提供基类、Registry 和 bufferlist。
// <immintrin.h> 提供 AVX2 的加载、XOR、存储等指令接口，<hiredis/hiredis.h>
// 提供 Redis 连接和命令。真实 FastTT 的编码及求解循环写在本文件。ISA-L
// 仅由 scaffold 通过 Registry 加载，调用点在两个 _chunks 函数的分支末尾。

using namespace std;
using namespace ceph;

namespace {
constexpr unsigned shift_bytes = 32;
static_assert(shift_bytes == sizeof(__m256i));
// 沿用原版 FastTT 的 16 symbol 缓存窗口。这里一个窗口是 512B。
constexpr size_t window_bytes = 16 * shift_bytes;

// 联合求解至多用两条有正移位的全局方程。每条的最大指数为 k-1，
// 所以乘积及行列式最高次数为 2*(k-1)。64 位系数位图允许 k 至多为 32。
// 这里的上限约束方程的移位次数，实际分片仍由 bufferlist 保存。
using Polynomial = uint64_t;
constexpr int max_data_chunks = (numeric_limits<Polynomial>::digits + 1) / 2;
constexpr size_t max_shift_bytes = (max_data_chunks - 1) * shift_bytes;
constexpr size_t max_feedback_bytes = 2 * max_shift_bytes;

// 本插件定义的布局。k=8 时，0..7 是 D0..D7，8 是 G+，9 是 G−，
// 10 是 L0，11 是 L1。普通 FastTT 的两份移位全局校验 G± 沿用原公式。
// 原来的整条带 XOR 校验 P0 在代数上等于 L0 XOR L1。这里分别存两份 L，
// 只缺一组中的一片时，可以用该组的其余数据和局部校验恢复。
// Layout 由 k 推导编号、归属、长度和方程系数。Layer 保存分组任务。
struct Layout {
  int k;

  int group_size() const { return k / 2; }
  int group_of(int data) const { return data < group_size() ? 0 : 1; }
  int local_id(int group) const { return k + 2 + group; }
  bool is_global(int id) const { return id == k || id == k + 1; }
  // 最大移位为 k-1 个 symbol。k=8 时每份完整全局校验多出 224B。
  unsigned tail_size() const { return (k - 1) * shift_bytes; }
  unsigned shard_size(int id, unsigned data_size) const
  {
    return data_size + (is_global(id) ? tail_size() : 0);
  }

  // 返回 Dj 向高地址移的 symbol 数，0 表示同位置 XOR，-1 表示该方程
  // 没有这个数据片。k=8 时 parity_shift(8, 3) 为 3，表示 D3[t]
  // 更新 G+[t+3]。parity_shift(10, 5) 为 -1，因为 D5 属于另一组。
  // 编码的移位地址与恢复时的方程矩阵都用这套规则。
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
  // 借鉴普通 TSX 用首个原始 symbol 作 Redis 键的思路。普通 TSX 用 P0
  // 的首符号，本插件对每个 G 分别用它自己的首符号，并在键里带片号。
  string key = "fasttt:lrc:raw-tail:v1:" + to_string(id) + ":";
  key.append(shard, shift_bytes);
  return key;
}

using RedisReply = unique_ptr<redisReply, decltype(&freeReplyObject)>;

// 这里封装尾部存取，计算公式由 FastTT 内核执行。每次 encode 或 decode
// 按需创建连接，调用 Redis 的部分直接用 hiredis。纯组内恢复无需连接。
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
    // Redis 成功保存尾部以后，返回给上层的 G 只保留前 B 字节。
    // splice 调整 bufferlist 引用的范围，主区留在已写好的原缓冲里。
    for (int id : ids) {
      work.at(id).splice(size, tail_size);
    }
    return 0;
  }
};

// 一个 AVX2 向量正好是 32B。循环的移位和长度按 symbol 对齐，Redis
// 回复和栈上的残差暂存起始地址可能未对齐，因此这里用非对齐版本。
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

void xor_bytes(char* out, const char* in, size_t size)
{
  for (size_t i = 0; i < size; i += shift_bytes) {
    xor_symbol(out + i, load_symbol(in + i));
  }
}

// Ceph 基类先准备了 B 字节输出槽。写 G 前在同一个 map 槽换成一块
// B+tail 的连续缓冲，起始地址按 32B 对齐。旧槽还没写入校验，无需复制。
// 返回地址的 [0,B) 是主区，B 起就是尾部。两种 FastTT 模式先在这里算全 G。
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

// 以输出位置 i 为坐标做 XOR 归约。offset 是该输入在方程中的字节移位，
// 因此贡献来自 data[i-offset]。局部 XOR 的每个 offset 都是 0。
struct ShiftedInput {
  const char* data;
  size_t offset;
};

// 本插件实现的通用移位归约。中段沿用原 FastTT 单片路径的四 symbol 展开，
// 用四个 AVX2 累加器保存四个位置，各自归约后直接交给 store。
// 首尾只有部分输入覆盖，所以按 shift 和 size 判断贡献。store 可以直接
// 写校验，也可以先与一份幸存校验 XOR 后写缺片。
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
      auto sum = _mm256_setzero_si256();
      for (const auto& input : inputs) {
        if (i >= input.offset && i - input.offset < size) {
          sum = _mm256_xor_si256(sum, load_symbol(input.data + (i - input.offset)));
        }
      }
      store(i, sum);
    }
  };
  // 从最晚的输入起点到最早的结束位置，每一项都有贡献。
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

// 组内单缺片的计算。把 group 中除 target 外的成员按相同位置 XOR。
// 恢复 D2 时输入是 D0、D1、D3、L0，重建 L0 时输入是 D0..D3。
// 这是本文件的 AVX2 单校验 XOR 实现。默认 k=8 时有四个输入，
// 走下面两对先异或再合并的快路径。其他组大小复用移位为零的归约。
void write_local(int target, const vector<int>& group, unsigned size,
                 map<int, bufferlist>& work)
{
  char* output = work.at(target).c_str();
  array<ShiftedInput, max_data_chunks / 2> inputs;
  unsigned index = 0;
  for (int id : group) {
    if (id != target) {
      inputs[index++] = {work.at(id).c_str(), 0};
    }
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

// 数据齐全且只需重建一份全局校验时调用。把各个 Dj 和它在 G 中的移位
// 传给 visit_shifted_sum。归约完的 symbol 直接写到目标片。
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

// 本插件的全局校验写入记录。WrittenParity 保存目前已写过的连续区间，
// ParityWindow 保存本次贡献与它的交集。首触位置直接存入寄存器中的值，
// 重叠位置才读取旧值并 XOR。这是原 FastTT 首写优化在可变 k 下的实现。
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
    // 相邻数据对的校验起点相差两个 symbol，每对至少贡献两个 symbol。
    // 因此合并后仍是一个连续区间，正、反两个移位方向都如此。
    begin = begin == end ? start : min(begin, start);
    end = max(end, stop);
    return window;
  }
};

// 编码的主要访存循环。顺序同原 FastTT 的 NMA 和窗口优化，先按 16 个
// symbol 分窗，再走相邻数据片对，最后走窗内 symbol。<true> 同算 G±、L0、
// L1，<false> 用于一次重建两个全局校验。输入指针在进入内层循环前取好。
// LRC 适配在于局部校验也复用本轮的两次加载。k=8 时前两对更新 L0，后
// 两对更新 L1。k=6 时 D2、D3 跨组，D2 累加到 L0，D3 首次写入 L1。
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
      // 相邻片在 G 中只差一个 symbol 的移位。以同组的 D0、D1 为例，
      // 以各自的校验起点计，G+ 贡献是 D0[t] XOR D1[t-1]，G− 贡献是
      // D1[t] XOR D0[t-1]，L0 贡献是 D0[t] XOR D1[t]。
      // 当前值加载两次，上一位置留在 prev_even、prev_odd 寄存器变量里。
      for (size_t i = 0; i < length; i += shift_bytes) {
        const auto current_even = load_symbol(even + i);
        const auto current_odd = load_symbol(odd + i);
        plus.add(i, _mm256_xor_si256(current_even, prev_odd));
        minus.add(i, _mm256_xor_si256(current_odd, prev_even));
        if constexpr (WriteLocals) {
          // 组大小为奇数时，这一对可能分别属于两个局部校验组。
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
      // 本输入窗最后一个 symbol 的移位贡献还落在下一位置。用同样的
      // 首写或重叠规则补上这两份贡献。
      plus.add(length, prev_odd);
      minus.add(length, prev_even);
    }
  }
}

// 本插件的联合选方程和求解代码，数学上用标准克拉默法则。系数是 GF(2)
// 上的移位多项式。z 表示移一个 32B symbol，uint64_t 第 s 位表示 z^s
// 是否出现。例如 1 XOR z 是 0b11。1 表示不移位的贡献，0 表示没有贡献。
// 这里的矩阵只写移位规则，真正的数据依旧在每个分片的 bufferlist 中。
// 行对应幸存校验，列对应缺失数据。最多解三个缺失数据片。
using Matrix = array<array<Polynomial, 3>, 3>;

unsigned first_term(Polynomial p)
{
  return __builtin_ctzll(p);
}

Polynomial multiply(Polynomial a, Polynomial b)
{
  // 遍历 b 的每个非零项，把 a 移位后 XOR 到结果。相同次数出现两次会抵消。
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
    // GF(2) 上加减相同，行列式各排列的乘积直接 XOR。
    result ^= term;
  } while (next_permutation(columns.begin(), columns.begin() + count));
  return result;
}

Matrix make_matrix(Layout layout, const vector<int>& equations, const vector<int>& missing)
{
  // 每项是缺失数据片在该校验中的移位。局部组之外的片保持系数为 0。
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
  // 在可用的 L0、L1、G+、G− 里选出与缺失数据数相同的方程。按此顺序
  // 枚举，先试能用局部方程的低位组合，取首个行列式非零的组合。
  // 默认 k=8 且缺 D0、D1 时，L1 对这两者的系数都是 0，L0 与 G+
  // 是首个可解组合。只需 D2..D7 和这两条校验作为辅助片。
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

Polynomial cofactor(const Matrix& matrix, unsigned count,
                    unsigned skip_row, unsigned skip_col)
{
  // 余子式说明某条方程的残差如何参与某个缺片的分子。
  // 删去该方程行和缺片列，再求行列式。GF(2) 上可以省略符号。
  Matrix minor{};
  unsigned dest_row = 0;
  for (unsigned row = 0; row < count; ++row) {
    if (row == skip_row) {
      continue;
    }
    unsigned dest_col = 0;
    for (unsigned col = 0; col < count; ++col) {
      if (col != skip_col) {
        minor[dest_row][dest_col++] = matrix[row][col];
      }
    }
    ++dest_row;
  }
  return determinant(minor, count - 1);
}

// 每个缺片一个 RecoveryColumn。output 指向 Ceph 工作表里的最终缓冲，
// cofactors 按方程行保存合成分子的移位系数。global_outputs 保存这个
// 缺片对各待重建 G 的写入起点，已包含属于这个缺片的移位。
// 继承了原 FastTT 用 maperasure_ptr 把结果留在输出槽的考虑。这里先让
// 多个缺片共用方程残差，再把每个缺片自己的分子直接组合进最终输出。
// tail 暂存递推越出输出范围的字节，用于一致性检查，与 G 的 Redis 尾部独立。
struct RecoveryColumn {
  char* output;
  array<Polynomial, 3> cofactors;
  array<char*, 2> global_outputs;
  array<char, max_feedback_bytes> tail;
};

bool zero_window(const char* input, size_t length)
{
  for (size_t i = 0; i < length; i += shift_bytes) {
    const auto value = load_symbol(input + i);
    if (!_mm256_testz_si256(value, value)) {
      return false;
    }
  }
  return true;
}

void divide_output_window(RecoveryColumn& column, size_t begin, size_t end,
                          size_t size, span<const size_t> feedback,
                          size_t global_count)
{
  const auto globals = span(column.global_outputs.data(), global_count);
  // 最低次项已在外层用 lead 对齐。当前地址已吸收来自更早位置的反馈，
  // 因此读出的值就是最终商，保留在原处。用它更新每个更高次项的目的位置。
  // 例如除以 1 XOR z 时，把当前 symbol XOR 到下一位置。该位置等自己的
  // 分子项加入后再求值。超出最终输出的更新用 tail 暂存，供零值校验。
  // 如果本步骤也在重建 G，同一个已解 symbol 直接补入相应校验位置。
  for (size_t offset = begin; offset < end; offset += shift_bytes) {
    const auto value = load_symbol(column.output + offset);
    for (char* parity : globals) {
      xor_symbol(parity + offset, value);
    }
    for (const size_t distance : feedback) {
      const size_t next = offset + distance;
      char* destination = next < size ? column.output + next
                                      : column.tail.data() + (next - size);
      xor_symbol(destination, value);
    }
  }
}

// 本插件的校验读取视图。输入片保持只读。片内模式的一段覆盖整个校验，
// Redis 模式的主区只有 B 字节，回复持有尾部直到计算完成。两段以逻辑
// 偏移连接，联合恢复按窗复制需要的字节，单方程直接取指定 symbol。
struct ParityInput {
  const char* main;
  size_t main_size;
  RedisReply tail{nullptr, freeReplyObject};

  size_t size() const { return main_size + (tail ? tail->len : 0); }
  const char* symbol_at(size_t offset) const
  {
    return offset < main_size ? main + offset : tail->str + (offset - main_size);
  }

  void copy_window(char* output, size_t begin, size_t end) const
  {
    const size_t main_end = min(end, main_size);
    if (begin < main_end) {
      memcpy(output, main + begin, main_end - begin);
    }
    const size_t tail_begin = max(begin, main_size);
    const size_t available_end = min(end, size());
    if (tail_begin < available_end) {
      memcpy(output + (tail_begin - begin), tail->str + (tail_begin - main_size),
             available_end - tail_begin);
    }
    const size_t zero_begin = max(begin, available_end);
    if (zero_begin < end) {
      memset(output + (zero_begin - begin), 0, end - zero_begin);
    }
  }
};

// 每条方程一个滚动残差缓冲，布局为 [历史][当前窗][前视区]。
// 历史保留余子式移位所需的较早残差。前视区接收当前窗输入因为移位
// 落到未来校验位置的贡献。这样只需随窗口滚动，容量和整片长度无关。
struct ResidualWindow {
  size_t history = 0;
  size_t lookahead = 0;
  array<char, max_feedback_bytes + window_bytes + max_shift_bytes> bytes;

  char* current() { return bytes.data() + history; }
};

// 每个幸存数据片对应一个描述。outputs 前 residual_count 项是参与的
// 残差写地址，之后是待重建 G 的写地址。一份数据最多影响一个 L 和两个 G。
// 先算好这些指针，再进入高频循环，无需为每个 symbol 重做分组判断。
struct SubstitutionInput {
  const char* data;
  array<char*, 3> outputs;
  unsigned residual_count = 0;
  unsigned output_count = 0;
};

template<unsigned Count>
void xor_shared(const char* input, const array<char*, 3>& outputs, size_t length)
{
  // 原 FastTT 的已知数据代入也把同一个 AVX2 加载供多个校验使用。
  // 此处把同一个 symbol 在寄存器里复用给所有相关残差或待重建校验。
  // 如 D0、D1 缺失时，D2、D3 每个 symbol 加载一次就同时更新 L0 和 G+。
  for (size_t i = 0; i < length; i += shift_bytes) {
    const auto value = load_symbol(input + i);
    for (unsigned dst = 0; dst < Count; ++dst) {
      xor_symbol(outputs[dst] + i, value);
    }
  }
}

void substitute_known(const SubstitutionInput& input, size_t begin, size_t length)
{
  auto outputs = input.outputs;
  // 残差指针始终指向滚动缓冲的当前窗。待重建 G 的指针对应全片起点，
  // 每次推进还要加上这个窗的绝对字节偏移。
  for (unsigned g = input.residual_count; g < input.output_count; ++g) {
    outputs[g] += begin;
  }
  const char* data = input.data + begin;
  switch (input.output_count) {
  case 1:
    xor_bytes(outputs[0], data, length);
    break;
  case 2:
    xor_shared<2>(data, outputs, length);
    break;
  case 3:
    xor_shared<3>(data, outputs, length);
    break;
  }
}

// 一个数据片待恢复且本步无需重建 G。直接把移位后的已知数据归约结果
// 从幸存校验中 XOR 掉，得到缺片在该方程中的移位值。写回时减去缺片自己的
// 移位，输出覆盖范围之外须为零。延续原 FastTT 对单擦除使用直接归约的思路。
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

// FastTT 全局步骤有三条执行路径。数据齐全就只重建目标校验。仅缺一个数据
// 片且本步无待重建 G，就直接走 recover_single。其余进入联合求解主循环。
// 联合循环的访存主要在已知数据代入、分子组合和递推写回，矩阵准备只执行
// 一次。作为阅读性能的例子，交接记录 r52 的 2MiB/片 Redis 基准中，D2
// 局部修复约 0.369ms，同组 D0+D1 约 1.165ms，都是整次调用的耗时。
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
  // 同时丢失 G 时，先准备已归零的完整输出。代入时累加已知数据的贡献，
  // 求商时累加恢复数据的贡献，移位与编码相同。这样可以复用这两段的加载。
  vector<pair<int, char*>> globals;
  for (int id : targets) {
    if (layout.is_global(id)) {
      char* output = prepare_global(layout, id, size, work);
      memset(output, 0, layout.shard_size(id, size));
      globals.emplace_back(id, output);
    }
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
  const auto map_outputs = [&globals, layout](int data, array<char*, 2>& outputs) {
    for (unsigned g = 0; g < globals.size(); ++g) {
      const auto [parity, output] = globals[g];
      outputs[g] = output + layout.parity_shift(parity, data) * shift_bytes;
    }
  };
  if (count == 1 && globals.empty()) {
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
  // 一个数据片和一个 G 由同一步恢复时，也走分窗路径以共享输入加载。
  // 这种 1×1 系统的行列式只有一个移位项。
  //
  // 两个缺片的例子。D0、D1 同时缺失时，记 L0 扣掉已知数据后的残差为 S，
  // G+ 扣掉已知数据后的残差为 R，则 S = D0 XOR D1，R = D0 XOR z·D1。
  // 行列式为 1 XOR z。D0 的分子是 z·S XOR R，D1 的分子是 S XOR R。
  // 当前通用实现分别构造两个分子，再各自做原地递推求商。
  const auto matrix = make_matrix(layout, equations, missing);
  const auto divisor = determinant(matrix, count);
  if (!divisor) {
    return -EIO;
  }
  array<RecoveryColumn, 3> columns;
  array<ResidualWindow, 3> residuals;
  for (unsigned col = 0; col < count; ++col) {
    auto& column = columns[col];
    column.output = work.at(missing[col]).c_str();
    for (unsigned row = 0; row < count; ++row) {
      const auto terms = cofactor(matrix, count, row, col);
      column.cofactors[row] = terms;
      if (terms) {
        const size_t history = (bit_width(terms) - 1) * shift_bytes;
        residuals[row].history = max(residuals[row].history, history);
      }
    }
    map_outputs(missing[col], column.global_outputs);
  }
  vector<SubstitutionInput> substitutions;
  substitutions.reserve(known_data.size());
  for (const auto& [id, data] : known_data) {
    SubstitutionInput input{data, {}};
    for (unsigned row = 0; row < count; ++row) {
      const int shift = layout.parity_shift(equations[row], id);
      if (shift >= 0) {
        const size_t offset = size_t(shift) * shift_bytes;
        auto& residual = residuals[row];
        residual.lookahead = max(residual.lookahead, offset);
        input.outputs[input.residual_count++] = residual.current() + offset;
      }
    }
    input.output_count = input.residual_count;
    for (const auto& [parity, output] : globals) {
      input.outputs[input.output_count++] = output + layout.parity_shift(parity, id) * shift_bytes;
    }
    substitutions.push_back(input);
  }
  // 最低非零项对应的 lead 用于对齐分子与输出。其余项减掉 lead 后，
  // 得到反馈到未来位置的字节距离。carry 是最大反馈距离。
  const auto lead_term = first_term(divisor);
  const size_t lead = lead_term * shift_bytes;
  vector<size_t> feedback;
  for (auto terms = divisor & (divisor - 1); terms; terms &= terms - 1) {
    feedback.push_back((first_term(terms) - lead_term) * shift_bytes);
  }
  const size_t carry = feedback.empty() ? 0 : feedback.back();
  const size_t data_end = lead + size;
  // 余子式乘残差最多含两份全局移位，当前公式的求解及检查范围至多
  // 是 B 加两个全局尾长。
  const size_t extent = size_t{size} + 2 * layout.tail_size();
  for (unsigned col = 0; col < count; ++col) {
    memset(columns[col].tail.data(), 0, extent - data_end);
  }
  for (unsigned row = 0; row < count; ++row) {
    auto& residual = residuals[row];
    fill_n(residual.bytes.data(), residual.history, 0);
    parities[row].copy_window(residual.current(), 0, residual.lookahead);
  }
  array<char, window_bytes> prefix;
  // 联合恢复的主循环。每轮先补入幸存校验，代入当前窗的已知数据，
  // 再用余子式合成当前窗的分子并求商。余子式的移位均非负，所以用当前
  // 残差窗和有限历史即可。这里保持原 FastTT 按窗代入及原地输出的思路。
  for (size_t begin = 0; begin < extent;) {
    size_t end = min(begin + window_bytes, extent);
    const bool in_data = begin >= lead && begin < data_end;
    // 在边界截断窗口，使本轮只处理前缀、有效输出或尾部检查区之一。
    if (begin < lead) {
      end = min(end, lead);
    } else if (in_data) {
      end = min(end, data_end);
    }
    const size_t length = end - begin;
    for (unsigned row = 0; row < count; ++row) {
      auto& residual = residuals[row];
      parities[row].copy_window(residual.current() + residual.lookahead,
                               begin + residual.lookahead, end + residual.lookahead);
    }
    if (begin < size) {
      const size_t data_length = min(end, size_t{size}) - begin;
      for (const auto& input : substitutions) {
        substitute_known(input, begin, data_length);
      }
    }
    for (unsigned col = 0; col < count; ++col) {
      auto& column = columns[col];
      char* window;
      size_t previous = 0;
      if (begin < lead) {
        window = prefix.data();
      } else if (in_data) {
        const size_t offset = begin - lead;
        window = column.output + offset;
        previous = offset ? min(carry, length) : 0;
        // 第一项直接初始化本窗的新位置，前窗已经写入的反馈必须保留。
        // 只有马上可能收到反馈、且尚未初始化的未来字节需要清零。
        const size_t known_end = offset ? offset + carry : 0;
        const size_t clear_begin = min(size_t{size}, max(end - lead, known_end));
        const size_t clear_end = min(size_t{size}, end - lead + carry);
        memset(column.output + clear_begin, 0, clear_end - clear_begin);
      } else {
        window = column.tail.data() + (begin - data_end);
        previous = length;
      }
      bool initialized = previous == length;
      for (unsigned row = 0; row < count; ++row) {
        const auto& residual = residuals[row];
        for (auto terms = column.cofactors[row]; terms; terms &= terms - 1) {
          const auto offset = residual.history - first_term(terms) * shift_bytes;
          const char* source = residual.bytes.data() + offset;
          if (initialized) {
            xor_bytes(window, source, length);
          } else {
            // 非零行列式保证本列至少有一个分子项。第一次写新范围时
            // 直接复制第一项，已收到反馈的前段用 XOR 保留旧贡献。
            xor_bytes(window, source, previous);
            memcpy(window + previous, source + previous, length - previous);
            initialized = true;
          }
        }
      }
      if (in_data) {
        divide_output_window(column, begin - lead, end - lead, size, feedback, globals.size());
      } else if (!zero_window(window, length)) {
        return -EIO;
      }
    }
    // 窗口前推后，只搬运下一轮仍要用的历史和前视字节。
    for (unsigned row = 0; row < count; ++row) {
      auto& residual = residuals[row];
      const size_t keep = residual.history + residual.lookahead;
      if (keep) {
        memmove(residual.bytes.data(), residual.bytes.data() + length, keep);
      }
    }
    begin = end;
  }
  return 0;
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
  // fasttt 在片内保留完整 G±，fasttt-redis 使用同一套计算并把 G± 的
  // 移位尾部存到 Redis。scaffold 给相同的分组配 ISA-L，方便对照。
  const auto& mode = profile["mode"];
  if (mode != "scaffold" && mode != "fasttt" && mode != "fasttt-redis") {
    *ss << "tsx_lrc requires mode=scaffold, mode=fasttt or mode=fasttt-redis";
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
  fasttt = mode != "scaffold";
  if (fasttt && g_code_env != CODE_ENVIRONMENT_UTILITY &&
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
  r = layers_init(ss);
  if (r) {
    return r;
  }
  return ErasureCode::init(profile, ss);
}

int ErasureCodeTsxLrc::layers_init(ostream* ss)
{
  // k=8 时的三项任务，编号均为外层片号。
  //   0 global  [0,1,2,3,4,5,6,7] -> [8,9]
  //   1 local0  [0,1,2,3]         -> [10]
  //   2 local1  [4,5,6,7]         -> [11]
  // Ceph 自带 lrc 可以在同一层使用前面生成的全局校验。本插件固定只对
  // 数据分局部组，三层都引用原始数据片。
  const Layout layout{data_chunks};
  layers.clear();
  vector<int> data(layout.k);
  iota(data.begin(), data.end(), 0);
  const auto middle = data.begin() + layout.group_size();
  layers.push_back({data, {layout.k, layout.k + 1}, {}, {}});
  layers.push_back({{data.begin(), middle}, {layout.local_id(0)}, {}, {}});
  layers.push_back({{middle, data.end()}, {layout.local_id(1)}, {}, {}});
  for (auto& layer : layers) {
    layer.chunks = layer.data;
    layer.chunks.insert(layer.chunks.end(), layer.coding.begin(), layer.coding.end());
    if (fasttt) {
      continue;
    }
    // 这是直接调用普通 isa 插件的对照。全局层用 Cauchy，局部层 m=1，
    // 由 ErasureCodeIsaDefault 的单校验分支做 region_xor。
    ErasureCodeProfile child{{"plugin", "isa"},
      {"technique", layer.coding.size() == 2 ? "cauchy" : "reed_sol_van"},
      {"k", std::to_string(layer.data.size())}, {"m", std::to_string(layer.coding.size())}};
    int r = ErasureCodePluginRegistry::instance().factory(
      "isa", directory, child, &layer.erasure_code, ss);
    if (r) {
      return r;
    }
  }
  return 0;
}

unsigned int ErasureCodeTsxLrc::get_chunk_size(unsigned int object_size) const
{
  // 基类依此把输入切成 k 个数据片。本插件将每个数据片上调至完整的
  // 32B symbol，空输入至少占一个 symbol。k=8、输入 16MiB 时 B=2MiB。
  // G± 后面的移位尾长独立于 B，scaffold 的 B 由全局 ISA 子码报告。
  if (fasttt) {
    const unsigned stripe_alignment = data_chunks * shift_bytes;
    const auto stripes = (uint64_t{object_size} + stripe_alignment - 1) / stripe_alignment;
    return max<uint64_t>(1, stripes) * shift_bytes;
  }
  return layers.empty() ? 0 : layers.front().erasure_code->get_chunk_size(object_size);
}

bool ErasureCodeTsxLrc::valid_ids(const set<int>& ids) const
{
  return ids.empty() || (*ids.begin() >= 0 && static_cast<unsigned>(*ids.rbegin()) < get_chunk_count());
}

// 只根据片号建计划。want 是要返回的有效片，available 是这次可用的片。
// known 同时包含 available 和计划中前面步骤能够生成的片。没有可推进的
// 步骤时返回 -EIO。这个函数由读前选片和读后执行共用。
//
// k=8 的几个具体例子，以只请求缺片为例。
//   D2      用 D0、D1、D3、L0 做局部 XOR，另一组无需读取。
//   D0、L0  先用 G+ 和 D1..D7 还原 D0，下一轮重建 L0。
//   D0、D1  两个未知量同组，局部 XOR 只提供一个方程。全局步骤用
//           L0 与 G+ 联合求解，所需数据是 D2..D7。
//   仅 G±   数据齐备，用全局编码关系重新算所请求的校验。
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
    // 借鉴 Ceph 官方 lrc 的逆序恢复。先试 local1、local0，再试 global。
    // 全局恢复补齐数据后，下一轮可能才具备重建局部校验的条件。
    for (int i = static_cast<int>(layers.size()) - 1; i >= 0; --i) {
      RepairStep step{static_cast<unsigned int>(i), {}, {}, {}};
      if (fasttt && i == 0) {
        // 真实 FastTT 的全局步骤可以联合使用 G 和 L。先收集当前的
        // 缺失数据与幸存数据，再补上可解的校验方程及需要重建的 G。
        vector<int> missing;
        for (int id : layers[i].data) {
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
        for (int id : layers[i].coding) {
          if (want.count(id) && !known.count(id)) {
            step.targets.insert(id);
          }
        }
        if (step.targets.empty()) {
          continue;
        }
      } else {
        // 普通层内恢复。局部层只有一条校验，这里的上限就是一个缺片。
        // scaffold 的全局层同理，允许恢复至多两个缺片。
        for (int id : layers[i].chunks) {
          (known.count(id) ? step.helpers : step.targets).insert(id);
        }
        if (step.targets.empty() || step.targets.size() > layers[i].coding.size()) {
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
  // 从 want 倒着追依赖，只保留对最终目标有用的整步。若这一步会生成
  // needed 中的某个片，就以它的 helpers 替换这一组待生成片。最后剩下
  // 的是实际要读的 inputs。这个裁剪只在候选计划内省读。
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
  // Ceph 基类外层把这组片号包装成自己的读取请求，之后实际执行读取。
  minimum->clear();
  RepairPlan plan;
  int r = make_repair_plan(want, available, &plan);
  if (!r) {
    *minimum = std::move(plan.inputs);
  }
  return r;
}

// 调用链为 ErasureCode::encode -> encode_prepare -> encode_chunks。
// encoded 的 key 是外层片号，数据槽已含原始数据，各校验槽已预分配 B
// 字节。want 是最终要交回的片号。这里检查 want 并写全四份校验，外层
// encode 随后才按 want 过滤。这个接口和普通 isa 的入口契约一致。
int ErasureCodeTsxLrc::encode_chunks(const set<int>& want,
                                    map<int, bufferlist>* encoded)
{
  if (layers.size() != 3 || !valid_ids(want) || encoded->size() != get_chunk_count()) {
    return -EINVAL;
  }
  const Layout layout{data_chunks};
  const auto size = encoded->begin()->second.length();
  if (fasttt && (size % shift_bytes || size > numeric_limits<unsigned>::max() - layout.tail_size())) {
    return -EINVAL;
  }
  for (const auto& chunk : *encoded) {
    if (size == 0 || chunk.first < 0 || static_cast<unsigned>(chunk.first) >= get_chunk_count() ||
        chunk.second.length() != size || !chunk.second.is_contiguous()) {
      return -EINVAL;
    }
  }
  if (fasttt) {
    write_parities<true>(layout, size, *encoded);
    RedisTails tails(redis_port, layout);
    return tails.enabled() ? tails.store({layout.k, layout.k + 1}, size, *encoded) : 0;
  }
  // scaffold 借鉴 Ceph 官方 lrc 的逐层调度。按 layers 的顺序把外层
  // bufferlist 映射到层内连续编号，直接调用普通 isa 的 encode_chunks，
  // 然后映射回来。bufferlist 在这里传递底层缓冲的引用。
  for (const auto& layer : layers) {
    map<int, bufferlist> layer_encoded;
    set<int> layer_want;
    for (unsigned int j = 0; j < layer.chunks.size(); ++j) {
      auto chunk = encoded->find(layer.chunks[j]);
      if (chunk == encoded->end() || chunk->second.length() == 0) {
        return -EINVAL;
      }
      layer_encoded[j] = chunk->second;
      layer_want.insert(j);
    }
    int r = layer.erasure_code->encode_chunks(layer_want, &layer_encoded);
    if (r) {
      return r;
    }
    for (unsigned int j = 0; j < layer.chunks.size(); ++j) {
      (*encoded)[layer.chunks[j]] = std::move(layer_encoded[j]);
    }
  }
  return 0;
}

// ErasureCode::_decode 已根据 chunks 准备 decoded。chunks 只有实际可用
// 片，decoded 还含为缺片预留的槽，幸存片通常引用同一底层缓冲。
// 只有 chunks 的 key 和完成的修复步骤能证明某个槽有有效数据。
// 这里重新规划本次步骤，准备实际片长，执行计算并清理未填的槽。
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
  // 基类拿第一份输入的长度给所有缺片预留空间。片内模式若第一份是 G，
  // 要先减去其尾长才能得到基准 B，其他片再按自己的类型核对长度。
  const auto prepared_size = first.second.length();
  const bool inline_tails = fasttt && !redis_port;
  const unsigned tail = inline_tails && layout.is_global(first.first) ? layout.tail_size() : 0;
  if (prepared_size <= tail) {
    return fail(-EINVAL);
  }
  const auto size = prepared_size - tail;
  if (fasttt && (size % shift_bytes || size > numeric_limits<unsigned>::max() - layout.tail_size())) {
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
    const auto& layer = layers[step.layer];
    // 仅调整本步实际要填的槽。数据和局部校验为 B，完整 G 为 B+tail。
    // recover_fasttt 和 write_local 都将结果直接写入工作表的目标槽。
    if (fasttt) {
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
        write_local(*step.targets.begin(), layer.chunks, size, *decoded);
      }
      known.insert(step.targets.begin(), step.targets.end());
      continue;
    }
    // scaffold 拼出普通 isa 子码的层内 map。layer_chunks 只有本步
    // 的有效帮助片，layer_decoded 带上所有工作槽。算完再映回外层片号。
    map<int, bufferlist> layer_chunks, layer_decoded;
    set<int> layer_want;
    for (unsigned int j = 0; j < layer.chunks.size(); ++j) {
      int id = layer.chunks[j];
      layer_decoded[j] = decoded->at(id);
      if (step.helpers.count(id)) {
        layer_chunks[j] = decoded->at(id);
      }
      if (step.targets.count(id)) {
        layer_want.insert(j);
      }
    }
    r = layer.erasure_code->decode_chunks(layer_want, layer_chunks, &layer_decoded);
    if (r) {
      return fail(r);
    }
    for (unsigned int j = 0; j < layer.chunks.size(); ++j) {
      (*decoded)[layer.chunks[j]] = layer_decoded[j];
    }
    known.insert(step.targets.begin(), step.targets.end());
  }
  // Redis 模式在各步完成后保存新生成的 G 尾部，再将返回范围收回到 B。
  r = tails.store(rebuilt_globals, size, *decoded);
  if (r) {
    return fail(r);
  }
  // 基类也会给没被读取的片分配槽。返回时保留实际输入和已恢复的片，
  // 清理其余未填的槽，避免上层把预留空间当成有效分片。
  for (auto i = decoded->begin(); i != decoded->end();) {
    if (known.count(i->first)) {
      ++i;
    } else {
      i = decoded->erase(i);
    }
  }
  return 0;
}
