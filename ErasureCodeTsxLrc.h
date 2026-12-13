// SPDX-License-Identifier: LGPL-2.1-or-later
#ifndef CEPH_ERASURE_CODE_TSX_LRC_H
#define CEPH_ERASURE_CODE_TSX_LRC_H

#include "erasure-code/ErasureCode.h"

class ErasureCodeTsxLrc final : public ceph::ErasureCode {
public:
  int init(ceph::ErasureCodeProfile& profile, std::ostream* ss) override;
  unsigned int get_chunk_count() const override { return data_chunks + 4; }
  unsigned int get_data_chunk_count() const override { return data_chunks; }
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
  int data_chunks = 8;
  int redis_port = 0;
};
#endif
