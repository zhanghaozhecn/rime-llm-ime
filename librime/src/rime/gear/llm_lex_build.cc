// llm_lex_build.cc — beam 词典读音表校验/生成（2026-12-07，GUI 入口）。
// 判据与缓存键与 llm_filter.cc 的 apply_dict_lex 逐式一致（keep 判定 =
// alpha_codes ∧ toned_frac<0.01 ∧ unknown_syls_frac<0.1；缓存键 = dict
// 路径 + mtime/size + import_tables 卷 + n_vocab + T2S 表指纹）。
#include <rime/gear/llm_lex_build.h>

#include <windows.h>

#include <llama.h>

#include <chrono>
#include <cstdio>
#include <cstring>

#include <rime/gear/llm_beam.h>
#include <rime/gear/llm_dict_lex.h>

namespace {

// 与 llm_filter.cc schema_dir_sanitized 逐字同式（缓存目录名一致性是
// 首键 LoadCache 命中的前提）。
std::string SchemaDirSanitized(const char *sid) {
  if (!sid || !*sid) return "";
  std::string out;
  for (size_t i = 0; i < strlen(sid) && i < 64; i++) {
    unsigned char c = (unsigned char)sid[i];
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    out.push_back(ok ? (char)c : '_');
  }
  return out;
}

bool FileExists(const std::string &p) {
  return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

void DirEnsure(const std::string &dir) {
  CreateDirectoryA(dir.c_str(), nullptr);  // 已存在即忽略
}

}  // namespace

namespace rime_llm_lex_build {

int EnsureForSchema(const char *dict_name, const char *schema_id,
                    const char *user_dir, const char *shared_dir,
                    const char *model_path, bool xingma,
                    std::string *status) {
  auto fail = [&](int code, const std::string &msg) {
    if (status) *status = msg;
    return code;
  };
  if (!dict_name || !*dict_name) return fail(-1, "词典名缺失");
  if (!user_dir || !*user_dir) return fail(-1, "用户目录缺失");

  // 1. 词典源：user dir → shared data dir（部署词典常驻共享目录，与
  //    apply_dict_lex 同优先级）。
  std::string dict_path;
  const char *dirs[2] = {user_dir, shared_dir};
  for (int i = 0; i < 2 && dict_path.empty(); i++) {
    if (!dirs[i] || !*dirs[i]) continue;
    std::string cand = std::string(dirs[i]) + "\\" + dict_name + ".dict.yaml";
    if (FileExists(cand)) dict_path = cand;
  }
  if (dict_path.empty())
    return fail(-1, "词典源未找到: " + std::string(dict_name) + ".dict.yaml");

  // 2. 缓存路径 llm_rerank/<方案>/beam_lex.bin（目录不存在则建）。
  const std::string sid = SchemaDirSanitized(schema_id);
  std::string root = std::string(user_dir) + "\\llm_rerank";
  std::string dir = sid.empty() ? root : root + "\\" + sid;
  DirEnsure(root);
  if (!sid.empty()) DirEnsure(dir);
  const std::string cpath = dir + "\\beam_lex.bin";

  // 3. 模型（mmap 一次性；词表必须 Chime 36,864 与运行期一致——缓存键
  //    n_vocab + tid 语义都依赖它）。
  std::string mp = (model_path && *model_path) ? model_path
                   : std::string(user_dir) + "\\chime12l-q4km.gguf";
  if (!FileExists(mp)) return fail(-2, "模型缺失: " + mp);
  llama_model_params mparams = llama_model_default_params();
  mparams.load_mode = LLAMA_LOAD_MODE_MMAP;
  llama_model *model = llama_model_load_from_file(mp.c_str(), mparams);
  if (!model) return fail(-2, "模型加载失败: " + mp);
  const llama_vocab *vocab = llama_model_get_vocab(model);
  const unsigned nv =
      vocab ? (unsigned)llama_vocab_n_tokens(vocab) : 0;

  // 4. 快照（词面 + 编译期基准读音）。
  std::vector<std::string> texts;
  std::vector<std::vector<std::vector<std::string>>> base;
  bool snap_ok = vocab && rime_llm_beam::LexSnapshotFromVocab(vocab, &texts,
                                                              &base);
  if (!snap_ok) {
    llama_model_free(model);
    return fail(-2, "模型词表不符 (n_vocab=" + std::to_string(nv) +
                        " != 36864)");
  }

  // 5. 缓存 → 推导 → 判据（与 apply_dict_lex 逐式一致）。
  // 先验表（2026-12-07）：同一方案目录下的 sentence_bias.tsv；缺失 = 空表
  //（缓存按无先验键，运行期文件出现后自动重推导）。
  const std::string prior_path = dir + "\\sentence_bias.tsv";
  rime_llm_dict_lex::PriorTable prior;
  rime_llm_dict_lex::LoadPriorTable(prior_path, &prior);
  rime_llm_dict_lex::LexResult res;
  const bool t2s = !xingma;
  bool ok = rime_llm_dict_lex::LoadCache(cpath, dict_path, prior_path, nv,
                                         &res, t2s);
  bool fresh = ok;
  if (!ok) {
    auto t0 = std::chrono::steady_clock::now();
    ok = rime_llm_dict_lex::Derive(dict_path, prior_path, prior, texts, base,
                                   &res, t2s);
    double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0)
                    .count();
    if (!ok) {
      llama_model_free(model);
      return fail(-3, "词典推导失败: " + dict_path);
    }
    if (!rime_llm_dict_lex::SaveCache(cpath, res)) {
      // 缓存写失败不阻断（下次首键重推导），仅提示
      if (status) *status += "（缓存写入失败，首键将重推导）";
    }
    const bool need = !res.alpha_codes || res.toned_frac >= 0.01 ||
                      res.unknown_syls_frac >= 0.1;
    char buf[192];
    if (need)
      snprintf(buf, sizeof(buf),
               "词表已生成 %zu 条（covered %d/%d，%.0fms）——整句将换表",
               res.entries.size(), res.covered, res.cjk_tokens, ms);
    else
      snprintf(buf, sizeof(buf),
               "词表已推导：基准词表形态（keep，covered %d/%d，%.0fms）",
               res.covered, res.cjk_tokens, ms);
    llama_model_free(model);
    if (status) *status = buf;
    return need ? 0 : 1;
  }
  llama_model_free(model);
  const bool need = !res.alpha_codes || res.toned_frac >= 0.01 ||
                    res.unknown_syls_frac >= 0.1;
  if (status)
    *status = need ? "词表缓存已最新（换表判据命中，首键直接换表）"
                   : "词表缓存已最新（基准词表，keep）";
  (void)fresh;
  return 2;
}

}  // namespace rime_llm_lex_build

// rime api → gear 接线（与 g_llm_pending_confirm_query 同模式：core 声明、
// gear 定义、静态链接）。
namespace rime {

int g_llm_lex_ensure(const char *dict_name, const char *schema_id,
                     const char *user_dir, const char *shared_dir,
                     const char *model_path, int xingma,
                     std::string *status) {
  return rime_llm_lex_build::EnsureForSchema(dict_name, schema_id, user_dir,
                                             shared_dir, model_path,
                                             xingma != 0, status);
}

}  // namespace rime
