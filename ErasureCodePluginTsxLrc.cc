// SPDX-License-Identifier: LGPL-2.1-or-later
#include "ceph_ver.h"
#include "ErasureCodePluginTsxLrc.h"
#include "ErasureCodeTsxLrc.h"

// 这里沿用 Ceph 的插件工厂写法。Registry 根据插件名加载 .so，factory 构造
// ErasureCodeTsxLrc，并由 init 读 profile、确定布局和后续的计算路径。
int ErasureCodePluginTsxLrc::factory(const std::string& directory,
                                   ceph::ErasureCodeProfile& profile,
                                   ceph::ErasureCodeInterfaceRef* erasure_code,
                                   std::ostream* ss)
{
  auto* code = new ErasureCodeTsxLrc(directory);
  int r = code->init(profile, ss);
  if (r) {
    delete code;
    return r;
  }
  *erasure_code = ceph::ErasureCodeInterfaceRef(code);
  return 0;
}

const char* __erasure_code_version() { return CEPH_GIT_NICE_VER; }

// 这个符号是 Ceph 动态加载器的注册入口。编解码代码从另一个文件里的
// encode_chunks 和 decode_chunks 进入。
int __erasure_code_init(char* plugin_name, char* directory)
{
  return ceph::ErasureCodePluginRegistry::instance().add(
    plugin_name, new ErasureCodePluginTsxLrc());
}
