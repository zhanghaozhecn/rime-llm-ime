// llm_lex_build.h — beam 词典读音表校验/生成（2026-12-07，Setup GUI
// 「保存并生效」整句模式时调用；运行期首键 apply_dict_lex 路径零改动，
// 首键经 LoadCache 吃这里预生成的缓存）。
//
// 自包含：加载模型（mmap，仅取词表 + 编译期读音解析）→ LoadCache 键
// 校验 → 失配则 Derive + SaveCache → 释放模型。不触碰 Beam 单例与
// filter 全局状态（Setup 进程一次性调用，装完即走）。
#ifndef RIME_GEAR_LLM_LEX_BUILD_H_
#define RIME_GEAR_LLM_LEX_BUILD_H_

#include <string>

namespace rime_llm_lex_build {

// 返回码：0 = 已生成（换表判据命中）；1 = keep 判据（基准词表形态）；
// 2 = 缓存已最新；负值 = 失败。status 恒非空（UTF-8，供 GUI 显示）。
// model_path 空时回退 <user_dir>\chime12l-q4km.gguf（生产默认）。
// xingma（2026-12-08）：形码方案关词典繁→简归一化（与运行期同口径）。
int EnsureForSchema(const char *dict_name, const char *schema_id,
                    const char *user_dir, const char *shared_dir,
                    const char *model_path, bool xingma, std::string *status);

}  // namespace rime_llm_lex_build

#endif  // RIME_GEAR_LLM_LEX_BUILD_H_
