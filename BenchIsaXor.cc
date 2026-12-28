// SPDX-License-Identifier: LGPL-2.1-or-later
// Ceph ISA calls region_xor for m=1 and single Vandermonde XOR repairs.
// Use ISA-L's 256-bit XOR driver here instead of Ceph's SSE2 implementation.
#include <algorithm>
#include <immintrin.h>
#include "erasure-code/isa/xor_op.h"
#include "isa-l/include/raid.h"

void region_xor(unsigned char** src, unsigned char* parity, int count, unsigned size)
{
  // Ceph supplies k >= 2 and 32-byte-aligned shards. ISA-L takes the output last.
  void* blocks[count + 1];
  std::copy_n(src, count, blocks);
  blocks[count] = parity;
  xor_gen_avx(count + 1, size, blocks);
  _mm_sfence();  // xor_gen_avx uses streaming stores.
}
