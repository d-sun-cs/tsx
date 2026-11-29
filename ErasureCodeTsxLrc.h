// SPDX-License-Identifier: LGPL-2.1-or-later
#ifndef CEPH_ERASURE_CODE_TSX_LRC_H
#define CEPH_ERASURE_CODE_TSX_LRC_H

#include "erasure-code/ErasureCode.h"

// FastTT-LRC 固定用两份全局校验和两份局部校验。公开的 encode、decode 和
// decode_concat 沿用 Ceph 的 ErasureCode 基类，调用方式和普通 isa 一样。
// 基类负责切数据、准备工作缓冲及按 want 保留编码结果。本类实现选片和
// encode_chunks/decode_chunks 两个计算入口。真实 FastTT 模式使用
// ErasureCodeTsxLrc.cc 的移位 XOR 内核。scaffold 用同一分组布局和
// ISA-L 子插件做对照。
class ErasureCodeTsxLrc final : public ceph::ErasureCode {
public:
  explicit ErasureCodeTsxLrc(const std::string& directory)
    : directory(directory) {}

  int init(ceph::ErasureCodeProfile& profile, std::ostream* ss) override;
  // profile 的 m=2 只数全局校验。实际输出还含两个局部校验。
  unsigned int get_chunk_count() const override { return data_chunks + 4; }
  unsigned int get_data_chunk_count() const override { return data_chunks; }
  // 向 Ceph 报告一份数据片的字节长度 B。G± 的完整长度由 Layout 另外计算。
  unsigned int get_chunk_size(unsigned int object_size) const override;

  // 读前把当前计划所需的外层片号交给 Ceph，由它负责实际读取。
  int _minimum_to_decode(const std::set<int>& want,
                        const std::set<int>& available,
                        std::set<int>* minimum) override;
  int encode_chunks(const std::set<int>& want,
                    std::map<int, ceph::bufferlist>* encoded) override;
  int decode_chunks(const std::set<int>& want,
                    const std::map<int, ceph::bufferlist>& chunks,
                    std::map<int, ceph::bufferlist>* decoded) override;

private:
  // 借鉴 Ceph 自带 lrc 插件的 ErasureCodeLrc::Layer。每层用片号描述一项编码
  // 任务，在需要调用子编码器时，把外层编号映射为连续的层内编号。
  // FastTT-LRC 自己定了半条带一组的固定布局。所有层引用同一批数据缓冲。
  struct Layer {
    // 本层编码输入和输出的外层片号。局部层的输入都是原始数据片。
    std::vector<int> data;
    std::vector<int> coding;
    // data 后接 coding。chunks[j] 是层内编号 j 对应的外层片号。
    // 例如默认 k=8 时，第二局部层的 chunks 是 {4,5,6,7,11}。
    std::vector<int> chunks;
    // scaffold 通过 Ceph Registry 加载一个 isa 子编码器。两个 FastTT 模式
    // 将此指针留空，局部计算和联合恢复由本插件的内核执行。
    ceph::ErasureCodeInterfaceRef erasure_code;
  };
  // 本插件的修复计划。局部优先借鉴官方 lrc，FastTT 的方程选择、跨步依赖
  // 和读前/读后共用的规划过程由本插件实现。
  struct RepairStep {
    // layers 的下标。第 0 层是全局层，第 1、2 层是两个局部层。
    unsigned int layer;
    // 执行这一步时必须已有的有效片，可能是实际读回的片，也可能由前一步恢复。
    std::set<int> helpers;
    // 这一步会填出的工作槽。为了满足依赖，可能包含 want 以外的中间结果。
    std::set<int> targets;
    // 仅供 FastTT 全局求解。每个值是一个幸存校验的外层片号，顺序对应矩阵的行。
    std::vector<int> equations;
  };
  struct RepairPlan {
    // 上层实际需要读的片号。前序步骤能够恢复的中间片已经从这里扣除。
    std::set<int> inputs;
    // 读完后按顺序执行的计算步骤。
    std::vector<RepairStep> steps;
  };

  std::string directory;
  std::vector<Layer> layers;
  int data_chunks = 8;
  bool fasttt = false;
  int redis_port = 0;
  int layers_init(std::ostream* ss);
  int make_repair_plan(const std::set<int>& want,
                       const std::set<int>& available,
                       RepairPlan* plan) const;
  bool valid_ids(const std::set<int>& ids) const;
};
#endif
