//
// llm_filter.cc - LLM candidate rerank filter
//
// Context text (rime_api get_context_text, collected by TSF frontend)
// + llama.cpp inference to rerank candidates.
// Core algorithm ported from llm_rerank project (rime_llm.cpp):
//   ctx decode once -> KV copy -> parallel candidate decode -> CE score
//
// 挂载语义（2026-08-29 定案，显式组件）：方案须在 engine/filters 显式
// 列出 llm_filter 才参与重排——位置由方案与其他 filter 的先后关系决定
//（如需在 simplifier/uniquifier 之后，由方案作者自行安排）。未列出 =
// 该方案无 LLM 重排。enabled 仍为运行时开关（默认 false 纯透传），
// 参数只来自**方案 schema.yaml 的 llm_rerank: 配置节**（2026-09-30 定案：
// 与插件版统一，取消全局 %APPDATA%\Rime\llm_rerank.yaml；改配置 = 改方案，
// 由 GUI 触发重新部署，部署期快照，无热重载）。
//
#include <rime/gear/llm_filter.h>
#include <rime/gear/prefix_gate_model.h>   // 2026-11-25 前缀确认门模型（生成）
#include <rime/gear/prefix_dyn_gate_model.h>
#include <rime/gear/ltr_model.h>   // 2026-12-10 LTR 候选排序模型（生成）
  // 2026-12-01 候选侧动态前缀门（生成）
#include <rime/gear/llm_ngram.h>
#include <rime/gear/llm_beam.h>           // 统一整句模式：LLM beam（2026-12-03）
#include <rime/gear/llm_dict_lex.h>       // 方案词典自动读音推导（2026-12-04）
#include <rime/gear/translator_commons.h>  // 组句候选音节化：Phrase/Spans/Projection（2026-11-28）
#include <rime/dict/reverse_lookup_dictionary.h>  // A5 反查表（2026-11-27）
#include <rime/candidate.h>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/engine.h>
#include <rime/menu.h>
#include <rime/schema.h>
#include <rime/service.h>
#include <rime_api.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <vector>
#include <boost/regex.hpp>  // code_pattern：与 speller/auto_select_pattern 同引擎同语义

#include "llama.h"
#include "ggml-backend.h"

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>  // COM 光标上文旁路: GetActiveObject/VARIANT
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#endif

namespace rime {

// 音节格共享（2026-12-03）：与 script_translator.cc 的发布结构逐字一致。
struct LlmLatticeEdge {
  int start;
  int end;
  std::string syllable;
  int type;
  double credibility;
  bool is_correction;
};
static std::shared_ptr<const std::vector<LlmLatticeEdge>> live_lattice(
    const std::string &code);

// ============================================================
// model state (module-level, one model per process)
// ============================================================
static llama_model *g_model = nullptr;
static llama_context *g_ctx = nullptr;
static const llama_vocab *g_vocab = nullptr;
static std::mutex g_mutex;
static std::atomic<bool> g_loaded{false};
static std::atomic<bool> g_loading{false};
// 2026-12-03 加载失败与「加载中」区分（真机排查：模型缺失/路径错时每键都落
// skip=model_loading，语料/面板与正常冷加载无法区分）。失败后 5s 内不再重试
// （避免每键一次失败落盘/日志）；重试成功即清除。
static std::atomic<bool> g_load_failed{false};
static std::atomic<int64_t> g_load_fail_ms{0};

static int64_t steady_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
// 未就绪时的 skip 原因：失败 > 加载中。
static const char* not_ready_reason() {
  return g_load_failed.load() ? "model_failed" : "model_loading";
}

// schema llm_rerank/ section (defaults match the old project):
//   enabled: true|false — false disables rerank entirely (pass-through)
//   code_pattern: 编码串**全串**正则匹配（2026-09-30 取代 min/max_code_len）；
//                 语义与引擎同 speller/auto_select_pattern（boost::regex_match）。
//                 例：'.{4}' 恰 4 码 / '.{4,}' 4 码以上 / '.{3,4}' / '[abcde]{4}'；
//                 空串 = 不限制；非法模式回退默认 '.{4}' 并写日志。
//   min_code_len / max_code_len: **旧键，已不生效**（解析保留仅为兼容历史
//                 方案；等价换算 min=4,max=0 ⇒ code_pattern '.{4}'）
//   two_code_sentence: true = 满长组优先（词长==⌊码长/2⌋ 的候选一组直接优先,
//                 组内融合分降序、同分稳定; 2026-11-07 取代 expected_length_weight）
//   freq_beta: **已删**（2026-11-05 标定产物退出用户配置面——用户没有标定能力；
//                 β=8 为内置常数与 τ 同待遇，方案残留旧行读取端忽略、保存时剥除）。
//                 用户词频对数融合 fused = score + β·log(1+eff)（score=原始
//                 LLM 分 −CE；对数域加法=词频无上限可翻盘），eff=Rime
//                 formula_d 时间衰减计数（tick 每词提交+1，与引擎调频同源；
//                 user_eff.tsv 持久化（旧名 user_freq.tsv）。β=8 连续文章语料重标定 (2026-11-02,
//                 平台 8~30 取左段; 旧 1.5 出自独立窗口径)
// 排序管线（顺序固定，与插件版一致）: CE 评分序 → 词频融合（融合应用于
//   评分序之上）→ 两码整句满长组优先（开关开启时）→ 稳定排序（失败哨兵
//   分排尾部）。
// CE 位置权重 (与插件版同源, 首项归一规范形; 2026-11-14 默认模型改
//   Qwen2.5-0.5B 后重标定 (1,1.10,0.60)+β14, 用户域 34k + wiki 池化 180k
//   网格, 偶半选→奇半验四半区一致, 见研究库 calibrate_model_05b; 旧
//   (1,1.05,0.45) 为 0.8B v3 值): ce2 判别
//   力最强(上下文契合+词内连贯), ce3 深入词内部降权; 4+ token 词只算前三
//   项——尾部外推证伪删除(λ 0→1 端到端命中率单调递减, λ=0 最优)。
// 参数来源（2026-09-30 用户定案，两版统一）：**只读方案的 llm_rerank 配置节**
//（%APPDATA%\Rime\*.schema.yaml；GUI/接入助手写入，部署期快照）——全局
// %APPDATA%\Rime\llm_rerank.yaml 已取消，与插件版（rime-lua 读同一节）一致：
// 改参数 = 改方案 + 重新部署，不再有 mtime 热重载。2026-08-29 起为显式组件：
// 方案 engine/filters 列出 llm_filter 才参与重排（enabled 默认 false 纯透传）。
// 默认模型路径 = RIME 用户目录根\Qwen...gguf（2026-08-31 用户澄清定案：
// "用户文件夹"= 小狼毫右键的用户文件夹——方案配置所在处，模型直接放根
// 目录、不套子文件夹，与 simplifier 取 user_data_dir 同源；8-27 曾误用
// %USERPROFILE%\gguf_models\）。
// 自定义位置用 llm_rerank model_path 显式指向。
// 注意 Service.deployer().user_data_dir 在引擎启动后才就绪，故不能在
// 静态初始化求值——g_model_path 留空，加载时懒取默认。
// 默认模型 = Chime BI-12L Q4_K_M（2026-12-02 用户定案切换；质量与 0.3B/12L-Q8 打平、
// 生产 CPU 延迟 55.8 vs 144.6ms（kv_unified / 6CE2+6CE3 / 14 线程）、
// 体积 144.5 vs 387MB）。权重由 Chime 官方 MLX 4-bit 反量化后本机重建
// Q4_K_M（Apache-2.0）。
static std::string default_model_path() {
  try {
    return (Service::instance().deployer().user_data_dir /
            "chime12l-q4km.gguf")
        .string();
  } catch (...) {
    return "chime12l-q4km.gguf";
  }
}
static std::string g_model_path;  // 空 = 未配置，load_model 时按默认兜底
static std::string g_loaded_from; // 当前已加载模型来自的路径（变更检测）
// 2026-12-02: 12L 词表（36,864 词级 piece）→ 贪心分词（见 tokenize）
static bool g_tok_greedy = false;
static std::unordered_map<std::string, llama_token> g_pieces;
static bool g_enabled = false;  // CPU only; GPU build retired (not published)
// 触发条件（2026-09-30 起）：编码串是否匹配 code_pattern，**全串匹配**，
// 语义与引擎同 Rime 自身的 speller/auto_select_pattern（boost::regex_match）。
// 取代旧的两个整数键 min_code_len / max_code_len（用户配置面已移除；解析端
// 保留 has_min/max 字段仅为兼容历史方案，本过滤层不再读它们）。
// 默认 ".{4}" = 恰 4 码，与旧默认（min=4, max=0 不限）生产主路径一致。
static const char *kDefaultCodePattern = ".{4}";
static std::string g_code_pattern = kDefaultCodePattern;
static boost::regex g_code_re;          // 编译缓存（llm_apply_params 时重建）
static bool g_code_re_ok = true;        // 模式非法 → false（回退默认成功后仍为 true）
static int g_min_code_len = 4;          // 保留：仅日志/兼容，不再作为用户配置项
static int g_max_code_len = 0;          // 保留：同上（0 = 无上限）
static bool g_sentence_mode = false;  // 整句模式：满覆盖候选进评分窗 (2026-11-22
// 用户定案，取代 two_code_sentence 两码整句满长规则——词长==⌊码长/2⌋ 退役；
// span 判定候选覆盖整个活动段，引擎 lattice 保证简拼/单韵母短码的合法解析
// 共存，两码方案下与旧规则逐位等价)
// 按键内预算纠错（2026-12-11）：低置信键用剩余预算做尾部纠错搜索。
// 2026-12-12 用户令：控制台增加开关（方案 llm_rerank/correction）。**默认关**
// （2026-12-12 真机体感延迟严重 → 关闭 100ms 内纠错层，代码保留）；
// 需要时勾选或 env RIME_LLM_IDLE_CORR=1 打开（0 关）。
static bool g_corr_on = false;
// 整句引擎原生直通（2026-12-06 用户定案）：整句模式取消词频账本（查询/
// bump/账本源招募）与 CE 评分 + 融合分排序 + span 显示序重排——LLM 仅用
// 于 beam 组句与自信前缀，其余候选按引擎原序原范围透传。真机测试「卡」
// 的主因 = 每键 CE 评分 + 150ms 预算等待 + 融合，一并去除。
// RIME_LLM_SENT_FUSION=1 回退旧融合管线（层1+CE+span 显示序）。
static bool g_sent_engine_order = [] {
  const char* e = getenv("RIME_LLM_SENT_FUSION");
  return !(e && e[0] == '1');
}();
// 满覆盖层 beam 排序（2026-12-09 用户令）：整句直通下，满覆盖候选按
// 原生类型分层（span/精确-联想/整读）后，同层内把 LLM beam 到的字词按
// share 名次提前、未命中保持引擎序。零额外推理（只用 beam rank_words）。
// A/B：RIME_LLM_SENT_WORDRANK=0 关（回到纯引擎序）。
static bool g_sent_wordrank = [] {
  const char* e = getenv("RIME_LLM_SENT_WORDRANK");
  return !(e && e[0] == '0');
}();
// script_translator 账本源招募的门（整句模式下账本源关闭，引擎范围回归
// 原生——词频单字不再经缩写边入场）。
bool g_llm_filter_sentence_mode() { return g_sentence_mode; }
// 强制 beam 置顶（2026-12-06 实验旋钮）：短路满覆盖词同台例外（beam_unpinned
// 的两个消费点：beam merge 与显示装配）——对照「存在满覆盖词时不置顶是否
// 真的更好」。默认关 = 现行为；探针/评测用，不发版语义。
static bool g_beam_force_pin = [] {
  const char* e = getenv("RIME_LLM_BEAM_PIN");
  return e && e[0] == '1';
}();

// 前缀软确认（2026-11-24 定案：合并单一路线，取代窗口 A + 句级 B 两路）：
// 唯一 pending 生产者 = 组句（ngram）给文本 + 窗口融合序投票：
//   ① 组句侧：top-20 组句按前导词(lead) 分组做 softmax，P(lead) ≥ 0.95
//      （研究库「组句自信前缀的更本质度量」：同精度下召回比"5 条 lead 全
//      一致"高 51%；阈值 0.90 落进双峰低谷，0.95–0.97 才稳）；
//   ② 窗口侧：该 lead 文本必须是窗口融合序第 1 且 span 对齐（文本一致铁律）；
//   ③ 守卫（2026-11-24 标定，**音节单位**）：确认后剩余 ≥2 音节；单音节
//      lead 例外（剩余 ≥1）。组句句子字数 = 音节数（中文一字一音节）；
//      不用码数——全拼 1 音节 2–6 码、简拼 1 码、双拼 2 码/音节，混拼后
//      码数与音节数无固定关系（旧「≥6 码 / 余 ≥4 码」是拍的，已退役）。
// 挂起后在下一次刷新路径执行 ctx->Select → Segment::Close 截段 → Forward +
// Compose 只重译剩余码（组合区内预确认，不上屏）。开关 = 方案节
// `llm_rerank/ngram_group`（GUI「N-gram 组句候选（含前缀自动确认）」，
// 2026-11-24 用户定案：确认信号只有组句 lead，独立键 prefix_confirm 退役）；
// 环境变量 RIME_LLM_PREFIX_CONFIRM=1 保留为真机实验的强制覆盖。
// θ 与单字倍数已退役（位次门不需要 θ）；组句返回空的窗不再自动确认
//（研究库：该档窗口路径 A 精度仅 56.8%）。
static bool g_prefix_confirm = false;      // 生效值（llm_apply_params 计算）
// 句子 CE（2026-11-30）：隐含在「LLM 重排组句」档（组句 ∧ 无前缀确认）；
// 模式 4（前缀自动选择）不计算。显式覆盖 RIME_LLM_SENT_CE=1|0。
static bool g_sent_ce_on = false;
static bool g_native_sent = false;  // Phase 2 A/B：原生 sentence 作组句/概率源
// CE step1 合批（2026-12-05）：整句模式评分窗 step1 行搭 beam 首位置
// decode。**默认关（2026-12-05 深夜 A/B 判负）**：免费行扩容后 CE decode
// 行已近零（实测 r2=0-4、多数键 r2=0 全 beam-hit 免费、r3=0），合批要省
// 的 step2 地板大半不存在，超集行+抓取反成净增项——PHASE cmp 7980 vs
// 7533ms（+5.9%）、每键 mean +3ms / last-key +7.6ms。代码保留：未来若
// CE 行数回升（ce_cands 调大/长窗）可用 RIME_LLM_CE_MERGE=1 实验启用。
static bool g_ce_merge = []() {
  const char *e = getenv("RIME_LLM_CE_MERGE");
  return e && e[0] == '1';
}();
static bool g_prefix_confirm_env = []() {
  const char *e = getenv("RIME_LLM_PREFIX_CONFIRM");
  return e && std::string(e) == "1";
}();
// 测试钩子（2026-11-23，仅排障）：RIME_LLM_TEST_PREFIX_CONFIRM=1 → 每键在
// 活动段选第一个"只覆盖前缀"的候选（end < 段末），验证 Select → Close 截段
// → Forward + Compose 在 filter 阶段的安全性（不依赖 LLM 评分）
static bool g_test_prefix_confirm = []() {
  const char *e = getenv("RIME_LLM_TEST_PREFIX_CONFIRM");
  return e && std::string(e) == "1";
}();
// 组句 lead 概率阈值（2026-11-24）：P(lead) ≥ 0.95（top-20 softmax）。
// 冒烟/排障可用 RIME_LLM_PREFIX_P 覆盖。
static double g_prefix_confirm_p = []() {
  const char *e = getenv("RIME_LLM_PREFIX_P");
  double v = e ? atof(e) : 0.95;
  return (v >= 0.0 && v <= 1.0) ? v : 0.95;
}();
// 前缀确认绝对置信度门（2026-11-25 研究定案）：窗口融合序第 1 候选的
// **首 token CE**（原始正 CE，小 = 模型认为该词很可能）≤ 阈值；空上文
// （无 CE）用 ngram 句分差 d≥阈值；有效上文 ≤1 字不确认（1 字前缀精度
// 仅 82%）。0 = 关闭（回到 2026-11-24 行为）。环境变量供真机 A/B。
static double g_prefix_ce1 = []() {
  const char *e = getenv("RIME_LLM_PREFIX_CE1");
  if (!e || !*e) return 11.0;
  double v = atof(e);
  return (v >= 0.0 && v <= 1e6) ? v : 11.0;
}();

// 输入闸阈值（2026-11-25 设 30；2026-11-27 放宽 128，与组句检查点上限
// 对齐）：增量组句后逐键成本不再随码长超线性（31–88 字母实测 1.3–3ms/键），
// Collect 30ms 预算 / CE 预算窗也与码长无关。真机被闸码长实测 p50=39 /
// p90=47 / max=54（整句模式打长句是常态）。连续重复 ≥8（code_repeat）
// 独立保留。A/B：RIME_LLM_GATE_LEN=30 回旧行为。
static int g_gate_len = []() {
  const char *e = getenv("RIME_LLM_GATE_LEN");
  if (!e || !*e) return 128;
  int v = atoi(e);
  return (v >= 4 && v <= 100000) ? v : 128;
}();

// ═══ 前缀确认门：LightGBM 模型（2026-11-25 用户定案落地）═══
// 41 个可部署特征（顺序见研究库 eval/calib/export_prefix_gate.py）→
// LightGBM 300 树 / 15 叶 → p̂ ≥ τ 才确认；取代 `P≥0.95 ∧ ce1≤11` 两道
// 手调门（P 仍是特征之一；训练域下界 p≥0.5 保留）。模型表随源码编译内嵌
// （prefix_gate_model.h，研究库 export 子命令生成）。
// A/B：RIME_LLM_PREFIX_MODEL=0 禁用模型（回退 ce1 门）、
// RIME_LLM_PREFIX_TAU 覆盖 τ、RIME_LLM_PREFIX_TABLOCK=0 关 ta 族黑名单。
static bool g_prefix_model_on = []() {
  const char *e = getenv("RIME_LLM_PREFIX_MODEL");
  if (e && *e && atof(e) == 0.0) return false;
  return true;
}();
static double g_prefix_tau = []() {
  const char *e = getenv("RIME_LLM_PREFIX_TAU");
  if (!e || !*e) return kPrefixTau;
  double v = atof(e);
  return (v >= 0.0 && v <= 1.0) ? v : kPrefixTau;
}();
static bool g_prefix_tablock_on = []() {
  const char *e = getenv("RIME_LLM_PREFIX_TABLOCK");
  return !(e && *e && atof(e) == 0.0);
}();
// ═══ 候选侧动态前缀（2026-12-01）═══
// 用户定案：lead 不必是 ngram 的 gram，可以是动态前缀——窗口候选文本 t 与
// top-20 句子前缀匹配，P(t) = 以 t 开头的句子质量份额。**不用 CE 序挑确认
// 目标**（CE 求和偏短词）；每个候选由 LightGBM 输出 q = P(真值以 t 开头)，
// 决策 = q ≥ τ 的候选里取**最长**（同长取 q 大）。特征 59 维（含 l_syl /
// t_rank_ce / n_elig / is_longest / support_share / p_ratio / rem_syl）。
// 开关 = 方案节 `llm_rerank/prefix_dyn`；环境变量 RIME_LLM_PREFIX_DYN 覆盖，
// RIME_LLM_PREFIX_DYN_TAU 覆盖 τ。旧 lead 路径保留（开关关 = 行为不变）。
static bool g_prefix_dyn = false;
static double g_prefix_dyn_tau = []() {
  const char *e = getenv("RIME_LLM_PREFIX_DYN_TAU");
  if (!e || !*e) return kDynPrefixTau;
  double v = atof(e);
  return (v >= 0.0 && v <= 1.0) ? v : kDynPrefixTau;
}();
// 整句词频归因 A/B（2026-11-26）：RIME_LLM_SENTENCE_ATTR=0 关闭——commit
// 回退旧行为（整句键入账）。插件版同钩子 = _G.llm_sentence_attr=false。
static bool g_sentence_attr_on = []() {
  const char *e = getenv("RIME_LLM_SENTENCE_ATTR");
  return !(e && *e && atof(e) == 0.0);
}();

// ta 族（先验可论证的结构性同音歧义；研究库 2026-11-25：40 触发 13 错，
// 真实用户域 8/10 = 80%；禁用后整体 +0.07~0.08pp、user 域 +0.55pp）
static bool PrefixTaBlocked(const std::string &lead) {
  static const char *kTa[] = {"他", "它", "她", "他们", "它们", "她们"};
  for (const char *t : kTa)
    if (lead == t) return true;
  return false;
}

// 字频表（模型文件自带；8421 字 → 首次访问建 unordered_map，一次 ~1ms）
static float PrefixCharFreq(const std::string &ch) {
  static const std::unordered_map<std::string, float> m = []() {
    std::unordered_map<std::string, float> t;
    t.reserve((size_t)kPrefixFreqN * 2);
    for (int i = 0; i < kPrefixFreqN; i++)
      t.emplace(kPrefixFreqChar[i], kPrefixFreqLog[i]);
    return t;
  }();
  auto it = m.find(ch);
  return it == m.end() ? -13.0f : it->second;
}

// 树推理（平坦数组，节点下标 1-based/树内；全局 = off + local−1）
static double PrefixModelScore(const double *x) {
  double s = 0.0;
  for (int t = 0; t < kPrefixTreeN; t++) {
    const int off = kPrefixTreeOff[t];
    int node = off;                        // 0-based 全局下标（local 1）
    while (kPrefixF[node] != 0) {
      const int f = kPrefixF[node] - 1;
      node = off +
             (x[f] <= kPrefixT[node] ? kPrefixL[node] : kPrefixR[node]) - 1;
    }
    s += kPrefixV[node];
  }
  if (s > 35.0) return 1.0;
  if (s < -35.0) return 0.0;
  return 1.0 / (1.0 + std::exp(-s));
}

// 候选侧动态前缀门（2026-12-01）：76 特征，另一份模型表（前缀 kDynPrefix*，
// 与研究库 eval/lgb/prefix_dyn_gate_model.h 同源，符号已改名避免与旧表冲突）。
static double DynPrefixModelScore(const double *x) {
  double s = 0.0;
  for (int t = 0; t < kDynPrefixTreeN; t++) {
    const int off = kDynPrefixTreeOff[t];
    int node = off;
    while (kDynPrefixF[node] != 0) {
      const int f = kDynPrefixF[node] - 1;
      node = off + (x[f] <= kDynPrefixT[node] ? kDynPrefixL[node]
                                              : kDynPrefixR[node]) - 1;
    }
    s += kDynPrefixV[node];
  }
  if (s > 35.0) return 1.0;
  if (s < -35.0) return 0.0;
  return 1.0 / (1.0 + std::exp(-s));
}

static double DynPrefixCharFreq(const std::string &ch) {
  static const std::unordered_map<std::string, double> m = []() {
    std::unordered_map<std::string, double> t;
    t.reserve((size_t)kDynPrefixFreqN * 2);
    for (int i = 0; i < kDynPrefixFreqN; i++)
      t.emplace(kDynPrefixFreqChar[i], kDynPrefixFreqLog[i]);
    return t;
  }();
  auto it = m.find(ch);
  return it == m.end() ? -13.0 : it->second;
}

// 词表（2026-12-01 新增特征 in_dict / dict_lf）：FNV-1a 32 位哈希 + 二分。
// 表由研究库 export_prefix_gate.py 生成（按哈希升序、已去重），与研究侧
// fnv1a32 逐字节一致；词表 = 万象词频 top20k（截断实验：与全量 2.18M 同效）。
static uint32_t DynPrefixHash32(const std::string &s) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < s.size(); i++) {
    h ^= (uint32_t)(unsigned char)s[i];
    h *= 16777619u;
  }
  return h;
}

static bool DynPrefixWordLog(const std::string &w, double *out) {
  const uint32_t h = DynPrefixHash32(w);
  int lo = 0, hi = kDynPrefixWordN - 1;
  while (lo <= hi) {
    const int mid = (lo + hi) / 2;
    const uint32_t v = kDynPrefixWordHash[mid];
    if (v == h) {
      *out = kDynPrefixWordLog[mid];
      return true;
    }
    if (v < h)
      lo = mid + 1;
    else
      hi = mid - 1;
  }
  return false;
}

// 动态前缀对拍导出（2026-12-01）：RIME_LLM_PREFIX_DYN_DUMP = 文件路径 →
// 每个窗一行 dynraw（原始输入：窗口/候选池/CE/组句）+ 每候选一行 dynpfx
// （76 维特征 + q）。研究库 eval/calib/dyn_pfx_parity.py 用它逐特征对拍
// C++ 与训练侧 builder。未设变量 = 零开销。
static std::string dyn_sanitize(const std::string &s) {
  std::string o = s;
  for (char &c : o)
    if (c == '|' || c == ';' || c == ':' || c == '\t' || c == '\n' ||
        c == '\r')
      c = '?';
  return o;
}
static FILE *dyn_dump_file() {
  static FILE *fp = []() -> FILE * {
    const char *p = getenv("RIME_LLM_PREFIX_DYN_DUMP");
    if (!p || !*p) return nullptr;
    return fopen(p, "a");
  }();
  return fp;
}

// ── 输出字形门 ──────────────────────────────────────────────────────
// 2026-12-03：N-gram 组句已退役（整句模式只保留 LLM beam），组句开关与
// 引擎/资产/缓存全部删除；g_ngram_group 恒 false 仅作历史引用占位。
static bool g_ngram_group = false;
// 输出字形门（2026-11-23 晚修）：filters 里确有 simplifier（且非 s2t 反向）
// = 方案输出简体。旧判据只认 simplifier/option_name 非空，把朙月这类
// **无 option_name 的恒转换**方案误判成繁体——真机报障根因（组句静默关闭
// → 单字前缀确认结构上永不触发）。
static bool g_simplified_scheme = false;
static std::string g_simplifier_option;  // simplifier/option_name（空 = 恒转换）
struct NgramGenInfo {   // 组句候选的附加信息（对齐 text）
  std::string lead;     // 前导词（beam 分词的第一词）
  int lead_end = 0;     // 前导词覆盖到的 code 偏移
  double score = 0.0;   // ngram 分（调试用）
};
struct PendingConfirm {
  bool valid = false;
  std::string input;    // 活动段切片（判定时的 code）
  size_t seg_start = 0; // 活动段在原始 input 中的起点
  std::string text;     // 待确认候选文本
  size_t end_pos = 0;   // 候选覆盖到的码位置（< 段末）
  int tries = 0;        // 重试计数（可重试失败上限，2026-11-24）
};
static PendingConfirm g_pending_confirm;
static std::mutex g_pending_confirm_mu;
// 2026-11-30 修（简拼压力测试）：提交/重置时必须丢弃挂起确认——否则上一次
// 组合的 pending 会跨组合重试，把旧组合的候选/段状态带进下一个码
// （真机表现：pfx 截短到 tq 后空格不提交，随后 1–2 例 few_candidates/旧 final）。
static void ClearPendingConfirm() {
  std::lock_guard<std::mutex> lk(g_pending_confirm_mu);
  g_pending_confirm.valid = false;
}
static bool g_in_confirm = false;  // 防重入（Select → Compose → Apply 递归）
// [整句词频归因]（2026-11-26）显示句的组句词路径环形表（cap 16）——Apply
// 注入时登记（text+code 双键，code = 该窗活动段切片 input_），OnCommit
// 归因时按「段文本+段码」取回切词。engine thread only（Apply/OnCommit
// 同线程，与 g_last_window 同契约）。
struct NgPathRec {
  std::string text;
  std::string code;
  std::vector<std::pair<std::string, int>> words;  // (词, 段码内偏移 end)
};
static std::vector<NgPathRec> g_ng_paths;
// 用户词频对数融合 (2026-09-02): fused = score + β·log(1+eff), β **内置常数**
// (2026-11-05 标定产物退出用户配置面——用户没有标定能力, 与 kFreqTau 同待遇;
//  **2026-11-14 默认模型改 Qwen2.5-0.5B 后重标定** β=14 + kCeW (1.0,1.10,
//  0.60), 用户域 34k + wiki 池化 180k 网格, 偶半选→奇半验四半区一致, 见
//  研究库 calibrate_model_05b; 旧 β=12/(1.05,0.45) 为 0.8B v3 六维值)
static double g_freq_beta = 14.0;
// CE 位置权重（唯一真源）。**2026-12-07 用户令：字词/整句统一 CE1-3 +
// 尾长项（CE4 已去）**：
//   L = c1 + w2·c2 + w3·c3 + w_tail·max(0, ntok-3)
// 历史：2026-12-03 起字词算 CE1-4（kCeW[3]=0.45，标定 12L Q4 pdsp wiki
//   60k 双半 OOF wrong 3.467%→3.433%，增益噪声级存档；w4 主要救 4-token
//   真值 21.09%→18.4%）；w_tail 0.1~0.8 无显著差（长真值样本仅 ~150）。
//   luna 冷账本子集最优偏低仅形状参考。kCeW[3] 保留 = Step4 死代码与
//   协议 v9 ce4 字段兼容（ce_steps=3 时恒 NaN → 协议空串）。
static constexpr double kCeW[4] = {1.0, 1.10, 0.60, 0.45};
static constexpr double kCeTailW = 0.20;

// LTR 扩展特征（2026-12-10 用户令：按旧自动前缀确认的 76 维研究补特征）。
// 前 kLtrFeatBase 个 = 现役 36 维（顺序不动，旧模型 kLtrScore 直接复用）；
// 之后 kLtrExtN 个为新增（CE 分量/句前缀质量/beam share/同终点 CE 分布）。
// dump 与推理同源：x[kLtrFeatBase + k] = xe[k]，模型重训后 kLtrFeatN 覆盖全量。
static constexpr int kLtrFeatBase = 36;
static constexpr int kLtrExtN = 35;
static constexpr int kLtrFeatExtN = kLtrFeatBase + kLtrExtN;

// debug_fusion 诊断 (2026-09-03 插件版先行、本文件移植): true = 逐块记录
// 评分→词频融合→词长加成全过程写 rime_llm_debug.txt (与插件版同名同格式;
// 差异: commit 行无码字段 — OnCommit 只收到上屏文本; reset 行按代次触发,
// 无法区分具体编辑键)。默认 false, 关闭时仅一次 bool 读零开销。
static bool g_debug_fusion = false;
// 形码方案（2026-12-08 用户定案，GUI 勾选）：词典侧繁→简归一化关闭、
// 异形词表关闭。程序无法自动识别方言/形码（编码都是字母串），由用户声明。
static bool g_xingma = false;
// COM 文档模型光标上文旁路开关 (2026-09-10 WPS 实验移植, 默认开; 定义与
// 模块见下方 comctx 节 / 消费点 GetContextTextPair)。2026-09-29 定案删
// com_context 配置项（两版同步）：旁路无常关配置，排障直接改此值重编。
static bool g_com_ctx_enabled = true;
static int g_min_tokens = 1;
static int g_max_ctx_tokens = 20;  // 2026-11-19: 0.6B ctx*=20（旧 10 为 0.5B 时代值）
static int g_n_threads = 4;        // default = GGML_DEFAULT_N_THREADS; override via cpu_cores

static void log_msg(const char *fmt, ...);    // defined below (fwd decl)
static void log_error(const char *fmt, ...);  // defined below (fwd decl)
static void write_m(const char *reason);      // defined below (fwd decl)
static void commit_stack_refund_or_clear(const char *reason);  // fwd decl
                                                              // (回撤退款)
static std::vector<llama_token> tokenize(const char *text);  // fwd decl
static double cross_entropy(const float *logits, int vs, int target_id);  // fwd decl
static std::string ConfirmedPrefixText(Context *ctx);  // fwd decl（前缀确认）

// KV 容量（2026-11-23 第②段：128 → 512，与插件版同值）。3-token 路径只需
// 11 seq × (ctx 20 + cand 2) = 242；整句 CE 路径需 1 × ctx + n × (ctx + 48)
// （n ≤ 6 候选、ctx ≤ 20 → ≈ 310）。512 两者都够，且整句 CE 与 3-token
// 共用同一 context/seq0/prep（合并收益：省掉每次一条重复的 ctx forward +
// O(vocab) 归一化）。历史 128 为 3-token 单独口径（64 时 S2 恒 ~100ms）。
static int g_n_ctx = 2048;
static int g_n_seq_max = 64;       // template seq 0 + worker seqs（CE1-3 前缀
                                   //   树 ≤ 2×16 行 + seq0；2026-12-07 起）
static int g_ce_cands = 32;        // 进入 CE 的候选数（层 1 序前 N；2026-12-10
                                   //   用户令：固定 20 行/步，退出配置面；
                                   //   2026-12-13 用户令：**与整句同步 32**——
                                   //   整句补算队列帽 32（SENT_CE_MAXQ），
                                   //   字词窗对齐同量，CE1-3 三步）
static int g_sent_beam = 4;        // 组句束宽（2026-12-07 sent_beam 配置项；
                                   //   仅整句模式消费，钳 [4,8]；默认 4 =
                                   //   2026-12-13 用户令，原 6（12-07 定案））

// ==== 参数来源（2026-09-30 用户定案：两版统一回归 Rime 原生做法）====
// **只读方案 schema.yaml 的 llm_rerank: 配置节**（部署期快照 Apply/Initialize）。
// 全局 %APPDATA%\Rime\llm_rerank.yaml 层**已取消**：与插件版一样，配置写在
// 方案里、改完由 GUI 触发重新部署（enabled / model_path 变更随之生效）。
// 旧键 min_code_len / max_code_len / min_tokens 仍解析（兼容历史方案），
// 但不再参与判定（触发条件 = code_pattern；最少上文 token 恒 1）。
struct LlmParamSet {
  bool has_enabled = false;      bool enabled = false;
  bool has_min_code_len = false; int min_code_len = 4;   // 旧键：解析保留、不再生效
  bool has_max_code_len = false; int max_code_len = 0;   // 旧键：解析保留、不再生效
  bool has_code_pattern = false; std::string code_pattern;  // 2026-09-30 新键
  bool has_sentence = false;     bool sentence_mode = false;
  bool has_ngram_group = false;   bool ngram_group = false;     // 2026-11-23 第②段
  // 2026-12-01 Phase 2：原生 sentence 作为组句/概率源（默认关，A/B 用）
  bool has_native_sent = false;   bool native_sent = false;
  // 2026-12-01：候选侧动态前缀（默认关；开 = 取代旧 lead 门）
  bool has_prefix_dyn = false;    bool prefix_dyn = false;
  // 前缀自动确认（2026-11-30 恢复独立键）：缺省 = 跟随 ngram_group（旧方案
  // 不写该键 → 行为不变）；GUI 四种模式靠它区分「组句」与「组句+前缀确认」。
  bool has_prefix_confirm = false; bool prefix_confirm = true;
  // freq_beta 字段已删（2026-11-05 退出用户配置面）→ g_freq_beta 内置常数
  bool has_min_tokens = false;   int min_tokens = 1;
  bool has_max_tokens = false;   int max_tokens = 20;  // 2026-11-19: 0.6B ctx*=20
  bool has_max_cand = false;     int max_cand = 6;     // 旧键（不再生效）
  // 2026-12-03：CE 口径改为「层 1 序前 N 个候选算完整 CE1-3」；
  // 2026-12-10 用户令：字词模式固定 20 行/步（CE2+CE3 两步），退出配置面
  // → 方案残留 ce_cands 旧行读取端忽略，恒 20。
  bool has_ce_cands = false;     int ce_cands = 10;   // 旧键：解析保留、不再生效
  // 2026-12-07：组句束宽 sent_beam（仅整句模式消费，直通后唯一 LLM 成本）。
  bool has_sent_beam = false;    int sent_beam = 4;
  bool has_cpu_cores = false;    int cpu_cores = 4;
  bool has_debug_fusion = false; bool debug_fusion = false;
  // 2026-12-08：形码方案（用户勾选）——词典不做繁→简归一化、不套异形词表。
  // 方言类/全拼类/带调全拼类共用异形词表并开 T2S；形码繁简字形码不同，二者皆关。
  bool has_xingma = false;       bool xingma = false;
  // 2026-12-12 用户令：按键内纠错开关（控制台「整句纠错」，**默认关**；仅音码
  // 整句消费）。env RIME_LLM_IDLE_CORR=0/1 覆盖。
  bool has_correction = false;   bool correction = false;
  bool has_model_path = false;   std::string model_path;
};
static LlmParamSet g_schema_params;  // 方案 llm_rerank 节快照（部署期固定）
static void load_model_async();      // fwd decl（定义在下方）

static void llm_apply_params() {
  const LlmParamSet &s = g_schema_params;
  g_enabled = s.has_enabled ? s.enabled : false;
  // 整句模式先于 code_pattern 读取（2026-11-22 锁定编码匹配要用）
  g_sentence_mode = s.has_sentence ? s.sentence_mode : false;
  // 2026-12-03 统一整句模式：LLM beam 取代 ngram 组句/句子 CE/前缀自动
  // 确认/动态前缀/原生 sentence。整句模式下这几个旧能力一律关闭（旧方案
  // 残留键读取端忽略），字词模式行为不变。
  g_ngram_group = false;
  g_prefix_confirm = false;
  g_native_sent = false;
  g_prefix_dyn = false;
  g_sent_ce_on = false;
  if (!g_sentence_mode) {
    // 字词模式：旧键不参与任何逻辑（保留解析仅为兼容历史方案）。
  }
  // 触发条件：code_pattern。空串 = 不限制（总是匹配）。
  // 整句模式锁定编码匹配（2026-11-22 用户定案）：sentence_mode on 时
  // 恒 '.{2,}'（2 码起参与重排）——方案节该行读取端忽略（手改 yaml 也
  // 不生效）；off 时方案节值生效
  g_code_pattern = s.has_code_pattern ? s.code_pattern : kDefaultCodePattern;
  if (g_sentence_mode)
    g_code_pattern = ".{2,}";
  g_code_re_ok = true;
  if (!g_code_pattern.empty()) {
    try {
      g_code_re = boost::regex(g_code_pattern);
    } catch (const std::exception &e) {
      log_error("code_pattern invalid ('%s': %s) -> fallback '%s'",
              g_code_pattern.c_str(), e.what(), kDefaultCodePattern);
      g_code_pattern = kDefaultCodePattern;
      try {
        g_code_re = boost::regex(g_code_pattern);
      } catch (...) {
        g_code_re_ok = false;  // 默认模式都编不过（理论上不会）→ 全部透传
      }
    }
  }
  // 旧键 min/max_code_len 仍解析（兼容历史方案），但**不再参与触发判定**；
  // 仅保留数值以免日志/兼容字段为空。
  g_min_code_len = s.has_min_code_len ? s.min_code_len : 4;
  g_max_code_len = s.has_max_code_len ? s.max_code_len : 0;
  // g_freq_beta 恒为内置常数（2026-11-05 退出用户配置面，不再从方案读取；
  // 方案残留 freq_beta 旧行忽略，保存时由 GUI 剥除）
  g_debug_fusion = s.has_debug_fusion ? s.debug_fusion : false;
  // 形码（2026-12-08 用户定案）：码由字形派生 → 关词典 T2S 归一化、关异形词表。
  g_xingma = s.has_xingma ? s.xingma : false;
  // 按键内纠错开关（2026-12-12）：方案缺键 = **默认关**（体感延迟优先）；
  // env RIME_LLM_IDLE_CORR 显式 0/1 覆盖（A/B 用，控制台开关优先于缺省）。
  g_corr_on = s.has_correction ? s.correction : false;
  if (const char *e = getenv("RIME_LLM_IDLE_CORR"); e && *e)
    g_corr_on = (e[0] != '0');
  // g_com_ctx_enabled 不再读配置（2026-09-29 删 com_context 配置项）——
  // 保持定义处 true，排障改代码重编
  g_min_tokens = s.has_min_tokens ? s.min_tokens : 1;
  g_max_ctx_tokens = s.has_max_tokens ? s.max_tokens : 20;
  // ce_cands 语义（2026-12-10 用户令）：字词模式 CE 固定行数/步（CE1 免费
  // 来自 ctx 根行）——候选数退出用户配置面，控制台已删该项；方案残留
  // ce_cands 旧行读取端忽略。整句直通不消费本值（自由 CE 走路径前缀/根
  // 行）。2026-12-13 用户令：**与整句补算队列帽同步 32**（CE1-3 三步，
  // 每步批 decode 成本与行数弱相关，20→32 增量成本低）。
  g_ce_cands = 32;
  if (g_ce_cands < 1) g_ce_cands = 1;
  if (g_ce_cands > 32) g_ce_cands = 32;
  // 组句束宽（2026-12-07 sent_beam 配置项，用户定案 4-8）：方案缺键回落
  // env RIME_LLM_SENT_BEAM（A/B 旋钮，合法域 1-32）→ 4（2026-12-13 用户令
  // 默认 4，原 6）。raw 钳 [1,32] 在 Beam::SetBeam；config 层在此钳 [4,8]。
  // 消费在 Beam::SetBeam（Init 调用点后），增量缓存键 cache.beam 使变宽
  // 自动冷跑。
  g_sent_beam = s.has_sent_beam ? s.sent_beam
              : [] {
                const char *e = getenv("RIME_LLM_SENT_BEAM");
                if (!e || !*e) return 4;
                int v = atoi(e);
                return (v >= 1 && v <= 32) ? v : 4;
              }();
  if (g_sent_beam < 4) g_sent_beam = 4;
  // 上限 32（2026-12-13）：束宽扫描实验 b12/b16 用；GUI 参数行仍钳 [4,8]，
  // 生产默认 4 不变。
  if (g_sent_beam > 32) g_sent_beam = 32;
  g_n_threads = s.has_cpu_cores ? s.cpu_cores : 4;
  // cap threads at hardware cores: 低核机器不应超订（变慢 + 每线程额外内存）
  unsigned hw = std::thread::hardware_concurrency();
  if (hw > 0 && (unsigned)g_n_threads > hw)
    g_n_threads = (int)hw;
  g_model_path = s.has_model_path ? s.model_path : default_model_path();
}

static void unload_model();  // 定义在后（enabled 关闭/路径变更时卸载，前置声明）

// 2026-12-03：N-gram 组句器（万象 .gram + 词库）已整体退役——整句模式
// 只保留 LLM beam。llm_ngram.cc 已从构建移除；本文件只保留 llm_ngram.h
// 的 Sentence::Word 类型给音节化辅助函数用（显示/Tab 仍需词边界）。

// ============================================================
// commit-history fallback state (engine thread only: OnCommit sink
// callback and Apply both run on the engine thread, no lock needed)
// ============================================================
static std::string g_fallback_buffer;  // session committed texts
static int g_fallback_gen_seen = 0;    // consumed reset generation

// 受限窗口粘性降级 (2026-08-18 八轮, 用户决策; 2026-09-11 简化定案):
// lagging 命中一次即标记本窗口"受限" (WPS 类应用 TSF 只暴露最近
// composition), 之后整窗只用历史上文——受限 store 快照不跟光标走
//（格内鼠标移位后首词拿到旧光标尾巴, 真机定局实验）, TSF 永不直接
// 消费。标记留存: reset 后仍处 Office 前台（WPS 内部 DocumentMgr 切换
// ——格/标签移动、编辑键）仅清历史、保留受限; 离开 Office 前台（真切
// 窗）才清除重评。鼠标移动 = reset 语义: focus:switch（WPS 格/标签）+
// 新鲜送达非历史尾部（同窗内无 DocumentMgr 切换的移动, 仅作事件信号）。
// engine thread only (同上)。
static bool g_ctx_limited = false;
static int g_limited_gen_seen = 0;

// ============================================================
// COM 文档模型光标上文旁路 (2026-09-10 WPS 实验移植; 探针源码 =
// scripts/probe_wps_ctx.cpp; 定案与真机数据 memory/wps-context-
// investigation.md 十一节)。WPS 文档正文只在自绘画布 (TSF store 只有
// composition), 但 COM 文档模型可读: WPS 12.1 实测文档打开即注册 ROT
// (打字前台态可用, 无微软 KB238610 失焦坑), ActiveWindow.Selection 前
// 64 字读链稳态 ~5.5ms (6 跳 IDispatch), 24/24 拍逐词跟随。
//
// 消费语义 (见 GetContextTextPair): 仅粘性降级 (g_ctx_limited, WPS 类
// 应用) 场景 — COM 缓存新鲜 → {com_text, "com"} (徽章仍 AI·TSF);
// 失败/过期/总开关关（代码级，见 g_com_ctx_enabled）→ 原 {hist, "rime"}
// (八轮方案零改动)。
// 好应用零开销: 线程懒启动 (首次降级命中才起), 前台 Office 才读 +
// 未附着 500ms 快速重试 / 附着后 2s 周期 (与插件版同款; 2026-09-11
// 审查发现历史 backoff 指数退避为死变量——附着成功即复位, 稳态实际
// 500ms 轮询, 已删并归位 2s)。COM 只在旁路线程调用 (STA 出站调用无需
// 消息泵, probe 实测背书); 引擎线程仅经 mutex 读缓存快照。
// ============================================================
#ifdef _WIN32
namespace comctx {

static std::mutex g_mu;             // guards g_text/g_stamp/g_title
static std::string g_text;          // UTF-8 caret-preceding text
static unsigned long long g_stamp = 0;   // GetTickCount64() of last good read
static std::wstring g_title;        // 发布时的前台标题（消费端指纹）

static std::mutex g_cv_mu;
static std::condition_variable g_cv;
static std::atomic<bool> g_kick{false};
static std::atomic<bool> g_started{false};

// 前台 Office 判定（2026-09-10 定案取代 lagging 后果判定做 COM 消费门控;
// 2026-09-11 扩展演示）: OpusApp 同属 MS Word（开发代号 Opus）与 WPS 文字
//（复刻 Word 窗口体系）; PP12FrameClass 同属 MS PowerPoint（2010+）与
// WPS 演示（实测 12.1.0.28505）→ 两个类名圈定"文字 + 演示"。输入法跟前台
// 焦点走, GetForegroundWindow 即打字处（候选窗不抢前台）。引擎线程每键
// 调用, 微秒级。表格 XLMAIN（复刻 Excel）刻意不含——单元格编辑态 COM
// 盲区（Office 系通病: 编辑态对象模型挂起、无 Selection.Start 等价物）,
// 输入法打字恰在盲区, 落 TSF/历史兜底。
enum class OfficeKind { NONE, WRITER, PPT };
static OfficeKind foreground_office() {
  HWND fg = GetForegroundWindow();
  if (!fg)
    return OfficeKind::NONE;
  wchar_t cls[64];
  if (GetClassNameW(fg, cls, 64) <= 0)
    return OfficeKind::NONE;
  if (wcscmp(cls, L"OpusApp") == 0)
    return OfficeKind::WRITER;
  if (wcscmp(cls, L"PP12FrameClass") == 0)
    return OfficeKind::PPT;
  return OfficeKind::NONE;
}

// ---- IDispatch 精简封装 (与探针同款; 错误只返回 hr, 调用方决策) ----
static HRESULT disp_invoke(IDispatch *obj, const wchar_t *name, WORD flags,
                           DISPPARAMS *pdp, VARIANT *ret) {
  DISPID dispid = 0;
  HRESULT hr = obj->GetIDsOfNames(IID_NULL, (LPOLESTR *)&name, 1,
                                   LOCALE_USER_DEFAULT, &dispid);
  if (FAILED(hr))
    return hr;
  VariantInit(ret);
  return obj->Invoke(dispid, IID_NULL, LOCALE_USER_DEFAULT, flags, pdp, ret,
                     nullptr, nullptr);
}
static HRESULT disp_get(IDispatch *obj, const wchar_t *name, VARIANT *ret) {
  DISPPARAMS dp;
  ZeroMemory(&dp, sizeof(dp));
  return disp_invoke(obj, name, DISPATCH_PROPERTYGET, &dp, ret);
}

// BSTR → UTF-8（文字/演示两条读链共用；失败时 out 不变返回 false）
static bool bstr_to_utf8(BSTR s, std::string &out) {
  if (!s)
    return false;
  int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 0)
    return false;
  out.resize(n - 1);
  if (n > 1)
    WideCharToMultiByte(CP_UTF8, 0, s, -1, &out[0], n, nullptr, nullptr);
  return true;
}

static void wlower(wchar_t *s) {
  for (; *s; ++s)
    if (*s >= L'A' && *s <= L'Z')
      *s = *s + 32;
}

// 文档名 ⊂ 前台标题校验（WPS 统一标签页防串档，2026-09-11 真机两轮定案）：
// WPS 多组件标签共用单一框架窗口，前台类名恒为 OpusApp（实测演示标签激活
// 仍 OpusApp、标题变"演示文稿1 - WPS Office"）——类名门控区分不了活动
// 组件。帧标题随活动标签文档名变，组件模型的 ActiveDocument.Name /
// ActivePresentation.Name 固定指本组件自己的活动文档：名字（全名与去
// 扩展名两种形态）都不在前台标题中 = 活动标签是另一组件（或前台是微软
// Office 而后台 WPS 同开），本组件读出的文本不属于当前光标处，判
// TAB_IDLE 落 TSF/历史。锚点不可用 Window.Caption——实测带修改标记尾缀
// " *" 且无扩展名剥不掉（"文字文稿1 *" ⊄ "文字文稿1 - WPS Office"）恒
// 误杀。名字取不到/去扩展名后过短（单字符易误配）→ 保守放行。
static bool name_matches_fg_title(const VARIANT &vname) {
  if (vname.vt != VT_BSTR || !vname.bstrVal || !*vname.bstrVal)
    return true;
  wchar_t full[128] = {0}, stem[128] = {0};
  const wchar_t *base = wcsrchr(vname.bstrVal, L'\\');
  base = base ? base + 1 : vname.bstrVal;
  wcsncpy_s(full, base, _TRUNCATE);
  wcsncpy_s(stem, base, _TRUNCATE);
  wchar_t *dot = wcsrchr(stem, L'.');
  if (dot && dot != stem)
    *dot = 0;
  if (wcslen(stem) < 2)
    return true;
  HWND fg = GetForegroundWindow();
  wchar_t title[256] = {0};
  if (!fg || GetWindowTextW(fg, title, 256) <= 0)
    return true;  // 标题取不到（罕见），保守放行
  wlower(full);
  wlower(stem);
  wlower(title);
  return wcsstr(title, full) != nullptr || wcsstr(title, stem) != nullptr;
}

enum class ReadResult {
  OK,
  NO_DOC,
  DEAD,
  TAB_IDLE
};  // NO_DOC: 无文档(保留引用) / DEAD: RPC 断(WPS 退出) / TAB_IDLE:
    // 附着正常但活动标签非本组件（WPS 统一标签页串档拦截）

// 活动标签判定（不依赖文件名，2026-09-11 三轮真机定案）：文字组件视图
// 窗口（_WwB 类，ActiveWindow.Hwnd）的根窗口 == 前台窗口 && 视图可见
// = 文字标签/文字窗口活动。统一标签页：视图随活动标签显隐（实测即时
// 翻转）；多独立窗口：视图都可见，但只有活动窗口的根 == 前台（他窗/
// 他应用前台时根不等——微软 Word 前台场景由此天然排除，无需名字）。
// 句柄取不到 = UNKNOWN（回落名字校验兜底）。
enum class TabActive { YES, NO, UNKNOWN };
static TabActive writer_tab_active(IDispatch *app_w) {
  if (!app_w)
    return TabActive::UNKNOWN;
  VARIANT vwin, vh;
  VariantInit(&vwin); VariantInit(&vh);
  long long h = 0;
  if (SUCCEEDED(disp_get(app_w, L"ActiveWindow", &vwin)) &&
      vwin.vt == VT_DISPATCH && vwin.pdispVal &&
      SUCCEEDED(disp_get(vwin.pdispVal, L"Hwnd", &vh))) {
    if (vh.vt == VT_I4)
      h = vh.lVal;
    else if (vh.vt == VT_I8)
      h = vh.llVal;
    else if (vh.vt == VT_R8)
      h = (long long)vh.dblVal;
  }
  VariantClear(&vwin); VariantClear(&vh);
  if (!h)
    return TabActive::UNKNOWN;
  HWND root = GetAncestor((HWND)(LONG_PTR)h, GA_ROOT);
  HWND fg = GetForegroundWindow();
  if (!root || !fg)
    return TabActive::UNKNOWN;
  if (root != fg)
    return TabActive::NO;
  return IsWindowVisible((HWND)(LONG_PTR)h) ? TabActive::YES : TabActive::NO;
}

// ---- 演示读链（WPP/PowerPoint，2026-09-11 本机实测验证）----
// app.ActiveWindow.Selection.Type==3(文本编辑) 时：start = TextRange.Start
//（框内 1-based 偏移）；前文 = ShapeRange.TextFrame.TextRange.Characters(
// start-len, len).Text（len = min(64, start-1)）。Type!=3 → NO_DOC
//（形状/幻灯片选择态）。表格 XLMAIN 不在此链（编辑态盲区）。
static ReadResult ppt_read_chain(IDispatch *app, std::string &out,
                                 TabActive wta) {
  VARIANT vwin, vsel, vtype, vstart, vshape, vframe, vrng, vtxt;
  VARIANT vpres, vname;
  VariantInit(&vwin); VariantInit(&vsel); VariantInit(&vtype);
  VariantInit(&vstart); VariantInit(&vshape); VariantInit(&vframe);
  VariantInit(&vrng); VariantInit(&vtxt);
  VariantInit(&vpres); VariantInit(&vname);
  auto vt_ok = [](const VARIANT &v) {
    return v.vt == VT_DISPATCH && v.pdispVal;
  };
  HRESULT hr;
  auto cleanup = [&]() {
    VariantClear(&vwin); VariantClear(&vsel); VariantClear(&vtype);
    VariantClear(&vstart); VariantClear(&vshape); VariantClear(&vframe);
    VariantClear(&vrng); VariantClear(&vtxt);
    VariantClear(&vpres); VariantClear(&vname);
  };
  // 串档拦截①：文字视图判定活动 = 活动标签必是文字（演示/表格都不是）
  if (wta == TabActive::YES) {
    cleanup();
    return ReadResult::TAB_IDLE;
  }
  if (FAILED(hr = disp_get(app, L"ActiveWindow", &vwin)) || !vt_ok(vwin)) {
    cleanup();
    if (hr == DISP_E_EXCEPTION)
      return ReadResult::NO_DOC;
    return ReadResult::DEAD;
  }
  // 串档拦截②：演示无窗口句柄（WPP Window.Hwnd/HWND 均空，实测），
  // 名字校验是演示链主判据——挡表格标签/微软 Office 前台；同基名文档
  // 场景由拦截①的 wta 覆盖
  if (FAILED(hr = disp_get(app, L"ActivePresentation", &vpres)) ||
      !vt_ok(vpres)) {
    cleanup();
    if (hr == DISP_E_EXCEPTION)
      return ReadResult::NO_DOC;
    return ReadResult::DEAD;
  }
  disp_get(vpres.pdispVal, L"Name", &vname);
  if (!name_matches_fg_title(vname)) {
    cleanup();
    return ReadResult::TAB_IDLE;
  }
  if (FAILED(hr = disp_get(vwin.pdispVal, L"Selection", &vsel)) ||
      !vt_ok(vsel) ||
      FAILED(hr = disp_get(vsel.pdispVal, L"Type", &vtype)) ||
      vtype.vt != VT_I4) {
    cleanup();
    if (hr == DISP_E_EXCEPTION)
      return ReadResult::NO_DOC;
    return ReadResult::DEAD;
  }
  if (vtype.lVal != 3) {  // ppSelectionText = 3：非文本编辑态
    cleanup();
    return ReadResult::NO_DOC;
  }
  ReadResult res = ReadResult::OK;
  do {
    if (FAILED(hr = disp_get(vsel.pdispVal, L"TextRange", &vrng)) ||
        !vt_ok(vrng) ||
        FAILED(hr = disp_get(vrng.pdispVal, L"Start", &vstart)) ||
        vstart.vt != VT_I4) {
      res = (hr == DISP_E_EXCEPTION) ? ReadResult::NO_DOC : ReadResult::DEAD;
      break;
    }
    long start = vstart.lVal;                     // 1-based
    long len = start - 1 > 64 ? 64 : start - 1;   // 前文字数（截 64）
    if (len <= 0) { out.clear(); break; }  // 光标在框首：前文真空
    if (FAILED(hr = disp_get(vsel.pdispVal, L"ShapeRange", &vshape)) ||
        !vt_ok(vshape) ||
        FAILED(hr = disp_get(vshape.pdispVal, L"TextFrame", &vframe)) ||
        !vt_ok(vframe)) {
      res = (hr == DISP_E_EXCEPTION) ? ReadResult::NO_DOC : ReadResult::DEAD;
      break;
    }
    VARIANT vfull;
    VariantInit(&vfull);
    if (FAILED(hr = disp_get(vframe.pdispVal, L"TextRange", &vfull)) ||
        !vt_ok(vfull)) {
      VariantClear(&vfull);
      res = (hr == DISP_E_EXCEPTION) ? ReadResult::NO_DOC : ReadResult::DEAD;
      break;
    }
    // Characters(start_index, length)：rgvark 反序 [length, start_index]
    VARIANT args[2];
    VariantInit(&args[0]); args[0].vt = VT_I4; args[0].lVal = len;
    VariantInit(&args[1]); args[1].vt = VT_I4;
    args[1].lVal = start - len;                   // 起始字符 = start-len
    DISPPARAMS dp;
    ZeroMemory(&dp, sizeof(dp));
    dp.rgvarg = args; dp.cArgs = 2;
    VariantClear(&vrng);  // 复用作出参：先释放首个 TextRange 引用
    if (FAILED(hr = disp_invoke(vfull.pdispVal, L"Characters",
                                DISPATCH_METHOD | DISPATCH_PROPERTYGET,
                                &dp, &vrng)) || !vt_ok(vrng)) {
      VariantClear(&vfull);
      res = (hr == DISP_E_EXCEPTION) ? ReadResult::NO_DOC : ReadResult::DEAD;
      break;
    }
    VariantClear(&vfull);
    if (FAILED(hr = disp_get(vrng.pdispVal, L"Text", &vtxt)) ||
        vtxt.vt != VT_BSTR) {
      res = (hr == DISP_E_EXCEPTION) ? ReadResult::NO_DOC : ReadResult::DEAD;
      break;
    }
    bstr_to_utf8(vtxt.bstrVal, out);
  } while (false);
  cleanup();
  return res;
}

static ReadResult read_chain(IDispatch *app, std::string &out,
                             TabActive wta) {
  // app.ActiveWindow → win.Selection → sel.Start → app.ActiveDocument →
  // doc.Range(pos-64, pos).Text   (rgvark 反序: 末参数在前)
  VARIANT vwin, vsel, vstart, vdoc, vrng, vtxt, vname;
  VariantInit(&vwin); VariantInit(&vsel); VariantInit(&vstart);
  VariantInit(&vdoc); VariantInit(&vrng); VariantInit(&vtxt);
  VariantInit(&vname);
  auto vt_ok = [](const VARIANT &v) { return v.vt == VT_DISPATCH && v.pdispVal; };
  HRESULT hr;
  auto cleanup = [&]() {
    VariantClear(&vwin); VariantClear(&vsel); VariantClear(&vstart);
    VariantClear(&vdoc); VariantClear(&vrng); VariantClear(&vtxt);
    VariantClear(&vname);
  };
  // 串档拦截①：视图窗口判定非活动（统一标签页切走/他窗前台）——
  // 不依赖文件名，同基名文档也能正确区分
  if (wta == TabActive::NO) {
    cleanup();
    return ReadResult::TAB_IDLE;
  }
  if (FAILED(hr = disp_get(app, L"ActiveWindow", &vwin)) || !vt_ok(vwin)) {
    cleanup();
    // RPC 层失败 (hr 为 RPC_*/CO_*) → WPS 进程不在; DISP 异常 → 无文档
    if (hr == DISP_E_EXCEPTION || hr == DISP_E_MEMBERNOTFOUND)
      return ReadResult::NO_DOC;
    return ReadResult::DEAD;
  }
  // ActiveDocument 前移：名字校验（串档拦截②兜底）与下方 Range 共用
  if (FAILED(hr = disp_get(app, L"ActiveDocument", &vdoc)) || !vt_ok(vdoc)) {
    cleanup();
    if (hr == DISP_E_EXCEPTION || hr == DISP_E_MEMBERNOTFOUND)
      return ReadResult::NO_DOC;
    return ReadResult::DEAD;
  }
  if (wta == TabActive::UNKNOWN) {
    // 视图句柄取不到时回落名字校验（YES 时有 root==fg 硬判据，跳过
    // 免受标题格式差异影响——Caption 轮误杀的教训）
    disp_get(vdoc.pdispVal, L"Name", &vname);
    if (!name_matches_fg_title(vname)) {
      cleanup();
      return ReadResult::TAB_IDLE;
    }
  }
  if (FAILED(hr = disp_get(vwin.pdispVal, L"Selection", &vsel)) ||
      !vt_ok(vsel) ||
      FAILED(hr = disp_get(vsel.pdispVal, L"Start", &vstart)) ||
      vstart.vt != VT_I4) {
    cleanup();
    if (hr == DISP_E_EXCEPTION || hr == DISP_E_MEMBERNOTFOUND)
      return ReadResult::NO_DOC;
    return ReadResult::DEAD;
  }
  long pos = vstart.lVal, from = pos - 64;
  if (from < 0) from = 0;
  ReadResult res = ReadResult::OK;
  do {
    VARIANT args[2];  // rgvark 反序: 末参数 (pos) 在前
    VariantInit(&args[0]); args[0].vt = VT_I4; args[0].lVal = pos;
    VariantInit(&args[1]); args[1].vt = VT_I4; args[1].lVal = from;
    DISPPARAMS dp;
    ZeroMemory(&dp, sizeof(dp));
    dp.rgvarg = args; dp.cArgs = 2;
    if (FAILED(hr = disp_invoke(vdoc.pdispVal, L"Range",
                                DISPATCH_METHOD | DISPATCH_PROPERTYGET,
                                &dp, &vrng)) || !vt_ok(vrng)) {
      res = (hr == DISP_E_EXCEPTION) ? ReadResult::NO_DOC : ReadResult::DEAD;
      break;
    }
    if (FAILED(hr = disp_get(vrng.pdispVal, L"Text", &vtxt)) ||
        vtxt.vt != VT_BSTR) {
      res = (hr == DISP_E_EXCEPTION) ? ReadResult::NO_DOC : ReadResult::DEAD;
      break;
    }
    bstr_to_utf8(vtxt.bstrVal, out);
  } while (false);
  cleanup();
  return res;
}

static void thread_proc() {
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  // 仅 WPS 系 ProgID（2026-09-11 定案）：COM 旁路只补 TSF/UIA 墙上唯一
  // 缺口=WPS——微软 Word/PPT 的 TSF store 完整（事件驱动时序优于 2s 轮询），
  // 无需 COM。Word/PPT 的 ProgID 回落已撤（共存双注册误附风险归零）。
  // 注意"附着成功 = 对的组件"已被 2026-09-11 串档真机证伪：WPS 统一标签
  // 页前台类名恒 OpusApp（演示标签激活也不变），Kwps 附着成功但活动标签
  // 是演示 → 读出文字文档冒充上文——组件消解改由读链标题校验（见
  // caption_matches_fg_title）+ 双附着探读（见下方循环）完成；前台是
  // 微软 Word 而后台 WPS 同开的场景同理由标题校验拦截。
  CLSID clsid_kwps, clsid_kwpp;
  bool has_kwps = SUCCEEDED(CLSIDFromProgID(L"Kwps.Application", &clsid_kwps));
  bool has_kwpp = SUCCEEDED(CLSIDFromProgID(L"KWPP.Application", &clsid_kwpp));
  if (!has_kwps && !has_kwpp) {
    CoUninitialize();  // 与 CoInitializeEx 配对（未装 WPS，旁路停用）
    return;
  }
  // 双组件持久附着 + 探读（2026-09-11 串档修复）：WPS 统一标签页的框架
  // 类名不随活动标签组件变（真机实测演示标签激活仍 OpusApp），旧"前台
  // 类名选单附着"设计失效——文字附着会一直读出文字文档全文冒充演示上
  // 文。改为 Kwps/KWPP 双附着，每轮按"前台类型对位优先、另一组件兜底"
  // 顺序读，由读链标题校验（TAB_IDLE）裁决哪个组件的活动文档才是当前
  // 光标处。DEAD（宿主退出）单独释放该组件下轮懒重附；双双无产出 →
  // 清缓存（消费端落 TSF/历史），未附着时 500ms 快速重试不变。
  IDispatch *app_w = nullptr;  // Kwps.Application（文字）
  IDispatch *app_p = nullptr;  // KWPP.Application（演示）
  bool logged_w = false, logged_p = false;
  bool com_pending = true;  // 前台 Office 且未附着 → 500ms 快速重试（文档
                            // 打开瞬间 WPS 才注册 ROT，缩短发现间隙；附着
                            // 成功回 2s 周期，开销仅微秒级 ROT 查询）
  for (;;) {
    // 周期 2s 兜底 (任何时刻缓存 age ≤ ~2s) + kick 即时唤醒 (OnCommit)
    {
      std::unique_lock<std::mutex> lk(g_cv_mu);
      g_cv.wait_for(lk, std::chrono::milliseconds(
                            g_kick.load() ? 1 : (com_pending ? 500 : 2000)));
    }
    if (!g_com_ctx_enabled) {
      std::unique_lock<std::mutex> lk(g_cv_mu);
      g_cv.wait_for(lk, std::chrono::seconds(5));
      continue;
    }
    bool woken_by_kick = g_kick.exchange(false);
    com_pending = false;
    // kick 统一延迟 ~50ms 再读（2026-09-12 信号层统一，与插件版同源）：
    // 编辑键/点击的 kick 若立即读会赶在应用处理完退格/点击之前拿到旧
    // 文本；commit kick 的文档更新同量级。下一键远晚于 100ms（人手速度），
    // 统一延迟无感；连续 kick 在 sleep 期间再次置位，下一轮 1ms 即醒合并。
    if (woken_by_kick) Sleep(50);
    // 读端前台判定（2026-09-10 与插件版对齐）：前台非 Office 跳过 COM 读
    //（消费端已有前台门控，旧缓存不会被误用——不清也安全；跳过读省
    // Office 后台挂机时的 0.3% CPU）
    OfficeKind fg = foreground_office();
    if (fg == OfficeKind::NONE) {
      continue;  // 回到 wait（正常周期），本轮不做 COM 读
    }
    // 文字附着先行：ActiveWindow.Hwnd 的视图窗口判定是活动标签主信号
    //（无文字文档时 UNKNOWN 回落名字校验）
    if (has_kwps && !app_w) {
      IUnknown *punk = nullptr;
      if (SUCCEEDED(GetActiveObject(clsid_kwps, nullptr, &punk)) && punk) {
        punk->QueryInterface(IID_IDispatch, (void **)&app_w);
        punk->Release();
        if (app_w && !logged_w) {
          log_msg("com ctx: attached via ROT (Kwps.Application)");
          logged_w = true;
        }
      }
    }
    TabActive wta = writer_tab_active(app_w);
    if (wta == TabActive::NO && app_w) {
      // 跨进程标签切换重附（2026-09-11 四轮真机定案）：新建文档/演示
      // 标签各起新 wps.exe、各持帧窗口，仅活动标签所属进程的帧可见——
      // 旧附着实例的视图 root≠前台恒 NO。实测 GetActiveObject 返回最新
      // 激活实例（sees 跟随活动标签切换），重附一次即取到活动实例，仍
      // NO 才真非活动（表格标签/他应用前台）。GetActiveObject 微秒级，
      // 每轮至多重附一次。
      app_w->Release();
      app_w = nullptr;
      if (has_kwps) {
        IUnknown *punk = nullptr;
        if (SUCCEEDED(GetActiveObject(clsid_kwps, nullptr, &punk)) && punk) {
          punk->QueryInterface(IID_IDispatch, (void **)&app_w);
          punk->Release();
        }
      }
      wta = writer_tab_active(app_w);
    }
    // 前台类型对位优先、另一组件兜底（统一标签页两类都可能藏在其后）
    OfficeKind order[2] = {fg, (fg == OfficeKind::WRITER) ? OfficeKind::PPT
                                                          : OfficeKind::WRITER};
    bool published = false;
    for (int i = 0; i < 2 && !published; i++) {
      bool is_p = (order[i] == OfficeKind::PPT);
      if (is_p ? !has_kwpp : !has_kwps)
        continue;
      IDispatch *&app = is_p ? app_p : app_w;
      bool &logged = is_p ? logged_p : logged_w;
      if (!app) {
        IUnknown *punk = nullptr;
        if (SUCCEEDED(GetActiveObject(is_p ? clsid_kwpp : clsid_kwps, nullptr,
                                      &punk)) &&
            punk) {
          punk->QueryInterface(IID_IDispatch, (void **)&app);
          punk->Release();
        }
        if (app && !logged) {
          log_msg("com ctx: attached via ROT (%s)",
                  is_p ? "KWPP.Application" : "Kwps.Application");
          logged = true;
        }
      }
      if (!app)
        continue;
      std::string txt;
      ReadResult r =
          is_p ? ppt_read_chain(app, txt, wta) : read_chain(app, txt, wta);
      if (r == ReadResult::OK) {
        wchar_t wt[256] = {0};
        HWND fh = GetForegroundWindow();
        if (fh)
          GetWindowTextW(fh, wt, 256);
        std::lock_guard<std::mutex> lk(g_mu);
        g_text = txt;
        g_stamp = GetTickCount64();
        g_title = wt;  // 消费端指纹: 标题变 = 切标签/切窗
        published = true;
      } else if (r == ReadResult::DEAD) {  // 宿主退出 (WPS/Word/WPP): 丢弃重附
        if (logged) {
          log_msg("com ctx: office app gone, will re-attach");
          logged = false;
        }
        app->Release();
        app = nullptr;
      }
      // NO_DOC (文档全关/演示非文本编辑态) 与 TAB_IDLE (活动标签非本
      // 组件): 保留 app 引用, 试另一组件
    }
    if (!published) {
      std::lock_guard<std::mutex> lk(g_mu);
      g_text.clear();
      g_stamp = 0;
      g_title.clear();
    }
    com_pending = (app_w == nullptr && app_p == nullptr);  // 全未附着才快试
  }
}

#ifdef _WIN32
static void llm_context_reset_hook(void*, const char*);  // 定义在 invalidate/kick 之后
#endif
static void ensure_started() {  // 首次粘性降级命中时调用 (引擎线程)
  bool expect = false;
  if (g_started.compare_exchange_strong(expect, true)) {
    // 编辑键 reset 钩子 (2026-09-14 信号时机对齐插件版): server IPC 收到
    // ResetContext 递增代次的瞬间 (RimeResetContextText) 即 invalidate+kick
    // ——只挂 GetContextTextPair (满码评分时) 比插件版 processor 按键回调
    // 慢一拍, 编辑后首词 ctx 空不推理。回调跑在 server IPC 线程锁外,
    // invalidate (mutex) + kick (atomic+cv) 无阻塞微秒级。注册放这里而
    // 非静态构造: 跨 TU 静态初始化顺序不定 (api.cc 的 g_context_text_
    // mutex 可能未构造), 首次使用时一切静态早已就绪; 代价是首个评分前
    // 的编辑键 miss 一次 (窗口极小)。
#ifdef _WIN32
    RimeSetContextResetHook(&llm_context_reset_hook, nullptr);
#endif
    std::thread(thread_proc).detach();
  }
}
static void kick() { g_kick.store(true); g_cv.notify_all(); }  // OnCommit 后
// 任何"光标前文本可能变了"的已知信号（编辑键/点击，2026-09-12 信号层
// 统一）：成对失效快照 + kick 延迟重读（~50ms）。失效保证读回窗口内
// 旧快照不冒充（消费端落 TSF/历史），kick 保证应用处理完编辑后读到新
// 真文。TSF 推送制本身事件自愈无需此信号——受益者是 COM 快照（原本
// 对非 commit 编辑事件是盲区，旧快照 2.5s 新鲜窗内冒充真文）。
static void invalidate() {
  std::lock_guard<std::mutex> lk(g_mu);
  g_text.clear();
  g_stamp = 0;
  g_title.clear();
}
#ifdef _WIN32
static void llm_context_reset_hook(void*, const char* reason) {
  comctx::invalidate();
  comctx::kick();
  ClearPendingConfirm();  // 组合被取消/重置：挂起确认不得跨组合
  write_m(reason);  // 常开语料 M 事件 + 按需 debug R 行
  commit_stack_refund_or_clear(reason);  // 回撤退款/边界清栈
}
#endif

// 引擎线程消费: 新鲜窗口内的缓存文本 (空串 = 不可用 → 调用方回落 hist)。
// 标题指纹：发布后前台标题变了（WPS 切标签/切窗即换标题）→ 旧快照属于
// 旧标签，拒用——挡住 ≤2s 轮询间隙的串档（OnCommit kick 会立刻换上新
// 标签文本）。任一侧标题取不到 → 保守放行。
static std::string snapshot(unsigned max_age_ms) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_stamp && GetTickCount64() - g_stamp <= max_age_ms) {
    wchar_t t[256] = {0};
    HWND fh = GetForegroundWindow();
    bool title_ok = (!fh || GetWindowTextW(fh, t, 256) <= 0);
    if (title_ok || g_title.empty() || g_title == t)
      return g_text;
  }
  return std::string();
}

}  // namespace comctx
#endif  // _WIN32

// ============================================================
// prepare pre-decode state: after commit, asynchronously run
// Step 1 (ctx decode -> save logits) so the next score call can
// skip Step 1 when the ctx matches.
// ============================================================
static std::vector<llama_token> g_prep_ctx;     // pre-decoded ctx tokens
static std::vector<float>       g_prep_logits;  // ctx_last logits
static float                    g_prep_m = 0;   // ctx_last logits 的 softmax max（随 prep 缓存，命中路径免 O(vocab) 重扫）
static double                   g_prep_lse = 0; // ctx_last logits 的 logsumexp（同上）
static bool                     g_prep_ready = false;
static std::atomic<int>         g_prep_seq{0};  // request seq, stale requests skip
static long                     g_seq0_gen = 0; // seq0 KV generation: bumped by any decode covering seq0
static long                     g_prep_gen = 0; // generation at which prep was produced

// 模型/词表代际切换时清空（定义见增量前缀 / 整句常数前缀节）
static void reset_prefix_state();
static void reset_sent_base_state();

// 2026-11-18: prepare() used to silently drop its request when the inference
// lock was held (try_to_lock). Nothing retried it, so the next full-code score
// paid the whole S1 (measured 58-136ms on real logs). Remember the dropped
// request and re-run it right after score_batch releases the lock.
static std::mutex                g_prep_pending_mu;
static std::vector<llama_token>  g_prep_pending_ctx;
static int                       g_prep_pending_seq = -1;
static void request_prepare_retry(const std::vector<llama_token> &ids,
                                  int seq) {
  std::lock_guard<std::mutex> lk(g_prep_pending_mu);
  g_prep_pending_ctx = ids;
  g_prep_pending_seq = seq;
}
static bool take_prepare_retry(std::vector<llama_token> &out, int &seq) {
  std::lock_guard<std::mutex> lk(g_prep_pending_mu);
  if (g_prep_pending_seq < 0)
    return false;
  out = std::move(g_prep_pending_ctx);
  seq = g_prep_pending_seq;
  g_prep_pending_ctx.clear();
  g_prep_pending_seq = -1;
  return true;
}

// ============================================================
// score result cache: same (ctx, input) reuses the previous rerank
// (翻页/候选窗重建不重复推理 — 对齐插件版 _G.llm_filter_cache)。
// 只存评分顺序（候选文本），词频融合/两码整句排序与 AI 徽章每次
// 按当前配置重放，改参数后重新部署缓存仍正确。reset 代次变
// （编辑键/窗口切换）→ 失效；ctx/input 变 → key 不匹配自然失效。
// engine 线程专用（Apply/Collect 均在引擎线程），无锁。
// ============================================================
// 评分结果缓存已删除（2026-11-11 用户定案）：同 (上文+编码) 的复用在生产里
// 命中率极低（每个新词的上文都变），却要维护一整套失效逻辑（编辑键/切窗代次/
// 候选集变化重放），删掉以简化。仍保留 reset 代次，仅用于调试窗口的"上文重置"
// 事件（编辑键/切窗信号本身对排障有用）。
static int                       s_seen_gen = -1;  // 上次见到的 reset 代次

// ============================================================
// 用户词频账本（2026-11-17 用户定案：衰减账 + 累计账合并为单文件单账本）:
// 两本账原本键相同（词\t码）、计数时机相同（OnCommit）、落盘节奏相同
// （每 20 词全量重写）——合并后一个 map、一次重写、单一格式，消除双文件
// 跨文件漂移与"同形异义格式"误读（2026-11-16 累计账读取事故）。
// engine thread only, 无锁。衰减 = librime algo::formula_d (引擎调频同源):
//   提交: dee = 1 + dee·exp((t_old - t_now)/τ)
//   查询: eff = dee·exp((t_word - t_now)/τ)   未提交期间持续衰减
//   τ=400; tick 每词提交 +1 (同 userdb UpdateTickCount)；半衰 ≈277 次上屏
// （2026-11-06 v3 六维联合标定；旧 800 出自 2026-11-02 连续文章重标定）。
// 累计计数 cum 不衰减（log(cum+1) 融合项）。
// 文件: RIME 用户目录 user_ledger.tsv（两版共用）
//   首行 "#tick=N"; 随后 # 注释行（列含义, 落盘自带）; 数据行
//   "词\t码\tdee\ttick\tcum"（2026-11-20 去掉行类型列 s——每行省 2 字节,
//   词必非 ASCII 不会与注释/旧格式混淆; 码可空）。
//   读取端兼容旧 6 列 s 行（s\t词\t码\tdee\ttick\tcum, 2026-11-20 前）。
//   修剪: eff<1e-3 且 cum=0 才丢——含中文词条终身保留（旧累计账语义），
//   全角标点等非中文行随衰减淘汰。
// 旧两账本读取端一次性迁移（只读, 旧文件保留不删；落盘写新名）:
//   user_eff.tsv（回退 user_freq.tsv）5 字段 → dee/tick, cum=commits(含中文时)
//   user_unigram.tsv（回退 user_bigram.tsv）u 行 → cum=max(cum, 次数)
//   eff 的 commits 列对含中文词条 = 真实累计次数（同一提交两处计数），
//   取 max 可补回 2026-11-16 读取事故丢失的累计次数。
// n_seen 不再记录（2026-11-17 用户定案：不参与打分, 无消费方）。
// ============================================================
struct UserStatEntry {
  double dee = 0;        // 衰减计数 (formula_d 的 dee)
  long long tick = 0;    // 最后提交 tick
  long long cum = 0;     // 累计提交次数 (原始计数不衰减; 含中文词条)
  // [回撤退款]（2026-11-20）bump 前快照浅栈（cap 4）——formula_d 递推
  // 确定性，恢复前像即精确退款；栈只在内存，跨重启为空则不退（回退现
  // 行为）。
  struct Snap {
    long long tick = 0;  // 该次 bump 的 tick（与 C 行 tick 对账）
    double dee = 0;      // bump 前 dee
    long long t = 0;     // bump 前 tick
    long long cum = 0;   // bump 前 cum
  };
  std::vector<Snap> hist;
};
static std::map<std::string, UserStatEntry> g_user_stats;
static long long g_user_tick = 0;
static bool g_user_stats_loaded = false;
// 内存账本所属方案（2026-11-22 按方案分目录）：切方案时旧账本先落盘到
// **旧方案**目录，再清空重载新方案账本——否则新方案保存会把旧方案条目
// 写进新文件（两套方案混写）
static std::string g_stats_schema;
static void user_stats_save_to(const std::string &sid);  // 定义在后
static int  g_user_stats_dirty = 0;
// [回撤退款] 引擎线程 bump/查询 × server IPC 线程退款（reset hook）→
// 账本统一互斥（recursive：bump→ensure_loaded/save 嵌套加锁）。
static std::recursive_mutex g_ledger_mu;
static constexpr double kFreqTau = 400.0;  // rime formula_d 时间常数 (v3 2026-11-06 六维联合标定; 旧 800 出自 2026-11-02)
// [账本有序源]（2026-11-27）代次计数：bump/refund/重载各 +1，
// script_translator 第三候选源比对后惰性重建音节键索引。
static unsigned long long g_ledger_src_gen = 0;

// 日志轮转（2026-09-04）：超过 limit 改名 .old（单文件轮转）防无限增长；
// 改名失败（被占等罕见）则继续追加，不丢日志。
static void rotate_if_large(const char *path, unsigned long long limit) {
  WIN32_FILE_ATTRIBUTE_DATA fa;
  if (GetFileAttributesExA(path, GetFileExInfoStandard, &fa) &&
      ((((unsigned long long)fa.nFileSizeHigh << 32) |
        (unsigned long long)fa.nFileSizeLow) > limit)) {
    std::string oldp = std::string(path) + ".old";
    DeleteFileA(oldp.c_str());
    MoveFileA(path, oldp.c_str());
  }
}

// 旧 open_log_file 已由下方 log_file_path/corpus_write_raw/debug_write_raw
// 取代（2026-11-17 记录重构）。保留此实现仅供旧调用兼容，新代码不再使用。
static FILE *open_log_file(const char *filename) {
  char path[MAX_PATH];
  const RimeApi *api = rime_get_api();
  if (api && api->get_user_data_dir) {
    const char *ud = api->get_user_data_dir();
    if (ud && *ud && strlen(ud) < MAX_PATH - 64) {
      snprintf(path, sizeof(path), "%s\\%s", ud, filename);
      rotate_if_large(path, 5ull * 1024 * 1024);
      return fopen(path, "a");
    }
  }
#ifdef _WIN32
  GetTempPathA(sizeof(path), path);
  strncat(path, filename, sizeof(path) - strlen(path) - 1);
  rotate_if_large(path, 5ull * 1024 * 1024);
  return fopen(path, "a");
#else
  (void)path;
  return nullptr;
#endif
}

// ── 方案子目录（2026-11-22 用户定案：四件全分）───────────────────────
// 目录 = <用户文件夹>\llm_rerank\<方案 ID>\：corpus/debug/账本/CE 偏置表
// 四个文件全部按方案隔离（不同方案混写同一语料/日志会让分析无法按方案
// 切分）。迁移规则："有状态资产"（账本/CE 偏置表）在该方案首次读写时从旧
// 位置**复制**一份（旧文件保留不删）——每个方案各得一份快照，此后独立
// 演进（键 = 词+码，码与方案绑定、天然不相交，历史条目跨方案共存无害）；
// 日志（corpus/debug）不复制，该方案从空文件开始写（否则每方案各背一份
// 全量历史，违背分目录初衷；旧混合日志留作历史）。
static std::mutex g_schema_mu;
static std::string g_schema_dir;

static std::string schema_dir_sanitized(const std::string &sid) {
  if (sid.empty())
    return "";
  std::string out;
  for (size_t i = 0; i < sid.size() && i < 64; i++) {
    unsigned char c = (unsigned char)sid[i];
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    out.push_back(ok ? (char)c : '_');
  }
  return out;
}

// LoadSchema / Apply 刷新（方案切换 = 新 session → 新 schema_id）
static void llm_set_schema_id(const std::string &sid) {
  std::string s = schema_dir_sanitized(sid);
  std::lock_guard<std::mutex> lk(g_schema_mu);
  if (g_schema_dir != s)
    g_schema_dir = s;
}

static std::string llm_schema_dir_name() {
  std::lock_guard<std::mutex> lk(g_schema_mu);
  return g_schema_dir;  // 空 = 方案不可得 → 调用方退回 llm_rerank 根
}

static bool llm_dir_ensure(const char *dir) {
  if (!CreateDirectoryA(dir, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
    return false;
  return true;
}

// 解析 filename 的最终路径：<llm_rerank>\<方案>\filename。
// migrate=true（账本/CE 偏置表）→ 该方案首用时从旧位置（llm_rerank 根 /
// 用户文件夹根）复制一份，旧文件保留；复制失败暂用旧位置，下次再试。
// 返回 false = 拿不到用户目录（调用方自行回退）。
static bool llm_file_path_ex(const char *filename, char *path, size_t n,
                             bool migrate, const std::string &sid) {
  const RimeApi *api = rime_get_api();
  if (!api || !api->get_user_data_dir) return false;
  const char *ud = api->get_user_data_dir();
  if (!ud || !*ud || strlen(ud) >= n - 80) return false;
  char root[MAX_PATH], dir[MAX_PATH];
  snprintf(root, sizeof(root), "%s\\llm_rerank", ud);
  // 方案不可得 → 直接用 llm_rerank 根（部署期/崩溃恢复等边缘场景，旧行为）
  if (sid.empty())
    snprintf(dir, sizeof(dir), "%s", root);
  else
    snprintf(dir, sizeof(dir), "%s\\%s", root, sid.c_str());
  snprintf(path, n, "%s\\%s", dir, filename);
  if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
    return true;  // 该方案文件已有 → 直接用
  if (migrate) {
    // 旧位置 1 = llm_rerank 根（方案层还不存在时）；
    // 旧位置 2 = 用户文件夹根
    for (int i = 0; i < 2; i++) {
      const char *src = (i == 0) ? root : ud;
      char oldp[MAX_PATH];
      snprintf(oldp, sizeof(oldp), "%s\\%s", src, filename);
      if (strcmp(oldp, path) == 0)   // 目标即旧位置（方案不可得）
        continue;
      if (GetFileAttributesA(oldp) == INVALID_FILE_ATTRIBUTES)
        continue;
      if (llm_dir_ensure(root) && llm_dir_ensure(dir) &&
          CopyFileA(oldp, path, TRUE)) {
        // 顺带复制 .old 轮转副本（有则复制，无则无操作）
        char oldo[MAX_PATH], newo[MAX_PATH];
        snprintf(oldo, sizeof(oldo), "%s.old", oldp);
        snprintf(newo, sizeof(newo), "%s.old", path);
        if (GetFileAttributesA(oldo) != INVALID_FILE_ATTRIBUTES)
          CopyFileA(oldo, newo, TRUE);
        return true;
      }
      snprintf(path, n, "%s", oldp);  // 复制失败：暂用旧位置，下次再试
      return true;
    }
  }
  if (!llm_dir_ensure(root) || !llm_dir_ensure(dir)) {
    // 目录建不出（权限异常等）：退回用户文件夹根原位置，绝不丢数据
    snprintf(path, n, "%s\\%s", ud, filename);
    return true;
  }
  return true;
}

// 日志（corpus/debug）：不迁移，该方案独享新文件
static bool llm_file_path(const char *filename, char *path, size_t n) {
  return llm_file_path_ex(filename, path, n, false, llm_schema_dir_name());
}

// 2026-12-08 廉价探测：词典码形是否带调（抽样 300 行，码列出现 [a-z]+[1-5]）。
// 用于「带调类方案 → 直接用类别级 beam 词表」的换源判断，避免先推导一遍。
static bool llm_dict_looks_toned(const std::string &dict_path) {
  FILE *f = fopen(dict_path.c_str(), "rb");
  if (!f) return false;
  char line[1024];
  int n_code = 0, n_toned = 0;
  bool body = false;
  while (fgets(line, sizeof(line), f) && n_code < 300) {
    std::string s(line);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    if (!body) {
      if (s == "...") body = true;
      continue;
    }
    if (s.empty() || s[0] == '#') continue;
    size_t t1 = s.find('\t');
    if (t1 == std::string::npos) continue;
    size_t t2 = s.find('\t', t1 + 1);
    std::string code = s.substr(t1 + 1, (t2 == std::string::npos ? s.size()
                                                               : t2) - t1 - 1);
    if (code.empty()) continue;
    n_code++;
    // 取第一个音节判断（词码带空格）
    size_t sp = code.find(' ');
    std::string syl = code.substr(0, sp);
    if (syl.size() >= 2) {
      char last = syl.back();
      if (last >= '1' && last <= '5') n_toned++;
    }
  }
  fclose(f);
  return n_code >= 10 && n_toned * 2 >= n_code;  // 过半带调
}

// 词典码是否「普通话音节形」（2026-12-08）：抽样码列，剥调 1-6 后音节
// ∈ 编译期基准音节集的比例 ≥90%。带调类别表 design_toned 是普通话词表，
// 只能给普通话类方案用；粤拼（aa/eo/oe/ng-/-p/-t/-k）等会判 false，
// 改为从方案词典推导。判据只看码形，不做方案特调。
static bool llm_dict_codes_look_mandarin(
    const std::string &dict_path,
    const std::unordered_set<std::string> &base_syls) {
  if (base_syls.empty()) return false;
  FILE *f = fopen(dict_path.c_str(), "rb");
  if (!f) return false;
  char line[1024];
  int n = 0, ok = 0;
  bool body = false;
  while (fgets(line, sizeof(line), f) && n < 300) {
    std::string s(line);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    if (!body) {
      if (s == "...") body = true;
      continue;
    }
    if (s.empty() || s[0] == '#') continue;
    size_t t1 = s.find('\t');
    if (t1 == std::string::npos) continue;
    size_t t2 = s.find('\t', t1 + 1);
    std::string code = s.substr(t1 + 1, (t2 == std::string::npos ? s.size()
                                                               : t2) - t1 - 1);
    if (code.empty()) continue;
    size_t i = 0;
    while (i < code.size() && n < 300) {
      size_t j = code.find(' ', i);
      if (j == std::string::npos) j = code.size();
      std::string syl = code.substr(i, j - i);
      if (!syl.empty() && syl.back() >= '1' && syl.back() <= '6')
        syl.pop_back();
      if (!syl.empty()) {
        n++;
        if (base_syls.count(syl)) ok++;
      }
      i = j + 1;
    }
  }
  fclose(f);
  return n >= 10 && ok * 10 >= n * 9;
}

// 2026-12-08 方案无关的 beam 资源（多音词偏置表 / 非规范词表 / 带调 beam
// 词表）：三层查找，先命中先用。
//   1) <user>\llm_rerank\<方案>\<file>   单方案覆盖（旧位置，兼容已部署件）
//   2) <user>\rime_llm\<file>            用户全局覆盖（日常编辑目标）
//   3) <shared>\rime_llm\<file>          随包默认（安装目录 data\rime_llm\）
static bool llm_asset_path(const char *filename, char *path, size_t n) {
  const RimeApi *api = rime_get_api();
  if (!api) return false;
  const char *ud = (api->get_user_data_dir) ? api->get_user_data_dir() : nullptr;
  const char *sd =
      (api->get_shared_data_dir) ? api->get_shared_data_dir() : nullptr;
  const std::string sid = llm_schema_dir_name();
  char cand[MAX_PATH];
  if (ud && *ud) {
    if (!sid.empty()) {
      snprintf(cand, sizeof(cand), "%s\\llm_rerank\\%s\\%s", ud, sid.c_str(),
               filename);
      if (GetFileAttributesA(cand) != INVALID_FILE_ATTRIBUTES) {
        snprintf(path, n, "%s", cand);
        return true;
      }
    }
    snprintf(cand, sizeof(cand), "%s\\rime_llm\\%s", ud, filename);
    if (GetFileAttributesA(cand) != INVALID_FILE_ATTRIBUTES) {
      snprintf(path, n, "%s", cand);
      return true;
    }
  }
  if (sd && *sd) {
    snprintf(cand, sizeof(cand), "%s\\rime_llm\\%s", sd, filename);
    if (GetFileAttributesA(cand) != INVALID_FILE_ATTRIBUTES) {
      snprintf(path, n, "%s", cand);
      return true;
    }
  }
  path[0] = '\0';
  return false;
}

// 有状态资产（账本/CE 偏置表）：首用复制快照
static bool llm_state_file_path(const char *filename, char *path, size_t n) {
  return llm_file_path_ex(filename, path, n, true, llm_schema_dir_name());
}

// 指定方案的账本/CE 偏置表路径（切方案时把**旧方案**内存账本落盘到旧目录）
static bool llm_state_file_path_for(const std::string &sid,
                                    const char *filename, char *path,
                                    size_t n) {
  return llm_file_path_ex(filename, path, n, true, sid);
}

// ── 词典读音表自动换表（2026-12-04，整句模式首键一次性）──
// 带调拼音 / 方言拼音 / 固定码形码方案：方案词典码形 ≠ 无调全拼时，从
// script_translator 词典（<dict>.dict.yaml）自动推导 beam 读音表换上，
// 方案使用者零配置。无调拼音词典（luna 类）保持编译期表（零扰动）。
// 本进程每方案至多走一遍（成败都不重试，防每键风暴）；推导 + 缓存读写
// 在 llm_dict_lex，换表在 Beam::ApplyLex（trie 锁外建、锁内换）。
// A/B：RIME_LLM_DICT_LEX=0 关、=1 强制换（含无调词典，实验用）。
static std::mutex g_lex_mu;
static std::string g_lex_done_sig;
// 当前已换上的词典读音表来源（空 = 编译期基准表）。同一进程 F4 切方案
// 共享一个 Beam 单例：wugniu/terra 换表后切回 luna 类无调方案（判据不过
// = kept），必须还原编译期表，否则 luna 的 beam 用着方言读音表整句不可用。
static std::string g_lex_applied_dict;

// 由 SnapshotForLex 的基准读音构造还原条目（Init 建表即每读音一条 trie
// 路径，还原逐条重建）。
static bool restore_builtin_lex() {
  std::vector<std::string> texts;
  std::vector<std::vector<std::vector<std::string>>> base;
  rime_llm_beam::Beam::Instance().SnapshotForLex(&texts, &base);
  std::vector<rime_llm_beam::LexEntry> entries;
  for (size_t tid = 0; tid < base.size(); tid++) {
    for (const auto &syls : base[tid]) {
      rime_llm_beam::LexEntry e;
      e.tid = (int)tid;
      e.syls = syls;
      entries.push_back(std::move(e));
    }
  }
  return rime_llm_beam::Beam::Instance().ApplyLex(entries);
}

static void apply_dict_lex(Engine *engine) {
  static const int k_mode = []() {
    const char *e = getenv("RIME_LLM_DICT_LEX");
    if (!e || !*e) return -1;  // -1 = 自动
    return e[0] == '0' ? 0 : (e[0] == '1' ? 1 : -1);
  }();
  if (k_mode == 0) return;
  if (!g_loaded.load() || !engine || !engine->schema()) {
    log_msg("lex: gate loaded=%d engine=%d", (int)g_loaded.load(),
            engine ? 1 : 0);
    return;
  }
  Config *config = engine->schema()->config();
  std::string dict_name;
  if (!config || !config->GetString("translator/dictionary", &dict_name) ||
      dict_name.empty()) {
    log_msg("lex: no translator/dictionary in schema config");
    return;
  }
  // 实验旋钮（2026-12-07）：**只换 beam 词表源**、不动引擎词典。用于隔离
  // 「beam 词表读音/覆盖面」与「引擎词典」两个变量（带调方案评测）。
  // 取值为词典名（user/shared 目录下 <name>.dict.yaml）；不设 = 跟随引擎。
  if (const char *ld = getenv("RIME_LLM_LEX_DICT"); ld && ld[0]) {
    dict_name = ld;
    log_msg("lex: dict source overridden by RIME_LLM_LEX_DICT -> %s",
            dict_name.c_str());
  }
  const std::string sig =
      llm_schema_dir_name() + "\x1f" + dict_name;
  {
    std::lock_guard<std::mutex> lk(g_lex_mu);
    if (g_lex_done_sig == sig) return;
    g_lex_done_sig = sig;  // 占位
  }
  // 定位词典源：user dir → shared data dir（部署词典常驻共享目录）。
  const RimeApi *api = rime_get_api();
  std::string dict_path;
  if (api && api->get_user_data_dir && api->get_user_data_dir()[0]) {
    std::string cand =
        std::string(api->get_user_data_dir()) + "\\" + dict_name + ".dict.yaml";
    if (GetFileAttributesA(cand.c_str()) != INVALID_FILE_ATTRIBUTES)
      dict_path = cand;
  }
  if (dict_path.empty() && api && api->get_shared_data_dir &&
      api->get_shared_data_dir()[0]) {
    std::string cand =
        std::string(api->get_shared_data_dir()) + "\\" + dict_name +
        ".dict.yaml";
    if (GetFileAttributesA(cand.c_str()) != INVALID_FILE_ATTRIBUTES)
      dict_path = cand;
  }
  if (dict_path.empty()) {
    log_msg("lex: dict source not found (%s) -> keep builtin lex",
            dict_name.c_str());
    return;
  }
  char cpath[MAX_PATH];
  cpath[0] = '\0';
  llm_file_path("beam_lex.bin", cpath, sizeof(cpath));

  // 整句读音/规范形先验（2026-12-07）：<方案>/sentence_bias.tsv。
  // A/B：RIME_LLM_SENT_BIAS=0 关（先验与 n-gram 都不启用，缓存按无先验键）。
  // **形码不装**（2026-12-09 修）：先验表的键是「字 + 拼音读音」，形码的
  // 字码是字母串，会与拼音字面撞键——巧码二码评测里 `C 的 di -12.0`（拼音
  // 「的读 di 极不可能」）被当成「的的形码 di」的先验，的每处 -12 → beam
  // 全句把 的 判给同码的 图/帆/峰/岁（wx1000 的 113 个错句里 的→图 59 次，
  // 关掉先验后前 100 句 SER 9.0%→3.0%）。形码无多音问题，先验本就无意义。
  static const bool k_sent_bias = []() {
    const char *e = getenv("RIME_LLM_SENT_BIAS");
    return !(e && e[0] == '0');
  }();
  char bpath[MAX_PATH];
  bpath[0] = '\0';
  llm_asset_path("sentence_bias.tsv", bpath, sizeof(bpath));
  const std::string prior_path =
      (k_sent_bias && !g_xingma && bpath[0]) ? std::string(bpath)
                                             : std::string();
  rime_llm_dict_lex::PriorTable prior;
  if (!prior_path.empty() &&
      !rime_llm_dict_lex::LoadPriorTable(prior_path, &prior)) {
    log_msg("bias: prior table not found (%s) -> no prior",
            prior_path.c_str());
  }
  // 非规范词表（异形词/词形转换，2026-12-08）：与多音词偏置表分离，用户可
  // 直接编辑。**类别口径（2026-12-08 用户定案）**：
  //   · 全拼类 / 带调全拼类 / 方言类 → 共用 sentence_rewrites.tsv
  //     （方言词典多为繁体，T2S 归一化后输出简体，异形词表同样适用）；
  //   · 形码（GUI 勾选 xingma）→ 不装任何异形词表（码由字形派生，繁简字形
  //     码不同，无普通话异形词问题）。
  // 兼容旧 gen 件的 R 行（prior.rewrites，作兜底）。
  std::vector<std::pair<std::string, std::string>> rewrites;
  char rpath[MAX_PATH];
  rpath[0] = '\0';
  if (!g_xingma) {
    llm_asset_path("sentence_rewrites.tsv", rpath, sizeof(rpath));
    if (k_sent_bias && rpath[0] &&
        rime_llm_dict_lex::LoadRewriteTable(rpath, &rewrites)) {
      // 独立件就绪（可为空表 = 用户清空）
    } else {
      rewrites = prior.rewrites;
    }
  }
  rime_llm_beam::Beam::Instance().SetRewrites(rewrites);
  rime_llm_beam::Beam::Instance().SetNgrams(prior.ngrams);
  if (!rewrites.empty() || !prior.ngrams.empty() || g_xingma)
    log_msg("bias: rewrites=%zu (src=%s) xingma=%d ngrams=%zu",
            rewrites.size(),
            rpath[0] && !rewrites.empty() ? "rewrites.tsv" : "bias-R",
            (int)g_xingma, prior.ngrams.size());

  rime_llm_dict_lex::LexResult res;
  // 期望词表尺寸（缓存键之一；换模型自动失效）。
  unsigned nv_expect = 0;
  {
    std::lock_guard<std::mutex> lk(g_mutex);
    nv_expect = g_vocab ? (unsigned)llama_vocab_n_tokens(g_vocab) : 0;
  }
  // 2026-12-08 带调类方案直接用**类别级 beam 词表**（方案无关资源，随包发布）：
  //   <shared>/rime_llm/design_toned.dict.yaml
  // 先廉价探测码形是否带调（抽样），再确认音节是普通话形才换源——粤拼等
  // 带调异体系若套普通话词表会整句不可达，必须走自己的词典推导。
  std::vector<std::string> lex_texts;
  std::vector<std::vector<std::vector<std::string>>> lex_base;
  bool snap_done = false;
  // 形码（xingma）不参与「带调普通话类表」换源：形码码由字形派生，即使
  // 码里带数字（笔画码）也不能套普通话词表。
  if (!g_xingma && !getenv("RIME_LLM_LEX_DICT") &&
      llm_dict_looks_toned(dict_path)) {
    rime_llm_beam::Beam::Instance().SnapshotForLex(&lex_texts, &lex_base);
    snap_done = true;
    std::unordered_set<std::string> base_syls;
    for (const auto &reading : lex_base)
      for (const auto &syls : reading)
        for (const auto &syl : syls) base_syls.insert(syl);
    if (llm_dict_codes_look_mandarin(dict_path, base_syls)) {
      char tpath[MAX_PATH];
      if (llm_asset_path("design_toned.dict.yaml", tpath, sizeof(tpath)) &&
          dict_path != tpath) {
        log_msg("lex: toned scheme -> class beam lex table (%s)", tpath);
        dict_path = tpath;
      }
    } else {
      log_msg("lex: toned non-Mandarin codes -> derive scheme dict (%s)",
              dict_path.c_str());
    }
  }
  // 形码（g_xingma）：词典不做繁→简归一化（码由字形派生）。
  const bool t2s = !g_xingma;
  bool ok = cpath[0] && nv_expect &&
            rime_llm_dict_lex::LoadCache(cpath, dict_path, prior_path,
                                         nv_expect, &res, t2s);
  if (!ok) {
    // 推导源快照（短持锁拷贝）；推导与建 trie 都在推理锁外。
    if (!snap_done) {
      rime_llm_beam::Beam::Instance().SnapshotForLex(&lex_texts, &lex_base);
      snap_done = true;
    }
    ok = rime_llm_dict_lex::Derive(dict_path, prior_path, prior, lex_texts,
                                   lex_base, &res, t2s);
    if (ok && cpath[0]) rime_llm_dict_lex::SaveCache(cpath, res);
  }
  if (!ok) {
    log_msg("lex: derive failed (%s) -> keep builtin lex", dict_path.c_str());
    return;
  }
  // （带调类换源已在推导前完成，见上方 llm_dict_looks_toned 分支。）
  // 自动换表判据（2026-12-04）：非字母码（异形码）∨ 显著带调（terra 类）
  // ∨ 推导音节大量逸出编译期音节集（形码/方言异体系）→ 换表；否则（luna
  // 类无调全拼）保持编译期表，零扰动。
  const bool need = !res.alpha_codes || res.toned_frac >= 0.01 ||
                    res.unknown_syls_frac >= 0.1;
  if (k_mode < 0 && !need) {
    // 判据不过（luna/rime_ice 类无调全拼）：**不换表**。若此前换过别方案的
    // 词典读音表（F4 切回），先还原编译期表——Beam 单例跨方案共存。
    std::lock_guard<std::mutex> lk(g_lex_mu);
    if (!g_lex_applied_dict.empty()) {
      if (restore_builtin_lex()) {
        log_msg("lex: builtin restored (was %s)",
                g_lex_applied_dict.c_str());
        g_lex_applied_dict.clear();
      } else {
        log_msg("lex: builtin restore failed (was %s)",
                g_lex_applied_dict.c_str());
      }
    }
    // 2026-12-08 全拼类多音词偏置：**只覆盖先验、不重建表**（结构零扰动，
    // 只有路径分变化）。无先验行时走原路（零行为变化）。
    if (res.prior_hits > 0 &&
        rime_llm_beam::Beam::Instance().ApplyPriors(res.entries)) {
      log_msg("lex: builtin lex + priors (%s) covered=%d/%d prior=%d "
              "toned=%.2f unknown_syls=%.2f %.0fms",
              dict_name.c_str(), res.covered, res.cjk_tokens, res.prior_hits,
              res.toned_frac, res.unknown_syls_frac, res.seconds * 1000.0);
    } else {
      log_msg("lex: builtin lex kept (%s) covered=%d/%d toned=%.2f "
              "unknown_syls=%.2f %.0fms; RIME_LLM_DICT_LEX=1 to force",
              dict_name.c_str(), res.covered, res.cjk_tokens, res.toned_frac,
              res.unknown_syls_frac, res.seconds * 1000.0);
    }
    return;
  }
  if (rime_llm_beam::Beam::Instance().ApplyLex(res.entries)) {
    {
      std::lock_guard<std::mutex> lk(g_lex_mu);
      g_lex_applied_dict = dict_name;
    }
    log_msg("lex: applied dict=%s covered=%d/%d word=%d entries=%zu "
            "prior=%d ngrams=%zu alpha=%d toned=%.2f unknown_syls=%.2f %.0fms",
            dict_name.c_str(), res.covered, res.cjk_tokens, res.word_hits,
            res.entries.size(), res.prior_hits, prior.ngrams.size(),
            (int)res.alpha_codes, res.toned_frac, res.unknown_syls_frac,
            res.seconds * 1000.0);
  } else {
    log_msg("lex: apply rejected (%s) -> keep builtin lex", dict_name.c_str());
  }
}

// user_ledger.tsv 路径 (RIME 用户目录 llm_rerank 子目录; 与日志同目录解析)。
// 文件名（2026-11-17 用户定案）：user_ledger.tsv = 合并账本（衰减 dee +
// 累计 cum 同一行）；旧 user_eff.tsv / user_unigram.tsv 由读取端一次性
// 迁移（只读, 旧文件保留不删），落盘一律写新名。
static bool user_ledger_file(char *path, size_t n) {
  // 有状态资产：该方案首次使用时从旧位置复制快照（2026-11-22 分目录）
  return llm_state_file_path("user_ledger.tsv", path, n);
}

// 指定方案的账本路径（切方案落盘旧账本用，2026-11-22）
static bool user_ledger_file_for(const std::string &sid, char *path,
                                 size_t n) {
  return llm_state_file_path_for(sid, "user_ledger.tsv", path, n);
}

// 含中文字符判定（U+4E00–U+9FFF；UTF-8 三字节首字节 E4–E9）。
static bool text_has_cjk_utf8(const std::string &w) {
  size_t i = 0;
  while (i < w.size()) {
    unsigned char c = (unsigned char)w[i];
    int len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2
            : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
    if (len == 3 && c >= 0xE4 && c <= 0xE9 && i + 2 < w.size() &&
        (unsigned char)w[i + 1] >= 0x80 && (unsigned char)w[i + 2] >= 0x80)
      return true;
    i += len;
  }
  return false;
}

// 按名字依次回退打开用户目录文件（新名优先、旧名兜底）。
static FILE *open_user_file(const char *const *names, int count) {
  const RimeApi *api = rime_get_api();
  if (!api || !api->get_user_data_dir)
    return nullptr;
  const char *ud = api->get_user_data_dir();
  if (!ud || !*ud)
    return nullptr;
  char path[MAX_PATH];
  for (int i = 0; i < count; i++) {
    snprintf(path, sizeof(path), "%s\\%s", ud, names[i]);
    if (FILE *f = fopen(path, "r"))
      return f;
  }
  return nullptr;
}

// 旧衰减账（user_eff.tsv / user_freq.tsv）: 5 字段 词\t码\tcommits\tdee\ttick。
// commits 对含中文词条 = 真实累计提交次数（两处计数同源同一提交），迁移时
// 直接作为 cum——可补回 2026-11-16 累计账读取事故丢失的次数。旧词级行
// （4/2 字段）不再迁移：分键语义下无法拆分到词码对。
static void user_stats_load_legacy_eff() {
  static const char *names[] = {"user_eff.tsv", "user_freq.tsv"};
  FILE *f = open_user_file(names, 2);
  if (!f)
    return;
  char line[1024];
  long long max_tick = 0, tick_hdr = 0;
  while (fgets(line, sizeof(line), f)) {
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
      line[--len] = 0;
    if (strncmp(line, "#tick=", 6) == 0) {
      tick_hdr = atoll(line + 6);
      continue;
    }
    char *p[6];
    int nf = 0;
    p[nf++] = line;
    while (nf < 6) {
      char *t = strchr(p[nf - 1], '\t');
      if (!t)
        break;
      *t = 0;
      p[nf++] = t + 1;
    }
    if (nf < 5)
      continue;
    UserStatEntry e;
    e.dee = atof(p[3]);
    e.tick = atoll(p[4]);
    e.cum = text_has_cjk_utf8(p[0]) ? atoll(p[2]) : 0;
    if (e.dee > 0 || e.cum > 0) {
      g_user_stats[std::string(p[0]) + "\t" + p[1]] = e;
      if (e.tick > max_tick)
        max_tick = e.tick;
    }
  }
  fclose(f);
  if (tick_hdr > 0)
    g_user_tick = tick_hdr;
  else if (g_user_tick <= 0)
    g_user_tick = max_tick;
}

// 旧累计账（user_unigram.tsv / user_bigram.tsv）: u\t词\t码\t次数。
// 旧行照原值接管（含非中文行, 保持迁移前评分口径）；新提交只对含中文
// 词条递增 cum。3 字段旧词级 u 行与旧 b 行忽略（合并口径语义已废弃）。
static void user_stats_load_legacy_uni() {
  static const char *names[] = {"user_unigram.tsv", "user_bigram.tsv"};
  FILE *f = open_user_file(names, 2);
  if (!f)
    return;
  char line[1024];
  while (fgets(line, sizeof(line), f)) {
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
      line[--len] = 0;
    if (strncmp(line, "#n=", 3) == 0)
      continue;  // n_seen 不再记录/消费（2026-11-17 用户定案）
    char *p[4];
    int nf = 0;
    p[nf++] = line;
    while (nf < 4) {
      char *t = strchr(p[nf - 1], '\t');
      if (!t)
        break;
      *t = 0;
      p[nf++] = t + 1;
    }
    if (nf < 4 || strcmp(p[0], "u") != 0)
      continue;
    long long n = atoll(p[3]);
    auto key = std::string(p[1]) + "\t" + p[2];
    auto it = g_user_stats.find(key);
    if (it != g_user_stats.end()) {
      if (n > it->second.cum)
        it->second.cum = n;
    } else {
      UserStatEntry e;
      e.cum = n;
      g_user_stats[key] = e;
    }
  }
  fclose(f);
}

// 用户词频 → beam token 先验（2026-12-09 用户令）：账本（重）载后全量重建
// beam 侧镜像；bump/refund 走单条增量（见 user_stats_bump_at / refund）。
// g_beam_uf_gen = 镜像对应的账本代次：载入/切方案/模型重建后首键对齐，
// 增量路径同步推进，避免每键 O(N) 全量重灌。空账本 = 零扰动。
static long long g_beam_uf_gen = -1;
static void beam_uf_sync_all() {
  // 模型未就绪（Beam 未 Init）时先跳过，首键由 Collect 的代次检查补灌。
  if (!rime_llm_beam::Beam::Instance().ready()) return;
  rime_llm_beam::Beam::Instance().UserFreqClear();
  for (const auto &kv : g_user_stats) {
    const size_t tab = kv.first.find('\t');
    if (tab == std::string::npos) continue;
    rime_llm_beam::Beam::Instance().UserFreqPut(
        kv.first.substr(0, tab), kv.first.substr(tab + 1), kv.second.dee,
        kv.second.tick);
  }
  g_beam_uf_gen = g_ledger_src_gen;
}

static void user_stats_ensure_loaded() {
  std::lock_guard<std::recursive_mutex> lk(g_ledger_mu);  // 回撤退款跨线程
  const std::string sid = llm_schema_dir_name();
  if (g_user_stats_loaded && g_stats_schema == sid)
    return;
  if (g_user_stats_loaded) {
    // 方案切换（2026-11-22 分目录）：旧方案账本落盘到旧目录后重载新方案
    user_stats_save_to(g_stats_schema);
    g_user_stats.clear();
  }
  g_user_stats_loaded = true;
  g_stats_schema = sid;
  ++g_ledger_src_gen;   // 账本（重）载 → 有序源索引失效
  char path[MAX_PATH];
  if (!user_ledger_file(path, sizeof(path))) {
    beam_uf_sync_all();
    return;
  }
  FILE *f = fopen(path, "r");
  if (!f) {
    // 首次升级：旧两账本一次性合并（只读, 旧文件保留；落盘写新账本）
    user_stats_load_legacy_eff();
    user_stats_load_legacy_uni();
    beam_uf_sync_all();
    return;
  }
  char line[1024];
  long long max_tick = 0, tick_hdr = 0;
  while (fgets(line, sizeof(line), f)) {
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
      line[--len] = 0;
    if (line[0] == '#') {
      // 首行 #tick=N; 其余 # 行 = 列含义注释（2026-11-20 起落盘自带）
      if (strncmp(line, "#tick=", 6) == 0)
        tick_hdr = atoll(line + 6);
      continue;
    }
    // 新: 词\t码\tdee\ttick\tcum; 旧(2026-11-20 前): s\t词\t码\tdee\ttick\tcum
    char *p[6];
    int nf = 0;
    p[nf++] = line;
    while (nf < 6) {
      char *t = strchr(p[nf - 1], '\t');
      if (!t)
        break;
      *t = 0;
      p[nf++] = t + 1;
    }
    const char *word, *code, *dee, *tk, *cu;
    if (nf == 6 && strcmp(p[0], "s") == 0) {  // 旧 s 行
      word = p[1]; code = p[2]; dee = p[3]; tk = p[4]; cu = p[5];
    } else if (nf == 5) {  // 2026-11-20 起新格式（词必非 ASCII, 不会撞 s 行）
      word = p[0]; code = p[1]; dee = p[2]; tk = p[3]; cu = p[4];
    } else {
      continue;
    }
    UserStatEntry e;
    e.dee = atof(dee);
    e.tick = atoll(tk);
    e.cum = atoll(cu);
    g_user_stats[std::string(word) + "\t" + code] = e;
    if (e.tick > max_tick)
      max_tick = e.tick;
  }
  fclose(f);
  if (tick_hdr > 0)
    g_user_tick = tick_hdr;
  else if (g_user_tick <= 0)
    g_user_tick = max_tick;
  beam_uf_sync_all();   // 账本镜像重建（2026-12-09）
}

// ── 词级聚合回退（2026-11-27，源码版；与插件版 word_agg 同构）──
// 层1/融合查询键 = (词, 候选 span 切片码)；账本存储键 = (词, 词自己的段码)。
// 整句模式下两者不同构（整段码查询命中仅 0.2–1.4%，词级键 7–12%），精确键
// miss 时回退**词级聚合**：Σ各码形 eff（各按自己的 tick 衰减）/ Σcum。
// 索引随账本 gen 惰性重建（载入/bump/refund 都递增 g_ledger_src_gen）。
// A/B：`RIME_LLM_FREQ_AGG=0` → 纯精确键（旧行为）。
struct WordAggEntry {
  long long cum = 0;
  std::vector<std::pair<long long, double>> forms;  // (tick, dee)
};
static std::map<std::string, WordAggEntry> g_word_agg;
static unsigned long long g_word_agg_gen = ~0ull;

static bool freq_agg_enabled() {
  static const bool on = getenv("RIME_LLM_FREQ_AGG") != nullptr
                             ? std::string(getenv("RIME_LLM_FREQ_AGG")) != "0"
                             : true;
  return on;
}

// 需已持 g_ledger_mu
static void word_agg_ensure() {
  user_stats_ensure_loaded();
  if (g_word_agg_gen == g_ledger_src_gen)
    return;
  g_word_agg.clear();
  for (const auto &kv : g_user_stats) {
    const size_t tab = kv.first.find('\t');
    if (tab == string::npos)
      continue;
    auto &a = g_word_agg[kv.first.substr(0, tab)];
    a.forms.emplace_back(kv.second.tick, kv.second.dee);
    a.cum += kv.second.cum;
  }
  g_word_agg_gen = g_ledger_src_gen;
}

static double word_agg_eff(const std::string &w) {
  auto it = g_word_agg.find(w);
  if (it == g_word_agg.end())
    return 0;
  double s = 0;
  for (const auto &f : it->second.forms)
    if (f.second > 0)
      s += f.second * exp((double)(f.first - g_user_tick) / kFreqTau);
  return s;
}

static long long word_agg_cum(const std::string &w) {
  auto it = g_word_agg.find(w);
  return it == g_word_agg.end() ? 0 : it->second.cum;
}

// 衰减有效计数 (融合用): rime formula_d 查询式（词码对）
static double user_freq_eff(const std::string &w, const std::string &code) {
  std::lock_guard<std::recursive_mutex> lk(g_ledger_mu);  // 回撤退款跨线程
  user_stats_ensure_loaded();
  word_agg_ensure();
  auto it = g_user_stats.find(w + "\t" + code);
  if (it == g_user_stats.end() || it->second.dee <= 0) {
    if (!freq_agg_enabled())
      return 0;
    return word_agg_eff(w);   // 词级聚合回退（跨码形/跨段长）
  }
  return it->second.dee *
         exp((double)(it->second.tick - g_user_tick) / kFreqTau);
}

// ── 用户累计 Unigram 计数 (v3 2026-11-06; 累计 Bigram 退役 2026-11-08) ──
// 融合项 = log(uni+1)（2026-11-11 简化：原 log p1 的分母与 δ 缩放均为窗内
// 常数 = 排序不变量，位级等价去除）。累计 Bigram 项已于 2026-11-08 退役。
// 累计计数与衰减计数同存 user_ledger.tsv 的 cum 列（2026-11-17 合并）；
// n_seen 连记录一并取消（不参与打分, 无消费方）。
static double user_unigram_term(const std::string &x, const std::string &code) {
  std::lock_guard<std::recursive_mutex> lk(g_ledger_mu);  // 回撤退款跨线程
  user_stats_ensure_loaded();
  word_agg_ensure();
  auto it = g_user_stats.find(x + "\t" + code);
  long long cum;
  if (it == g_user_stats.end()) {
    if (!freq_agg_enabled())
      return 0;
    cum = word_agg_cum(x);   // 词级聚合回退（Σ 各码形累计）
  } else {
    cum = it->second.cum;
  }
  return log((double)(cum + 1));
}

// 累计 unigram 原始计数（调试窗口"累计频"列 / CE 偏置 fade 门用）
static long long user_uni_count(const std::string &x, const std::string &code) {
  std::lock_guard<std::recursive_mutex> lk(g_ledger_mu);  // 回撤退款跨线程
  user_stats_ensure_loaded();
  word_agg_ensure();
  auto it = g_user_stats.find(x + "\t" + code);
  if (it != g_user_stats.end())
    return it->second.cum;
  return freq_agg_enabled() ? word_agg_cum(x) : 0;
}

// ── CE 偏置（2026-11-26 改名；原「词码对（扣分）修正」）─────────────
// 表放用户目录 `llm_rerank/<方案>/ce_bias.tsv`（属有状态资产；旧名
// llm_pairfix.tsv 只读兜底一次），行 `词<TAB>码<TAB>分数`（无第三列 =
// 默认 -5）；`#` 注释；无文件 = 机制休眠；融合读一次（每窗一次，相对推理
// 成本可忽略）——编辑即时生效。
// **只承载负分**（2026-11-26 用户定案：字词两种键都不支持正分；正分行
// 读取端跳过）。fade：用户该 (词,码) 累计 >= kCeBiasFadeUni 次 -> 让位。
// 旧 2026-11-13 pairfix 推导（wiki 拆半/用户域回放）保留在文件头历史注释：
// 与@vkh 等污染对按字频抬分；负分只破 CE 险胜的近平局。
//
// 字-音节偏置（同属「CE 偏置」，已落地 T1）：单字候选按
// min(0, log P(读音|字)) 修正（λ=1，只打折），与词键同表、按候选文本长度
// 分流。生成器 = 研究库 `eval/tools/gen_ce_bias_share.py`。
static const double kCeBiasPenaltyDefault = 5.0;
static const long long kCeBiasFadeUni = 3;

static bool ce_bias_file(char *path, size_t n) {
  // 有状态资产：该方案首次使用时从旧位置复制快照（2026-11-22 分目录）
  if (llm_state_file_path("ce_bias.tsv", path, n) &&
      GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
    return true;
  // 旧名兜底（只读；改名后首次运行时用）
  return llm_state_file_path("llm_pairfix.tsv", path, n);
}

// 读 CE 偏置表 → out[key 词\t码] = 负分；false = 文件缺失（休眠）
static bool ce_bias_table(std::map<std::string, double> *out) {
  char path[MAX_PATH];
  if (!ce_bias_file(path, sizeof(path)))
    return false;
  FILE *f = fopen(path, "r");
  if (!f)
    return false;
  char line[512];
  while (fgets(line, sizeof(line), f)) {
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
      line[--len] = '\0';
    if (!len || line[0] == '#')
      continue;
    char *t1 = strchr(line, '\t');
    if (!t1)
      continue;
    *t1 = '\0';
    char *t2 = strchr(t1 + 1, '\t');
    // 无第三列 = 默认 -5；第三列负数 = 扣分。2026-11-26：正分行跳过
    // （字词两种键都不支持正分）。
    double delta = -kCeBiasPenaltyDefault;
    if (t2) {
      *t2 = '\0';
      char *end = nullptr;
      double v = strtod(t2 + 1, &end);
      if (end == t2 + 1)
        continue;  // 第三列非法：与插件版一致，跳过
      if (v > 0.0)
        continue;
      delta = v;
    }
    if (*line && *(t1 + 1))
      (*out)[std::string(line) + "\t" + (t1 + 1)] = delta;
  }
  fclose(f);
  return true;
}

static size_t utf8_len(const std::string &s);   // 定义见文件后段

// 命中返回负分 CE 偏置；fade 让位（该 (词,码) 累计 ≥3 → 0）
static double ce_bias_delta(const std::map<std::string, double> &tbl,
                            const std::string &w,
                            const std::string &code) {
  // 词键只作用于**多字**候选（单字走字-音节键；否则 1 音节窗里
  // 「全码 == 音节码」会让同一行被两条路各加一次）
  if (utf8_len(w) == 1)
    return 0.0;
  auto it = tbl.find(w + "\t" + code);
  if (it == tbl.end() || it->second >= 0.0)
    return 0.0;
  if (user_uni_count(w, code) >= kCeBiasFadeUni)
    return 0.0;
  return it->second;
}

static void user_stats_save_to(const std::string &sid) {
  std::lock_guard<std::recursive_mutex> lk(g_ledger_mu);  // 回撤退款跨线程
  char path[MAX_PATH];
  const std::string target = sid.empty() ? llm_schema_dir_name() : sid;
  bool got = target == llm_schema_dir_name()
                 ? user_ledger_file(path, sizeof(path))
                 : user_ledger_file_for(target, path, sizeof(path));
  if (!got)
    return;
  FILE *f = fopen(path, "w");
  if (!f)
    return;
  fprintf(f, "#tick=%lld\n", g_user_tick);
  // 列含义注释（2026-11-20 起每帧自带；读取端跳过一切 # 行）
  fprintf(f, "#词\t码\t衰减计数dee\t最近提交tick\t累计次数cum\n");
  fprintf(f, "#码可空（2026-11-21 起简码/顶屏提交也记录完整输入码，空码仅剩"
             "无 composition 的边缘提交）；dee 每词提交 = 1 + dee·exp(-Δ/400)；"
             "tick 每词提交 +1；cum 仅中文词递增\n");
  for (auto &kv : g_user_stats) {
    // 落盘修剪：衰减有效计数 <1e-3 且无累计提交的冷词条不写（对融合分
    // 影响 <0.002 nats）——含中文词条 cum>0 终身保留（旧累计账语义），
    // 非中文行（全角标点等）随衰减淘汰，文件有界于中文词表规模。
    double eff = kv.second.dee *
                 exp((double)(kv.second.tick - g_user_tick) / kFreqTau);
    if (eff < 1e-3 && kv.second.cum <= 0)
      continue;
    fprintf(f, "%s\t%.3f\t%lld\t%lld\n", kv.first.c_str(), kv.second.dee,
            kv.second.tick, kv.second.cum);
  }
  fclose(f);
}

static void user_stats_save() {
  user_stats_save_to(g_stats_schema);
}

// 入账门检（2026-11-20 用户定案：仅计含中文的上屏——纯标点不入账，标点
// 永不进重排窗口，dee 纯浪费且常用标点（，。）持续 bump 永不达修剪线）；
// 门检失败连 tick 也不推，更同源 rime userdb "词条提交才推 tick"。
static bool user_stats_bump_gates(const std::string &w) {
  bool has_non_ascii = false;
  for (unsigned char ch : w)
    if (ch >= 0x80) {
      has_non_ascii = true;
      break;
    }
  if (!has_non_ascii)
    return false;
  return text_has_cjk_utf8(w);
}

// 显式 tick 版本（2026-11-26 整句词频归因）。2026-12-10 用户令：整句提交
// 也**逐词 +1**（τ=400 以词为单位；N 词按顺序各占一个 tick）——旧「一次
// commit 事件 +1、N 词共享」会让衰减时钟以句为单位，与词单位标定不对应。
// 单词条路径 = bump（自动 ++g_user_tick）。
static void user_stats_bump_at(const std::string &w, const std::string &code,
                               long long tick) {
  if (!user_stats_bump_gates(w))
    return;
  std::lock_guard<std::recursive_mutex> lk(g_ledger_mu);  // 回撤退款跨线程
  user_stats_ensure_loaded();
  UserStatEntry &e = g_user_stats[w + "\t" + code];
  // [回撤退款] bump 前快照进浅撤销栈（cap 4，回撤环总在近处）
  e.hist.push_back({tick, e.dee, e.tick, e.cum});
  if (e.hist.size() > 4)
    e.hist.erase(e.hist.begin());
  e.dee = 1 + e.dee * exp((double)(e.tick - tick) / kFreqTau);
  e.tick = tick;
  ++e.cum;
  ++g_ledger_src_gen;   // 有序源索引失效
  // 用户词频进 beam（2026-12-09）：增量同步 token 先验镜像。
  rime_llm_beam::Beam::Instance().UserFreqPut(w, code, e.dee, e.tick);
  if (rime_llm_beam::Beam::Instance().ready())
    g_beam_uf_gen = g_ledger_src_gen;
  if (++g_user_stats_dirty >= 20) {
    user_stats_save();
    g_user_stats_dirty = 0;
  }
}

static void user_stats_bump(const std::string &w, const std::string &code) {
  // 2026-12-09 用户令：整句模式恢复入账（用户词频作为 beam token 先验）。
  // 12-06 直通取消的是**层1 查询**，不是账本本身；查询路径仍跳过，所以
  // 不会重现 fen/fei/fan 洪水。
  if (!user_stats_bump_gates(w))  // 门检在前：被拒提交不推 tick
    return;
  std::lock_guard<std::recursive_mutex> lk(g_ledger_mu);  // 回撤退款跨线程
  user_stats_ensure_loaded();
  ++g_user_tick;
  user_stats_bump_at(w, code, g_user_tick);  // 递归锁同线程重入
}

// [回撤退款]（2026-11-20）: 提交被回撤（M backspace/delete/undo）→ 撤销
// 该次 bump。按条目撤销栈顶 tick 匹配提交 tick → 恢复 bump 前像（d/t/c
// 精确还原）；栈空（跨重启）/tick 不配 → 不退（回退现行为）。退款立即
// 落盘（悬在内存被杀进程吞掉就白退）；cum=0 的错词由既有修剪规则自然
// 淘汰。server IPC 线程调用（reset hook），与引擎线程 bump/查询互斥。
static bool user_stats_refund(const std::string &w, const std::string &code,
                              long long tick) {
  std::lock_guard<std::recursive_mutex> lk(g_ledger_mu);
  user_stats_ensure_loaded();
  auto it = g_user_stats.find(w + "\t" + code);
  if (it == g_user_stats.end() || it->second.hist.empty())
    return false;
  UserStatEntry::Snap s = it->second.hist.back();
  if (s.tick != tick)
    return false;
  it->second.hist.pop_back();
  it->second.dee = s.dee;
  it->second.tick = s.t;
  it->second.cum = s.cum;
  ++g_ledger_src_gen;   // 有序源索引失效
  // 用户词频进 beam（2026-12-09）：退款还原镜像（无账目 → 删除条目）。
  if (it->second.dee > 0)
    rime_llm_beam::Beam::Instance().UserFreqPut(w, code, it->second.dee,
                                               it->second.tick);
  else
    rime_llm_beam::Beam::Instance().UserFreqErase(w, code);
  if (rime_llm_beam::Beam::Instance().ready())
    g_beam_uf_gen = g_ledger_src_gen;
  user_stats_save();
  g_user_stats_dirty = 0;
  return true;
}

// ── 账本有序源（2026-11-27）: script_translator 第三候选源的数据出口 ──
// 词级聚合（2026-11-27 B2）：返回该词的**全部码形**（按 cum 降序，仅供消费
// 侧逐个试切音节）+ **跨码形聚合**的当前衰减 eff（词级总词频；eff < 0.5 的
// 冷词不入源）。**不做音节切分**（本文件无词典表）——原始码串交消费侧
// （script_translator 经词典 syllabary 切分，切不开就换下一个码形）。
// 结构布局须与 script_translator.cc 顶部的声明逐字一致（ad-hoc 跨文件先例
// = g_llm_pending_confirm_query, context.cc:19）。
struct LedgerSrcEntry {
  string word;
  vector<string> codes;
  double eff;
};

size_t g_llm_user_source_gen() {
  std::lock_guard<std::recursive_mutex> lk(g_ledger_mu);
  user_stats_ensure_loaded();
  return g_ledger_src_gen;
}

void g_llm_user_source_entries(vector<LedgerSrcEntry> *out) {
  if (!out)
    return;
  std::lock_guard<std::recursive_mutex> lk(g_ledger_mu);
  user_stats_ensure_loaded();
  // 每词：收集全部非空码形（cum 降序、并列取 dee 高）+ 跨码形聚合 eff
  struct CodeForm {
    string code;
    long long cum;
    double dee;
    long long tick;
  };
  map<string, vector<CodeForm>> forms;
  for (const auto &kv : g_user_stats) {
    const size_t tab = kv.first.find('\t');
    if (tab == string::npos)
      continue;
    const string w = kv.first.substr(0, tab);
    const string c = kv.first.substr(tab + 1);
    if (c.empty())
      continue;   // 空码条目（捕获失败提交）不可音节化
    const UserStatEntry &e = kv.second;
    forms[w].push_back(CodeForm{c, e.cum, e.dee, e.tick});
  }
  out->clear();
  const double now = static_cast<double>(g_user_tick);
  for (auto &kv : forms) {
    auto &v = kv.second;
    std::stable_sort(v.begin(), v.end(),
                     [](const CodeForm &a, const CodeForm &b) {
                       if (a.cum != b.cum)
                         return a.cum > b.cum;
                       return a.dee > b.dee;
                     });
    // 跨码形聚合 eff：每条目各自按自己的 tick 衰减后求和（各码形是不同
    // 提交事件的独立证据，词频总和 = 该词的真实使用量）
    double eff = 0.0;
    LedgerSrcEntry le;
    le.word = kv.first;
    le.codes.reserve(v.size());
    for (const auto &f : v) {
      le.codes.push_back(f.code);
      if (f.dee > 0)
        eff += f.dee * exp((f.tick - now) / kFreqTau);
    }
    if (eff < 0.5)
      continue;
    le.eff = eff;
    out->push_back(std::move(le));
  }
  // 热词优先：消费侧有总封顶（64），按 eff 降序保证截断取的是最热词
  // 而非词表字母序前缀（UTF-8 序会把常用汉字词排到尾部被截掉）
  std::stable_sort(out->begin(), out->end(),
                   [](const LedgerSrcEntry &a, const LedgerSrcEntry &b) {
                     return a.eff > b.eff;
                   });
}

// 最近一次候选窗的输入码（词码对记账 OnCommit 用; engine thread 写读）
static std::string g_last_input;

// ============================================================
// 记录文件（2026-11-17 用户定案：只保留两个文件）
//   常开语料 rime_llm_corpus.tsv（TSV，不轮转，独立可分析）
//   按需 debug rime_llm_debug.txt（| 分隔，10MB 单轮转）
// 事件 ID 串联两文件；debug 只写语料没有的字段（CE/eff/耗时/错误），
// 不重复词/码/上下文/候选序/配置。
// ============================================================
static const char *kCorpusFile = "rime_llm_corpus.tsv";
static const char *kDebugFile = "rime_llm_debug.txt";
static const char *kCorpusMagic = "#RIME_CORPUS\tv2\t";
static const char *kDebugMagic = "#RIME_DEBUG|v2|";
static const unsigned long long kDebugRotateBytes = 10ull * 1024 * 1024;
static std::mutex g_log_mu;
// 头部检查按**路径**缓存（2026-11-22 分方案）：同一进程可能写多个方案的
// 语料/debug 文件，一次性布尔会让第二个方案跳过头部校验直接追加
static std::string g_corpus_checked_path;
static bool g_corpus_ok = true;
static std::string g_debug_checked_path;
static bool g_debug_ok = true;
static std::atomic<long long> g_event_seq{0};
static std::mutex g_event_mu;
static std::string g_last_event_id;

struct LastWindow {
  std::string id;
  std::string code;
  std::vector<std::string> engine;
  std::vector<std::string> window;
  std::vector<std::string> final_list;
  long long tick = 0;
};
static LastWindow g_last_window;  // engine thread only (Apply/Collect/OnCommit)

// [回撤退款]（2026-11-20）提交栈（cap 8）: OnCommit（引擎线程）压入，
// reset hook（server IPC 线程）在 backspace/delete/undo 时弹出退款；
// navigation/enter/focus 边界清栈——与语料 strict 弹栈口径逐字对齐。
// words 非空 = 词级归因的组记录（2026-11-26）：一次提交 N 个词条目整组
// 退款（弹栈粒度仍是「一次提交」）；word/code 保留组内首词供 RF 显示。
struct CommitRec {
  std::string word;
  std::string code;
  long long tick = 0;
  std::string cid;
  std::vector<std::pair<std::string, std::string>> words;  // (词, 码)
  // 2026-12-10 用户令：整句归因 tick 逐词；ticks 与 words 平行（组退款用）。
  std::vector<long long> ticks;
};
static std::mutex g_commit_mu;
static std::vector<CommitRec> g_commit_stack;
static void commit_stack_push(const std::string &word,
                              const std::string &code, long long tick,
                              const std::string &cid,
                              std::vector<std::pair<std::string, std::string>>
                                  words = {},
                              const std::vector<long long> &ticks = {}) {
  std::lock_guard<std::mutex> lk(g_commit_mu);
  CommitRec rec;
  rec.word = word;
  rec.code = code;
  rec.tick = tick;
  rec.cid = cid;
  rec.words = std::move(words);
  rec.ticks = ticks;
  g_commit_stack.push_back(rec);
  if (g_commit_stack.size() > 8)
    g_commit_stack.erase(g_commit_stack.begin());
}
static void commit_stack_clear() {
  std::lock_guard<std::mutex> lk(g_commit_mu);
  g_commit_stack.clear();
}

static bool log_file_path(const char *filename, char *path, size_t n) {
  // 2026-11-21 起 corpus/debug 收进用户文件夹 llm_rerank 子目录
  // （llm_file_path 内含根目录旧文件一次性迁移）；用户目录不可得才回退 %TEMP%
  if (llm_file_path(filename, path, n))
    return true;
#ifdef _WIN32
  char tmp[MAX_PATH];
  GetTempPathA(sizeof(tmp), tmp);
  snprintf(path, n, "%s%s", tmp, filename);
  return true;
#else
  (void)path;
  (void)n;
  return false;
#endif
}

static std::string now_stamp() {
#ifdef _WIN32
  SYSTEMTIME st;
  GetLocalTime(&st);
  char b[40];
  snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d:%02d.%03d", st.wYear,
           st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
           st.wMilliseconds);
  return b;
#else
  std::time_t t = std::time(nullptr);
  std::tm tm_buf;
  localtime_r(&t, &tm_buf);
  char b[32];
  std::strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S", &tm_buf);
  return b;
#endif
}

static std::string now_hms() {
  std::time_t t = std::time(nullptr);
  std::tm tm_buf;
#ifdef _WIN32
  localtime_s(&tm_buf, &t);
#else
  localtime_r(&t, &tm_buf);
#endif
  char ts[16];
  std::strftime(ts, sizeof(ts), "%H:%M:%S", &tm_buf);
  return ts;
}

static std::string new_event_id(const char *kind, long long tick) {
  (void)kind;
  long long seq = ++g_event_seq;
#ifdef _WIN32
  SYSTEMTIME st;
  GetLocalTime(&st);
  char b[96];
  snprintf(b, sizeof(b), "%04d%02d%02dT%02d%02d%02d%03d-%lld-%04lld",
           st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
           st.wMilliseconds, tick, seq);
  return b;
#else
  char b[64];
  snprintf(b, sizeof(b), "0-%lld-%04lld", tick, seq);
  return b;
#endif
}

static void remember_event(const std::string &id) {
  std::lock_guard<std::mutex> lk(g_event_mu);
  g_last_event_id = id;
}

static std::string last_event_id() {
  std::lock_guard<std::mutex> lk(g_event_mu);
  return g_last_event_id;
}

static std::string tsv_escape(const std::string &s) {
  std::string t;
  t.reserve(s.size() + 8);
  for (char c : s) {
    switch (c) {
      case '\\': t += "\\\\"; break;
      case '\t': t += "\\t"; break;
      case '\n': t += "\\n"; break;
      case '\r': t += "\\r"; break;
      default: t += c;
    }
  }
  return t;
}

static std::string pipe_escape(const std::string &s) {
  std::string t = s;
  for (auto &c : t) {
    if (c == '|')
      c = '/';
    else if (c == '\n' || c == '\r')
      c = ' ';
  }
  return t;
}

static std::string cand_escape(const std::string &s) {
  std::string t;
  t.reserve(s.size() + 8);
  for (char c : s) {
    switch (c) {
      case '\\': t += "\\\\"; break;
      case ',': t += "\\,"; break;
      case '\t': t += "\\t"; break;
      case '\n': t += "\\n"; break;
      case '\r': t += "\\r"; break;
      default: t += c;
    }
  }
  return t;
}

static std::string join_strs(const std::vector<std::string> &v, size_t maxn) {
  std::string t;
  size_t n = v.size() < maxn ? v.size() : maxn;
  for (size_t i = 0; i < n; i++) {
    if (i)
      t += ',';
    t += cand_escape(v[i]);
  }
  return t;
}

static std::vector<std::string> texts_of(const std::vector<an<Candidate>> &v,
                                         size_t maxn) {
  std::vector<std::string> out;
  size_t n = v.size() < maxn ? v.size() : maxn;
  out.reserve(n);
  for (size_t i = 0; i < n; i++)
    out.push_back(v[i]->text());
  return out;
}

static std::string ctx_tail(const std::string &s, size_t n) {
  if (s.size() <= n)
    return s;
  size_t cut = s.size() - n;
  while (cut < s.size() && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
    ++cut;
  return s.substr(cut);
}

static std::string path_base(const std::string &p) {
  size_t x = p.find_last_of("\\/");
  return x == std::string::npos ? p : p.substr(x + 1);
}

static bool check_header_locked(const char *path, const char *magic,
                                const char *header_line) {
  FILE *f = fopen(path, "rb");
  if (f) {
    char line[512] = {0};
    bool has_line = fgets(line, sizeof(line), f) != nullptr;
    fclose(f);
    if (has_line)
      return strncmp(line, magic, strlen(magic)) == 0;
    // 空文件（外部清空/轮转竞态的产物）：无数据可丢，"wb" 重写头救活——
    // 此前 fgets 返回 NULL 直接判坏 → 写入器对空文件全静默（2026-11-27
    // 深夜真机实锤，fix-history 七）；非空无头文件仍按坏文件拒绝（无法
    // 安全补头）。
    f = fopen(path, "wb");
    if (!f)
      return false;
    fputs(header_line, f);
    fputc('\n', f);
    fclose(f);
    return true;
  }
  f = fopen(path, "ab");
  if (!f)
    return false;
  fputs(header_line, f);
  fputc('\n', f);
  fclose(f);
  return true;
}

static void corpus_write_raw(const std::string &line) {
  std::lock_guard<std::mutex> lk(g_log_mu);
  char path[MAX_PATH];
  if (!log_file_path(kCorpusFile, path, sizeof(path)))
    return;
  // 头校验每次写入都做 (2026-11-27): 同 debug_write_raw 的轮转/外部挪动
  // 后无头文件问题——校验失败/文件缺失即补写头, 不再按路径缓存一次。
  g_corpus_ok = check_header_locked(
      path, kCorpusMagic,
      (std::string(kCorpusMagic) + now_stamp() + "\tsource").c_str());
  if (!g_corpus_ok)
    return;
  FILE *f = fopen(path, "ab");
  if (!f)
    return;
  fwrite(line.data(), 1, line.size(), f);
  fputc('\n', f);
  fclose(f);
}

// ── debug 每键批量缓冲（2026-11-27）────────────────────────────────
// debug_fusion=true 的逐行写（整句 ~41 行 D/键，每行 头校验×2 + 轮转检查
// + 追加 ≈ 4-5 次文件开合）实测 +288ms/键，被文件系统过滤放大 → 宿主键
// 队列积压（曾伪装成「space 落刷新窗被吞」，见 fix-history 2026-11-27）。
// 改为事件内缓冲、Collect 事件尾一次落盘（一次头校验 + 一次轮转 + 一次
// 追加）。guard 外调用点（提交 E 行 / 其它线程 log_error）保持逐行即时
// 写。缓冲上限 256KB、首行超龄 50ms 兜底（事件异常中断也不丢行、不无限
// 迟到）。缓冲受 g_log_mu 保护（与即时路径同锁，跨线程 log_error 安全）。
static std::string g_dbg_batch;
static std::chrono::steady_clock::time_point g_dbg_batch_t0{};
static int g_dbg_batch_depth = 0;  // 仅引擎线程置位（Collect 同线程）

// 批量落盘（调用方持 g_log_mu）。路径在 flush 时解析——Collect 事件内
// 方案不会切换，缓冲行与落盘路径天然一致。
static void debug_batch_flush_locked() {
  if (g_dbg_batch.empty())
    return;
  std::string out;
  out.swap(g_dbg_batch);
  char path[MAX_PATH];
  if (!log_file_path(kDebugFile, path, sizeof(path)))
    return;
  g_debug_ok = check_header_locked(
      path, kDebugMagic,
      (std::string(kDebugMagic) + now_stamp() + "|source").c_str());
  if (!g_debug_ok)
    return;
  rotate_if_large(path, kDebugRotateBytes);
  g_debug_ok = check_header_locked(
      path, kDebugMagic,
      (std::string(kDebugMagic) + now_stamp() + "|source").c_str());
  if (!g_debug_ok)
    return;
  FILE *f = fopen(path, "ab");
  if (!f)
    return;
  fwrite(out.data(), 1, out.size(), f);  // out 自带行尾换行
  fclose(f);
}

// 事件缓冲 guard（RAII）：Collect 事件段使用，最外层关闭时批量落盘；
// 最外层打开时先落掉上一事件异常中断的残留。
struct DbgBatchGuard {
  DbgBatchGuard() {
    std::lock_guard<std::mutex> lk(g_log_mu);
    if (++g_dbg_batch_depth == 1)
      debug_batch_flush_locked();
  }
  ~DbgBatchGuard() {
    std::lock_guard<std::mutex> lk(g_log_mu);
    if (--g_dbg_batch_depth == 0)
      debug_batch_flush_locked();
  }
};

static void debug_write_raw(const std::string &line, bool force) {
  if (!force && !g_debug_fusion)
    return;
  std::lock_guard<std::mutex> lk(g_log_mu);
  if (g_dbg_batch_depth > 0) {
    // 事件缓冲路径：追加大缓冲；上限 256KB 或首行 >50ms 旧 → 先落盘
    const bool stale =
        !g_dbg_batch.empty() &&
        std::chrono::steady_clock::now() - g_dbg_batch_t0 >
            std::chrono::milliseconds(50);
    if ((int)g_dbg_batch.size() >= (256 << 10) || stale)
      debug_batch_flush_locked();
    if (g_dbg_batch.empty())
      g_dbg_batch_t0 = std::chrono::steady_clock::now();
    g_dbg_batch += line;
    g_dbg_batch.push_back('\n');
    return;
  }
  char path[MAX_PATH];
  if (!log_file_path(kDebugFile, path, sizeof(path)))
    return;
  // 头校验每次写入都做 (2026-11-27 修, 原按路径缓存一次): rotate 把
  // .txt 挪去 .old 后, 新 .txt 由 fopen("ab") 创建时**不带文件头** →
  // 下一进程的校验读到数据行 → g_debug_ok 恒 false → 所有 debug 写入
  // (含 force 行) 跨进程静默死亡 (2026-11-27 07:02 轮转后实锤: 三轮
  // 真机测试的 pfx 日志全部丢失)。校验失败/文件缺失会补写头。
  g_debug_ok = check_header_locked(
      path, kDebugMagic,
      (std::string(kDebugMagic) + now_stamp() + "|source").c_str());
  if (!g_debug_ok)
    return;
  rotate_if_large(path, kDebugRotateBytes);
  g_debug_ok = check_header_locked(
      path, kDebugMagic,
      (std::string(kDebugMagic) + now_stamp() + "|source").c_str());
  if (!g_debug_ok)
    return;
  FILE *f = fopen(path, "ab");
  if (!f)
    return;
  fwrite(line.data(), 1, line.size(), f);
  fputc('\n', f);
  fclose(f);
}

static void log_msg(const char *fmt, ...) {
  if (!g_debug_fusion)
    return;
  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  debug_write_raw(std::string("-|X|scope=ops|msg=") + pipe_escape(buf), false);
}

static void log_error(const char *fmt, ...) {
  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  debug_write_raw(std::string("-|X|scope=error|msg=") + pipe_escape(buf), true);
}

static std::string write_w(const std::string &id, const std::string &src,
                           const std::string &code, const std::string &ctx,
                           const std::vector<std::string> &engine,
                           const std::vector<std::string> &window,
                           const std::vector<std::string> &final_list,
                           long long tick, const std::string &status,
                           const std::string &skip, bool prep,
                           const std::string &flags,
                           const std::string &comp = std::string()) {
  std::string line = "W\t" + id + "\t" + now_stamp() + "\t" +
                     tsv_escape(src) + "\t" + tsv_escape(code) + "\t" +
                     tsv_escape(ctx_tail(ctx, 120)) + "\t" +
                     join_strs(engine, 10) + "\t" + join_strs(window, 20) +
                     "\t" + join_strs(final_list, 20) + "\t" +
                     std::to_string(tick) + "\t" + status + "\t" +
                     tsv_escape(skip) + "\t" + (prep ? "1" : "0") + "\t" +
                     tsv_escape(flags) + "\t" +
                     // v9（2026-11-27）：联想类标 =「窗内位次;最终序位次」
                     // （1 基、≤20、逗号分隔；空 = 无联想候选）。供离线统计
                     // 联想词的位置/选重率（字数启发式不可靠：余额=yu+e 与
                     // 月=yue 同 span、组句字数≠音节数）。
                     "comp=" + comp;
  corpus_write_raw(line);
  remember_event(id);
  g_last_window.id = id;
  g_last_window.code = code;
  g_last_window.engine = engine;
  g_last_window.window = window;
  g_last_window.final_list = final_list;
  g_last_window.tick = tick;
  return id;
}

static int rank_of(const std::vector<std::string> &v, const std::string &w) {
  for (size_t i = 0; i < v.size(); i++)
    if (v[i] == w)
      return (int)i + 1;
  return -1;
}

// v8（2026-11-26 整句词频归因）：可选 path 尾字段 =「词:码/词:码/…」
// （词级归因路径）；空 = 保持旧 11 字段形状。ref 匹配放宽为**后缀**——
// 归因 C 行码 = 各段码拼接，尾段窗码是其尾部（单段 == 全等）。
static std::string write_c(const std::string &word, const std::string &code,
                           long long tick, bool cjk,
                           const std::string &path = std::string()) {
  std::string ref;
  int re = -1, rw = -1, rf = -1;
  const std::string &wc = g_last_window.code;
  bool wl_match = !code.empty() && !wc.empty() &&
                  (wc == code ||
                   (code.size() >= wc.size() &&
                    code.compare(code.size() - wc.size(), wc.size(), wc) == 0));
  if (wl_match) {
    ref = g_last_window.id;
    re = rank_of(g_last_window.engine, word);
    rw = rank_of(g_last_window.window, word);
    rf = rank_of(g_last_window.final_list, word);
  }
  // 窗口只对应一次输入尝试：任何提交后消费，避免空码提交后旧窗被
  // 后续同码简码提交误引用。
  g_last_window = LastWindow();
  std::string id = new_event_id("C", tick);
  std::string line = "C\t" + id + "\t" + now_stamp() + "\t" + ref + "\t" +
                     tsv_escape(word) + "\t" + tsv_escape(code) + "\t" +
                     std::to_string(re) + "\t" + std::to_string(rw) + "\t" +
                     std::to_string(rf) + "\t" + std::to_string(tick) + "\t" +
                     (cjk ? "cjk=1" : "");
  if (!path.empty())
    line += "\t" + tsv_escape(path);
  corpus_write_raw(line);
  remember_event(id);
  return id;
}

static const char *reset_kind(const char *reason) {
  if (!reason)
    return "unknown";
  if (strcmp(reason, "focus:switch") == 0)
    return "focus";
  if (strcmp(reason, "editkey:backspace") == 0)
    return "backspace";
  if (strcmp(reason, "editkey:delete") == 0)
    return "delete";
  if (strcmp(reason, "editkey:navigation") == 0)
    return "navigation";
  if (strcmp(reason, "editkey:enter") == 0)
    return "enter";
  if (strcmp(reason, "editkey:undo-clipboard") == 0)
    return "undo-clipboard";
  return "unknown";
}

static void write_m(const char *reason) {
  std::string id = new_event_id("M", 0);
  std::string ref = last_event_id();
  std::string line = "M\t" + id + "\t" + now_stamp() + "\t" + ref + "\t" +
                     reset_kind(reason) + "\t\t";
  corpus_write_raw(line);
  int gen = 0;
  const RimeApi *api = rime_get_api();
  if (api && api->context_reset_generation)
    gen = api->context_reset_generation();
  debug_write_raw(id + "|R|gen=" + std::to_string(gen), false);
}

// [回撤退款] reset hook 调用（server IPC 线程）: backspace/delete/undo 弹
// 最近提交退款（RF debug 行只记 id+tick，词/码在 cid 关联的 C 行里）；
// navigation/enter/focus 边界清栈；未映射原因保守不动栈。
static void commit_stack_refund_or_clear(const char *reason) {
  const char *kind = reset_kind(reason);
  bool retract = !strcmp(kind, "backspace") || !strcmp(kind, "delete") ||
                 !strcmp(kind, "undo-clipboard");
  if (!retract) {
    if (!strcmp(kind, "unknown"))
      return;
    commit_stack_clear();
    return;
  }
  CommitRec rec;
  {
    std::lock_guard<std::mutex> lk(g_commit_mu);
    if (g_commit_stack.empty())
      return;
    rec = g_commit_stack.back();
    g_commit_stack.pop_back();
  }
  // 词级归因组记录（2026-11-26）：一次提交 N 个词条目整组退款；部分退款
  // 也算 ok（各条目独立 hist 栈，逐条精确还原）。
  bool ok = false;
  if (!rec.words.empty()) {
    for (size_t wi = 0; wi < rec.words.size(); wi++) {
      // 2026-12-10：归因组逐词 tick（ticks 与 words 平行）；旧记录无 ticks
      // 时回退提交级 tick。
      const long long t = wi < rec.ticks.size() ? rec.ticks[wi] : rec.tick;
      ok = user_stats_refund(rec.words[wi].first, rec.words[wi].second, t) ||
           ok;
    }
  } else {
    ok = user_stats_refund(rec.word, rec.code, rec.tick);
  }
  debug_write_raw(rec.cid + "|RF|refund=" + (ok ? "1" : "0") +
                      "|tick=" + std::to_string(rec.tick) +
                      (rec.words.empty()
                           ? ""
                           : "|n=" + std::to_string(rec.words.size())),
                  false);
}

static void write_h(const std::string &schema, const std::string &model) {
  char beta[16];
  snprintf(beta, sizeof(beta), "%.2f", g_freq_beta);
  std::string id = new_event_id("H", g_user_tick);
  std::string line = "H\t" + id + "\t" + now_stamp() + "\tsource\t" +
                     tsv_escape(schema) + "\t" + tsv_escape(path_base(model)) +
                     "\t" + tsv_escape(g_code_pattern) + "\t" +
                     std::to_string(g_ce_cands) + "\t" +
                     std::to_string(g_max_ctx_tokens) + "\t" +
                     (g_sentence_mode ? "1" : "0") + "\t" + beta + "\t400";
  corpus_write_raw(line);
}

// 诊断数值: 哨兵/非有限 → 短标记, 免 %f 展开 -1e308 撑爆行宽
static std::string dbg_num(double v) {
  if (!(v > -1e307))
    return "-inf";
  char b[32];
  snprintf(b, sizeof(b), "%.3f", v);
  return b;
}

// 右对齐 8 列版（CE 列哨兵 -1e10 若用 %8.3f 会展开成 16 字符撑破行宽）
static std::string dbg_num8(double v) {
  std::string s = dbg_num(v);
  if (s.size() < 8)
    s.insert(0, 8 - s.size(), ' ');
  return s;
}

// debug 行（只写语料没有的字段；首字段 = 语料事件 ID）
static void debug_write_p(const std::string &id, double total, bool prep) {
  char b[160];
  snprintf(b, sizeof(b), "%s|P|total=%.1f|prep=%d", id.c_str(), total,
           prep ? 1 : 0);
  debug_write_raw(b, false);
}

static void debug_write_d(const std::string &id, int final_rank, double ce,
                          double ce1, double ce2, double ce3, double eff,
                          double fb, double u1, int full, double key,
                          double sdelta, int cerank, int finrank, double q) {
  char b[512];
  snprintf(b, sizeof(b),
           "%s|D|%d|ce=%s|ce1=%s|ce2=%s|ce3=%s|eff=%.3f|fb=%.3f|u1=%.3f"
           "|full=%d|key=%s|sdelta=%g|cerank=%d|finrank=%d|q=%.2f",
           id.c_str(), final_rank, dbg_num(ce).c_str(), dbg_num(ce1).c_str(),
           dbg_num(ce2).c_str(), dbg_num(ce3).c_str(), eff, fb, u1, full,
           dbg_num(key).c_str(), sdelta, cerank, finrank, q);
  debug_write_raw(b, false);
}

static void debug_write_e(const std::string &id, double before, double after,
                          int dirty) {
  char b[192];
  snprintf(b, sizeof(b), "%s|E|eff_before=%.3f|eff_after=%.3f|dirty=%d",
           id.c_str(), before, after, dirty);
  debug_write_raw(b, false);
}

// ============================================================
// 实时调试管道 rime_llm_live（2026-11-10，与插件版 rime_llm.cpp 同协议）：
// debug_fusion 开时把 V/L/C/S/E/R 行协议广播给外部查看器
// （WeaselLLMDebug.exe）。行语义见查看器源头部注释。设计约束：
//   - 懒启动：首次 live_send 才起接纳线程（debug_fusion 关 = 零开销）
//   - 广播带 50ms 超时（overlapped WriteFile）——查看器卡死/断开即踢，
//     绝不阻塞打字路径；无连接 = 一次 mutex + 空列表遍历
//   - rime.dll 随 WeaselServer 进程生命周期加载，接纳线程不设停机
// 仅 Windows（其余平台 live_send 为空实现）。
// ============================================================
#ifdef _WIN32
static const char *kLivePipeName = "\\\\.\\pipe\\rime_llm_live";
static const char *kLiveProtoDate = "2026-11-10";

static std::mutex g_live_mu;
static std::vector<HANDLE> g_live_clients;
static std::atomic<bool> g_live_started{false};

// 单句柄单次写：overlapped + 50ms 超时（超时/失败由调用方踢客户端）
static bool live_write_raw(HANDLE h, const std::string &s) {
  OVERLAPPED ov = {};
  ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!ov.hEvent)
    return false;
  bool ok = false;
  BOOL pending = WriteFile(h, s.data(), (DWORD)s.size(), NULL, &ov);
  if (pending || GetLastError() == ERROR_IO_PENDING) {
    DWORD written = 0;
    if (GetOverlappedResultEx(h, &ov, &written, 50, FALSE))
      ok = true;
    else
      CancelIo(h);
  }
  CloseHandle(ov.hEvent);
  return ok;
}

static void live_drop_client(HANDLE h) {
  DisconnectNamedPipe(h);
  CloseHandle(h);
}

// 接纳线程：每次建一个管道实例阻塞等连接，连上即推 V 行并加入客户端
// 列表，随后建下一实例。上限 8 个并发查看器。
static void live_thread_proc() {
  for (;;) {
    HANDLE h = CreateNamedPipeA(kLivePipeName,
                                PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED,
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                8, 64 * 1024, 64 * 1024, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
      Sleep(2000);
      continue;
    }
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) {
      CloseHandle(h);
      Sleep(2000);
      continue;
    }
    BOOL conn = ConnectNamedPipe(h, &ov);
    if (!conn && GetLastError() == ERROR_IO_PENDING)
      conn = WaitForSingleObject(ov.hEvent, INFINITE) == WAIT_OBJECT_0;
    BOOL connected = conn || GetLastError() == ERROR_PIPE_CONNECTED;
    CloseHandle(ov.hEvent);
    if (!connected) {
      CloseHandle(h);
      Sleep(500);
      continue;
    }
    std::string hello =
        std::string("V|rime-llm-live|1|source|") + kLiveProtoDate + "\n";
    if (live_write_raw(h, hello)) {
      std::lock_guard<std::mutex> lk(g_live_mu);
      g_live_clients.push_back(h);
    } else {
      live_drop_client(h);
    }
  }
}

static void live_broadcast(const std::string &line) {
  bool f = false;
  if (g_live_started.compare_exchange_strong(f, true))
    std::thread(live_thread_proc).detach();
  std::string s = line + "\n";
  std::lock_guard<std::mutex> lk(g_live_mu);
  for (auto it = g_live_clients.begin(); it != g_live_clients.end();) {
    if (live_write_raw(*it, s))
      ++it;
    else {
      live_drop_client(*it);
      it = g_live_clients.erase(it);
    }
  }
}

// 行发送入口：debug_fusion 门控（与 rime_llm_debug.txt 同开关）
static void live_send(const std::string &line) {
  if (!g_debug_fusion || line.empty())
    return;
  live_broadcast(line);
}
#else
static void live_send(const std::string &) {}  // non-Windows: no-op
#endif  // _WIN32

// 自由文本字段转义：| → 全角｜、换行 → 空格（行协议字段分隔符保护，
// 与插件版 lua live_esc 一致）
static std::string live_esc(const std::string &s) {
  std::string r;
  r.reserve(s.size());
  for (char c : s) {
    if (c == '|') {
      r += "\xEF\xBD\x9C";  // ｜ (U+FF5C)
    } else if (c == '\n' || c == '\r') {
      r += ' ';
    } else {
      r += c;
    }
  }
  return r;
}

// 数值字段：有限 → %.3f；否则空串（"无分"标记，与协议约定一致）
static std::string live_num(double v) {
  if (!(v == v) || v <= -1e307)
    return "";
  char b[32];
  snprintf(b, sizeof(b), "%.3f", v);
  return b;
}

// ============================================================
// async model loading (non-blocking for the IME)
// ============================================================
static void load_model_async() {
  // 路径变更自动重载（2026-09-01）：GUI/schema 改 model_path 而模型已
  // 加载时，旧模型驻留内存、新路径被无视——此处检测变更即卸载，随后
  // 走正常加载。检测收敛在本函数，部署期 Apply 调用点自动受益。
  if (g_loaded.load() && g_loaded_from != g_model_path) {
    log_msg("model path changed: %s -> %s (reload)",
            g_loaded_from.c_str(), g_model_path.c_str());
    unload_model();
  }
  if (g_loaded.load() || g_loading.load())
    return;
  // 失败冷却（2026-12-03）：模型缺失/路径错时每键都会走到这里重试（llama
  // 每次都要开文件/建 backend），5s 内只保留失败状态、不再重试。
  if (g_load_failed.load() && steady_ms() - g_load_fail_ms.load() < 5000)
    return;
  g_load_failed.store(false);
  g_loading.store(true);

  std::thread([]() {
#ifdef _WIN32
    // 加载期 (2GB 模型读取 + 反量化 + warmup 全线程 decode) 会吃满
    // CPU/IO, 期间新进程启动 (QQ 音乐等 CEF 应用) 会被拖到秒级挂起;
    // 降低本线程 (及 warmup 创建的 llama worker 线程) 优先级让位系统,
    // 加载完成后恢复
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    if (g_model_path.empty())
      g_model_path = default_model_path();  // 此刻 Service 目录已就绪
    log_msg("loading model: %s", g_model_path.c_str());

    llama_backend_init();

    llama_model_params mparams = llama_model_default_params();
    // GPU 实验开关（2026-12-13 用户令）：**非延迟类实验一律 GPU 推理提速，
    // 生产保持 CPU**——默认 CPU 不动；RIME_LLM_DEVICE=gpu 时 n_gpu_layers
    // 全量上卡（RIME_LLM_GPU_LAYERS 覆盖层数，负数=全部，llama 口径）。
    // 仅 CUDA 构建的 dll（RIME_LLM_LLAMA_CUDA=ON → build-mt-cuda）真正
    // 上卡；CPU 构建请求 gpu 时 llama 忽略 offload、行为同 CPU。设备枚举
    // 走 ggml_backend_dev_*（两种构建都导出），无 GPU 记日志回 CPU。
    // 注意：CUDA 与 CPU 的归约次序不同 → CE 低位有 ~1e-4 差异，排序实验
    // 无影响；位级一致门（门 A）仍用 CPU 构建对拍。
    {
      const char *dev = getenv("RIME_LLM_DEVICE");
      if (dev && (dev[0] == 'g' || dev[0] == 'G') &&
          (dev[1] == 'p' || dev[1] == 'P') &&
          (dev[2] == 'u' || dev[2] == 'U')) {
        int gpu_devs = 0;
        const size_t nd = ggml_backend_dev_count();
        for (size_t di = 0; di < nd; di++) {
          if (ggml_backend_dev_type(ggml_backend_dev_get(di)) ==
              GGML_BACKEND_DEVICE_TYPE_GPU)
            gpu_devs++;
        }
        if (gpu_devs > 0) {
          const char *gl = getenv("RIME_LLM_GPU_LAYERS");
          mparams.n_gpu_layers = gl ? atoi(gl) : -1;
          log_msg("device=gpu: %d CUDA device(s), n_gpu_layers=%d",
                  gpu_devs, mparams.n_gpu_layers);
        } else {
          log_msg("device=gpu requested but no GPU device; staying cpu");
        }
      }
    }
    // 锁页（2026-11-28 P1，与插件版同构）：mmap + VirtualLock 常驻物理内
    // 存，消久闲后页被逐出的首键尖峰（代价：常驻 +~0.4GB）；锁失败 llama
    // 内部告警、按普通 mmap 行为继续。A/B：RIME_LLM_MLOCK=0 回纯 mmap。
    {
      const char *mlk = getenv("RIME_LLM_MLOCK");
      mparams.load_mode = (mlk && mlk[0] == '0') ? LLAMA_LOAD_MODE_MMAP
                                                 : LLAMA_LOAD_MODE_MMAP_MLOCK;
    }

    g_model = llama_model_load_from_file(g_model_path.c_str(), mparams);
    if (!g_model) {
      log_error("failed to load model: %s", g_model_path.c_str());
      g_load_failed.store(true);
      g_load_fail_ms.store(steady_ms());
      g_loading.store(false);
      return;
    }
    g_vocab = llama_model_get_vocab(g_model);
    // 2026-12-02: 12L 词表（36,864 词级 piece）→ 贪心分词；其它模型走 SPM
    g_tok_greedy = (llama_vocab_n_tokens(g_vocab) == 36864);
    g_pieces.clear();
    if (g_tok_greedy) {
      const int vs = llama_vocab_n_tokens(g_vocab);
      for (int i = 0; i < vs; i++) {
        const char *t = llama_vocab_get_text(g_vocab, i);
        if (t && *t) g_pieces.emplace(t, i);
      }
      log_msg("tokenizer: greedy pieces=%zu", g_pieces.size());
    }

    llama_context_params cparams = llama_context_default_params();
    // 单 context（2026-12-04 Step A）：CE 与 beam 共用此池——n_ctx 4096 /
    // n_seq_max 256 取 beam 原参数（CE 的 seq 全在 [0..63] 分区，
    // beam 分区 [64..255]；两池合一省 ~98MB）。g_n_ctx/g_n_seq_max 保留
    // 为 CE 分区内的行为参数，不再是 context 参数。
    cparams.n_ctx = 4096;
    cparams.n_threads = g_n_threads;
    cparams.n_threads_batch = g_n_threads;
    // seq 池（2026-12-14）：默认 **768**（用户令全量重算束宽 10 的前置——
    // 一次性全句 b10+ 在 256 池会 seq 池耗尽丢假设：120 句诊断 75 句触发）。
    // kv_unified 下 KV 内存只按 n_ctx 分配，加 seq 仅元数据开销。env
    // RIME_LLM_SEQ_MAX 覆盖（钳 [256,1024]，须 ≥ beam 侧 kMaxSeqs_rt 同源
    // 值）。
    {
      const char *sqe = getenv("RIME_LLM_SEQ_MAX");
      int sq = sqe && sqe[0] ? atoi(sqe) : 768;
      if (sq < 256) sq = 256;
      if (sq > 1024) sq = 1024;
      cparams.n_seq_max = sq;
    }
    // KV 统一池（2026-11-28，与插件版同构）：llama 默认 kv_unified=false 把
    // 多 seq 批逐序列拆成独立 ubatch，每行独立付一遍全部权重（实测 marginal
    // 9.1ms/行）；unified 后 6.2ms/行（5 线程）、4.5ms/行（8 线程），且 KV
    // 分配从 n_seq_max×n_ctx（20×512 ≈ 1.14GB）降到 1×n_ctx（≈58MB）。
    // CE 位级一致性已验（prof_s2 --ce-check：42 候选 × split/unified ×
    // 5/8 线程 Δ=0、排序零翻转、prep 重复零漂移）。A/B：
    // RIME_LLM_KV_UNIFIED=0 回分裂式。
    {
      const char *kvu = getenv("RIME_LLM_KV_UNIFIED");
      cparams.kv_unified = !(kvu && kvu[0] == '0');
    }

    g_ctx = llama_init_from_model(g_model, cparams);
    if (!g_ctx) {
      log_error("failed to create context: %s", g_model_path.c_str());
      llama_model_free(g_model);
      g_model = nullptr;
      g_load_failed.store(true);
      g_load_fail_ms.store(steady_ms());
      g_loading.store(false);
      return;
    }

    // warmup 前恢复 NORMAL: llama 的 decode 是多线程协同 (7 个 worker
    // 条件变量同步), 低优先级下 worker 会被 NORMAL 线程饿死 → 加载
    // 永远卡在 warmup (实测 13 分钟无 model ready)
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
#endif
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      // 2026-12-02：12L 词表不能走 llama_tokenize（该 GGUF 的 tokenizer 元数据
      // 是占位 "llama"，实测 llama_tokenize 直接崩 0xc0000005）；贪心模式用
      // 「。」的真实 token id 预热，SPM 模式行为不变。
      std::vector<llama_token> wt;
      if (g_tok_greedy) {
        wt = tokenize("。");
      } else {
        llama_token tokens[4];
        int n_tokens = llama_tokenize(g_vocab, "\n", 1, tokens, 4, true, true);
        if (n_tokens > 0) wt.assign(tokens, tokens + n_tokens);
      }
      if (!wt.empty()) {
        llama_batch batch = llama_batch_get_one(wt.data(), (int)wt.size());
        llama_set_logits_ids(g_ctx, nullptr, 0);
        llama_set_ce_lse(g_ctx, false);
        llama_decode(g_ctx, batch);
      }
    }

    rime_llm_beam::Beam::Instance().Init(g_model, g_vocab, g_n_threads,
                                         g_ctx, &g_mutex);
    // 模型重建：beam 镜像清零，首键由代次检查全量重灌（2026-12-09）。
    g_beam_uf_gen = -1;
    rime_llm_beam::Beam::Instance().SetBeam(g_sent_beam);

    g_loaded_from = g_model_path;  // 供路径变更检测（load_model_async 头部）
    g_loaded.store(true);
    g_loading.store(false);
    reset_prefix_state();
    reset_sent_base_state();
    log_msg("model ready (n_ctx=%d threads=%d)",
            g_n_ctx, g_n_threads);
  }).detach();
}

// release the loaded model (2GB) when rerank is disabled via schema
// re-deploy. The filter is rebuilt on every deploy; the constructor's
// enabled=false（部署期 Apply）及路径变更重载（load_model_async）
// 都会调用——关开关真正释放内存而不是驻留到进程退出。
static void unload_model() {
  // filter rebuild can race an in-flight load (async thread); wait for it
  // to finish before freeing under the lock
  while (g_loading.load())
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_loaded.load() || g_model || g_ctx) {
    // beam context 必须先于 model 释放
    rime_llm_beam::Beam::Instance().Shutdown();
    if (g_ctx) {
      llama_free(g_ctx);
      g_ctx = nullptr;
    }
    if (g_model) {
      llama_model_free(g_model);
      g_model = nullptr;
    }
    g_vocab = nullptr;
    g_tok_greedy = false;
    // 换表状态随 Beam 一起失效（新 Beam = 编译期基准表）
    {
      std::lock_guard<std::mutex> lk(g_lex_mu);
      g_lex_applied_dict.clear();
    }
    g_pieces.clear();
    g_loaded.store(false);
    g_prep_ready = false;
    g_prep_ctx.clear();
    g_prep_logits.clear();
    reset_prefix_state();
    reset_sent_base_state();
    log_msg("model unloaded");
  }
  // 下次启用/改路径后立即允许重新尝试（不受失败冷却影响）
  g_load_failed.store(false);
  g_load_fail_ms.store(0);
}

// ============================================================
// normalize: a newline (CRLF / LF / CR, all three forms) is a
// paragraph boundary - only the last paragraph counts as context,
// so multi-line documents stay separated ("进行打字测试\n进行
// 打字测试" -> "进行打字测试"). Within the paragraph, strip
// whitespace so prepare() and score_batch() always compare
// identical token sequences (prep hit requires exact ctx match).
// ============================================================
static std::string normalize_ctx(const std::string& s) {
  std::string t = s;
  // last paragraph: cut at the last newline character
  size_t p = t.find_last_of("\r\n");
  if (p != std::string::npos)
    t = t.substr(p + 1);
  // strip remaining whitespace inside the paragraph
  t.erase(std::remove_if(t.begin(), t.end(),
                         [](unsigned char c) { return std::isspace(c) != 0; }),
          t.end());
  return t;
}

// ============================================================
// 上文来源判定纯逻辑 (滞后/残留/新鲜度/空文本) — 不依赖引擎与模型,
// 可独立测试。scripts/test_llm_context.cpp 复制本命名空间做 gold
// 断言 — 修改判定必须同步测试文件并重跑 (改错会误用 TSF/历史通道)。
// ============================================================
namespace ctx_logic {

// 滞后检测 (2026-08-14, WPS): WPS 的 TSF 文本访问只暴露最近 composition
// 相关文本 (实测连续打 N 个"测试"只采到 2 字符), 此时 TSF 文本是上屏历史
// 的尾部子串且明显更短 → 粘性降级到历史 (2026-08-18 用户最终决策, 标
// AI·历史; 判据取舍见 GetContextTextPair 头注释)。
inline bool lagging(const std::string &tsf, const std::string &hist) {
  if (tsf.empty() || hist.empty())
    return false;  // 空文本不在滞后检测范围内 (调用侧已排除非空 TSF)
  size_t tlen = tsf.size();
  return tlen * 2 < hist.size() && hist.size() > tlen &&
         hist.compare(hist.size() - tlen, tlen, tsf) == 0;
}

// 取 hist 尾部 ≤max_bytes 的完整字符 (UTF-8 边界对齐): 按字节切会在汉字
// 中间切开 → 子串匹配恒失败 → 中文尾部恒误判 (2026-08-13 实测)。
inline std::string hist_tail(const std::string &hist, size_t max_bytes) {
  // std::min<size_t>: 显式模板参数使 min 宏 (windows.h) 不展开 (min 后跟
  // `<` 非 `(`), 与 GetContextTextPair 原实现一致
  size_t n = std::min<size_t>(max_bytes, hist.size());
  size_t start = hist.size() - n;
  while (start < hist.size() &&
         (static_cast<unsigned char>(hist[start]) & 0xC0) == 0x80)
    ++start;  // 跳过 continuation bytes, 取完整字符
  return hist.substr(start);
}

// 残留检测: 陈旧 TSF 文本可能属于其他应用 (32 位应用加载官方 TSF 无采集
// 代码, context_text 残留上次应用旧文本)。commit history 是当前会话同步
// 累积的, 正常场景光标前文本必然包含最近上屏词 (hist 尾部); 不含 → 过期。
inline bool stale(const std::string &tsf, const std::string &hist) {
  std::string tail = hist_tail(hist, 8);
  return !tail.empty() && tsf.find(tail) == std::string::npos;
}

// 尾部连贯判定（鼠标移动 reset 信号, 2026-09-11 深夜全应用推广）:
// h 与 t 任一为另一的尾部 = 光标仍在连续打字位置——好应用 tsf 是全文
//（历史为其尾部）、受限 store 的 tsf=最后上屏词（为历史尾部）。互不为
// 尾部 = 光标被移走（同窗内移动不触发 reset 代次，但 selection-change
// 会送达新位置文本）
inline bool ends_with(const std::string &h, const std::string &t) {
  return t.size() <= h.size() &&
         h.compare(h.size() - t.size(), t.size(), t) == 0;
}
inline bool tail_consistent(const std::string &h, const std::string &t) {
  return ends_with(h, t) || ends_with(t, h);
}

// 空文本分类: age<1.5s 且历史非空 → transient empty (commit 后 TSF 异步
// 刷新未落地 / selection-change 采到不稳定选择) → 用历史兜底让候选窗仍
// 重排; 否则真空 (光标在文档开头/全删, 历史上屏词在光标后不是上文) → 跳过。
inline bool transient_empty(const std::string &hist,
                            unsigned long long age_ms) {
  return age_ms < 1500 && !hist.empty();
}

}  // namespace ctx_logic

// ============================================================
// UTF-8 字符数（数非续字节 0x10xxxxxx）— 用于 long-word-first 词长排序
// ============================================================
static size_t utf8_len(const std::string &s) {
  size_t n = 0;
  for (unsigned char ch : s)
    if ((ch & 0xC0) != 0x80)
      n++;
  return n;
}

// 去掉最后一个 UTF-8 字符（对齐字符边界；动态前缀的父前缀用）
static std::string utf8_drop_last(const std::string &s) {
  if (s.empty()) return s;
  size_t i = s.size() - 1;
  while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
  return s.substr(0, i);
}

// ── 字-音节 CE 偏置行（T1 = log P(读音|字)，λ=1，2026-11-26 用户定案）──
// **与 (词,码) 行同表**：`llm_rerank/<方案>/ce_bias.tsv`（2026-11-26
// 用户定案：一个方案要么整句要么字词，同格式两种键共用一表；按候选文本
// 长度分流——单字查本行、多字查 (词,码) 行，互不命中）。行
// `字<TAB>码<TAB>分数`。
// 码 = 该字的**读音码**（不是输入片段）：有 syll_chars 表时按上节解析——
// span 本身即整读 → 用 span；双拼「音 + 形」→ 取命中的最长前缀（2 码）；
// 前缀简拼 / 纠错（span 只是读音的前缀）→ **不叠**（读音不确定，整读分层
// 已把它压到后面，2026-11-26 用户定案②）。无表 = 旧规则（span；3 码取前 2）。
// 只对**单字候选 + 已算 CE** 生效；无文件 = 休眠。
// **只打折不加分**：值取 min(0, log share)——码不带声调时同一 (字,码) 会
// 汇总两个音节（如 `的 da` = de 99% + dí 1%），总和 >1 不该变成加分。
// A/B：`RIME_LLM_CE_SHARE=0` 关。与插件版同构。
static std::mutex g_ce_share_mu;
static std::map<std::string, double> g_ce_share_tbl;
static std::string g_ce_share_sid;
static bool g_ce_share_ready = false;

static bool ce_share_file(char *path, size_t n) {
  // 统一表 = 与 (词,码) 键同一文件（复用同一解析，含旧名兜底）
  return ce_bias_file(path, n);
}

// 按方案缓存（切方案自动重读）。返回 false = 无表/已关。
static bool ce_share_table(const std::map<std::string, double> **out) {
  static const char *env = getenv("RIME_LLM_CE_SHARE");
  if (env && env[0] == '0' && env[1] == '\0')
    return false;
  std::lock_guard<std::mutex> lk(g_ce_share_mu);
  const std::string sid = llm_schema_dir_name();
  if (g_ce_share_ready && g_ce_share_sid == sid) {
    if (g_ce_share_tbl.empty())
      return false;
    *out = &g_ce_share_tbl;
    return true;
  }
  g_ce_share_tbl.clear();
  g_ce_share_ready = true;
  g_ce_share_sid = sid;
  char path[MAX_PATH];
  if (!ce_share_file(path, sizeof(path)))
    return false;
  FILE *f = fopen(path, "r");
  if (!f)
    return false;
  char line[512];
  while (fgets(line, sizeof(line), f)) {
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
      line[--len] = '\0';
    if (!len || line[0] == '#')
      continue;
    char *t1 = strchr(line, '\t');
    if (!t1)
      continue;
    *t1 = '\0';
    char *t2 = strchr(t1 + 1, '\t');
    if (!t2)
      continue;
    *t2 = '\0';
    char *end = nullptr;
    double v = strtod(t2 + 1, &end);
    if (end == t2 + 1)
      continue;
    if (*line && *(t1 + 1))
      g_ce_share_tbl[std::string(line) + "\t" + (t1 + 1)] = v;
  }
  fclose(f);
  if (g_ce_share_tbl.empty())
    return false;
  *out = &g_ce_share_tbl;
  return true;
}

// ── 音节 → 整读字串（syll_chars.tsv，2026-11-26 用户定案①）──
// 表 = `音节<TAB>字字字…`（研究库 eval/tools/gen_syll_chars.py 按**引擎词库**
// 生成，与引擎码空间严格一致；派生只读资产，**不迁移**、各方案独立生成）。
// 两件事：
//   ① 整读判定（显示序分层）：单字候选 span 那段码命中该音节且含该字 = 整读；
//      否则 = 前缀简拼（完成匹配 / 简码 / 纠错）→ 显示序沉到整读之后。
//   ② 双拼「2 码音 + 1~2 码形」偏置键解析：沿 span 从长到短取命中前缀
//      （带成员校验；旧实现硬编码「3 码取前 2」，4 码静默失效）。
// 表缺失 / `RIME_LLM_EXACT_TIER=0` → 退回旧行为（不分层；偏置按 span / 3 码
// 取前 2）。按方案缓存（切方案自动重读）。与插件版同构。
static std::mutex g_syll_mu;
static std::map<std::string, std::string> g_syll_tbl;
static std::string g_syll_sid;
static bool g_syll_ready = false;

static bool syll_chars_file(char *path, size_t n) {
  if (!llm_file_path("syll_chars.tsv", path, n))
    return false;
  if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
    return true;
  // 方案目录缺失 → llm_rerank 根兜底（与插件版路径顺序一致）
  const RimeApi *api = rime_get_api();
  if (!api || !api->get_user_data_dir)
    return false;
  const char *ud = api->get_user_data_dir();
  if (!ud || !*ud)
    return false;
  char rootp[MAX_PATH];
  snprintf(rootp, sizeof(rootp), "%s\\llm_rerank\\syll_chars.tsv", ud);
  if (GetFileAttributesA(rootp) == INVALID_FILE_ATTRIBUTES)
    return false;
  snprintf(path, n, "%s", rootp);
  return true;
}

// 整读表（按方案缓存）。false = 无表 / A/B 关闭 → 调用方走旧规则。
static bool syll_chars_table(const std::map<std::string, std::string> **out) {
  static const char *env = getenv("RIME_LLM_EXACT_TIER");
  if (env && env[0] == '0' && env[1] == '\0')
    return false;
  std::lock_guard<std::mutex> lk(g_syll_mu);
  const std::string sid = llm_schema_dir_name();
  if (g_syll_ready && g_syll_sid == sid) {
    if (g_syll_tbl.empty())
      return false;
    *out = &g_syll_tbl;
    return true;
  }
  g_syll_tbl.clear();
  g_syll_ready = true;
  g_syll_sid = sid;
  char path[MAX_PATH];
  if (!syll_chars_file(path, sizeof(path)))
    return false;
  FILE *f = fopen(path, "r");
  if (!f)
    return false;
  char line[4096];   // 最长行 879 B（全拼 yi）
  while (fgets(line, sizeof(line), f)) {
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
      line[--len] = '\0';
    if (!len || line[0] == '#')
      continue;
    char *t1 = strchr(line, '\t');
    if (!t1)
      continue;
    *t1 = '\0';
    if (!*line || !*(t1 + 1))
      continue;
    g_syll_tbl[line] = t1 + 1;
  }
  fclose(f);
  if (g_syll_tbl.empty())
    return false;
  *out = &g_syll_tbl;
  return true;
}

// ── 引擎音节集合（2026-11-30；组句候选词内切分用）──
// script_translator 在翻译期把本方案 dict 的 Syllabary 发过来（Table::
// GetSyllabary，与引擎 syllabifier 同一套拼写），词内音节 DP **优先用它**——
// 不再依赖本机派生的 syll_chars.tsv（该表由研究工具按引擎词库生成、安装包
// 不带；其它设备/其它方案缺表时只剩词边界 → 组合区只有词间空格、Tab 也只能
// 按词跳）。表仍保留为兜底，同时继续供整读分层/字-音节偏置（那两项需要
// 「音节→字」反查，syllabary 给不了）。
// 发布按主 table 指针去重（换方案/换 dict 才重发）；读侧拿 shared_ptr 快照，
// 切方案瞬间不会与重发竞争。
static std::mutex g_live_syl_mu;
static std::shared_ptr<const std::set<std::string>> g_live_syl;
static const void *g_live_syl_src = nullptr;

// 由 script_translator.cc 调用；src = 主 table 指针。
void g_llm_publish_syllabary(const void *src,
                             const std::set<std::string> &syl) {
  if (!src || syl.empty())
    return;
  std::lock_guard<std::mutex> lk(g_live_syl_mu);
  if (src == g_live_syl_src && g_live_syl)
    return;
  g_live_syl = std::make_shared<const std::set<std::string>>(syl);
  g_live_syl_src = src;
}

// 读侧快照（空 = 尚未发布）。
static std::shared_ptr<const std::set<std::string>> live_syllabary() {
  std::lock_guard<std::mutex> lk(g_live_syl_mu);
  return g_live_syl;
}

// ── 音节格共享（2026-12-03）──
// script_translator 把当前输入的 SyllableGraph 转成规范全拼边发布过来；
// 组句器（llm_ngram）在 RIME_LLM_LATTICE=rime 时改用它，从而与引擎的
// 全拼/简拼/模糊音/双拼切分同源。结构布局须与 script_translator.cc 逐字一致。
static std::mutex g_live_lat_mu;
static std::shared_ptr<const std::vector<LlmLatticeEdge>> g_live_lat;
static std::string g_live_lat_code;
static const void *g_live_lat_src = nullptr;

void g_llm_publish_lattice(const void *src, const std::string &code,
                           std::vector<LlmLatticeEdge> edges) {
  if (!src || code.empty())
    return;
  std::lock_guard<std::mutex> lk(g_live_lat_mu);
  g_live_lat = std::make_shared<const std::vector<LlmLatticeEdge>>(
      std::move(edges));
  g_live_lat_code = code;
  g_live_lat_src = src;
}

static std::shared_ptr<const std::vector<LlmLatticeEdge>> live_lattice(
    const std::string &code) {
  std::lock_guard<std::mutex> lk(g_live_lat_mu);
  if (g_live_lat && g_live_lat_code == code)
    return g_live_lat;
  return nullptr;
}

// 2026-11-30 修（简拼压力测试）：剩余码能否完整切成音节。
// 前缀确认后引擎要重新组合剩余码；若剩余是纯简拼（tq/ss/aa），真机上
// Select→重译会把随后的空格吞掉，并把旧段状态泄漏到下一个组合
// （jintiantq / womentq / ssss / aaaaaaaa 复现）。整读剩余（xie/xiexie 等）
// 不受影响；两套音节表都缺失时不改变旧行为。
static bool code_full_syllables(const std::string &code) {
  if (code.empty())
    return true;
  // 2 字母剩余只可能是单音节或 aa/oo 这类 1 字母音节串——真机上 Select
  // 后空格必被吞（jintiantq/womentq/ssss/aaaaaaaa 实测），一律不确认。
  if (code.size() < 3)
    return false;
  auto syl = live_syllabary();
  const std::map<std::string, std::string> *tbl = nullptr;
  const bool have_tbl =
      syll_chars_table(&tbl) && tbl != nullptr && !tbl->empty();
  if ((!syl || syl->empty()) && !have_tbl)
    return true;
  auto is_syl = [&](const std::string &s) -> bool {
    if (s.size() < 2 || s.size() > 6)
      return false;
    // 纯声母简拼（tq/ss/zh…）一律不算整读；整读音节必含元音
    // （m/n/ng 等叹词不在前缀确认范围）。
    if (s.find_first_of("aeiouv") == std::string::npos)
      return false;
    if (have_tbl)  // 表 = 引擎词库派生的规范音节（优先）
      return tbl->count(s) > 0;
    return syl->count(s) > 0;
  };
  std::vector<char> dp(code.size() + 1, 0);
  dp[0] = 1;
  for (size_t i = 0; i < code.size(); i++) {
    if (!dp[i])
      continue;
    for (size_t j = i + 1; j <= code.size() && j <= i + 6; j++)
      if (is_syl(code.substr(i, j - i)))
        dp[j] = 1;
  }
  return dp[code.size()] != 0;
}


// 单字整读判定 + 偏置键解析。返回 exact（span 本身即整读）；key 空 = 前缀
// 简拼 / 纠错（不叠偏置，显示序沉到整读之后）。
static bool syll_judge(const std::map<std::string, std::string> &syl,
                       const std::string &text, const std::string &span,
                       std::string *key) {
  auto it = syl.find(span);
  if (it != syl.end() && it->second.find(text) != std::string::npos) {
    *key = span;
    return true;
  }
  if (span.size() > 2) {   // 双拼「音 + 形」：取命中的最长前缀
    for (size_t k = span.size() - 1; k >= 2; k--) {
      std::string pre = span.substr(0, k);
      auto it2 = syl.find(pre);
      if (it2 != syl.end() && it2->second.find(text) != std::string::npos) {
        *key = pre;
        return false;
      }
    }
  }
  key->clear();
  return false;
}

// 单字候选是否为「不完整音节」（前缀简拼 / 纠错）：1 字档首选与自动前缀
// 确认都要跳过它（2026-11-26 用户定案②）。无表 / 非单字 / span 异常 → false。
static bool cand_is_prefix_only(const std::string &text, size_t start,
                                size_t end, const std::string &code,
                                size_t seg_start) {
  if (utf8_len(text) != 1)
    return false;
  const std::map<std::string, std::string> *syl = nullptr;
  if (!syll_chars_table(&syl))
    return false;
  const long long s0 = (long long)start - (long long)seg_start;
  const long long e0 = (long long)end - (long long)seg_start;
  if (s0 < 0 || e0 <= s0 || (size_t)e0 > code.size())
    return false;
  std::string key;
  syll_judge(*syl, text, code.substr((size_t)s0, (size_t)(e0 - s0)), &key);
  return key.empty();
}

// 候选是否为**联想/补全**（2026-11-27 用户定案）：原生 script_translator 对
// 词级补全候选设 type="completion"（词条码比已输入长，如 fudandaxue →
// 复旦大学站）；精确匹配 = phrase/user_phrase/ledger；组句 = ngram_group。
// 简化器/唯一化器会包 ShadowCandidate——简化保留原 type，唯一化改成
// "uniquified"，故用 GetGenuineCandidate 剥到真身再判。
// 用途：显示序「同 span 精确在前、联想在后」+ 前缀确认不把联想词当同 span
// 首选占位。
static bool cand_is_completion(const an<Candidate> &c) {
  if (!c)
    return false;
  if (c->type() == "completion")
    return true;
  if (c->type() == "uniquified" || c->type() == "shadow" ||
      c->type() == "simplified") {
    // 合并候选里**只要有一条是精确匹配**，这段文本就有精确路径可走
    // （同文本可能来自 userdb 精确 + 词库联想）→ 按精确对待。
    bool any = false, all_comp = true;
    for (auto &g : Candidate::GetGenuineCandidates(c)) {
      if (!g)
        continue;
      any = true;
      if (g->type() != "completion")
        all_comp = false;
    }
    return any && all_comp;
  }
  return false;
}

// 原生组句候选（type="sentence"；grammar 组件启用后 script_translator 自带）。
// 唯一化/简化包装同样剥真身判（与 cand_is_completion 同口径）。
static bool cand_is_sentence(const an<Candidate> &c) {
  if (!c)
    return false;
  if (c->type() == "sentence")
    return true;
  if (c->type() == "uniquified" || c->type() == "shadow" ||
      c->type() == "simplified") {
    for (auto &g : Candidate::GetGenuineCandidates(c)) {
      if (g && g->type() == "sentence")
        return true;
    }
  }
  return false;
}

// 垃圾候选文本守卫（2026-12-05）：字面 "<unk>"（SPM unk 词面）与 U+FFFD
// 替换符永不是合法候选——进评分窗占免费席、进菜单显脏。收集期丢弃，
// debug 留痕（引擎若真产出此类候选，日志可见、语料 engine_top 不再被污染）。
static bool cand_text_garbage(const std::string &t) {
  if (t.empty())
    return false;
  if (t.find("<unk>") != std::string::npos)
    return true;
  if (t.find("\xEF\xBF\xBD") != std::string::npos)  // U+FFFD
    return true;
  return false;
}

// 原生 sentence 取真身（uniquified/shadow 展开）；非 sentence 返回空。
static const Sentence *cand_sentence(const an<Candidate> &c) {
  if (!c)
    return nullptr;
  an<Sentence> s = As<Sentence>(c);
  if (!s && (c->type() == "uniquified" || c->type() == "shadow" ||
             c->type() == "simplified")) {
    for (auto &g : Candidate::GetGenuineCandidates(c)) {
      s = As<Sentence>(g);
      if (s)
        break;
    }
  }
  return s ? s.get() : nullptr;
}

// 原生句首词在输入码中的结束位置（Spans 音节顶点；失败 = -1）。
static int sentence_lead_end(const Sentence *s) {
  if (!s || s->components().empty())
    return -1;
  Spans spans = const_cast<Sentence *>(s)->spans();
  const size_t n = s->components()[0].code.size();
  if (spans.Count() < n)
    return -1;
  size_t pos = spans.start();
  for (size_t i = 0; i < n; ++i) {
    size_t next = spans.NextStop(pos);
    if (next == pos)
      return static_cast<int>(pos);
    pos = next;
  }
  return static_cast<int>(pos);
}

// 原生句 components → 自研 Sentence::words（词 + 词结束码偏移），供句子 CE。
static void sentence_words(const Sentence *s,
                           std::vector<rime_llm_ngram::Sentence::Word> *out) {
  if (!s)
    return;
  Spans spans = const_cast<Sentence *>(s)->spans();
  size_t pos = spans.start();
  for (const auto &comp : s->components()) {
    const size_t n = comp.code.size();
    for (size_t i = 0; i < n; ++i) {
      size_t next = spans.NextStop(pos);
      if (next == pos)
        break;
      pos = next;
    }
    out->push_back({comp.text, static_cast<int>(pos)});
  }
}

// 联想候选在列表中的 1 基位次（≤limit，逗号分隔；W 行 v9 类标用）。
static std::string comp_positions(const std::vector<an<Candidate>> &v,
                                  size_t limit = 20) {
  std::string s;
  for (size_t i = 0; i < v.size() && i < limit; i++) {
    if (!cand_is_completion(v[i]))
      continue;
    if (!s.empty())
      s += ",";
    s += std::to_string(i + 1);
  }
  return s;
}

// ══ A5 匹配可信度进融合分（2026-11-27，两版同构）═══
// 纠错/补全/简拼的 credibility 惩罚（calculus.cc kAbbreviationPenalty/
// kCorrectionPenalty、syllabifier.cc kCompletionPenalty）只进引擎权重，
// 融合不读候选 quality → 多字纠错候选可被 CE/词频顶到首位。这里用
// <方案>.reverse.bin（文本→完整码）+ 候选 span 切片码重放引擎的匹配分类，
// 把同类惩罚按 δ 补进融合分：
//   completion 类型 → kPenCompletion（音节补全）
//   全部音节 = 整读或首字母简拼 → kPenAbbrev × 简拼音节数（DP 最小代价对齐）
//   其余（纠错/模糊音/不可达）→ kPenCorrection × 纠错音节数
// **只对多字候选生效**：单字纠错已由 T1 字-音节偏置打折，叠加会双罚。
// 与「整读分层」不重复——分层只做单字块显示档位，不进分。反查表缺失/
// 反查 miss → 0（不猜）。δ 默认 1 = 与引擎同强度；A/B RIME_LLM_CRED_DELTA。
static constexpr double kPenAbbrev = -0.6931471805599453;    // log(0.5)
static constexpr double kPenCompletion = -2.995732273553991; // log(0.05)
static constexpr double kPenCorrection = -4.605170185988091; // log(0.01)

// A5 δ：可信度惩罚强度，0 = 关（A/B 钩子）。读一次静态缓存。
static double cred_delta() {
  static double d = -1.0;
  if (d < 0.0) {
    const char *e = std::getenv("RIME_LLM_CRED_DELTA");
    double v = e ? std::atof(e) : 1.0;
    d = v >= 0.0 ? v : 1.0;
  }
  return d;
}

// 反查表（<方案>.reverse.bin，部署产物在用户目录 build\ 子目录；根目录一份
// 兜底布局差异）按方案缓存。缺表/打开失败 → 惩罚恒 0；失败按 128 次调用
// 节流重试（部署竞态下首开失败不至于永久失效）。
static ReverseDb *cred_rev_db(const std::string &sid) {
  static std::mutex mu;
  static std::map<std::string, an<ReverseDb>> cache;
  static std::map<std::string, int> fail;
  if (sid.empty())
    return nullptr;
  std::lock_guard<std::mutex> lk(mu);
  auto it = cache.find(sid);
  if (it != cache.end())
    return it->second.get();
  auto fit = fail.find(sid);
  if (fit != fail.end()) {
    if (++fit->second < 128)
      return nullptr;
    fail.erase(fit);
  }
  try {
    path p = Service::instance().deployer().user_data_dir / "build" /
             (sid + ".reverse.bin");
    auto db = New<ReverseDb>(p);
    if (!db || !db->Load()) {
      p = Service::instance().deployer().user_data_dir / (sid + ".reverse.bin");
      db = New<ReverseDb>(p);
      if (!db || !db->Load())
        db = nullptr;
    }
    if (db) {
      cache[sid] = db;
      return db.get();
    }
  } catch (...) {
  }
  fail[sid] = 0;
  return nullptr;
}

// span 码 vs 反查码逐音节 DP 对齐：每音节消费 ≥1 码，代价 = 整读 0 /
// 首字母简拼 kPenAbbrev / 其余 kPenCorrection，取最小代价对齐；
// 不可达 = 全纠错近似（匹配无法按音节解释）。
static double cred_align_penalty(const std::string &code,
                                 const std::string &reading) {
  std::vector<std::string> syls;
  {
    std::string cur;
    for (char ch : reading) {
      if (ch == ' ' || ch == '\t') {
        if (!cur.empty()) {
          syls.push_back(cur);
          cur.clear();
        }
      } else {
        cur.push_back(ch);
      }
    }
    if (!cur.empty())
      syls.push_back(cur);
  }
  const int n = (int)syls.size(), m = (int)code.size();
  if (n <= 0 || m <= 0)
    return 0.0;
  const double INF = 1e308;
  std::vector<std::vector<double>> dp(n + 1, std::vector<double>(m + 1, INF));
  dp[0][0] = 0.0;
  for (int k = 0; k < n; k++) {
    const std::string &syl = syls[(size_t)k];
    for (int p = 0; p <= m; p++) {
      if (dp[(size_t)k][(size_t)p] >= INF)
        continue;
      for (int l = 1; p + l <= m; l++) {
        double cost;
        if (l == (int)syl.size() && !code.compare((size_t)p, (size_t)l, syl))
          cost = 0.0;
        else if (l == 1 && code[(size_t)p] == syl[0])
          cost = kPenAbbrev;
        else
          cost = kPenCorrection;
        double nx = dp[(size_t)k][(size_t)p] + cost;
        if (nx < dp[(size_t)k + 1][(size_t)(p + l)])
          dp[(size_t)k + 1][(size_t)(p + l)] = nx;
      }
    }
  }
  return dp[(size_t)n][(size_t)m] >= INF ? kPenCorrection * n
                                         : dp[(size_t)n][(size_t)m];
}

// 候选匹配可信度惩罚（≤0，δ 由调用方乘）。span_code = 候选 span 切片码。
static double cand_cred_penalty(const an<Candidate> &c,
                                const std::string &span_code,
                                const std::string &sid) {
  if (!c || span_code.empty())
    return 0.0;
  if (cand_is_completion(c))
    return kPenCompletion;
  std::string type = c->type();
  an<Candidate> g = c;
  if (type == "uniquified" || type == "shadow" || type == "simplified") {
    auto gs = Candidate::GetGenuineCandidates(c);
    if (gs.empty() || !gs.front())
      return 0.0;
    g = gs.front();
    type = g->type();
  }
  // 只对 script/table 源的精确路径分类；组句/标点/其它类型不猜
  if (type != "phrase" && type != "table" && type != "user_phrase" &&
      type != "ledger")
    return 0.0;
  if (utf8_len(g->text()) < 2)
    return 0.0;   // 单字纠错 = T1 字-音节偏置管辖，不双罚
  ReverseDb *db = cred_rev_db(sid);
  if (!db)
    return 0.0;
  std::string reading;
  if (!db->Lookup(g->text(), &reading) || reading.empty())
    return 0.0;
  return cred_align_penalty(span_code, reading);
}

// ══ 组句候选音节化（2026-11-28）═══
// 症状（开 ngram_group 才有）：显示首选的组合区没有音节分隔（jin tian 变成
// jintian）；Tab 不能在音节间跳转（Tab 在 key_bindings:/move_by_word_with_tab
// 里重派发成 Shift+Right，navigator 以 ShiftAsControl 落到 RightBySyllable）。
// 根因两处同源：
//   ① 组句注入用裸 SimpleCandidate → preedit 恒空 → Composition::GetPreedit
//      回落成无分隔的原码切片；
//   ② navigator 的音节停靠点只来自**选中候选** As<Phrase> 的 spans()
//      （Navigator::BeginMove）——SimpleCandidate 不是 Phrase → 只剩
//      AddSpan(seg.start, seg.end) 一个整段停靠点 → JumpRight 算出
//      new_pos == caret_pos 返回 false → Tab 直通应用程序。
// 修法：注入 Phrase 派生类，预置 preedit + 音节顶点（Syllabify 直接返回）。
// 顶点 = 组句词边界（words[].code_end，权威）+ 词内音节 DP（音节集合 =
// **引擎 syllabary**〔script_translator 发布，2026-11-30〕，缺省回
// syll_chars.tsv；约束「音节数 == 词字数」消解 xian/xi'an 这类歧义；两者
// 都缺 → 退化为仅词边界，Tab 按词跳，仍好于整段）。
// language 传 nullptr：Language::intelligible 恒 false → 引擎 userdb 学习
// 行为与裸 SimpleCandidate 完全一致（组句不入 userdb；整句词频归因仍走
// LlmFilter::OnCommit 的 g_ng_paths）。A/B：RIME_LLM_NGRAM_SYLL=0 关回裸
// SimpleCandidate（便于对拍）。
class NgramSyllabifier : public PhraseSyllabifier {
 public:
  explicit NgramSyllabifier(std::vector<size_t> vertices)
      : vertices_(std::move(vertices)) {}
  Spans Syllabify(const Phrase *) override {
    Spans s;
    if (vertices_.size() >= 2)
      s.set_vertices(std::vector<size_t>(vertices_));
    return s;
  }

 private:
  std::vector<size_t> vertices_;
};

class NgramGroupPhrase : public Phrase {
 public:
  // vertices = 段内相对字节偏移（含 0 与 code.size()）；内部转原串坐标
  // （navigator 的停靠点与 ctx->input() 同一坐标系）
  NgramGroupPhrase(size_t start, size_t end, const std::string &text,
                   const std::string &preedit, std::vector<size_t> vertices)
      : Phrase(nullptr, "ngram_group", start, end, New<DictEntry>()) {
    entry_->text = text;
    entry_->preedit = preedit;
    for (auto &v : vertices)
      v += start;
    if (vertices.size() >= 2)
      set_syllabifier(New<NgramSyllabifier>(std::move(vertices)));
  }
};

// 组句候选音节化开关（A/B，读一次静态缓存）
static bool ngram_syll_on() {
  static int on = -1;
  if (on < 0) {
    const char *e = std::getenv("RIME_LLM_NGRAM_SYLL");
    on = (e && e[0] == '0' && e[1] == '\0') ? 0 : 1;
  }
  return on != 0;
}

// 音节成员判定：引擎 syllabary（set，权威、跨设备可用）优先；缺省时用
// syll_chars.tsv（map）兜底。两者都无 → ok() false（只切词边界）。
struct SyllLookup {
  const std::set<std::string> *set = nullptr;
  const std::map<std::string, std::string> *map = nullptr;
  bool ok() const { return set || map; }
  bool has(const std::string &k) const {
    return set ? set->find(k) != set->end()
               : (map && map->find(k) != map->end());
  }
};

// 音节切片类型：0 = 全拼（syllabary 命中）、1 = 简拼边、-1 = 非法。
// 简拼边口径与 llm_ngram 的 BuildForms 形式表一致：音节首字母 1 字母，
// 或 zh / ch / sh 两字母。**必须支持简拼边**——2026-12-01 用户报障：
// 其它设备上简拼声母在组合区黏在一起（`wm` 没按 `w m` 分隔，候选却对）。
// 根因：旧 DP 只认 syllabary 里的**全拼**拼写，简拼词（我们=wm、具体=jt）
// 切不开 → 退回「只切词边界」→ 整词的声母连写。旧行为只在音节集合恰好
// 含缩写拼写的机器上碰巧正确，跨设备不一致。
static int syll_slice_kind(const std::string &s, const SyllLookup &syl) {
  if (syl.has(s))
    return 0;
  if (s.size() == 1) {
    const char c = s[0];
    return (c >= 'a' && c <= 'z') ? 1 : -1;
  }
  if (s.size() == 2 && s[1] == 'h' &&
      (s[0] == 'z' || s[0] == 'c' || s[0] == 's'))
    return 1;
  return -1;
}

// 单段码的音节切分：exact_n > 0 = 期望音节数（消歧），0 = 不限定。
// 输出各音节字节长度；false = 切不开。
// 代价 = 简拼边数（全拼优先）：`xian` 2 字读作 xi+an 而不是 xia+n
//（后者含 1 条简拼边），`wm` 2 字只能切成 w+m。
static bool ngram_syll_dp(const std::string &code, const SyllLookup &syl,
                          int exact_n, std::vector<size_t> *lens) {
  const size_t m = code.size();
  if (m == 0)
    return false;
  const size_t kmax = exact_n > 0 ? (size_t)exact_n : m;
  const int kInf = 1 << 20;
  // cost[i][k] = code[i..m) 切成 k 个音节的简拼边数（kInf = 不可行）
  std::vector<std::vector<int>> cost(m + 1,
                                     std::vector<int>(kmax + 1, kInf));
  cost[m][0] = 0;
  for (size_t i = m; i-- > 0;) {
    for (size_t j = i + 1; j <= m && j - i <= 6; j++) {
      const int kind = syll_slice_kind(code.substr(i, j - i), syl);
      if (kind < 0)
        continue;
      for (size_t k = 1; k <= kmax; k++)
        if (cost[j][k - 1] < kInf && cost[i][k] > cost[j][k - 1] + kind)
          cost[i][k] = cost[j][k - 1] + kind;
    }
  }
  size_t want = 0;
  int best = kInf;
  if (exact_n > 0) {
    if (cost[0][(size_t)exact_n] < kInf) {
      want = (size_t)exact_n;
      best = cost[0][(size_t)exact_n];
    }
  } else {
    for (size_t k = 1; k <= kmax; k++)
      if (cost[0][k] < best) {
        best = cost[0][k];
        want = k;
      }
  }
  if (want == 0 || best >= kInf)
    return false;
  // 回溯：同等代价下取最长可行音节（常见读法优先；歧义已由 exact_n 消解）
  lens->clear();
  size_t i = 0;
  int acc = best;
  for (size_t k = want; k > 0; k--) {
    size_t pick = 0;
    for (size_t j = m; j > i; j--) {
      if (j - i > 6 || cost[j][k - 1] >= kInf)
        continue;
      const int kind = syll_slice_kind(code.substr(i, j - i), syl);
      if (kind < 0 || cost[j][k - 1] + kind != acc)
        continue;
      pick = j;
      break;
    }
    if (pick == 0)
      return false;
    acc -= syll_slice_kind(code.substr(i, pick - i), syl);
    lens->push_back(pick - i);
    i = pick;
  }
  return i == m;
}

// 段内音节顶点（含 0 与 code.size()）：组句词边界权威 + 词内切分。
// 词内切分优先级（2026-12-09 修 terra）：
//   ① **引擎音节格**（RimeLattice 发布的 SyllableGraph 边，输入坐标）——
//      带调方案（地球拼音）的引擎 syllabary 是**带调规范拼写**（jin1），
//      而用户输入是无调形式（jin，algebra derive 出来的 spelling）→ 旧 DP
//      一个字都认不出 → 只剩词边界（真机/沙箱实证 preedit
//      'jinxing da zi ceshi'，2 字词都不切）。音节格边是引擎**实际切分**，
//      带调/简拼/模糊音/双拼全对，按词段求一条连续路径取边界即可。
//   ② 引擎 syllabary / syll_chars.tsv + 字数约束 DP（无 lattice 时兜底；
//      全拼类方案在这里本来就正确）。
//   ③ 都缺 → 仅词边界（Tab 按词跳，仍好于整段）。
static void ngram_syll_vertices(
    const std::string &code,
    const std::vector<rime_llm_ngram::Sentence::Word> &words,
    const std::vector<rime_llm_beam::LatEdge> *lat,
    std::vector<size_t> *verts) {
  verts->clear();
  verts->push_back(0);
  SyllLookup syl;
  auto live = live_syllabary();
  if (live) {
    syl.set = live.get();
  } else {
    const std::map<std::string, std::string> *tbl = nullptr;
    if (syll_chars_table(&tbl))
      syl.map = tbl;
  }
  size_t prev = 0;
  for (const auto &w : words) {
    const size_t e = (size_t)w.code_end;
    if (e <= prev || e > code.size())
      continue;
    bool done = false;
    const int n_ch = (int)utf8_len(w.word);
    // ① 音节格：在 [prev, e) 内找一条「音节数 == 词字数」的连续边路径
    //    （与旧 DP 的字数约束同义，消解 xian / xi'an 这类歧义）。
    if (lat && !lat->empty() && n_ch > 0) {
      const size_t span = e - prev;
      // 边分两档：全拼（type==0）优先，简拼/模糊兜底——有全拼边时不要用
      // abbrev 边拼出「c|e」这类非音节边界（错调输入实测 preedit 'c ē'）。
      std::vector<std::vector<size_t>> nxt[2];
      nxt[0].resize(span + 1);
      nxt[1].resize(span + 1);
      for (const auto &le : *lat) {
        if (le.start < (int)prev || le.end > (int)e || le.end <= le.start)
          continue;
        const size_t s = (size_t)le.start - prev, t = (size_t)le.end - prev;
        if (le.type == 0) nxt[0][s].push_back(t);
        nxt[1][s].push_back(t);  // 兜底档也含全拼边
      }
      for (int tier = 0; tier < 2 && !done; tier++) {
        std::vector<std::vector<char>> ok((size_t)n_ch + 1,
                                          std::vector<char>(span + 1, 0));
        ok[0][0] = 1;
        for (int k = 0; k < n_ch; k++)
          for (size_t p = 0; p <= span; p++) {
            if (!ok[(size_t)k][p]) continue;
            for (size_t t : nxt[tier][p]) ok[(size_t)k + 1][t] = 1;
          }
        if (!ok[(size_t)n_ch][span]) continue;
        // 回溯（前缀取起点最小 = 末尾音节最长，取法稳定）
        std::vector<size_t> path;
        size_t t = span;
        bool bad = false;
        for (int k = n_ch; k > 0; k--) {
          path.push_back(t);
          size_t best = span + 1;
          for (size_t p = 0; p < t; p++) {
            if (!ok[(size_t)k - 1][p]) continue;
            bool edge = false;
            for (size_t tt : nxt[tier][p])
              if (tt == t) { edge = true; break; }
            if (edge) { best = p; break; }
          }
          if (best > span) { bad = true; break; }
          t = best;
        }
        if (bad) continue;
        // path 是从末位往前回溯收集的（降序），必须反向写入，否则
        // verts->back() < p 的单调守卫会把前面较小的音节边界全丢掉
        // （今天 2 字只留 7 → preedit 整段 jintian；2026-12-11 真机报障）。
        for (auto it = path.rbegin(); it != path.rend(); ++it) {
          const size_t p = *it;
          if (p > 0 && p < span && verts->back() < prev + p)
            verts->push_back(prev + p);
        }
        done = true;
      }
    }
    // ② syllabary + 字数约束 DP
    bool exact_ok = false;
    if (!done && syl.ok()) {
      std::vector<size_t> lens;
      if (n_ch > 0 &&
          ngram_syll_dp(code.substr(prev, e - prev), syl, n_ch, &lens)) {
        size_t p = prev;
        for (size_t l : lens) {
          p += l;
          if (p > prev && p < e && verts->back() < p)
            verts->push_back(p);
        }
        exact_ok = true;
      }
    }
    // ③ 无字数约束（2026-12-11 修）：纠错候选的文本与输入音节数不一致
    //    （tianqi 打成 tinaqi，修正句「天气」2 字覆盖 3 个输入音节），
    //    ①/② 的字数约束必然失败 → 整段粘成 tinaqi、今天也可能只剩词边界。
    //    preedit 描述的是**键击**，这里按输入本身能切出的音节再补一次。
    if (!done && !exact_ok && syl.ok()) {
      std::vector<size_t> lens;
      if (ngram_syll_dp(code.substr(prev, e - prev), syl, 0, &lens)) {
        size_t p = prev;
        for (size_t l : lens) {
          p += l;
          if (p > prev && p < e && verts->back() < p)
            verts->push_back(p);
        }
        exact_ok = true;   // 无约束 DP 已成功：不要再走 ③b 的格路径
      }
    }
    // ③b 音节格兜底：syl 缺失时按格边任意路径切（不约束边数）。
    // 先只用全拼边（type 0），避免简拼/纠错长边把「jintiande」切成
    // jintian|de（最短边数优先会挑到跨音节长边）；无全拼路径再放开。
    if (!done && !exact_ok && lat && !lat->empty()) {
      const size_t span = e - prev;
      for (int tier = 0; tier < 2 && !done; tier++) {
        std::vector<std::vector<size_t>> nx(span + 1);
        for (const auto &le : *lat) {
          if (le.start < (int)prev || le.end > (int)e || le.end <= le.start)
            continue;
          if (tier == 0 && le.type != 0) continue;
          nx[(size_t)le.start - prev].push_back((size_t)le.end - prev);
        }
        const int kInf = 1 << 20;
        std::vector<int> dist(span + 1, kInf);
        dist[0] = 0;
        for (size_t p = 0; p <= span; p++) {
          if (dist[p] >= kInf) continue;
          for (size_t t : nx[p])
            if (dist[t] > dist[p] + 1) dist[t] = dist[p] + 1;
        }
        if (dist[span] >= kInf) continue;
        std::vector<size_t> path;
        size_t t = span;
        bool ok_path = true;
        while (t > 0) {
          size_t best = span + 1;
          for (size_t p = 0; p < t; p++) {
            if (dist[p] + 1 != dist[t]) continue;
            bool edge = false;
            for (size_t tt : nx[p])
              if (tt == t) { edge = true; break; }
            if (edge) { best = p; break; }
          }
          if (best > span) { ok_path = false; break; }
          path.push_back(best);
          t = best;
        }
        if (!ok_path) continue;
        // 同 ①：path 降序，反向写入
        for (auto it = path.rbegin(); it != path.rend(); ++it) {
          const size_t p = *it;
          if (p > 0 && p < span && verts->back() < prev + p)
            verts->push_back(prev + p);
        }
        done = true;
      }
    }
    if (verts->back() != e)
      verts->push_back(e);
    prev = e;
  }
  if (prev < code.size() && verts->back() != code.size())
    verts->push_back(code.size());
}

// preedit = 顶点切片按分隔符连接 + 方案 preedit_format（与引擎
// ScriptSyllabifier::GetPreeditString 同构：分隔符取 translator|speller/
// delimiter 首字符）。Projection 按方案缓存（xform 编译一次）。
static std::string ngram_preedit(Engine *engine, const std::string &code,
                                 const std::vector<size_t> &verts) {
  if (!engine || !engine->schema() || verts.size() < 2)
    return std::string();
  Config *config = engine->schema()->config();
  std::string delim;
  if (!config->GetString("translator/delimiter", &delim))
    config->GetString("speller/delimiter", &delim);
  const char dc = delim.empty() ? 0 : delim[0];
  std::string out;
  for (size_t i = 0; i + 1 < verts.size(); i++) {
    if (i && dc && !out.empty() && out.back() != dc)
      out.push_back(dc);
    out.append(code, verts[i], verts[i + 1] - verts[i]);
  }
  static std::mutex mu;
  static std::map<std::string, an<Projection>> cache;
  const std::string sid = llm_schema_dir_name();
  an<Projection> proj;
  {
    std::lock_guard<std::mutex> lk(mu);
    auto it = cache.find(sid);
    if (it == cache.end()) {
      an<Projection> p = New<Projection>();
      p->Load(config->GetList("translator/preedit_format"));
      it = cache.emplace(sid, p).first;
    }
    proj = it->second;
  }
  if (proj)
    proj->Apply(&out);
  return out;
}

// 候选自身 span 切片码（2026-11-27 两级回退第一步）：查询键与账本存储键
// (词, 词自己的段码) 同构——整句模式用整段码查询命中仅 0.2–1.4%（词级键
// 7–12%）。字词模式段=单词 → 与旧行为等价；组句候选 span=整段 → no-op。
// span 缺失/越界 → 回落整段 input。
static std::string cand_query_code(const an<Candidate> &c,
                                   const std::string &input,
                                   size_t seg_start) {
  if (!c)
    return input;
  const long long s = (long long)c->start() - (long long)seg_start;
  const long long e = (long long)c->end() - (long long)seg_start;
  if (s < 0 || e <= s || (size_t)e > input.size())
    return input;
  return input.substr((size_t)s, (size_t)(e - s));
}

// 单字候选的读音先验修正（不是单字 / 简码 / 未命中 → 0）
static double ce_share_delta(const std::map<std::string, double> &tbl,
                             const std::string &text, int start, int end,
                             const std::string &code, int seg_start) {
  if (utf8_len(text) != 1 || end - start < 1)
    return 0.0;   // 全拼 1 字母音节是完整读音；双拼 1 码简码查不到键
  // 候选 span 是整个 input 的绝对偏移；code 是活动段切片 → 先减段起点
  const int s0 = start - seg_start;
  const int e0 = end - seg_start;
  if (s0 < 0 || e0 < 0 || s0 >= e0 || (size_t)e0 > code.size())
    return 0.0;
  const std::string span = code.substr((size_t)s0, (size_t)(e0 - s0));
  if (span.empty())
    return 0.0;
  // 读音码解析（2026-11-26 用户定案②）：整读 → span；双拼音+形 → 前缀；
  // 前缀简拼 / 纠错 → 不叠偏置。无表 = 旧规则。
  std::string key;
  const std::map<std::string, std::string> *syl = nullptr;
  if (syll_chars_table(&syl)) {
    syll_judge(*syl, text, span, &key);
  } else {
    key = span;
    if (tbl.find(text + "\t" + key) == tbl.end() && span.size() == 3)
      key = span.substr(0, 2);   // 双拼 3 码 = 2 码读音 + 形码
  }
  if (key.empty())
    return 0.0;
  auto it = tbl.find(text + "\t" + key);
  if (it == tbl.end() || it->second > 0.0)
    return 0.0;   // 只打折不加分（见函数头注）
  return it->second;
}

// 连续重复字母闸（2026-11-25，学万象 limit_repeated）：全拼里同一字母连续
// ≥8 次一定是异常输入（连打/误触），会在引擎侧放大候选枚举。返回是否超限。
static bool has_repeat_run(const std::string &s, size_t limit) {
  size_t run = 1;
  for (size_t i = 1; i < s.size(); i++) {
    if (s[i] == s[i - 1]) {
      if (++run >= limit)
        return true;
    } else {
      run = 1;
    }
  }
  return false;
}

// ============================================================
// tokenize
// ============================================================
// 2026-12-02: Chime 12L 词表（36,864 词级 piece）用贪心最长匹配（≤6 字、
// 跳过空白、unk=1）；其它模型（MNN 64k 等）仍走 llama_tokenize。
// 判据 = 词表大小 36,864（模型数据自决，不新增配置项/不改 GUI）。
static std::vector<std::string> utf8_chars(const char *s) {
  std::vector<std::string> out;
  for (size_t i = 0; s[i];) {
    unsigned char c = (unsigned char)s[i];
    int n = 1;
    if ((c & 0xE0) == 0xC0) n = 2;
    else if ((c & 0xF0) == 0xE0) n = 3;
    else if ((c & 0xF8) == 0xF0) n = 4;
    if (i + n > strlen(s)) n = 1;
    out.push_back(std::string(s + i, n));
    i += n;
  }
  return out;
}

static std::vector<llama_token> greedy_tokenize(const char *text) {
  std::vector<llama_token> ids;
  std::vector<std::string> ch = utf8_chars(text);
  size_t i = 0;
  while (i < ch.size()) {
    const std::string &c = ch[i];
    if (c == " " || c == "\t" || c == "\n" || c == "\r") { i++; continue; }
    size_t max_span = std::min<size_t>(6, ch.size() - i);
    bool hit = false;
    for (size_t span = max_span; span >= 1; span--) {
      std::string piece;
      for (size_t k = 0; k < span; k++) piece += ch[i + k];
      auto it = g_pieces.find(piece);
      if (it != g_pieces.end()) {
        ids.push_back(it->second);
        i += span;
        hit = true;
        break;
      }
    }
    if (!hit) { ids.push_back(1); i++; }  // Chime unk = 1
  }
  return ids;
}

static std::vector<llama_token> tokenize(const char *text) {
  if (g_tok_greedy) return greedy_tokenize(text);
  std::vector<llama_token> toks(128);
  int n = llama_tokenize(g_vocab, text, (int)strlen(text), toks.data(),
                         (int)toks.size(), true, true);
  if (n < 0) {
    toks.resize(-n);
    n = llama_tokenize(g_vocab, text, (int)strlen(text), toks.data(),
                       (int)toks.size(), true, true);
  }
  toks.resize(n > 0 ? n : 0);
  return toks;
}

// CE 上文锚（2026-11-28，两版同构）：Qwen3-0.6B 在裸单词（1 token）上文时
// 预测退化为先验序——wiki 分条首句大样本配对实测（2994 句，0.6B）：bare n=1
// top1 命中 0.0%、句号锚后 6.71%，ΔCE −6.10 nats（win/lose 2808/186，
// z=47.9）；「英雄」后事迹 14.3 败于「世纪」8.4 即此。垫「。」把输入还原成
// 训练分布内的句中形态（attention sink/文档边界文献支持）。n=2 专项验证
// （3000 新句配对）：句号锚 ΔCE −0.0096、z=−0.15 = 零效应（n=2 bare 已健康
// top1 12.5%），endoftext/im_end 锚在 n=2 显著为负（z=−5.0/−16.7）——故规则
// 收窄为**仅 n=1 垫锚**。0.5B 同效；0.8B 不需要但无害。A/B：
// RIME_LLM_CTX_ANCHOR=0。
static const llama_vocab *g_anchor_vocab = nullptr;  // 锚 token 随词表代缓存
static int g_anchor_tok = -1;
static std::vector<llama_token> ctx_ids_for_ce(std::vector<llama_token> ids,
                                               bool *anchored = nullptr) {
  static const bool kOn = !(getenv("RIME_LLM_CTX_ANCHOR") &&
                            getenv("RIME_LLM_CTX_ANCHOR")[0] == '0');
  // 仅恰 1 token（==1）垫锚；空上文（=0）不垫（评分路径 ctx 恒非空，
  // 此守卫纯对齐研究侧 sim_rerank 口径）。*anchored = 本窗实际垫锚
  //（W 行 flags=anchor 语料标记用，2026-11-28）。
  if (!kOn || ids.size() != 1) {
    if (anchored) *anchored = false;
    return ids;
  }
  if (g_anchor_vocab != g_vocab) {
    auto t = tokenize("。");
    g_anchor_tok = t.empty() ? -1 : (int)t[0];
    g_anchor_vocab = g_vocab;
  }
  if (g_anchor_tok >= 0) {
    ids.insert(ids.begin(), g_anchor_tok);
    if (anchored) *anchored = true;
  } else if (anchored) {
    *anchored = false;
  }
  return ids;
}

// 推理用上文尾部文本（2026-11-12 调试窗口协议 v4，灰显用）：截尾保留的
// ids 逐 token 拼 piece —— 字节级 BPE 的各 token piece 恰好等于原文中
// 连续字节段，拼接 = 精确尾部（真实 token 边界，非字符数估算）。
static std::string tokens_piece(const std::vector<llama_token> &ids) {
  std::string s;
  char buf[256];
  for (auto id : ids) {
    int n = llama_token_to_piece(g_vocab, id, buf, sizeof(buf), 0, true);
    if (n > 0) s.append(buf, n);
  }
  return s;
}

// ============================================================
// 增量上文前缀（2026-12-02，cap=32，与插件版同构）：窗口 = 锚（末 max_ctx
// token）+ 提交追加。提交后只 decode 新词；超过 cap 才重置回末 max_ctx
//（这次重置由 OnCommit 的 plan 在后台做掉，不落在下一键的评分路径上）。
// 状态只由“应用上文”（不含组合区已确认前缀）驱动：增长 / 回退（退格：共同
// token 前缀复用，见 ensure_ctx_kv 的 shrink 分支）/ 重锚（光标、外部编辑）。
// A/B：RIME_LLM_CTX_CAP=0 回旧口径（每次末 max_ctx，无增量）。
// ============================================================
static std::mutex g_win_mu;
static std::string g_win_app;               // 上次的应用上文（已 normalize）
static std::vector<llama_token> g_win_ids;  // 窗口 ids（不含组合区已确认前缀）
static int g_ctx_cap = []() {
  const char *e = getenv("RIME_LLM_CTX_CAP");
  return (e && *e) ? atoi(e) : 32;
}();

static void win_reanchor_locked(const std::string &app) {
  g_win_ids = tokenize(app.c_str());
  if ((int)g_win_ids.size() > g_max_ctx_tokens)
    g_win_ids.erase(g_win_ids.begin(), g_win_ids.end() - g_max_ctx_tokens);
}

// 推进前缀状态并返回窗口 ids（不含组合区已确认前缀；不含「。」锚）。
static std::vector<llama_token> win_ids_for(const std::string &app) {
  std::lock_guard<std::mutex> lk(g_win_mu);
  if (g_ctx_cap <= 0) {                     // A/B：旧口径（每次末 max_ctx）
    auto t = tokenize(app.c_str());
    if ((int)t.size() > g_max_ctx_tokens)
      t.erase(t.begin(), t.end() - g_max_ctx_tokens);
    return t;
  }
  if (app == g_win_app) return g_win_ids;
  const bool dbg = getenv("RIME_LLM_CTX_DBG") != nullptr;
  if (!g_win_app.empty() && app.size() > g_win_app.size() &&
      app.compare(0, g_win_app.size(), g_win_app) == 0) {
    // 增长（提交）：只 tokenize 新增文本，窗口 KV 原样保留
    auto d = tokenize(app.substr(g_win_app.size()).c_str());
    g_win_ids.insert(g_win_ids.end(), d.begin(), d.end());
    if (dbg)
      log_msg("win: grow +%d -> %d", (int)d.size(), (int)g_win_ids.size());
  } else if (!g_win_app.empty() && app.size() < g_win_app.size() &&
             g_win_app.compare(0, app.size(), app) == 0) {
    // 回退（退格）：新文本是旧文本的前缀。窗口只含末 |win| 个 token，
    // 与旧窗口取共同前缀——通常正好是旧窗口去掉被删词，0 decode。
    auto t = tokenize(app.c_str());
    if (t.size() > g_win_ids.size())
      t.erase(t.begin(), t.end() - g_win_ids.size());
    size_t c = 0;
    while (c < t.size() && c < g_win_ids.size() && g_win_ids[c] == t[c]) c++;
    if (c == 0) {
      win_reanchor_locked(app);
    } else {
      g_win_ids.resize(c);
      g_win_ids.insert(g_win_ids.end(), t.begin() + c, t.end());
    }
    if (dbg)
      log_msg("win: shrink common=%d -> %d", (int)c, (int)g_win_ids.size());
  } else {
    win_reanchor_locked(app);  // 光标移动 / 外部编辑 / 来源切换
    if (dbg)
      log_msg("win: reanchor app_len=%d -> %d", (int)app.size(),
              (int)g_win_ids.size());
  }
  g_win_app = app;
  if ((int)g_win_ids.size() > g_ctx_cap &&
      (int)g_win_ids.size() > g_max_ctx_tokens) {
    // 跨 cap：重置到末 max_ctx（这就是下一窗的锚）
    g_win_ids.erase(g_win_ids.begin(), g_win_ids.end() - g_max_ctx_tokens);
  }
  return g_win_ids;
}

static void reset_prefix_state() {
  std::lock_guard<std::mutex> lk(g_win_mu);
  g_win_app.clear();
  g_win_ids.clear();
}

// 统一上文规则（2026-12-04 用户定案，Step B）：上文字符 ≤1（含空）→
// ["。」；≥1 token 裸用（不垫锚，单 token 原样）。n0 由此开 CE——1000 句
// 万象同源实验：锚定 CE 对不开 CE 净 +19（修21:坏2），垫「。」再 +1.6pp。
// A/B：RIME_LLM_CTX_UNIFIED=0 回旧口径（n==1 锚、n0 不算 CE）。
static bool g_ctx_unified = []() {
  const char *e = getenv("RIME_LLM_CTX_UNIFIED");
  return !(e && e[0] == '0');
}();

// 评分/预解码统一入口：应用上文（不含组合区）+ 组合区已确认前缀（完整追加，
// 不参与容量策略）；旧口径 n=1 垫「。」锚（与插件版同构）。anchored 回传
// 本窗是否垫锚（统一规则恒 false）。
static std::vector<llama_token> ctx_ids_with_conf(const std::string &app_ctx,
                                                  const std::string &conf,
                                                  bool *anchored = nullptr,
                                                  std::string *ctx_used = nullptr) {
  if (g_ctx_unified) {
    auto ids = win_ids_for(app_ctx);
    if (!conf.empty()) {
      auto pids = tokenize(conf.c_str());
      if (!pids.empty()) ids.insert(ids.end(), pids.begin(), pids.end());
    }
    if (utf8_chars(tokens_piece(ids).c_str()).size() <= 1) {
      // n0 / 1 字 → 「。」（句首先验；与 beam 侧统一规则同一条）
      if (ctx_used) ctx_used->clear();
      if (anchored) *anchored = false;
      return tokenize("。");
    }
    if (ctx_used) ctx_used->assign(tokens_piece(ids));
    if (anchored) *anchored = false;
    return ids;
  }
  auto ids = win_ids_for(app_ctx);
  if ((int)ids.size() < g_min_tokens && conf.empty()) {
    if (ctx_used) ctx_used->clear();
    if (anchored) *anchored = false;
    return {};
  }
  if (!conf.empty()) {
    auto pids = tokenize(conf.c_str());
    if (!pids.empty()) ids.insert(ids.end(), pids.begin(), pids.end());
  }
  if (ctx_used) *ctx_used = tokens_piece(ids);
  return ctx_ids_for_ce(std::move(ids), anchored);
}

// 候选词 token 边界段显（2026-11-21 调试窗口协议 v7，"词"列）：逐 token 拼
// piece，每个 token 结束时若已拼出完整 UTF-8 字符则封一段——分隔符只落在
// token 边界 ∩ 字符边界：单 token 含多字不劈（标志/测试 在 Qwen3-0.6B 为
// 单 token → 原样显示），一个字由 2 token 拼成 → 合并成一段（不劈字），
// 多 token 词按真实边界分段（错事=[错][事] → 错/事，cmak → cm/ak）。
// 段间 '/'。拼接结果 = 原词文本（字节级 BPE 的 piece 拼接恰好还原原文，
// 同 tokens_piece）。
// ⚠ 字符完整性判定（2026-11-21 踩坑修正，插件 rime_llm.cpp 同款）：UTF-8
// 多字节字符**以续字节结尾**（错 = E9 94 99，末字节是续字节）——"末字节
// 非续字节"判定是反的，会让 CJK 永不封段、整词并一段（曾据此误报错事/
// 标志等全为单 token，评分路径 ce2 有值才暴露）。正确做法 = 用 lead 字节
// 推断期望长度、数续字节凑齐才算完整。
static std::string token_seg_display(const std::vector<llama_token> &ids) {
  std::string out, cur;
  char buf[256];
  int remain = 0;  // 当前字符还差的续字节数（0 = 处于字符边界）
  for (auto id : ids) {
    // 特殊词面守卫（2026-12-05 真机 <unk> 词列根因）：unk/控制/自定义
    // token 的 piece = 词面名（字面 "<unk>" 等，token_to_piece special=true
    // 原样拷 token_text），不是候选文本的还原——段显"拼接还原原词"的
    // 铁律被破坏。生僻字/扩展区字不在 Chime 词表 → tokenize 记 unk id →
    // 词列显示 <unk> 而真菜单显示真字。任何一枚出现 → 整段段显作废
    //（返回空串 → 查看器回落显示原词，word_txt 的空 seg 约定）。
    if (g_vocab && (llama_vocab_get_attr(g_vocab, id) &
                    (LLAMA_TOKEN_ATTR_UNKNOWN | LLAMA_TOKEN_ATTR_CONTROL |
                     LLAMA_TOKEN_ATTR_USER_DEFINED)))
      return std::string();
    int n = llama_token_to_piece(g_vocab, id, buf, sizeof(buf), 0, true);
    // 词面名直查（2026-12-05 真机复验补）：Chime GGUF 的 unk（id 1）**属性
    // 位没标**（UNKNOWN/CONTROL 都不在 → 上一条 attr 守卫漏过），token_to_piece
    // 照样吐字面 "<unk>"——按词面直查兜底。
    if (n >= 5 && memcmp(buf, "<unk>", 5) == 0)
      return std::string();
    for (int k = 0; k < n; k++) {
      unsigned char b = (unsigned char)buf[k];
      cur += (char)b;
      if (remain > 0) {
        remain--;
      } else if (b < 0x80) {
        // ASCII：自身即完整字符，remain 保持 0
      } else if ((b & 0xE0) == 0xC0) {
        remain = 1;   // 2 字节字符（还差 1 续字节）
      } else if ((b & 0xF0) == 0xE0) {
        remain = 2;   // 3 字节字符（CJK 常态）
      } else {
        remain = 3;   // 4 字节字符（扩展区）
      }
    }
    if (remain == 0 && !cur.empty()) {  // token 结束且字符完整 → 封段
      if (!out.empty()) out += '/';
      out += cur;
      cur.clear();
    }
  }
  if (!cur.empty()) {  // 末段残字节（正常不可达）原样收尾，不丢字
    if (!out.empty()) out += '/';
    out += cur;
  }
  return out;
}

// ============================================================
// CE helper: -log(softmax(x)[target])
// 通用优化（2026-11-06，两版同步；不依赖特定指令集、不改评分语义）：
// ① 尾部跳过：与 max 相差 > kLseSkipNat 的项不做 exp——单项贡献
//    < e^-20 ≈ 2.1e-9，全词表（26 万封顶）总贡献 < 5.5e-4，即 lse 偏差
//    < 0.0006 nats，比候选间典型 CE 差（≥0.01）小一个数量级以上；
//    真实分布高度集中，跳过量通常 >90%（近乎均匀的病态分布退化为原速）。
// ② exp 用 float 版 expf（标量运算，无 SIMD 依赖），求和仍 double 累加。
// 实测（13900H 锁频）：单次全词表归一化 ~2ms → ~0.1ms；prep 命中路径
// 配合归一化量缓存（见 score_batch）CE1 段 ~0ms。
// ============================================================
static const float kLseSkipNat = 20.0f;  // 尾部跳过阈值（nats，误差界见上）

static double cross_entropy(const float *logits, int vs, int target_id) {
  float m = -1e30f;
  for (int k = 0; k < vs; k++)
    if (logits[k] > m)
      m = logits[k];
  const float cut = m - kLseSkipNat;
  double se = 0;
  for (int k = 0; k < vs; k++)
    if (logits[k] >= cut)
      se += expf(logits[k] - m);
  return -((double)(logits[target_id] - m) - log(se));
}

// Normalizer (max, logsumexp) for a logits vector, computed once and reused
// across multiple CE targets. Step 1 scores all candidates against the same
// ctx logits, so the O(vocab) scan was repeated per candidate (5x waste,
// ~5ms of the CE1 stage); with a shared normalizer it becomes O(vocab) once
// + O(1) per target. 2026-11-06: tail skip + expf on top, and the normalizer
// result is cached with the prep state — the prep-hit path skips the scan
// entirely (CE1 stage ~0ms).
static void logits_normalizer(const float *logits, int vs, float &m, double &lse) {
  m = -1e30f;
  for (int k = 0; k < vs; k++)
    if (logits[k] > m)
      m = logits[k];
  const float cut = m - kLseSkipNat;
  double se = 0;
  for (int k = 0; k < vs; k++)
    if (logits[k] >= cut)
      se += expf(logits[k] - m);
  lse = log(se);
}
static double ce_target(const float *logits, int target_id, float m, double lse) {
  return -((double)(logits[target_id] - m) - lse);
}

// Chime 词表 unk 的 token id（2026-12-14 单字排序）：按词面 "<unk>" 识别
// 一次并缓存（Chime 实际 id=1，但 unk 属性位没标——12.05-3 段显守卫同源
// 问题）。查不到（非 Chime 词表/未加载）返回 -1 = 不排除。
static llama_token unk_token_id() {
  static llama_token id = [] {
    if (!g_vocab) return (llama_token)-1;
    const int n = llama_vocab_n_tokens(g_vocab);
    for (int t = 0; t < n; t++) {
      const char *s = llama_vocab_get_text(g_vocab, (llama_token)t);
      if (s && strcmp(s, "<unk>") == 0) return (llama_token)t;
    }
    return (llama_token)-1;
  }();
  return id;
}
static bool toks_have_unk(const std::vector<llama_token> &toks) {
  const llama_token u = unk_token_id();
  if (u < 0) return false;
  for (llama_token t : toks)
    if (t == u) return true;
  return false;
}

// （2026-11-28 P0-2 第 2 段注：CE 后处理已改走镜像 ggml CE_LSE op 的图内
//  标量抽取——llama_get_ce_lse，宿主扫描与并行池双双退役，数值逐位不变。）

// ctx KV 就绪（调用方持 g_mutex，2026-11-23 与插件版同构）：返回 ctx 末位
// logits（指向 g_prep_logits）与归一化量；失败返回 nullptr。三条路径：
//   ① prep 完全命中（ctx 相同）→ 零成本
//   ② 前缀延伸（新 ctx = 旧 prep ctx + 新增 token）→ 只 decode 增量：
//      前缀软确认后 ctx = 上文 + P，上文部分的 KV 原样保留（§11.8 协同）
//   ③ 否则全量重建（memory_clear + decode）
static void invalidate_sent_base();  // 单 context 分区安全清（定义在
                                     // ensure_sent_base 的静态块之后）
static const float *ensure_ctx_kv(const std::vector<llama_token> &ctx_ids,
                                  int vs, float &m, double &lse) {
  if (g_prep_ready && ctx_ids == g_prep_ctx && g_seq0_gen == g_prep_gen) {
    m = g_prep_m;
    lse = g_prep_lse;
    return g_prep_logits.data();
  }
  const int ctx_len = (int)ctx_ids.size();
  int from = 0;
  int mode = 0;  // 0=全量 1=延伸 2=收缩/尾部替换（退格、改词）
  if (g_prep_ready && g_seq0_gen == g_prep_gen) {
    const int old_len = (int)g_prep_ctx.size();
    const int mlen = (std::min)(ctx_len, old_len);
    int c = 0;
    while (c < mlen && ctx_ids[c] == g_prep_ctx[c]) c++;
    if (c == old_len && ctx_len > c) {
      mode = 1;
      from = c;
    } else if (c > 0 && c < old_len) {
      mode = 2;
      from = c;
      // 纯收缩（新 ctx 恰是旧 ctx 的前缀）：保留 [0,c) 的 KV，末位 logits
      // 必须重算 → 从 c-1 起 decode
      if (ctx_len == c) from = c - 1;
    }
  }
  auto *mem = llama_get_memory(g_ctx);
  if (mode == 0) {
    // 单 context 分区安全（2026-12-04 Step A）：绝不清整池——beam 分区
    // [64..255] 的 KV 必须存活。只清 CE 分区 [0..63]：seq 0 由下方全量
    // 重 decode；worker 残留防御性清除；整句基座（seq 19）标记失效、
    // ensure_sent_base 按需自重建。旧整池 clear 还会静默抹掉 seq 19 而
    // 不复位 g_sent_base_ready（既有隐患），此处一并修复。
    llama_memory_seq_rm(mem, 0, -1, -1);
    for (int sid = 1; sid < 64; sid++)
      llama_memory_seq_rm(mem, (llama_seq_id)sid, -1, -1);
    invalidate_sent_base();
  } else if (mode == 2) {
    llama_memory_seq_rm(mem, 0, (llama_pos)from, -1);
  }
  // 增量/收缩是主路径（提交/退格），只在此时留痕
  if (mode != 0)
    log_error("ctx_kv: %s from=%d ctx=%d prep=%d gen=%ld",
              mode == 1 ? "extend" : "shrink", from, ctx_len,
              (int)g_prep_ctx.size(), g_seq0_gen);
  llama_batch b = llama_batch_init(ctx_len - from, 0, 1);
  int row = 0;
  for (int j = from; j < ctx_len; j++, row++) {
    b.token[row] = ctx_ids[j];
    b.pos[row] = j;
    b.n_seq_id[row] = 1;
    b.seq_id[row][0] = 0;
    b.logits[row] = (j + 1 == ctx_len) ? 1 : 0;
  }
  b.n_tokens = row;
  llama_set_logits_ids(g_ctx, nullptr, 0);
  llama_set_ce_lse(g_ctx, false);  // ctx 预填只用 logits，宿主算 normalizer
  bool ok = llama_decode(g_ctx, b) == 0;
  llama_batch_free(b);
  if (!ok) {
    if (mode != 0) {
      // 增量/收缩失败（KV 耗尽等）：置无效并回退全量重建一次（递归深度 1）
      g_prep_ready = false;
      return ensure_ctx_kv(ctx_ids, vs, m, lse);
    }
    log_error("ctx decode failed");
    return nullptr;
  }
  g_seq0_gen++;
  const float *cl = llama_get_logits_ith(g_ctx, ctx_len - from - 1);
  if (!cl) return nullptr;
  g_prep_logits.assign(cl, cl + vs);
  g_prep_gen = g_seq0_gen;
  g_prep_ctx = ctx_ids;
  logits_normalizer(g_prep_logits.data(), vs, g_prep_m, g_prep_lse);
  g_prep_ready = true;
  m = g_prep_m;
  lse = g_prep_lse;
  return g_prep_logits.data();
}

// ============================================================
// core scoring:
//   Step 1: decode ctx -> save logits -> CE of cand[0] from it
//   Step 2: KV copy ctx -> worker seqs, parallel decode cand[0] first
//           tokens (rows deduped by first token, 2026-11-07) -> CE of cand[1]
//   Step 3: decode second tokens (rows deduped by (c0,c1) pair; extra
//           pairs seq_cp their own seq) -> CE of cand[2]
// ============================================================
// CE step1 合批交接（2026-12-05）：filter 引擎线程在 beam Run 前把评分窗
// 超集候选的 step1 行搭 beam 首位置 decode（ExtraRow/ExtraOut，见
// llm_beam.h）；抓到的 (max,lse,logits) 按首 token 索引打包成本结构，
// 经 AsyncTask 快照交给 worker——score_batch Step2 对命中的行零 decode
// 直接取 CE2（KV 也已在该 seq 上，step3 照常续 decode），未命中行回退
// 独立补 decode（数值口径 = 图内 CE_LSE 同式，仅 ubatch 形状差的低位浮点
// 漂移，融合序不受影响——与免费行扩容同性质）。
struct HandedStep1 {
  bool valid = false;
  int ctx_len = 0;
  std::vector<llama_token> ctx_ids;   // 防御比对（不匹配整组弃用）
  std::vector<llama_token> toks;      // 去重首 token（下标 i 的 seq = i+1）
  std::vector<float> rmax;
  std::vector<double> rlse;
  std::vector<std::vector<float>> logits;
  int n_seq = 0;                      // 已占 worker seq 数（1..n_seq）
};
// 返回 true = 评分完成（结果可发布）；false = 中途取消（异步评分器代次
// 变化——新 submit 覆盖 / cancel，结果整体丢弃）。中断检查点 = 拿锁后 /
// CE1 后(Step2 前) / Step2 后(Step3 前)：批 decode 单步 ~10-25ms，Step
// 粒度中断足够（2026-11-22 异步基建，两版同构）。同步调用（非异步路径/
// 研究工具）传缺省 nullptr/0，恒走完。
static bool score_batch(const std::vector<llama_token> &ctx_ids,
                        const std::vector<std::vector<llama_token>> &cands,
                        std::vector<double> &scores_out,
                        std::vector<std::array<double, 5>> *ce3_out = nullptr,
                        bool *prep_hit_out = nullptr,
                        const std::atomic<long> *cancel_gen = nullptr,
                        long my_gen = 0, int ce_steps = 3,
                        const std::vector<rime_llm_beam::Result::PathRow>
                            *beam_paths = nullptr,
                        const HandedStep1 *handed = nullptr) {
  scores_out.assign(cands.size(), -1e10);
  if (ce3_out)  // 五分量初值 NaN（缺 token / 失败位 → 调试端显示空）
    ce3_out->assign(cands.size(), {NAN, NAN, NAN, NAN, NAN});
  if (prep_hit_out)
    *prep_hit_out = false;
  int n_cands = (int)cands.size();
  if (n_cands == 0)
    return true;

  auto cancelled = [&]() {
    return cancel_gen &&
           cancel_gen->load(std::memory_order_relaxed) != my_gen;
  };

  auto t0 = std::chrono::high_resolution_clock::now();
  std::unique_lock<std::mutex> lock(g_mutex);
  // 拿锁后先查一次：等待锁期间任务可能已被覆盖（白跑整段 Step1）
  if (cancelled())
    return false;
  auto t1 = std::chrono::high_resolution_clock::now();
  double wait_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();


  int ctx_len = (int)ctx_ids.size();
  int vs = llama_vocab_n_tokens(g_vocab);

  // 免费行扩容（2026-12-05）：token 序列 = beam 终态路径**前缀**的候选，
  // CE 分量直接取 beam 导出值（beam 侧按 ce_target 同式折算的绝对 CE，
  // 见 llm_beam.cc 行归一化），不进 step2/3/4 decode 行计划——beam 已为
  // 这些行付过 decode。beam 与本函数的 ubatch 形状不同 → 数值低位浮点差
  // （KV 内容相同），融合序不受影响。字词模式 paths 空 = 原行为。
  std::vector<int> beam_hit(n_cands, -1);
  int n_beam_free = 0;
  if (beam_paths) {
    for (int i = 0; i < n_cands; i++) {
      const auto &t = cands[(size_t)i];
      if (t.empty()) continue;
      for (size_t p = 0; p < beam_paths->size(); p++) {
        const auto &pr = (*beam_paths)[p];
        if ((int)t.size() > (int)pr.tids.size()) continue;
        bool eq = true;
        for (size_t k = 0; k < t.size(); k++) {
          if (pr.tids[k] != (int)t[k]) {
            eq = false;
            break;
          }
        }
        if (eq) {
          beam_hit[(size_t)i] = (int)p;
          break;
        }
      }
    }
  }
  // group candidates by token count（beam 前缀免费候选不进行计划）
  std::vector<int> idx2, idx3;
  for (int i = 0; i < n_cands; i++) {
    if (beam_hit[(size_t)i] >= 0)
      continue;
    if (cands[i].size() >= 2)
      idx2.push_back(i);
    if (cands[i].size() >= 3)
      idx3.push_back(i);
  }
  int M = (int)idx2.size();
  int K = (int)idx3.size();

  // Step 1: ctx KV —— prep 完全命中零成本 / 前缀延伸只 decode 增量 / 否则
  // 全量（2026-11-23 与插件版同构，见 ensure_ctx_kv）。
  bool use_prep = g_prep_ready && ctx_ids == g_prep_ctx &&
                  g_seq0_gen == g_prep_gen;
  if (prep_hit_out)
    *prep_hit_out = use_prep;
  float m0 = 0;
  double lse0 = 0;
  double ms1 = 0;
  auto ts1_0 = std::chrono::high_resolution_clock::now();
  const float *ctx_logits = ensure_ctx_kv(ctx_ids, vs, m0, lse0);
  auto ts1_1 = std::chrono::high_resolution_clock::now();
  ms1 = std::chrono::duration<double, std::milli>(ts1_1 - ts1_0).count();
  if (!ctx_logits) return true;  // ctx decode failed（结果全哨兵照常发布）
  // Step 1 CE: P(cand[0] | ctx) for all candidates
  // all candidates share the same ctx logits -> one normalizer scan
  // (2026-11-06: normalizer cached with prep state, hit path skips the scan)
  auto ts_ce1_0 = std::chrono::high_resolution_clock::now();
  std::vector<double> ce_sum(n_cands, 0.0);
  // CE 位置权重 (kCeW[0/1/2]): 见文件头注释; CE1-3 现役（2026-12-07 去 CE4）
  for (int i = 0; i < n_cands; i++) {
    double c1 = ce_target(ctx_logits, cands[i][0], m0, lse0);
    ce_sum[i] = kCeW[0] * c1;
    if (ce3_out)
      (*ce3_out)[i][0] = c1;  // 原始分量（未乘权重，调试展开用）
  }
  auto ts_ce1_1 = std::chrono::high_resolution_clock::now();
  double ms_ce1 =
      std::chrono::duration<double, std::milli>(ts_ce1_1 - ts_ce1_0).count();

  // beam 前缀候选覆盖 CE1（并补 CE2+ 分量）——放在 Step1 之后统一覆盖
  for (int i = 0; i < n_cands; i++) {
    if (beam_hit[(size_t)i] < 0) continue;
    const auto &pr =
        (*beam_paths)[(size_t)beam_hit[(size_t)i]];
    const int nt = (int)cands[(size_t)i].size();
    const int use = (std::min)(nt, ce_steps);
    double cs = 0.0;
    for (int k = 0; k < use; k++) {
      cs += kCeW[k] * pr.ces[(size_t)k];
      if (ce3_out && k < 4) (*ce3_out)[(size_t)i][k] = pr.ces[(size_t)k];
    }
    ce_sum[(size_t)i] = cs;
    n_beam_free++;
  }
  log_msg("beam_rows: free=%d/%d paths=%zu rows2=%d rows3=%d", n_beam_free,
          n_cands, beam_paths ? beam_paths->size() : 0, M, K);


  // 中断检查（Step2 前）：非合批路径此时未分配 worker seq（无 KV 泄漏）；
  // 合批版 handed 行的 KV 已在 beam 里 decode（seq 1..n_seq）——取消一并
  // 释放（残留由下键预计划块的 seq_rm 1..16 自愈兜底）。
  if (cancelled()) {
    if (handed && handed->valid && handed->ctx_len == ctx_len &&
        handed->ctx_ids == ctx_ids) {
      auto *memc = llama_get_memory(g_ctx);
      for (int s = 1; s <= handed->n_seq; s++)
        llama_memory_seq_rm(memc, s, 0, -1);
    }
    return false;
  }

  // Step 2/3: 前缀去重批量 decode（2026-11-07，两版同步）
  // 行按"已解码前缀"分组：step2 行 = 候选首 token（去重）；step3 行 =
  // (首token, 次token) 对（去重）。同一行上的多个候选从同一 logits 行
  // 读各自的 CE 目标——CE 数学与逐候选行完全一致，只省掉重复行的
  // decode 与 head 计算（标定语料实测 20.3% 行共享首 token、34.1% 窗
  // 省 ≥1 行；行边际成本实测 ~8-9ms，典型窗口省 ~6-7ms）。
  // seq 分配：每个 step2 行一条 worker seq（seq_cp 0→s）；step3 对里
  // 该首 token 的第一个对复用 step2 seq，同首 token 的后续对
  // seq_cp(step2 seq→新 seq) 携带 [ctx, c0] KV——worker seq 总数 =
  // 不同前缀路径数 ≤ 候选数 ≤ n_seq_max-1，天然不越界。
  double ms2a = 0, ms2b = 0, ms3 = 0;
  int seq_top = 0;  // 使用的最大 worker seq（尾部清理用）
  // step2 行：按首 token 去重（线性扫描，候选数 ≤ max_candidates）
  std::vector<llama_token> r2_tok;
  std::vector<std::vector<int>> r2_cands;
  for (int ci : idx2) {
    size_t u = 0;
    while (u < r2_tok.size() && r2_tok[u] != cands[ci][0]) u++;
    if (u == r2_tok.size()) {
      r2_tok.push_back(cands[ci][0]);
      r2_cands.emplace_back();
    }
    r2_cands[u].push_back(ci);
  }
  const int U = (int)r2_tok.size();
  // step3 行：按 (首token, 次token) 对去重
  struct Row3 { int base; llama_token tok1; std::vector<int> cands; int seq; };
  std::vector<Row3> rows3;
  for (int ci : idx3) {
    int base = -1;
    for (int u = 0; u < U; u++)
      if (r2_tok[u] == cands[ci][0]) { base = u; break; }
    int v = 0;
    while (v < (int)rows3.size() &&
           !(rows3[v].base == base && rows3[v].tok1 == cands[ci][1])) v++;
    if (v == (int)rows3.size()) rows3.push_back({base, cands[ci][1], {}, 0});
    rows3[v].cands.push_back(ci);
  }
  const int V = (int)rows3.size();

  bool step2_ok = false;
  bool step3_ok = false;
  // CE step1 合批（2026-12-05）：handed 命中的首 token 行零 decode 直接取
  // CE2（KV 已在 handed seq 上，step3 续 decode 照常）；缺失行回退独立
  // 补 decode。r2_seq[u] = 首 token 的 worker seq（step3 复用基准）。
  std::unordered_map<llama_token, int> hand_idx;
  bool hand_ok = handed && handed->valid && handed->ctx_len == ctx_len &&
                 handed->ctx_ids == ctx_ids;
  if (hand_ok) {
    for (int i = 0; i < (int)handed->toks.size(); i++)
      hand_idx[handed->toks[(size_t)i]] = i;
  }
  std::vector<int> r2_seq(U, 0);
  int fresh = 0;  // 已分配到的最大 worker seq（handed 占 1..n_seq）

  // CE2+CE3 单批合并（2026-12-11 阶段 0）：普通路径 step2/step3 是两次
  // decode，各付一次权重流地板（~4.5ms/次）。把每个 (c0,c1) 对拆成同一
  // seq 的两个连续位置（ctx_len / ctx_len+1）一次 decode，同时拿到
  // CE2/CE3；代价是多 (V-covered) 行（split=U+V 行，merge=2V+orphan 行）。
  // 仅当多出的行数 ≤ slack 时启用（首 token 高度分叉时拆开更便宜）。
  // handed 合批路径（CE_MERGE 默认关）KV 已带 c0，不能走 2-position。
  // A/B: 未设 = 仅 extra==0（纯省一次地板）；=N 放宽；=-1 关闭。
  static const int kMerge23Slack = []() {
    const char *e = getenv("RIME_LLM_MERGE23");
    return e ? atoi(e) : 0;
  }();
  std::vector<int> first_pair((size_t)U, -1);
  int covered = 0;
  bool pair_bad = false;
  for (int v = 0; v < V; v++) {
    const int b = rows3[(size_t)v].base;
    if (b < 0 || b >= U) {
      pair_bad = true;
      break;
    }
    if (first_pair[(size_t)b] < 0) {
      first_pair[(size_t)b] = v;
      covered++;
    }
  }
  const int orphan = U - covered;
  const int merge_extra = (2 * V + orphan) - (U + V);
  const bool merge23 = !hand_ok && !pair_bad && V > 0 &&
                       merge_extra <= kMerge23Slack;
  if (merge23) {
    auto ts23_0 = std::chrono::high_resolution_clock::now();
    std::vector<int> o_seq((size_t)U, 0);
    auto *mem23 = llama_get_memory(g_ctx);
    for (int v = 0; v < V; v++) {
      rows3[(size_t)v].seq = ++fresh;
      llama_memory_seq_cp(mem23, 0, rows3[(size_t)v].seq, 0, -1);
    }
    for (int u = 0; u < U; u++) {
      if (first_pair[(size_t)u] >= 0) continue;
      o_seq[(size_t)u] = ++fresh;
      llama_memory_seq_cp(mem23, 0, o_seq[(size_t)u], 0, -1);
    }
    seq_top = fresh;
    const int total = 2 * V + orphan;
    llama_batch b23 = llama_batch_init(total, 0, 1);
    std::vector<int> rowA((size_t)V, -1), rowB((size_t)V, -1),
        rowO((size_t)U, -1);
    int rr = 0;
    for (int v = 0; v < V; v++) {
      const llama_seq_id sq = (llama_seq_id)rows3[(size_t)v].seq;
      rowA[(size_t)v] = rr;
      b23.token[rr] = r2_tok[(size_t)rows3[(size_t)v].base];
      b23.pos[rr] = (llama_pos)ctx_len;
      b23.n_seq_id[rr] = 1;
      b23.seq_id[rr][0] = sq;
      b23.logits[rr] = 1;
      rr++;
      rowB[(size_t)v] = rr;
      b23.token[rr] = rows3[(size_t)v].tok1;
      b23.pos[rr] = (llama_pos)(ctx_len + 1);
      b23.n_seq_id[rr] = 1;
      b23.seq_id[rr][0] = sq;
      b23.logits[rr] = 1;
      rr++;
    }
    for (int u = 0; u < U; u++) {
      if (first_pair[(size_t)u] >= 0) continue;
      rowO[(size_t)u] = rr;
      b23.token[rr] = r2_tok[(size_t)u];
      b23.pos[rr] = (llama_pos)ctx_len;
      b23.n_seq_id[rr] = 1;
      b23.seq_id[rr][0] = (llama_seq_id)o_seq[(size_t)u];
      b23.logits[rr] = 1;
      rr++;
    }
    b23.n_tokens = rr;
    llama_set_logits_ids(g_ctx, nullptr, 0);
    llama_set_ce_lse(g_ctx, true);  // CE2/CE3 需要图内 (max,lse)
    const bool ok23 = llama_decode(g_ctx, b23) == 0;
    if (ok23) {
      // CE2：每个首 token 取一条 c0 行（有 pair 用首 pair 的 rowA，否则
      // orphan 行）。同一 c0 的各 pair rowA 数值相同，取首条即可。
      for (int u = 0; u < U; u++) {
        const int row = first_pair[(size_t)u] >= 0
                            ? rowA[(size_t)first_pair[(size_t)u]]
                            : rowO[(size_t)u];
        const double *cl = llama_get_ce_lse(g_ctx, row);
        float *l = llama_get_logits_ith(g_ctx, row);
        if (!cl || !l) {
          for (int ci : r2_cands[(size_t)u]) {
            ce_sum[ci] = -1e10;
            if (ce3_out)
              (*ce3_out)[ci] = {NAN, NAN, NAN, NAN, NAN};
          }
          continue;
        }
        const float rm = (float)cl[0];
        const double rlse = cl[1];
        for (int ci : r2_cands[(size_t)u]) {
          const double c2 = -((double)(l[cands[ci][1]] - rm) - rlse);
          ce_sum[ci] += kCeW[1] * c2;
          if (ce3_out)
            (*ce3_out)[ci][1] = c2;
        }
      }
      // CE3：每个 pair 的 c1 行
      for (int v = 0; v < V; v++) {
        const int row = rowB[(size_t)v];
        const double *cl = llama_get_ce_lse(g_ctx, row);
        float *l = llama_get_logits_ith(g_ctx, row);
        if (!cl || !l) {
          for (int ci : rows3[(size_t)v].cands) {
            ce_sum[ci] = -1e10;
            if (ce3_out)
              (*ce3_out)[ci] = {NAN, NAN, NAN, NAN, NAN};
          }
          continue;
        }
        const float rm = (float)cl[0];
        const double rlse = cl[1];
        for (int ci : rows3[(size_t)v].cands) {
          const double c3 = -((double)(l[cands[ci][2]] - rm) - rlse);
          ce_sum[ci] += kCeW[2] * c3;
          if (ce3_out)
            (*ce3_out)[ci][2] = c3;
        }
      }
      step2_ok = step3_ok = true;
    } else {
      for (int ci : idx2) ce_sum[ci] = -1e10;
      if (ce3_out)
        for (int ci : idx2) (*ce3_out)[ci] = {NAN, NAN, NAN, NAN, NAN};
      log_error("step23 decode failed");
      g_prep_ready = false;
    }
    llama_batch_free(b23);
    auto ts23_1 = std::chrono::high_resolution_clock::now();
    ms2b = std::chrono::duration<double, std::milli>(ts23_1 - ts23_0).count();
    log_msg("merge23: U=%d V=%d orphan=%d rows=%d seqs=%d ok=%d", U, V,
            orphan, total, fresh, (int)step2_ok);
  }

  if (!merge23 && U > 0) {
    auto ts2_0 = std::chrono::high_resolution_clock::now();
    if (hand_ok) fresh = handed->n_seq;
    // 分配 seq：命中 handed 直接用其 seq；缺失行分配新 seq 待补 decode
    std::vector<int> miss;
    for (int u = 0; u < U; u++) {
      auto it = hand_ok ? hand_idx.find(r2_tok[(size_t)u]) : hand_idx.end();
      if (it != hand_idx.end()) {
        r2_seq[u] = it->second + 1;   // handed 下标 i 的 seq = i+1
      } else {
        r2_seq[u] = ++fresh;
        miss.push_back(u);
      }
    }
    seq_top = fresh;
    auto ts2_kv = std::chrono::high_resolution_clock::now();

    step2_ok = true;
    if (!miss.empty()) {
      // KV copy ctx (seq 0) -> 补 decode 行各一条 worker seq
      for (int u : miss)
        llama_memory_seq_cp(llama_get_memory(g_ctx), 0, r2_seq[u], 0, -1);

      llama_batch b2 = llama_batch_init((int)miss.size(), 0, (int)miss.size());
      int rr = 0;
      for (int u : miss) {
        b2.token[rr] = r2_tok[u];
        b2.pos[rr] = ctx_len;
        b2.n_seq_id[rr] = 1;
        b2.seq_id[rr][0] = r2_seq[u];
        b2.logits[rr] = 1;
        rr++;
      }
      b2.n_tokens = rr;
      llama_set_logits_ids(g_ctx, nullptr, 0);
      llama_set_ce_lse(g_ctx, true);
      step2_ok = llama_decode(g_ctx, b2) == 0;
      if (step2_ok) {
        // CE 标量抽取（2026-11-28 P0-2 第 2 段，与插件版同构）：归一化
        // (max,lse) 在图内算好（镜像 ggml CE_LSE op），宿主只做 O(1) 查表。
        // 数值逐位同宿主扫描（同循环序 + 同 CRT expf/log）。
        for (int k = 0; k < rr; k++) {
          int u = miss[(size_t)k];
          const double *cl = llama_get_ce_lse(g_ctx, k);
          float *l = llama_get_logits_ith(g_ctx, k);
          if (!cl || !l) {
            for (int ci : r2_cands[u]) ce_sum[ci] = -1e10;
            if (ce3_out)
              for (int ci : r2_cands[u]) (*ce3_out)[ci] = {NAN, NAN, NAN, NAN, NAN};
            continue;
          }
          const float rm = (float)cl[0];    // float max 的 double 精确投影
          const double rlse = cl[1];
          for (int ci : r2_cands[u]) {
            double c2 = -((double)(l[cands[ci][1]] - rm) - rlse);
            ce_sum[ci] += kCeW[1] * c2;
            if (ce3_out)
              (*ce3_out)[ci][1] = c2;
          }
        }
      } else {
        for (int ci : idx2)
          ce_sum[ci] = -1e10;
        if (ce3_out)
          for (int ci : idx2) (*ce3_out)[ci] = {NAN, NAN, NAN, NAN, NAN};
        // B7（2026-11-21）：改 log_error（force 写 X 行）——原 log_msg 被
        // debug_fusion 门控，debug 关时推理失败零痕迹，用户无从排查
        log_error("step2 decode failed");
        // 失败自愈：prep 命中路径无 memory_clear，decode 失败多为 KV 耗尽
        // （见下方 worker 清理说明）——置无效强制下次 score 走全流程重建
        g_prep_ready = false;
      }
      llama_batch_free(b2);
    }
    if (step2_ok) {
      // handed 命中行的 CE2（beam 合批 decode 时抓取；miss 行已在上方抽过
      // ——r2_cands 分区不相交，各候选恰一次）。数值 = 图内 CE_LSE 同式，
      // 仅 ubatch 形状差的低位浮点漂移（KV 内容相同），融合序不受影响。
      for (int u = 0; u < U; u++) {
        auto it = hand_ok ? hand_idx.find(r2_tok[(size_t)u])
                          : hand_idx.end();
        if (it == hand_idx.end())
          continue;
        const int hi = it->second;
        const float rm = handed->rmax[(size_t)hi];
        const double rlse = handed->rlse[(size_t)hi];
        const std::vector<float> &hl = handed->logits[(size_t)hi];
        for (int ci : r2_cands[u]) {
          double c2 = -((double)(hl[cands[ci][1]] - rm) - rlse);
          ce_sum[ci] += kCeW[1] * c2;
          if (ce3_out)
            (*ce3_out)[ci][1] = c2;
        }
      }
      if (hand_ok)
        log_msg("merge: hand rows=%d hit=%d miss=%d", U,
                U - (int)miss.size(), (int)miss.size());
    }
    auto ts2_1 = std::chrono::high_resolution_clock::now();
    ms2a = std::chrono::duration<double, std::milli>(ts2_kv - ts2_0).count();
    ms2b = std::chrono::duration<double, std::milli>(ts2_1 - ts2_kv).count();
  }

  // Step 3: 前缀 (c0,c1) 去重 decode
  if (!merge23 && V > 0 && step2_ok) {
    // 中断检查（Step3 前）：step2 worker seq 已分配，先释放再退出
    if (cancelled()) {
      auto *mem0 = llama_get_memory(g_ctx);
      for (int s = 1; s <= seq_top; s++)
        llama_memory_seq_rm(mem0, s, 0, -1);
      return false;
    }
    auto ts3_0 = std::chrono::high_resolution_clock::now();
    // seq 分配：每个首 token 的第一个对复用 step2 seq（合批版 = r2_seq，
    // handed 行的 KV 同样带 [ctx,c0]）；后续对
    // seq_cp(step2 seq → 新 seq)——拷贝发生在 step3 decode 的 update
    // 阶段，取的是 step2 后（ctx+c0）的状态，c1 尚未 decode
    {
      std::vector<int> base_cnt(U, 0);
      int fresh3 = seq_top;
      for (auto &r : rows3) {
        if (r.base < 0) continue;  // 理论不可达（idx3 ⊆ idx2），防御
        if (++base_cnt[r.base] == 1) {
          r.seq = r2_seq[r.base];  // 复用 step2 seq（handed 或补 decode）
        } else {
          r.seq = ++fresh3;
          llama_memory_seq_cp(llama_get_memory(g_ctx),
                              r2_seq[r.base], r.seq, 0, -1);
        }
      }
      seq_top = fresh3;
    }
    llama_batch b3 = llama_batch_init(V, 0, V);
    for (int v = 0; v < V; v++) {
      b3.token[v] = rows3[v].tok1;
      b3.pos[v] = ctx_len + 1;
      b3.n_seq_id[v] = 1;
      b3.seq_id[v][0] = rows3[v].seq;
      b3.logits[v] = 1;
    }
    b3.n_tokens = V;
    llama_set_logits_ids(g_ctx, nullptr, 0);
    llama_set_ce_lse(g_ctx, true);
    step3_ok = llama_decode(g_ctx, b3) == 0;
    if (step3_ok) {
      for (int v = 0; v < V; v++) {
        const double *cl = llama_get_ce_lse(g_ctx, v);
        float *l = llama_get_logits_ith(g_ctx, v);
        if (!cl || !l) {
          for (int ci : rows3[v].cands) ce_sum[ci] = -1e10;
          if (ce3_out)
            for (int ci : rows3[v].cands) (*ce3_out)[ci] = {NAN, NAN, NAN, NAN, NAN};
          continue;
        }
        const float rm = (float)cl[0];
        const double rlse = cl[1];
        for (int ci : rows3[v].cands) {
          double c3 = -((double)(l[cands[ci][2]] - rm) - rlse);
          ce_sum[ci] += kCeW[2] * c3;
          if (ce3_out)
            (*ce3_out)[ci][2] = c3;
        }
      }
    } else {
      for (auto &r : rows3)
        for (int ci : r.cands) ce_sum[ci] = -1e10;
      if (ce3_out)
        for (auto &r : rows3)
          for (int ci : r.cands) (*ce3_out)[ci] = {NAN, NAN, NAN, NAN, NAN};
      // B7（2026-11-21）：同 step2——失败日志改 force（X|scope=error）
      log_error("step3 decode failed");
      g_prep_ready = false;  // 同 Step2：失败自愈
    }
    llama_batch_free(b3);
    auto ts3_1 = std::chrono::high_resolution_clock::now();
    ms3 = std::chrono::duration<double, std::milli>(ts3_1 - ts3_0).count();
  } else if (V > 0) {
    // step2 失败：idx3 候选直接置哨兵（旧实现跟随一次必败 decode，结果相同）
    for (auto &r : rows3)
      for (int ci : r.cands) ce_sum[ci] = -1e10;
  }

  // ── Step 4（CE1-4 口径，2026-12-03 落地；2026-12-07 用户令去 CE4 后
  // 恒跳过（ce_steps<4），代码保留作协议/历史兼容）：前缀 (c0,c1,c2) 去重，
  // 与 step3 同构。
  // 相对旧 3-token 只多一层 decode；行数 ≤ 候选数，seq 复用 step3 行。
  // 整句模式延迟压力大时 ce_steps=3（跳过本步，字词/整句用不同公式）。
  {
    std::vector<int> idx4;
    if (ce_steps >= 4)
      for (int i = 0; i < n_cands; i++)
        if (beam_hit[(size_t)i] < 0 && (int)cands[i].size() >= 4)
          idx4.push_back(i);
    if (!idx4.empty() && step3_ok) {
      if (cancelled()) {
        auto *mem0 = llama_get_memory(g_ctx);
        for (int s = 1; s <= seq_top; s++)
          llama_memory_seq_rm(mem0, s, 0, -1);
        return false;
      }
      auto ts4_0 = std::chrono::high_resolution_clock::now();
      struct Row4 {
        int base;
        llama_token tok2;
        std::vector<int> cands;
        int seq;
      };
      std::vector<Row4> rows4;
      for (int ci : idx4) {
        int base = -1;
        for (int v = 0; v < V; v++) {
          const Row3 &r3 = rows3[v];
          if (r3.base >= 0 && r2_tok[(size_t)r3.base] == cands[ci][0] &&
              r3.tok1 == cands[ci][1]) {
            base = v;
            break;
          }
        }
        int w = 0;
        while (w < (int)rows4.size() &&
               !(rows4[w].base == base && rows4[w].tok2 == cands[ci][2]))
          w++;
        if (w == (int)rows4.size())
          rows4.push_back({base, cands[ci][2], {}, 0});
        rows4[w].cands.push_back(ci);
      }
      // 理论不可达（idx4 ⊆ idx3 ⊆ idx2）的防御：base<0 直接哨兵
      for (size_t w = 0; w < rows4.size();) {
        if (rows4[w].base < 0) {
          for (int ci : rows4[w].cands) ce_sum[ci] = -1e10;
          rows4.erase(rows4.begin() + (long)w);
        } else {
          ++w;
        }
      }
      const int R4 = (int)rows4.size();
      if (R4 > 0) {
        std::vector<int> base_cnt(V, 0);
        int fresh = seq_top;
        for (auto &r : rows4) {
          if (++base_cnt[r.base] == 1) {
            r.seq = rows3[r.base].seq;  // 复用 step3 seq（ctx+c0+c1）
          } else {
            r.seq = ++fresh;
            llama_memory_seq_cp(llama_get_memory(g_ctx), rows3[r.base].seq,
                                r.seq, 0, -1);
          }
        }
        seq_top = fresh;
        llama_batch b4 = llama_batch_init(R4, 0, R4);
        for (int w = 0; w < R4; w++) {
          b4.token[w] = rows4[w].tok2;
          b4.pos[w] = ctx_len + 2;
          b4.n_seq_id[w] = 1;
          b4.seq_id[w][0] = rows4[w].seq;
          b4.logits[w] = 1;
        }
        b4.n_tokens = R4;
        llama_set_logits_ids(g_ctx, nullptr, 0);
        llama_set_ce_lse(g_ctx, true);
        if (llama_decode(g_ctx, b4) == 0) {
          for (int w = 0; w < R4; w++) {
            const double *cl = llama_get_ce_lse(g_ctx, w);
            float *l = llama_get_logits_ith(g_ctx, w);
            if (!cl || !l) {
              for (int ci : rows4[w].cands) ce_sum[ci] = -1e10;
              continue;
            }
            const float rm = (float)cl[0];
            const double rlse = cl[1];
            for (int ci : rows4[w].cands) {
              double c4 = -((double)(l[cands[ci][3]] - rm) - rlse);
              ce_sum[ci] += kCeW[3] * c4;
              if (ce3_out) (*ce3_out)[ci][3] = c4;  // 调试展开（协议 v9 ce4）
            }
          }
        } else {
          for (auto &r : rows4)
            for (int ci : r.cands) ce_sum[ci] = -1e10;
          log_error("step4 decode failed");
          g_prep_ready = false;
        }
        llama_batch_free(b4);
      }
      auto ts4_1 = std::chrono::high_resolution_clock::now();
      ms3 += std::chrono::duration<double, std::milli>(ts4_1 - ts4_0).count();
    } else if (!idx4.empty()) {
      // step3 失败：CE4 无法算，候选整体哨兵（与 step2/3 失败同口径）
      for (int ci : idx4) ce_sum[ci] = -1e10;
    }
  }

  // 尾长项（2026-12-03）：>ce_steps token 的尾部不再 decode，用 token 数线性
  // 补偿（字词 ce_steps=4 锚 4；整句 ce_steps=3 锚 3）。
  for (int i = 0; i < n_cands; i++) {
    if (ce_sum[i] <= -1e9) continue;
    const int nt = (int)cands[i].size();
    if (nt > ce_steps) {
      const double tw = kCeTailW * (double)(nt - ce_steps);
      ce_sum[i] += tw;
      if (ce3_out) (*ce3_out)[i][4] = tw;  // 调试展开（协议 v9 尾长项）
    }
  }

  // worker 序列 KV 清理（2026-09-04 修"推理自停"根因，与插件版同步）：
  // seq_cp 是共享标记非复制，Step2/3 的 decode cell 评分后仍归属 worker
  // seq；prep 命中路径无 memory_clear，同 ctx 连续评分（退格重打/改码
  // 不换 ctx/失败重试）每轮净耗 cell——n_ctx=128 约 14 轮耗尽 → decode
  // 静默失败 → 全哨兵分且 prep_ready 仍真 → 卡死失败循环，仅 commit
  // 触发 prepare 或重部署可解（非本机实测）。评分尾部立即释放 worker
  // 归属：共享 cell 只去掉一个归属方，seq0 与 prep 状态不受影响，prep
  // 命中照常，每次评分净耗归零。2026-11-07 起清理 1..seq_top
  // （= 不同前缀路径数，含 step3 分叉的新 seq）。
  if (seq_top > 0) {
    auto *mem = llama_get_memory(g_ctx);
    for (int s = 1; s <= seq_top; s++)
      llama_memory_seq_rm(mem, s, 0, -1);
  }

  // final scoring: weighted CE sum (first 3 tokens only, no extrapolation
  // - removed 2026-09-16, lambda=0 was optimal across the whole 0..1 sweep)
  auto ts_sc_0 = std::chrono::high_resolution_clock::now();
  for (int i = 0; i < n_cands; i++) {
    scores_out[i] = ce_sum[i] > -1e9 ? -ce_sum[i] : -1e10;
  }

  auto t2 = std::chrono::high_resolution_clock::now();
  double total_ms = std::chrono::duration<double, std::milli>(t2 - t0).count();
  double ms_score =
      std::chrono::duration<double, std::milli>(t2 - ts_sc_0).count();
  // one score line per inference (prep hit check)
  // timing: wait=S1(lock) S1=ctx decode(0 on prep hit) CE1=P(cand0|ctx)
  //         KV=KV copy S2=decode cand0 S3=decode cand1 score=weighted sum
  //         r2/r3 = 前缀去重后的 step2/step3 行数（2026-11-07）
  log_msg("score: wait=%.0fms S1=%.0fms CE1=%.0fms KV=%.0fms S2=%.0fms "
          "S3=%.0fms score=%.0fms total=%.0fms prep=%d ctx_tok=%d cand=%d "
          "r2=%d r3=%d",
          wait_ms, ms1, ms_ce1, ms2a, ms2b, ms3, ms_score, total_ms,
          use_prep ? 1 : 0, ctx_len, n_cands, U, V);
  return true;
}

// ============================================================
// 整句 CE 的常数前缀（2026-12-02，与插件版同构）：独立 seq 常驻，绝不
// 触碰 seq0 的词级前缀。
//
// 旧实现（2026-12-02 前）与词级共用 ensure_ctx_kv(seq0)：整句 CE 用 BOS
// 单 token 作 ctx 时与词级窗口不匹配 → memory_clear，seq0 的词级前缀每键
// 被清一次（增量复用失效），提交后预热的重置也会被下一窗整句 CE 抹掉。
// 现在 BOS 走 kSentBaseSeq（n_seq_max=20 的最后一格），候选仍用 1..n。
// ============================================================
static constexpr int kSentBaseSeq = 19;   // n_seq_max=20 的最后一格
static bool g_sent_base_ready = false;
static std::vector<llama_token> g_sent_base_ctx;
static std::vector<float> g_sent_base_logits;
static float g_sent_base_m = 0;
static double g_sent_base_lse = 0;

// 分区安全清（2026-12-04 Step A，定义见调用点 ensure_ctx_kv mode 0）：
// 只复位整句基座的就绪旗标，KV 由调用方的 seq_rm 清除、按需自重建。
static void invalidate_sent_base() {
  g_sent_base_ready = false;
  g_sent_base_ctx.clear();
}

static const float *ensure_sent_base(const std::vector<llama_token> &ctx_ids,
                                     int vs, float &m, double &lse) {
  if (g_sent_base_ready && ctx_ids == g_sent_base_ctx) {
    m = g_sent_base_m;
    lse = g_sent_base_lse;
    return g_sent_base_logits.data();
  }
  if (ctx_ids.empty())
    return nullptr;
  auto *mem = llama_get_memory(g_ctx);
  llama_memory_seq_rm(mem, kSentBaseSeq, 0, -1);
  const int n = (int)ctx_ids.size();
  llama_batch b = llama_batch_init(n, 0, 1);
  for (int j = 0; j < n; j++) {
    b.token[j] = ctx_ids[j];
    b.pos[j] = j;
    b.n_seq_id[j] = 1;
    b.seq_id[j][0] = kSentBaseSeq;
    b.logits[j] = (j + 1 == n) ? 1 : 0;
  }
  b.n_tokens = n;
  llama_set_logits_ids(g_ctx, nullptr, 0);
  llama_set_ce_lse(g_ctx, false);  // 宿主 normalizer 扫描
  bool ok = llama_decode(g_ctx, b) == 0;
  llama_batch_free(b);
  if (!ok) {
    g_sent_base_ready = false;
    return nullptr;
  }
  const float *cl = llama_get_logits_ith(g_ctx, n - 1);
  if (!cl)
    return nullptr;
  g_sent_base_logits.assign(cl, cl + vs);
  logits_normalizer(g_sent_base_logits.data(), vs, g_sent_base_m,
                    g_sent_base_lse);
  g_sent_base_ctx = ctx_ids;
  g_sent_base_ready = true;
  m = g_sent_base_m;
  lse = g_sent_base_lse;
  return g_sent_base_logits.data();
}

static void reset_sent_base_state() {
  g_sent_base_ready = false;
  g_sent_base_ctx.clear();
  g_sent_base_logits.clear();
}

// ============================================================
// 整句 CE 打分（2026-11-23 第②段；2026-11-30 起供模式 3 句子重排）
//
// 2026-11-24 定案改为 phrase-only：组句只提供文本 + "自信前缀"概率，句子
// 本身不参与 CE（前缀确认的窗口证据由 3-token 融合序给出）。
//
// 「LLM 从 5 个组句候选中选 1 个」的真正依据：3-token 路径只看句首三个
// token，对整句重排几乎无效（研究 §11.7：A 区 +6pp、B 区 +1pp，词表内
// 甚至 −1.7pp）；整句 CE 重排 top-1 万象 64%/57%。
//
// 2026-12-02 改为独立常数前缀 seq（见 ensure_sent_base）：BOS 常驻，
// 不触碰 seq0；候选用 seq 1..n，跑完释放。
//
// sum_out = 完整候选的条件 CE 和（正数，越小越可能）；ce3_out = 前三个
// token 的**原始 CE**（未加权，供子词块零 decode 复用——PM 的前 k 个 token
// 与某个 FM 候选逐位相同时，条件概率与 FM 同位置分量完全相同）。
// 返回 false = 前置条件不成立（候选数/长度/KV 预算）或 ctx decode 失败。
// ============================================================
static bool score_full_batch(const std::vector<llama_token> &ctx_ids,
                             const std::vector<std::vector<llama_token>> &cands,
                             std::vector<double> &sum_out,
                             std::vector<int> &ntok_out,
                             std::vector<std::array<double, 5>> *ce3_out,
                             int max_tokens = 48,
                             std::vector<std::vector<double>> *tok_out = nullptr) {
  int n = (int)cands.size();
  sum_out.assign(n, 0.0);
  ntok_out.assign(n, 0);
  if (ce3_out)
    ce3_out->assign(n, {NAN, NAN, NAN, NAN, NAN});
  if (tok_out)
    tok_out->assign(n, {});
  if (n == 0 || n > g_n_seq_max - 1 || ctx_ids.empty())
    return false;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_loaded.load() || !g_ctx)
    return false;
  const int ctx_len = (int)ctx_ids.size();
  const int vs = llama_vocab_n_tokens(g_vocab);
  int max_len = 0;
  for (const auto &c : cands)
    max_len = (std::max)(max_len, (int)c.size());
  // 每 seq 预算：总 KV 扣掉 ctx 后 n 条 worker 均分（每条需 ctx_len+候选长度）
  int budget = (g_n_ctx - ctx_len) / n - ctx_len - 1;
  max_len = (std::min)(max_len, (std::min)(max_tokens, budget));
  if (max_len <= 0)
    return false;

  // ---- 常数前缀 KV：独立 seq 常驻（绝不清 seq0 的词级前缀）----
  float m0 = 0;
  double lse0 = 0;
  const float *cl = ensure_sent_base(ctx_ids, vs, m0, lse0);
  if (!cl)
    return false;  // 前缀 decode 失败：本轮回 nil，下次全流程兜底

  // 首 token CE（共享常数前缀末位 logits，须在候选 decode 之前算完）
  for (int i = 0; i < n; i++) {
    if (cands[i].empty())
      continue;
    double c = ce_target(cl, cands[i][0], m0, lse0);
    sum_out[i] = c;
    ntok_out[i] = 1;
    if (ce3_out)
      (*ce3_out)[i][0] = c;
    if (tok_out)
      (*tok_out)[i].push_back(c);
  }
  // 常数前缀 KV → 每个候选 seq（先清目的 seq，上一轮残留会叠加脏 KV）
  auto *mem0 = llama_get_memory(g_ctx);
  for (int i = 0; i < n; i++) {
    llama_memory_seq_rm(mem0, i + 1, 0, -1);
    llama_memory_seq_cp(mem0, kSentBaseSeq, i + 1, 0, -1);
  }

  // ---- 一次性 decode 全部候选 token（每候选一条 seq，ctx KV 已 copy）----
  // 逐步 decode（每 token 一次 forward）在 0.6B 上每步约 20ms、15 步 ≈ 300ms；
  // 这里把所有候选 token 放进**同一个 batch**、一次 forward 取全位置 logits，
  // CE 只做查表/归一化——同一数学，forward 次数从 ΣN 降到 1。
  std::vector<int> base(n, -1);
  std::vector<int> lens(n, 0);
  int total = 0;
  for (int i = 0; i < n; i++) {
    lens[i] = (std::min)((int)cands[i].size(), max_len);
    total += lens[i];
  }
  if (total <= 0) {
    for (int i = 0; i < n; i++)
      llama_memory_seq_rm(mem0, i + 1, 0, -1);
    return true;
  }
  llama_batch b = llama_batch_init(total, 0, n);
  int row = 0;
  for (int i = 0; i < n; i++) {
    base[i] = row;
    int len = lens[i];
    for (int j = 0; j < len; j++, row++) {
      b.token[row] = cands[i][j];
      b.pos[row] = ctx_len + j;
      b.n_seq_id[row] = 1;
      b.seq_id[row][0] = i + 1;
      // 该 token 的 logits 预测下一个 token；最后一个不用
      b.logits[row] = (j + 1 < len) ? 1 : 0;
    }
  }
  b.n_tokens = row;
  llama_set_logits_ids(g_ctx, nullptr, 0);
  llama_set_ce_lse(g_ctx, false);  // 宿主 normalizer 扫描
  bool ok = llama_decode(g_ctx, b) == 0;
  if (ok) {
    for (int i = 0; i < n; i++) {
      int len = lens[i];
      for (int j = 1; j < len; j++) {
        float *l = llama_get_logits_ith(g_ctx, base[i] + j - 1);
        if (!l) {
          sum_out[i] = 1e10;
          break;
        }
        float m;
        double lse;
        logits_normalizer(l, vs, m, lse);
        double c = ce_target(l, cands[i][j], m, lse);
        sum_out[i] += c;
        ntok_out[i] = j + 1;
        if (ce3_out && j < 3)
          (*ce3_out)[i][j] = c;
        if (tok_out)
          (*tok_out)[i].push_back(c);
      }
    }
  } else {
    // 失败自愈：prep 命中路径不清 KV，decode 失败可能是 KV 耗尽——
    // 置无效强制下一次走全流程重建（同 score_batch Step2/3）
    log_error("full-sentence decode failed (%d cands, %d tokens)", n, total);
    g_prep_ready = false;
    g_sent_base_ready = false;
    for (int i = 0; i < n; i++)
      sum_out[i] = 1e10;
  }
  llama_batch_free(b);
  // worker seq 清理（seq0 与 prep 保留，3-token 路径仍可命中）
  for (int i = 0; i < n; i++)
    llama_memory_seq_rm(mem0, i + 1, 0, -1);
  return true;
}

// ============================================================
// prepare: pre-decode Step 1 (ctx decode -> save logits) so the
// next score_batch can skip Step 1 when the ctx matches.
// Runs in the g_mutex (same as score_batch); called from a detached
// thread after commit. seq is a request sequence: a newer prepare
// supersedes an older one, which skips itself when it acquires the lock.
// ============================================================
static void prepare(const std::vector<llama_token> &ctx_ids, int seq) {
  // 推理进行中 (score_batch 持锁) 则放弃本轮: prep 只是预解码优化,
  // 下次 score 的全流程 (self-refresh) 兜底, 不排队等待 —— 避免
  // prepare 风暴占用 g_mutex 阻塞 IPC 消息线程 (QQ 音乐等应用打不开)
  std::unique_lock<std::mutex> lock(g_mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    // 2026-11-18: do not drop silently - remember it and retry after the
    // in-flight score releases the lock (see retry_pending_prepare()).
    request_prepare_retry(ctx_ids, seq);
    log_msg("prepare: DEFER score in progress (seq=%d ctx_tok=%d)", seq,
            (int)ctx_ids.size());
    return;
  }

  int ctx_len = (int)ctx_ids.size();
  if (ctx_len == 0)
    return;

  // dedup: same ctx already pre-decoded (by a previous prepare or by a
  // score full pass self-refresh) -> nothing to do
  if (g_prep_ready && ctx_ids == g_prep_ctx)
    return;

  // stale request: a newer prepare arrived while this one waited for the lock
  if (seq != g_prep_seq.load()) {
    log_msg("prepare: SKIP stale seq=%d current=%d ctx_tok=%d", seq,
            g_prep_seq.load(), ctx_len);
    return;
  }
  auto t0 = std::chrono::high_resolution_clock::now();
  int vs = llama_vocab_n_tokens(g_vocab);

  // 2026-12-02：与 score 共用 ensure_ctx_kv 的四条路径（命中/延伸/收缩/
  // 全量）——提交后只 decode 新词、退格只 decode 尾部；不再无条件
  // memory_clear + 全量重解（旧实现让增量复用完全失效）。
  float m = 0;
  double lse = 0;
  if (!ensure_ctx_kv(ctx_ids, vs, m, lse)) {
    log_error("prepare: ctx decode failed");
    return;  // score falls back to the full pass
  }
  auto t1 = std::chrono::high_resolution_clock::now();
  double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  log_msg("prepare: seq=%d ctx_tok=%d %.0fms", seq, ctx_len, ms);
}

// 2026-11-18: run a prepare() that was deferred because the inference lock
// was busy. Called right after score_batch() returns (lock released).
static void retry_pending_prepare() {
  std::vector<llama_token> ids;
  int seq = -1;
  if (!take_prepare_retry(ids, seq))
    return;
  if (!g_loaded.load() || ids.empty())
    return;
  if (seq != g_prep_seq.load())
    return;  // a newer request superseded it
  std::thread([ids, seq]() { prepare(ids, seq); }).detach();
  log_msg("prepare: retry deferred ctx_tok=%d seq=%d", (int)ids.size(), seq);
}

// ============================================================
// 异步评分器（2026-11-22 异步基建，两版同构）
// 同步路径零 LLM：Collect 每键 async_submit 投递，评分在持久工作线程执行；
// 字词模式 submit+wait（与既有同步评分等价的延迟面——当前词重排零回归），
// 整句模式 submit 不等待（0 LLM 打字流畅），结果经后续 Collect 的收割点
// 回填（同指纹重复 query 即缓存命中；整句挂账补写语料 W ok）。
// 任务槽覆盖式 + 代次中断（submit/cancel 递增 g_async_gen，score_batch
// 每 Step 边界检查）+ 40ms 去抖（非 immediate 任务，等编码稳定才开跑）。
// 指纹 = 归一化上文 \x1f 候选 \x1e 拼接原串（上文/候选变化自然失效，无需
// 失效链）。结果槽只存最近完成一份。
// ============================================================
static std::atomic<long> g_async_gen{1};
static std::mutex g_async_mu;
static std::condition_variable g_async_cv;
static std::thread g_async_thread;
static std::atomic<bool> g_async_started{false};

static constexpr int kAsyncDebounceMs = 40;

// 整句模式同步等待预算（2026-11-23 修）：原先整句模式"投递即走"，当前键
// 只能显示层 1 序，LLM 评分只在同指纹重查时才用上（真机 100ms/键实测
// 连续整句打字从未上屏）。改为每键最多等这么久——真机实测 6 个长词候选
// 的 3-token 打分约 65ms，150ms 留余量；超时仍回退挂账 pending（层 1 序）。
// 环境变量 RIME_LLM_SENTENCE_WAIT_MS 可覆盖（0 = 旧的"投递即走"语义，
// 测试/回退用）。
static int g_sentence_wait_ms = []() {
  const char *e = getenv("RIME_LLM_SENTENCE_WAIT_MS");
  if (!e)
    return 150;
  int v = atoi(e);
  return v < 0 ? 150 : v;
}();

// OOV 注入（2026-12-04，仅整句模式）：beam 词边界候选（Chime 词级 piece，
// 单 piece = 1 token）中挑引擎没有的 (text,span) 注入候选列表——词典缺词
// 的低频词也能上候选。打分守卫 = beam 侧 share（路径质量占比，剪枝截尾
// 略偏高）；单 token 候选天然免费（CE1 来自 ctx 行，零额外 decode）。
// **默认开（2026-12-10 用户令，推翻 2026-12-05 默认关）**：wx1000 失败集
// 步数模拟证明 OOV 净提升（总选择 203→198、5 句各少一步、无一句变多），
// 且生成侧已收窄到完整全拼词、不再恒尾——与同层词同台排序。
// A/B：RIME_LLM_OOV=0 关；RIME_LLM_OOV_MAX 注入上限；MIN_SHARE 门槛。
static bool g_oov_on = []() {
  const char *e = getenv("RIME_LLM_OOV");
  return !(e && e[0] == '0');
}();
static int g_oov_max = []() {
  const char *e = getenv("RIME_LLM_OOV_MAX");
  if (!e)
    return 3;
  int v = atoi(e);
  return v < 0 ? 3 : (v > 8 ? 8 : v);
}();
static double g_oov_min_share = []() {
  const char *e = getenv("RIME_LLM_OOV_MIN_SHARE");
  if (!e)
    return 0.02;
  double v = atof(e);
  return (v > 0.0 && v < 1.0) ? v : 0.02;
}();
// 覆盖长度上限（字母）：真词极少超 4 音节；更长的多 piece concat 是主导
// 句的短语片段（如 也就是所谓@0-14），与自信前缀语义重复 = 菜单噪声
//（2026-12-04 晚门 A 实证）。0 = 不限。
static int g_oov_max_cov = []() {
  const char *e = getenv("RIME_LLM_OOV_MAX_COV");
  if (!e)
    return 12;
  int v = atoi(e);
  return v < 0 ? 12 : v;
}();
// OOV 摆放臂（2026-12-11 用户令的消融）：
//   tree（默认）= 注入词进层内排序 / LTR 树，与同层候选同台竞争；
//   class_tail  = 注入词**不进排序**，落在「同类（同 span 层）末尾」——
//                 非 OOV 候选保持原有排序，OOV 插到 span >= 自身的最后一个
//                 非 OOV 之后（无同层则落菜单尾）。
// 「同类」按 span（覆盖输入字符数）分层，与显示序的层定义一致。
// A/B：RIME_LLM_OOV_ORDER=class_tail｜tree。
static const std::string g_oov_order = []() {
  const char *e = getenv("RIME_LLM_OOV_ORDER");
  return std::string(e && *e ? e : "tree");
}();

static bool oov_cand_is(const an<Candidate> &c) {
  return c && c->type() == "llm_oov";
}

// OOV「同类末尾」摆放（RIME_LLM_OOV_ORDER=class_tail）：
// 非 OOV 候选保持 di 的既有排序；每个 OOV 插到「span >= 自身」的最后一个
// 非 OOV 之后（= 同 span 层末尾，层内不再是树/CE 名次），无同层则落尾。
// 多个 OOV 按注入序保持相对顺序。
static void oov_place_class_tail(std::vector<size_t> &di,
                                 const std::vector<an<Candidate>> &seq,
                                 const std::vector<long long> &span) {
  std::vector<size_t> non, oov;
  non.reserve(di.size());
  oov.reserve(di.size());
  for (size_t i : di) {
    if (oov_cand_is(seq[i]))
      oov.push_back(i);
    else
      non.push_back(i);
  }
  if (oov.empty()) return;
  for (size_t k : oov) {
    size_t at = non.size();
    for (size_t j = non.size(); j-- > 0;) {
      if (span[non[j]] >= span[k]) {
        at = j + 1;
        break;
      }
    }
    non.insert(non.begin() + (long)at, k);
  }
  di.swap(non);
}

// CE step1 合批交接（2026-12-05）：定义见 score_batch 上方（须先于其
// 引用）；AsyncTask 以 shared_ptr 携带。
struct HandedStep1;

struct AsyncTask {
  bool valid = false;
  long gen = 0;                // 提交时的代次（中断判定基准）
  bool immediate = false;      // wait 模式：跳过去抖立即开跑
  std::string fingerprint;
  std::string ctx_norm;        // normalize_ctx 后的上文（token 化源）
  // 2026-12-02 增量前缀：ctx 窗口在引擎线程（Collect）算好，worker 直接使用
  // ——worker 重算会看到已推进的前缀状态（把提交后的文本当退格），且与
  // prepare/plan 的 ids 不一致，prep 永远 miss。
  std::vector<llama_token> ctx_ids;
  bool ctx_anchored = false;   // 本窗垫了「。」锚（W flags=anchor）
  std::string ctx_used;        // 推理实际使用的上文尾（协议 v4 灰显）
  std::vector<std::string> cand_texts;
  // 子词（PM，部分覆盖候选）清单：保留字段（统一准入后恒空）
  std::vector<std::string> pm_texts;
  // 句子 CE（2026-11-30，分支 B）：满覆盖组句文本（≤5 条，ngram 序）——
  // 与词级评分同任务、共用 ctx prep；仅显示重排用。
  std::vector<std::string> sent_texts;
  int ce_steps = 3;   // 2026-12-07 用户令：字词/整句统一 CE1-3（CE4 已去）
  // 免费行扩容（2026-12-05）：beam 终态路径快照（提交时从 beam_res.paths
  // 拷贝，worker 侧无竞态）——score_batch 对「token 序列 = 某路径前缀」的
  // 候选取导出 CE、不进 decode 行计划。字词模式无 beam = 空。
  std::vector<rime_llm_beam::Result::PathRow> beam_paths;
  // CE step1 合批交接（2026-12-05）：引擎线程预计划 + beam 合批 decode 的
  // 抓取结果（shared_ptr 免深拷贝；写读两端都在 g_mutex 内，发布经
  // g_async_mu 快照，无竞态）。
  std::shared_ptr<HandedStep1> handed;
  std::chrono::steady_clock::time_point enq_at;
};
static AsyncTask g_async_task;

struct AsyncRes {
  bool valid = false;
  std::string fingerprint;
  // 提交序文本（2026-11-24）：指纹改成顺序无关后，候选序会随融合变化，
  // 应用快照必须**按文本**映射而不是按下标。
  std::vector<std::string> cand_texts;
  std::vector<std::string> pm_texts;
  std::vector<double> scores;   // 提交序（= 提交时 candidates_ 的序）
  std::vector<std::array<double, 5>> ce3;
  std::vector<std::string> segs;  // token 边界段显（协议 v7，对齐提交序）
  // 子词复用分：保留字段（统一准入后恒空）
  std::vector<double> pm_scores;
  // 句子 CE（2026-11-30）：与 sent_texts 对齐的整句 sum_ce / ntok
  std::vector<std::string> sent_texts;
  std::vector<double> sent_sums;
  std::vector<int> sent_ntok;
  // 句子 CE 明细（协议 v8 T 行，2026-11-30）：与 sent_texts 对齐的 token
  // 段显（'/' 分隔，同词列口径）与逐 token 原始 CE（求和式用）
  std::vector<std::string> sent_segs;
  std::vector<std::vector<double>> sent_tok_ce;
  std::string ctx_used;           // 推理用上文尾部（协议 v4，调试灰显）
  bool prep_hit = false;
  bool ctx_anchored = false;      // 本窗评分垫了「。」锚（W flags=anchor）
  double ev_ms = 0;
};
static AsyncRes g_async_result;

// 无按键刷新门控（2026-11-23 第②段）：整句 CE 落地时自增。整句 CE 已于
// 2026-11-24 退役（phrase-only），代次现在恒不前进——刷新链只由
// RimeLlmPendingConfirm()（有挂起确认）驱动。槽保留：rime_api.h 的
// RimeLlmAsyncRevision() 仍需一个稳定指针。
static std::atomic<int> g_async_revision{0};
std::atomic<int> *g_llm_async_revision_slot() {
  return &g_async_revision;
}

// 刷新重入深度（2026-11-23 晚修）：RimeRefreshComposition 执行期间 >0。
// 前缀软确认的 ctx->Select 只能在刷新路径里做——在 PushInput 的
// update_notifier 里改组合区会让 process_key 后续流程异常（真机表现为
// 该键无响应、TSF 侧卡死，需杀服务）。见 OnContextUpdate。
static std::atomic<int> g_refresh_depth{0};
std::atomic<int> *g_llm_refresh_depth_slot() {
  return &g_refresh_depth;
}

// 待执行的前缀确认（2026-11-23 晚修）：weasel 侧 Refresh 据此在代次未变时
// 也允许一次重译（挂起确认必须有机会被刷新执行，否则要等到下一个 LLM
// 结果落地才生效）。经 g_llm_pending_confirm_query 暴露给 rime_api_impl.h。
bool g_llm_pending_confirm_query() {
  std::lock_guard<std::mutex> lk(g_pending_confirm_mu);
  return g_pending_confirm.valid;
}

// ===== 67890 长度键快照（2026-12-13，llm_pkeys 处理器经导出函数读取）=====
// 首选句文本 + 每字码偏移（ngram_syll_vertices 复用 Tab 顶点机制，逐字
// 边界）。代次防护：Apply 入口 ++gen 使快照失效，只有整句模式 Collect 的
// beam 落地才刷新——字词模式/模式外组合的代次不刷新 → 处理器自动失活，
// 数字键走原生选候选语义。
static std::mutex g_pkeys_mu;
static long long g_pkeys_gen = 0;        // 当前 Collect 代次
static long long g_pkeys_snap_gen = -1;  // 快照对应的代次（-1 = 无）
static std::string g_pkeys_input;        // 快照码（= 活动段切片）
static std::string g_pkeys_top;          // 首选句文本
static std::vector<int> g_pkeys_off;     // 每字码偏移（[0]=0，nchars+1 项）
// 开关：RIME_LLM_PKEYS=0 关（回退 A/B）；缺省开（真机手感确认入口）。
static const bool g_pkeys_on = [] {
  const char *e = getenv("RIME_LLM_PKEYS");
  return !(e && e[0] == '0');
}();
static const bool g_pkeys_dbg = [] {
  const char *e = getenv("RIME_LLM_PKEYS_DBG");
  return e && e[0] == '1';
}();

// 67890 快照查询（llm_pkeys 处理器调用，同 dll 内自由函数）。返回 false =
// 数字键不劫持（代次失效/无整句快照/开关关）。
bool llm_pkeys_query(std::string *top, std::vector<int> *off) {
  std::lock_guard<std::mutex> lk(g_pkeys_mu);
  if (!g_pkeys_on || g_pkeys_snap_gen != g_pkeys_gen) return false;
  if (g_pkeys_top.empty() || g_pkeys_off.size() < 2) return false;
  if (top) *top = g_pkeys_top;
  if (off) *off = g_pkeys_off;
  return true;
}

// 全量重算键（2026-12-13 用户令 ②，llm_pkeys 处理器在 `` ` `` 上调用；
// 2026-12-14 用户令束宽 8→10、默认关——RIME_LLM_REBEAM=1 显式开）：
// 置位后下一次 Collect 以 beam10 全量重算（ResetCache 弃增量缓存），候选
// 1/2 句整体替换。返回 false = 未置位（非整句模式/模型未就绪），处理器
// 放行该键原样上屏。
static bool g_rebeam_pending = false;
bool llm_rebeam_request() {
  if (!g_sentence_mode || !g_loaded.load() || g_load_failed.load())
    return false;
  g_rebeam_pending = true;
  return true;
}

// 无头探针上文注入（2026-12-01，仅 RimeSetPrecedingText 调用）：直接写
// LLM filter 的上文兜底缓冲，使 CE/前缀门在无 TSF 的探针里可复现。
// 生产链路不经过这里（TSF/COM 提供 ctx）。
void g_llm_set_preceding_text(const char *text) {
  if (!text) return;
  if (FILE *fp = dyn_dump_file())
    fprintf(fp, "ctxset: %s\n", dyn_sanitize(text).c_str());
  g_fallback_buffer = text;
}

// 指纹（2026-11-22）：归一化上文 \x1f 候选 \x1e 拼接；2026-11-23 追加子词
// 清单（\x1d 分隔，整句模式才有）——子词复用分与候选集属同一快照，指纹
// 必须绑定，否则同 FM 不同 PM 的 query 会错命中缓存（与插件版
// async_fingerprint 同构；字词模式 pm 为空 → 指纹格式保持不变）。
static std::string async_fingerprint(const std::string &ctx_norm,
                                     const std::vector<std::string> &cands,
                                     const std::vector<std::string> &pm,
                                     const std::vector<std::string> &sent = {}) {
  // 2026-11-24：候选/子词按**文本排序**后再拼指纹（顺序无关）——此前顺序
  // 参与指纹，刷新重排一次指纹即变 → 重新投递 → 新结果再换序 → 自持循环
  //（真机表现为服务满 CPU 空转、所有 TSF 应用在管线上等死）。
  std::string fp = ctx_norm;
  fp.push_back('\x1f');
  {
    std::vector<std::string> cs = cands;
    std::sort(cs.begin(), cs.end());
    for (size_t i = 0; i < cs.size(); i++) {
      if (i)
        fp.push_back('\x1e');
      fp += cs[i];
    }
  }
  if (!pm.empty()) {
    fp.push_back('\x1d');
    std::vector<std::string> ps = pm;
    std::sort(ps.begin(), ps.end());
    for (size_t i = 0; i < ps.size(); i++) {
      if (i)
        fp.push_back('\x1e');
      fp += ps[i];
    }
  }
  // 句子 CE 清单（2026-11-30；2026-12-01 固定 top-3）：组句满覆盖文本参与
  // sum_ce，与候选集同快照（排序后拼，指纹顺序无关）
  if (!sent.empty()) {
    fp.push_back('\x1a');
    std::vector<std::string> ss = sent;
    std::sort(ss.begin(), ss.end());
    for (size_t i = 0; i < ss.size(); i++) {
      if (i)
        fp.push_back('\x1e');
      fp += ss[i];
    }
  }
  // 评分口径标记（保留一个尾标记：历史快照/插件版同构；整句 CE 已于
  // 2026-11-24 退役，现在恒为 3-token 口径）
  fp.push_back('\x1b');
  return fp;
}

// 挂账：整句模式异步投递时登记（fp → W 行所需信息），评分结果收割时补写
// W ok（flags=async）+ P 行。任务被覆盖/取消则条目随容量清理丢弃（快速
// 连打的中间键不落语料 = "只有完成的评分才落 W"的异步语义）。
struct AsyncPending {
  std::string wid;
  std::string code;            // 活动段切片码
  std::string wctx;
  std::vector<std::string> engine_vec;
  std::vector<std::string> window_vec;   // 层1窗（提交序）
  std::vector<std::string> qcode_vec;    // span 切片查询码（对齐 window_vec，
                                         // 2026-11-27 两级回退；空 = 回落 code）
  std::vector<double> share_vec;         // 字-音节偏置（对齐 window_vec；挂账
                                         // 时已丢候选对象，必须提交时快照）
  long long tick = 0;
  std::string src;
  bool sent_on = false;        // 挂账来源（整句模式恒 true）
};
static std::map<std::string, AsyncPending> g_async_pending;

// 评分快照缓存（fp → AsyncRes）：同指纹重复 query（翻页/候选窗重建/收割
// 回填）命中即融合，0 LLM。融合分每次现算（eff/CE 偏置 微秒级），缓存只存
// 原始评分快照——语义与同步版逐位一致。
static std::map<std::string, AsyncRes> g_async_cache;

// 评分快照可用性（2026-12-05 半残窗守卫）：全哨兵（无任何 > -1e9 的分）
// = 模型加载交接期评分失败——融合会退化层1序（freq_only 形态），W 记 ok
// 会污染评测口径。视同无快照：整窗 skip 透传（score_failed）、不进缓存。
static bool async_res_usable(const AsyncRes &r) {
  for (double s : r.scores)
    if (s > -1e9) return true;
  return false;
}

// 挂账回填：补写 W ok + P 行。final = 窗内候选融合重排（文本域现算，与
// 同步版融合公式逐位一致；eff/uni/CE 偏置 为微秒级内存查询；账本 tick 与
// 提交时刻的漂移 ≤1 词提交，v1 接受——D/L/C 明细行省略，W final 序已够
// 评测）。
static void async_write_pending(const AsyncPending &pend,
                                const AsyncRes &snap) {
  // 半残窗守卫（2026-12-05）：全哨兵 = 加载交接期评分失败 → 整窗 skip
  // 透传，不写 ok（W 记 ok 的退化层1序窗会污染评测统计）。
  if (!async_res_usable(snap)) {
    write_w(pend.wid, pend.src, pend.code, pend.wctx, pend.engine_vec,
            pend.window_vec, {}, pend.tick, "skip", "score_failed", false,
            "");
    return;
  }
  std::map<std::string, double> cb_tbl;
  bool cb_on = ce_bias_table(&cb_tbl);
  double min_valid = 0.0;
  bool have_min = false;
  for (size_t i = 0; i < pend.window_vec.size(); i++) {
    double s = i < snap.scores.size() ? snap.scores[i] : -1e10;
    if (s > -1e9 && (!have_min || s < min_valid)) {
      min_valid = s;
      have_min = true;
    }
  }
  std::vector<size_t> ord(pend.window_vec.size());
  std::vector<double> fused(pend.window_vec.size(), -1e308);
  for (size_t i = 0; i < pend.window_vec.size(); i++) {
    ord[i] = i;
    double s = i < snap.scores.size() ? snap.scores[i] : -1e10;
    const std::string &t = pend.window_vec[i];
    // span 切片查询码（2026-11-27 两级回退）：挂账时快照的 qcode_vec；
    // 缺失（旧挂账）→ 回落整段 pend.code
    const std::string &qc = (i < pend.qcode_vec.size() && !pend.qcode_vec[i].empty())
                                ? pend.qcode_vec[i]
                                : pend.code;
    double s1 = g_freq_beta * std::log(1.0 + user_freq_eff(t, qc)) +
                user_unigram_term(t, qc);
    double pf = cb_on ? ce_bias_delta(cb_tbl, t, pend.code) : 0.0;
    double sd = i < pend.share_vec.size() ? pend.share_vec[i] : 0.0;
    if (s > -1e9)
      fused[i] = s + s1 + pf + sd;
    else  // 无 CE 分（哨兵/缺失）：层1 分 + 窗内最低 LLM 分（压制窗底）
          // ——不叠 CE 偏置（2026-11-24：只修 CE 系统性偏差）
      fused[i] = s1 + (have_min ? min_valid : 0.0);
  }
  std::stable_sort(ord.begin(), ord.end(), [&fused](size_t a, size_t b) {
    return fused[a] > fused[b];  // stable = 同分保提交序（层1 序）
  });
  std::vector<std::string> final_list;
  for (size_t k : ord) final_list.push_back(pend.window_vec[k]);
  write_w(pend.wid, pend.src, pend.code, pend.wctx, pend.engine_vec,
          pend.window_vec, final_list, pend.tick, "ok", "",
          snap.prep_hit, snap.ctx_anchored ? "async,anchor" : "async");
  debug_write_p(pend.wid, snap.ev_ms, snap.prep_hit);
  // D 行（2026-11-22 整句分段开发补）：挂账回填此前只有 W ok + P 行，
  // CE 数值无日志——评测与调试都要逐候选 CE。字段语义与主路径一致：
  // ce=加权分（scores）、ce1-3=原始分量、eff/u1 回填时刻现算、full=1
  //（挂账恒整句模式）、key=融合分、sdelta=CE 偏置、cerank=提交序
  //（层1）、finrank=回填后名次。
  for (size_t r = 0; r < ord.size(); r++) {
    size_t i = ord[r];
    double ce = i < snap.scores.size() ? snap.scores[i] : -1e10;
    auto c3 = (i < snap.ce3.size())
                  ? snap.ce3[i]
                  : std::array<double, 5>{NAN, NAN, NAN, NAN, NAN};
    const std::string &t = pend.window_vec[i];
    const std::string &qc2 =
        (i < pend.qcode_vec.size() && !pend.qcode_vec[i].empty())
            ? pend.qcode_vec[i]
            : pend.code;
    double eff = user_freq_eff(t, qc2);
    double u1 = user_unigram_term(t, qc2);
    double pf = (cb_on && ce > -1e9)
                    ? ce_bias_delta(cb_tbl, t, pend.code) : 0.0;
    if (ce > -1e9 && i < pend.share_vec.size())
      pf += pend.share_vec[i];   // 字-音节偏置并入 sdelta（显示端只认总和）
    debug_write_d(pend.wid, (int)r + 1, ce, c3[0], c3[1], c3[2], eff,
                  g_freq_beta * std::log(1.0 + eff), u1, 1, fused[i], pf,
                  (int)i + 1, (int)r + 1,
                  0.0);  // q=0：回填路径只有文本快照，无候选 type/span 可分类
  }
}

// 子词复用分（reuse_pm_scores）已于 2026-11-24 退役：统一准入后子词
// 直接进评分窗拿真分，不再需要 FM 前缀复用。

static void async_worker_loop() {
  for (;;) {
    AsyncTask task;
    {
      std::unique_lock<std::mutex> lk(g_async_mu);
      g_async_cv.wait(lk, [] { return g_async_task.valid; });
      task = g_async_task;
      g_async_task.valid = false;   // 领走
      // 去抖：非 immediate 任务等 40ms 无更新才开跑；期间新任务到达
      //（notify 唤醒）则换新任务重新等。immediate（字词 wait 路径）跳过。
      if (!task.immediate) {
        for (;;) {
          auto deadline =
              task.enq_at + std::chrono::milliseconds(kAsyncDebounceMs);
          bool updated = g_async_cv.wait_until(lk, deadline, [&] {
            return g_async_task.valid && g_async_task.enq_at > task.enq_at;
          });
          if (!updated)
            break;
          task = g_async_task;
          g_async_task.valid = false;
        }
      }
    }
    // 领取后已被覆盖/取消（gen 前进）：丢弃，回到等待
    if (task.gen != g_async_gen.load(std::memory_order_relaxed))
      continue;

    // 模型懒加载触发（与同步路径同语义：不等待加载——加载中任务发布
    // 失败结果，wait 路径上层 skip not_ready；就绪后后续任务正常评分）
    if (!g_loaded.load()) {
      if (!g_loading.load())
        load_model_async();
      {
        std::lock_guard<std::mutex> lk(g_async_mu);
        g_async_result = AsyncRes{};
        g_async_cv.notify_all();
      }
      continue;
    }

    AsyncRes res;
    res.fingerprint = task.fingerprint;
    auto t0 = std::chrono::high_resolution_clock::now();
    // 2026-12-02 增量前缀：ctx 窗口与「。」锚都在引擎线程（Collect）算好
    std::vector<llama_token> ctx_ids = task.ctx_ids;
    bool ctx_ok = (int)ctx_ids.size() >= g_min_tokens;
    res.ctx_used = task.ctx_used;
    res.ctx_anchored = task.ctx_anchored;  // W flags=anchor（语料口径标记）
    std::vector<std::vector<llama_token>> cand_ids;
    if (ctx_ok) {
      for (auto &s : task.cand_texts) {
        auto ids = tokenize(s.c_str());
        if (ids.empty())
          ids.push_back(0);
        res.segs.push_back(token_seg_display(ids));
        cand_ids.push_back(std::move(ids));
      }
    }
    if (!ctx_ok || cand_ids.size() < 2) {
      std::lock_guard<std::mutex> lk(g_async_mu);
      g_async_result = AsyncRes{};   // 失败发布（valid=false）
      g_async_cv.notify_all();
      continue;
    }
    bool done = false;
    try {
      done = score_batch(ctx_ids, cand_ids, res.scores, &res.ce3,
                         &res.prep_hit, &g_async_gen, task.gen,
                         task.ce_steps, &task.beam_paths, task.handed.get());
    } catch (...) {
      log_error("exception in async score_batch");
    }
    // 评分线程锁已释放：补跑被延迟的 prepare（同步路径收尾动作同款）
    retry_pending_prepare();
    auto t1 = std::chrono::high_resolution_clock::now();
    res.ev_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (done) {
      // 子词复用分通道已于 2026-11-24 退役（子词进窗拿真分，不再需要
      // FM 前缀复用）；task.pm_texts 现恒空。
      // 句子 CE（2026-11-30，分支 B）：与词级共用 ctx prep，一次批 forward；
      // 行数预算 90，超过降级 top-3（ngram 序）。
      if (!task.sent_texts.empty()) {
        auto ts0 = std::chrono::high_resolution_clock::now();
        std::vector<std::vector<llama_token>> sids;
        sids.reserve(task.sent_texts.size());
        int rows = 0;
        for (const auto &s : task.sent_texts) {
          auto ids = tokenize(s.c_str());
          if (ids.empty())
            ids.push_back(0);
          rows += (int)ids.size();
          sids.push_back(std::move(ids));
        }
        constexpr int kSentRowBudget = 90;
        if (rows > kSentRowBudget && sids.size() > 3) {
          sids.resize(3);
          rows = 0;
          for (auto &v : sids)
            rows += (int)v.size();
        }
        std::vector<double> sums;
        std::vector<int> nt;
        std::vector<std::vector<double>> stok;   // 逐 token 原始 CE（T 行）
        bool sok = false;
        // 2026-12-02 用户定案：整句 CE **不使用上文**（无条件打分）；
        // 词级候选窗仍用 ctx。BOS 单 token 作常数前缀，不走 ctx 锚。
        std::vector<llama_token> sent_ctx;
        {
          llama_token bos = llama_vocab_bos(g_vocab);
          sent_ctx.push_back(bos >= 0 ? bos : 0);
        }
        try {
          sok = score_full_batch(sent_ctx, sids, sums, nt, nullptr, 48, &stok);
        } catch (...) {
          log_error("exception in async score_full_batch");
        }
        if (sok) {
          for (size_t i = 0; i < sids.size(); i++) {
            res.sent_texts.push_back(task.sent_texts[i]);
            res.sent_sums.push_back(sums[i]);
            res.sent_ntok.push_back(nt[i]);
            res.sent_segs.push_back(token_seg_display(sids[i]));
            res.sent_tok_ce.push_back(std::move(stok[i]));
          }
        }
        auto ts1 = std::chrono::high_resolution_clock::now();
        res.ev_ms += std::chrono::duration<double, std::milli>(ts1 - ts0)
                         .count();
      }
      res.valid = true;
      res.cand_texts = task.cand_texts;  // 快照按文本映射（2026-11-24）
      std::lock_guard<std::mutex> lk(g_async_mu);
      g_async_result = std::move(res);
      g_async_cv.notify_all();
    }
    // 中断（done=false）：不发布，结果槽留给新任务
  }
}

static void async_ensure_thread() {
  if (g_async_started.load())
    return;
  std::lock_guard<std::mutex> lk(g_async_mu);
  if (!g_async_started.load()) {
    g_async_thread = std::thread(async_worker_loop);
    g_async_thread.detach();    // 进程内常驻，随进程退出
    g_async_started.store(true);
  }
}

static std::string async_submit(
    const std::string &ctx_norm, const std::vector<std::string> &cand_texts,
    const std::vector<std::string> &pm_texts, bool immediate,
    const std::vector<std::string> &sent_texts,
    const std::vector<llama_token> &ctx_ids, bool ctx_anchored,
    const std::string &ctx_used, int ce_steps = 3,
    std::vector<rime_llm_beam::Result::PathRow> beam_paths = {},
    std::shared_ptr<HandedStep1> handed = nullptr) {
  if (cand_texts.size() < 2 || ctx_ids.empty())
    return "";
  // 统一规则（2026-12-04）：n0/1 字的 ctx_norm 为空但 ctx_ids=["。」，
  // CE 照算；旧口径仍按空 ctx_norm 跳过。
  if (!g_ctx_unified && ctx_norm.empty())
    return "";
  async_ensure_thread();
  std::string fp = async_fingerprint(ctx_norm, cand_texts, pm_texts,
                                     sent_texts);
  {
    std::lock_guard<std::mutex> lk(g_async_mu);
    long gen = g_async_gen.fetch_add(1, std::memory_order_relaxed) + 1;
    g_async_task = AsyncTask{};
    g_async_task.valid = true;
    g_async_task.gen = gen;
    g_async_task.immediate = immediate;
    g_async_task.fingerprint = fp;
    g_async_task.ctx_norm = ctx_norm;
    g_async_task.ctx_ids = ctx_ids;
    g_async_task.ctx_anchored = ctx_anchored;
    g_async_task.ctx_used = ctx_used;
    g_async_task.cand_texts = cand_texts;
    g_async_task.ce_steps = ce_steps;
    g_async_task.pm_texts = pm_texts;
    g_async_task.sent_texts = sent_texts;
    g_async_task.beam_paths = std::move(beam_paths);
    g_async_task.handed = std::move(handed);
    g_async_task.enq_at = std::chrono::steady_clock::now();
  }
  g_async_cv.notify_all();
  return fp;
}

// 字词模式：阻塞等待指纹匹配的评分结果（与既有同步评分等价的延迟面）。
static bool async_wait(const std::string &fp, int timeout_ms, AsyncRes &out) {
  std::unique_lock<std::mutex> lk(g_async_mu);
  bool got = g_async_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                 [&] {
                                   return g_async_result.valid &&
                                          g_async_result.fingerprint == fp;
                                 });
  if (!got)
    return false;
  out = g_async_result;
  g_async_result.valid = false;   // 取走即清（调用方有缓存）
  return true;
}

// 整句模式：非阻塞收割最近完成的评分结果。
static bool async_poll(AsyncRes &out) {
  std::lock_guard<std::mutex> lk(g_async_mu);
  if (!g_async_result.valid)
    return false;
  out = g_async_result;
  g_async_result.valid = false;
  return true;
}

// 代次递增 + 清任务槽：提交后中断在跑的评分（省 CPU 与锁占用）。
// 结果槽保留——完成的评分成果仍可被后续收割点回收。
static void async_cancel() {
  g_async_gen.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lk(g_async_mu);
  g_async_task = AsyncTask{};
}

// 收割点（2026-11-22）：回收最近完成的评分成果——回填缓存 + 补写挂账
//（W ok / flags=async + P 行）。两个调用点：① Collect 入口（每次 query，
// 翻页/候选窗重建命中缓存即 0 LLM）；② OnCommit（上屏时本词评分多半已
// 完成——立即落账，场景内最后一词也有 ok 行，语料断言与词码对 ref 关联
// 都不再依赖"下一次 query"）。调用方须与 Collect 同线程（commit 通知与
// process_key 同在 server 消息线程——语料写入无跨线程竞争）。
static void async_harvest() {
  // 单槽结果（3-token 路径；整句 CE 已于 2026-11-24 退役）
  {
    AsyncRes old;
    if (async_poll(old)) {
      if (async_res_usable(old))
        g_async_cache[old.fingerprint] = old;  // 半残结果不进缓存
      auto pit = g_async_pending.find(old.fingerprint);
      if (pit != g_async_pending.end()) {
        async_write_pending(pit->second, old);
        g_async_pending.erase(pit);
      }
    }
  }
  if (g_async_cache.size() > 16)
    g_async_cache.clear();
}

// ============================================================
// LlmRerankTranslation
// ============================================================

LlmRerankTranslation::LlmRerankTranslation(an<Translation> translation,
                                           const std::string &input,
                                           size_t seg_start, size_t seg_end,
                                           const std::string &ctx,
                                           const std::string &src,
                                           Engine *engine)
    : translation_(translation), input_(input), seg_start_(seg_start),
      seg_end_(seg_end), ctx_(ctx), src_(src), engine_(engine) {
  // 词码对记账（2026-11-13）: 记最近窗码供 OnCommit 用（commit 时 input
  // 已清空; 同插件版 pending_code 捕获语义。engine thread, 无竞争）
  g_last_input = input;
  Collect();
}

bool LlmRerankTranslation::Next() {
  // 2026-11-24 关键修复（真机整机卡死根因）：必须与基类 Exhaustible 配合。
  // `Menu::Prepare` 的循环是
  //   while (candidates_.size() < requested && !result_->exhausted())
  //     { Peek(); Next(); }
  // 本类此前从不 set_exhausted(true)：当请求条数 > 我们提供的条数时，
  // Peek() 返回空、Next() 原地返回 false → 循环永不退出（满 CPU 空转，
  // 服务 IPC 全堵，所有 TSF 应用一起冻住）。走到末尾即置 exhausted。
  if (index_ >= candidates_.size()) {
    set_exhausted(true);
    return false;
  }
  ++index_;
  if (index_ >= candidates_.size())
    set_exhausted(true);
  return !exhausted();
}

an<Candidate> LlmRerankTranslation::Peek() {
  if (index_ >= candidates_.size())
    return nullptr;
  return candidates_[index_];
}

void LlmRerankTranslation::Collect() {
  if (g_pkeys_dbg)
    fprintf(stderr, "pkeys: collect code='%s'\n", input_.c_str());
  // 2026-12-10 实验诊断：Collect 总耗时（CE_PROBE=1 时打印到 stderr）。
  struct CollDbg {
    std::chrono::high_resolution_clock::time_point t0 =
        std::chrono::high_resolution_clock::now();
    ~CollDbg() {
      const char *e = getenv("RIME_LLM_CE_PROBE");
      if (e && e[0] == '1')
        fprintf(stderr, "collect: %.1fms\n",
                std::chrono::duration<double, std::milli>(
                    std::chrono::high_resolution_clock::now() - t0)
                    .count());
    }
  } coll_dbg;
  // v3 两层重排 (2026-11-07 用户定案): 层1 = 全体候选 eff+累计Unigram 打分稳定
  // 降序（同分保引擎序）→ 前 max_candidates 进 LLM 评分（层2 三项融合重排,
  // 在下方融合块）, 其余按层1 序透传。目标在层1 前 k 外 → 必然不在首位
  // （评测 sweep_2layer 同语义, 全窗参评）。文件序无关性: 引擎调频与否仅
  // 影响冷词同分打破（目标卷入 ≤0.05pp 窗, 研究库 §三十三·附 6）。
  std::vector<an<Candidate>> tail;      // 窗外候选（层1 序透传，FM+子词混排）
  std::vector<double> s1_head;   // 层1 分（对齐 candidates_; 无 CE 分回退用）
  // W flags rb（2026-12-13 用户令 ② 全量重算键）：本窗为 `` ` `` 触发的
  // beam10 全量重算窗（置位/消费在下方 beam 块）。rbc = 本次重算并入纠错
  // 编辑边（2026-12-14 用户令，见消费点注释）。
  bool w_rebeam = false;
  bool w_rebeam_corr = false;
  bool w_corr_on = false;      // 本键编辑边开着（重算或 RIME_LLM_CORR 强制）
  bool w_corr_forced = false;  // 按键路径强制（测试旋钮）
  std::vector<char> win_fm;      // 窗内候选 FM 标志（对齐 candidates_，整句模式）
  // CE 偏置表：融合前读一次（有符号，2026-11-26 起正负都照加），本窗融合复用。
  std::map<std::string, double> cb_tbl;
  bool cb_on = false;
  // 字-音节 CE 偏置表（按方案缓存；无表 = nullptr）
  const std::map<std::string, double> *share_tbl = nullptr;

  std::vector<an<Candidate>> allc;
  // 限量收集（2026-11-22 卡死修复，与插件版同构）：旧全量收集强制引擎
  // 一次性完整翻译所有候选——朙月大词库的候选爆炸主要来自连续声母简拼
  // （全拼串的 completion 有限，简拼串海量），单码秒级 CPU
  // （enabled=false 对照实测 40 倍差）→ 每键卡死。
  // 双重限制：上限 + **10ms 时间预算**（个数闸管收多少、预算闸管贵不
  // 贵；深枚举的单次 Peek 内部秒级、预算无法打断——必须在深枚举发起前
  // 拦住）。2026-11-25：上限 16 → 64（覆盖档位配额需要更深的候选池；
  // 实测同一码拉 1 条与 64 条耗时相同——开销在译文构造，不在逐个取候选）。
  // 2026-12-10 用户令：上限 64 → 200（全拼类码余量充足），预算 30ms →
  // 10ms（兜住简拼深枚举；超出部分由下方 drain 按引擎序补回）。
  // A/B/回退用 env：RIME_LLM_COLLECT_MAX（200）/ RIME_LLM_COLLECT_MS（10）。
  static const size_t kMaxCollect = [] {
    const char *e = getenv("RIME_LLM_COLLECT_MAX");
    int v = e ? atoi(e) : 200;
    if (v < 1) v = 1;
    if (v > 4096) v = 4096;
    return (size_t)v;
  }();
  static const auto collect_budget = std::chrono::milliseconds([] {
    const char *e = getenv("RIME_LLM_COLLECT_MS");
    int v = e ? atoi(e) : 10;
    return v < 0 ? 0 : v;
  }());
  const auto collect_start = std::chrono::steady_clock::now();
  for (size_t n = 0; n < kMaxCollect; n++) {
    if (std::chrono::steady_clock::now() - collect_start > collect_budget)
      break;
    auto cand = translation_->Peek();
    if (!cand)
      break;
    translation_->Next();
    // 垃圾候选守卫（2026-12-05）：字面 <unk>/U+FFFD 不入池（先 Next 再
    // 判——丢弃不能挡住游标前进，否则下一轮 Peek 恒同一枚）。
    if (cand_text_garbage(cand->text())) {
      log_msg("admit: DROP garbage '%s'", cand->text().c_str());
      continue;
    }
    allc.push_back(cand);
  }
  // 收集段耗时/条数（2026-12-10 调参：区分"收集循环"与 Collect 总耗时的
  // 唯一口径；CE_PROBE=1 才打印）
  {
    const char *e = getenv("RIME_LLM_CE_PROBE");
    if (e && e[0] == '1')
      fprintf(stderr, "collect_loop: %.1fms n=%zu\n",
              std::chrono::duration<double, std::milli>(
                  std::chrono::steady_clock::now() - collect_start)
                  .count(),
              allc.size());
  }
  // engine_top 用引擎原序（组句注入前捕获；语料 W 的 engine_top 字段口径不变）
  std::vector<std::string> engine_vec = texts_of(allc, 10);

  DbgBatchGuard dbg_batch_guard;  // 事件内 debug 批量缓冲，Collect 尾一次落盘

  // ═══ N-gram 组句候选前置注入（2026-11-23 第②段，与插件版同构）═══
  // 生成 top-20 整句候选放在候选流最前（同文本去重），后续层1/准入/3-token
  // 评分/前缀判定沿用既有逻辑：span == 活动段 → FM。组句**不参与 CE**
  // （2026-11-24 phrase-only：显示只置顶 ngram 序第 1，top-20 分数供 lead
  // 概率）。只在整句模式 + 方案输出简体 + ≥4 码（≈2 音节）时启用。
  // 注入点的开关态 gate（2026-11-23 晚修）：option_name 存在时（显式开关
  // 方案）按当前状态判定；空 = simplifier 恒转换，恒可注入。
  const bool simp_on =
      g_simplifier_option.empty() ||
      (engine_ && engine_->context() &&
       engine_->context()->get_option(g_simplifier_option));
  std::map<std::string, NgramGenInfo> gen_info;
  std::vector<std::string> gen_texts;   // ngram 序（显示置顶/全句 CE 投递用）
  // 句子 CE（2026-11-30，分支 B，只做显示）：满覆盖句列表 + 实际置顶文本。
  // 句子 CE（2026-11-30 用户定案）：开关隐含在「LLM 重排组句」档——模式 3
  // （组句 ∧ prefix_confirm=false）计算并选优；模式 4（前缀自动选择）不算。
  // 合并验证通过前两档保持分开。RIME_LLM_SENT_CE=1|0 显式覆盖。
  const bool sent_ce_on = g_sent_ce_on;
  std::vector<rime_llm_ngram::Sentence> gen_fulls;
  std::string gen_disp_text;

  // ═══ 统一整句模式：LLM beam（2026-12-03 用户定案）═══
  // 候选 1 = beam 首选满句；候选 2 = 整句自信时的第二句 / 不全自信时的最长
  // 自信前缀（可跨多个 token/词）。两者固定置顶、不参与 CE 窗口。ngram 组句、
  // 句子 CE、前缀自动确认、动态前缀、原生 sentence 全部退役（下方旧 ngram
  // 块因 g_ngram_group 恒 false 不再执行）。
  std::vector<an<Candidate>> beam_cands;
  // 附加候选（2026-12-13 多前缀 extras 已退役，恒空；保留容器兼容下游）
  // beam_texts，进 seq 由树统一排序。beam_cands 仍是“置顶槽”专用。
  std::vector<an<Candidate>> extra_cands;
  std::set<std::string> beam_texts;   // 置顶候选文本（不参与 CE/tail）
  rime_llm_beam::Result beam_res;
  bool beam_ok = false;        // 本键 beam 出了句（含不置顶的短码满覆盖词）
  bool beam_unpinned = false;  // 短码：LLM 句参与融合，不置顶/不出前缀
  // 2026-12-10 免费/低价 CE 源快照（函数作用域）：beam ctx 根 logits + ctx
  // token。直通分支的层内排序在 beam 块之外（6451 的 if 已退出），CE1 取根
  // 行、CE2+ 补算复用同一 ctx。仅 beam ok 且 unified ctx 时非空。
  std::vector<float> beam_root_keep;
  std::vector<llama_token> beam_ctx_keep;
  // 按键内预算纠错（2026-12-11）：legacy 路径（空上文/非 unified）的归一化
  // 上文 + 本键起点时间（预算 = 每键总预算 − 已用）。
  bool beam_legacy_ctx_ok = false;
  std::string beam_ctx_str;
  const auto t_sent = std::chrono::steady_clock::now();
  // CE step1 合批交接（2026-12-05）：整句块内填充，评分提交点消费
  //（函数作用域——提交点在本块之外）。
  std::shared_ptr<HandedStep1> hand;
  // 2026-12-03 晚：整句模式先取消上一键遗留的 CE 任务，避免与 beam 抢
  // CPU（async 任务槽覆盖式；本键的 CE 在 beam 之后再投递）。
  if (g_sentence_mode)
    async_cancel();
  // 词典读音表（2026-12-04）：带调/方言/形码方案首键自动换表（内部
  // 每方案至多一次；luna 类无调词典内部直接返回，零开销）。
  if (g_sentence_mode)
    apply_dict_lex(engine_);
  if (g_sentence_mode && !input_.empty()) {
    // 用户词频 token 先验（2026-12-09）：整句模式不走层1 查询，账本原先
    // 只靠 commit 懒加载——这里显式 ensure（首键一次文件读；切方案自动
    // 重载），再同步 beam 镜像/时钟。
    user_stats_ensure_loaded();
    if (rime_llm_beam::Beam::Instance().ready() &&
        g_beam_uf_gen != g_ledger_src_gen)
      beam_uf_sync_all();
    rime_llm_beam::Beam::Instance().UserFreqSetNow(g_user_tick);
    std::vector<rime_llm_beam::LatEdge> lat_edges;
    auto lat = live_lattice(input_);
    if (lat) {
      lat_edges.reserve(lat->size());
      for (const auto &le : *lat) {
        rime_llm_beam::LatEdge x;
        x.start = le.start;
        x.end = le.end;
        x.syllable = le.syllable;
        // Rime SpellingType → 边类：0 全拼 / 1 简拼-补全 / 2 模糊
        x.type = (le.type == 0) ? 0 : (le.type == 1 ? 2 : 1);
        // 2026-12-09 用户令：只保留「空闲时单路径重打分」纠错方案，同步
        // 纠错实验封存。引擎 corrector 边（is_correction→type 3）也是同步
        // 路径，映射注释掉、恢复实验前行为；beam 侧 type 3 代码保留待闲时
        // 方案复用。
        // x.type = le.is_correction
        //              ? 3
        //              : ((le.type == 0) ? 0 : (le.type == 1 ? 2 : 1));
        lat_edges.push_back(std::move(x));
      }
    }
    // Step B 前缀交接（统一规则）：beam 与词 CE 共享 seq 0 的上下文 KV 与
    // 根 logits（消除 beam 的重复 prefill）。2026-12-05 合批：同锁内再做
    // CE step1 预计划（评分窗超集的首 token 行 seq_cp 到 worker seq），
    // 搭 beam 首位置 decode 同批执行（省 score_batch 独立 step2 的一道
    // 权重流式地板）——锁必须连续覆盖 seq_cp 与 decode，否则 worker 的
    // 评分尾清理可能擦掉刚 cp 的 KV。
    // 全量重算键（2026-12-13 用户令 ②；2026-12-14 用户令束宽 8→**10**）：
    // `` ` `` 置位 → beam10 全量重算（ResetCache 弃增量缓存与 seq 池；本
    // 点在 ensure_ctx_kv 之前，ctx 根 seq 随后重建）。槽位 1/2 = 新首选
    // 句/第二句；W flags 追加 rb。一次性消费；重算后的增量缓存 beam=10，
    // 下一键（beam4）自动冷跑一次。束宽定案依据：束宽扫描一次性口径
    // b10-12 为 SER 平台期（~27.4%），b10 最差延迟 413ms 可接受（memory
    // §28c ⑦）。需要大池（RIME_LLM_SEQ_MAX，默认已抬 768）——一次性全句
    // 在 256 池会 seq 池耗尽丢假设。
    if (g_rebeam_pending) {
      g_rebeam_pending = false;
      w_rebeam = true;
      if (g_pkeys_dbg)
        fprintf(stderr, "pkeys: rebeam consume code='%s'\n", input_.c_str());
      rime_llm_beam::Beam::Instance().SetBeam(10);
      rime_llm_beam::Beam::Instance().ResetCache();
      // 纠错并入全量重算（2026-12-14 用户令）：`` ` `` 一次性重算开启
      // 编辑边（邻键替换/换位，12-09 通道原样），覆盖整码所有位置——
      // 同步通道每键 +37.7ms 不可接受（12-09 封存），一次性口径摊销无感。
      // RIME_LLM_REBEAM_CORR=0 关；形码不启用（字母码非拼音）。Run 之后
      // 在按键束宽恢复点一并 SetCorrection(false)，增量路径零编辑边。
      static const bool rb_corr_on = [] {
        const char *e = getenv("RIME_LLM_REBEAM_CORR");
        return !(e && e[0] == '0');
      }();
      if (rb_corr_on && !g_xingma) {
        rime_llm_beam::Beam::Instance().SetCorrection(true);
        w_rebeam_corr = true;
        w_corr_on = true;
      }
    } else {
      // 测试/实验旋钮（2026-12-14）：RIME_LLM_CORR=1 在**按键路径**强制开
      // 编辑边——只用于无头探针验证纠错通道（反引号在部分沙箱被 punctuator
      // 吃掉，探针到不了 llm_pkeys）；代价 = 12-09 实测每键 +37.7ms，生产
      // 不要开（正式入口是 `` ` `` 一次性重算）。
      static const bool corr_force = [] {
        const char *e = getenv("RIME_LLM_CORR");
        return e && e[0] == '1';
      }();
      if (corr_force && !g_xingma) {
        rime_llm_beam::Beam::Instance().SetCorrection(true);
        w_corr_on = true;
        w_corr_forced = true;
      }
    }
    std::vector<uint32_t> beam_ids;
    std::vector<float> beam_root;
    std::vector<llama_token> ce_rows_tok;  // 预计划去重首 token
    bool ok = false;                     // 本键 beam Run 返回（两路合一）
    if (g_ctx_unified && g_loaded) {
      std::vector<llama_token> ids;
      std::lock_guard<std::mutex> lk(g_mutex);
      ids = ctx_ids_with_conf(normalize_ctx(ctx_), "");
      if (!ids.empty()) {
        int vs = llama_vocab_n_tokens(g_vocab);
        float m = 0;
        double lse = 0;
        const float *cl = ensure_ctx_kv(ids, vs, m, lse);
        if (cl) {
          beam_root.assign(cl, cl + vs);
          beam_ids.assign(ids.begin(), ids.end());
          // ═══ CE step1 预计划（合批超集）═══
          // 超集保证：终窗（层1 前 N − beam 文本排除 + 免费通道 + ENG-TOP
          // 保底）的解码行 ⊆ 层1 前 N+2 非句候选 ∪ 引擎首位。未覆盖的
          // 极端（beam 文本同名挤位 >2 等）由 score_batch 缺行补 decode
          // 兜底，正确性不依赖超集完备。A/B：RIME_LLM_CE_MERGE=0 跳过。
          if (allc.size() >= 2 && g_ce_merge) {
            auto *mem = llama_get_memory(g_ctx);
            for (int s = 1; s <= 16; s++)   // 残留兜底（16 < kSentBaseSeq 19）
              llama_memory_seq_rm(mem, s, 0, -1);
            const size_t n_sup =
                (size_t)(g_ce_cands > 0 ? g_ce_cands : 10) + 2;
            std::vector<size_t> sidx(allc.size());
            std::vector<double> ss1(allc.size());
            for (size_t i = 0; i < allc.size(); i++) {
              sidx[i] = i;
              const std::string qc =
                  cand_query_code(allc[i], input_, seg_start_);
              ss1[i] = g_freq_beta *
                           std::log(1.0 +
                                    user_freq_eff(allc[i]->text(), qc)) +
                       user_unigram_term(allc[i]->text(), qc);
            }
            std::stable_sort(sidx.begin(), sidx.end(),
                             [&ss1](size_t a, size_t b) {
                               return ss1[a] > ss1[b];
                             });
            std::vector<size_t> sup;
            size_t picked = 0;
            for (size_t k = 0; k < sidx.size() && picked < n_sup; k++) {
              size_t c = sidx[k];
              if (cand_is_sentence(allc[c]))
                continue;
              sup.push_back(c);
              picked++;
            }
            if (!engine_vec.empty() && !engine_vec[0].empty()) {
              for (size_t c = 0; c < allc.size(); c++) {
                if (allc[c]->text() == engine_vec[0] &&
                    !cand_is_sentence(allc[c])) {
                  sup.push_back(c);
                  break;
                }
              }
            }
            for (size_t c : sup) {
              if ((int)ce_rows_tok.size() >= 16)
                break;   // seq 1..16 < kSentBaseSeq 19，硬上限
              auto t = tokenize(allc[c]->text().c_str());
              if (t.size() < 2)
                continue;   // 单 token 候选 CE1 免费，无 step1 行
              bool dup = false;
              for (int q = 0; q < (int)ce_rows_tok.size(); q++)
                if (ce_rows_tok[(size_t)q] == t[0]) {
                  dup = true;
                  break;
                }
              if (dup)
                continue;
              ce_rows_tok.push_back(t[0]);
            }
            for (int s = 0; s < (int)ce_rows_tok.size(); s++)
              llama_memory_seq_cp(mem, 0, s + 1, 0, -1);
          }
        }
        // 2026-12-09 用户令：只保留「空闲时单路径重打分」纠错方案——同步
        // beam 编辑边实验（Stage 1）封存，激活点注释掉（默认 false，与实验
        // 前逐位一致）。实现代码保留待闲时方案复用；不要恢复此块：同步
        // 编辑边使最坏键 +30ms 以上，超出用户 10–20ms 预算。
        // {
        //   const char *ce = getenv("RIME_LLM_CORR");
        //   const char *cge = getenv("RIME_LLM_CORR_ENGINE");
        //   rime_llm_beam::Beam::Instance().SetCorrection(
        //       ce && ce[0] == '1' && !g_xingma);
        //   rime_llm_beam::Beam::Instance().SetCorrectionEngine(
        //       cge && cge[0] == '1' && !g_xingma);
        // }
        // 合批 Run（持锁、no-lock 重载；extra 空 = 纯 beam，行为同旧）。
        // 非 unified ctx 或 ensure 失败走块外 legacy 重载（自行加锁）。
        if (g_pkeys_dbg)
          fprintf(stderr, "pkeys: beam enter ids=%zu lat=%zu\n",
                  beam_ids.size(), lat_edges.size());
        if (!beam_ids.empty()) {
          struct BeamDoneDbg {
            const bool *ok;
            const std::vector<rime_llm_beam::Sentence> *sents;
            bool dbg;
            ~BeamDoneDbg() {
              if (dbg)
                fprintf(stderr, "pkeys: beam done ok=%d sents=%zu\n",
                        (int)*ok, sents->size());
            }
          } bddbg{&beam_ok, &beam_res.sentences, g_pkeys_dbg};
          rime_llm_beam::ExtraOut ex;
          std::vector<rime_llm_beam::ExtraRow> xrows;
          xrows.reserve(ce_rows_tok.size());
          for (int s = 0; s < (int)ce_rows_tok.size(); s++)
            xrows.push_back({s + 1, ce_rows_tok[(size_t)s], (int)ids.size()});
          const bool run_ok = rime_llm_beam::Beam::Instance().Run(
              input_, beam_ids, beam_root, lat ? &lat_edges : nullptr,
              &beam_res, xrows.empty() ? nullptr : &xrows,
              xrows.empty() ? nullptr : &ex);
          ok = run_ok;
          if (run_ok && ex.decoded) {
            hand = std::make_shared<HandedStep1>();
            hand->valid = true;
            hand->ctx_len = (int)ids.size();
            hand->ctx_ids.assign(ids.begin(), ids.end());
            hand->toks = ce_rows_tok;
            hand->rmax = std::move(ex.rmax);
            hand->rlse = std::move(ex.rlse);
            hand->logits = std::move(ex.logits);
            hand->n_seq = (int)ce_rows_tok.size();
          } else if (!ce_rows_tok.empty()) {
            // 未合批成功：清残留（下键预计划块 seq_rm 兜底）
            auto *mem2 = llama_get_memory(g_ctx);
            for (int s = 1; s <= (int)ce_rows_tok.size(); s++)
              llama_memory_seq_rm(mem2, s, 0, -1);
          }
        }
      }
    }
    if (beam_ids.empty()) {
      beam_ctx_str = normalize_ctx(ctx_);
      beam_legacy_ctx_ok = true;
      ok = rime_llm_beam::Beam::Instance().Run(
          input_, beam_ctx_str, lat ? &lat_edges : nullptr, &beam_res);
    }
    if (w_rebeam)    // 恢复按键束宽（此处两路均已出锁）
      rime_llm_beam::Beam::Instance().SetBeam(g_sent_beam);
    if (w_corr_on)   // 编辑边只作用于本次运行；按键路径保持零编辑边
      rime_llm_beam::Beam::Instance().SetCorrection(false);
    if (ok && !beam_ids.empty() && !beam_root.empty()) {
      // 免费 CE1 源快照（36,864 floats ≈ 144KB/键，一次性拷贝；仅 unified
      // ctx 路径有根 logits，legacy 路径跳过 → 层内排序退回纯 hit/rank）。
      beam_root_keep = beam_root;
      beam_ctx_keep.assign(beam_ids.begin(), beam_ids.end());
    }
    if (ok && beam_res.ok && !beam_res.sentences.empty()) {
      beam_ok = true;
      const auto &top = beam_res.sentences[0];
      gen_disp_text = top.text;
      for (const auto &s : beam_res.sentences) {
        NgramGenInfo gi;
        if (!s.words.empty()) {
          gi.lead = s.words[0].text;
          gi.lead_end = s.words[0].code_end;
        }
        gi.score = s.score;
        gen_info[s.text] = gi;
        gen_texts.push_back(s.text);
      }
      // 组句候选 comment = 该句概率（2026-12-14 用户令）——"98.6%" 样式；
      // sentence_p 缺失/越界 → 空 comment（不显示）。
      auto fmt_pct = [](double p) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%.1f%%", p * 100.0);
        return std::string(buf);
      };
      auto sent_pct = [&](size_t idx) -> std::string {
        if (idx < beam_res.sentence_p.size() &&
            beam_res.sentence_p[idx] >= 0.0 &&
            beam_res.sentence_p[idx] <= 1.0001)
          return fmt_pct(beam_res.sentence_p[idx]);
        return std::string();
      };
      // 调试模式句子 comment（2026-12-14 用户令「句子概率同理」）：概率后面
      // 附同样四分量——CE = beam 首选路径加权 CE（仅首选句有 paths[0]）；b（CE
      // 偏置）与 u（累计词频）对句子不可分/不存在 → 显示「-」；f = 词频 bonus
      // 沿首选路径求和（uf_hits）。非调试模式只有概率（原样）。
      auto sent_cmt = [&](size_t k) -> std::string {
        std::string pfx = sent_pct(k);
        if (!g_debug_fusion) return pfx;
        const double sc =
            k < beam_res.sentences.size() ? beam_res.sentences[k].score : 0.0;
        std::string ce = "-";
        if (k == 0 && !beam_res.paths.empty()) {
          const auto &pr = beam_res.paths[0];
          const size_t nt = pr.ces.size();
          double v = 0.0;
          if (nt >= 1) v += pr.ces[0];
          if (nt >= 2) v += 1.10 * pr.ces[1];
          if (nt >= 3) v += 0.60 * pr.ces[2];
          if (nt > 3) v += 0.20 * (double)(nt - 3);
          char cb[24];
          snprintf(cb, sizeof(cb), "%.2f", v);
          ce = cb;
        }
        double uf = 0.0;
        if (k == 0)
          for (const auto &h : beam_res.uf_hits) uf += h.bonus;
        char b[160];
        snprintf(b, sizeof(b), "%s S sc%.2f CE%s b- f%+.2f u-", pfx.c_str(), sc,
                 ce.c_str(), uf);
        return b;
      };
      auto add_cand = [&](size_t end_off, const std::string &text,
                          const std::vector<rime_llm_beam::Word> &words,
                          const char *ctype,
                          const std::string &comment = std::string())
          -> an<Candidate> {
        if (text.empty() || end_off == 0 || end_off > input_.size())
          return nullptr;
        if (ngram_syll_on() && strcmp(ctype, "llm_prefix") != 0) {
          std::vector<rime_llm_ngram::Sentence::Word> ws;
          ws.reserve(words.size());
          for (const auto &w : words) {
            rime_llm_ngram::Sentence::Word x;
            x.word = w.text;
            x.code_end = w.code_end;
            ws.push_back(std::move(x));
          }
          std::vector<size_t> vts;
          ngram_syll_vertices(input_, ws, &lat_edges, &vts);
          std::string pre = ngram_preedit(engine_, input_, vts);
          std::string wdbg;
          for (const auto &x : ws) {
            if (!wdbg.empty()) wdbg.push_back(',');
            wdbg += x.word;
            wdbg.push_back('@');
            wdbg += std::to_string(x.code_end);
          }
          // 2026-12-09 诊断：terra 真机「词间空格但词内不切」——区分
          // 顶点算错（切分未命中）与 preedit 为空回落。debug_fusion 门内。
          log_msg("beam_syll: code=%s words=%zu [%s] verts=%zu pre='%s'",
                  input_.c_str(), ws.size(), wdbg.c_str(), vts.size(),
                  pre.c_str());
          auto c = New<NgramGroupPhrase>(seg_start_, seg_start_ + end_off,
                                         text, pre, std::move(vts));
          if (!comment.empty())
            c->set_comment(comment);
          return an<Candidate>(c);
        }
        return an<Candidate>(new SimpleCandidate(
            ctype, seg_start_, seg_start_ + end_off, text, comment));
      };
      auto add_path = [&](const std::string &text,
                          const std::vector<rime_llm_beam::Word> &words) {
        NgPathRec rec;
        rec.text = text;
        rec.code = input_;
        for (const auto &w : words) rec.words.emplace_back(w.text, w.code_end);
        g_ng_paths.push_back(std::move(rec));
        if (g_ng_paths.size() > 16) g_ng_paths.erase(g_ng_paths.begin());
      };
      // 2026-12-03 用户定案（真机短码）：**存在满覆盖词**（覆盖整个活动段、
      // 非引擎组句/联想）时，LLM 句只作为普通满覆盖候选与它们同台比较融合分，
      // 不置顶、不出自信前缀——短码本就是词级选择，CE/词频更有发言权，也
      // 避免同一文本重复置顶。
      bool has_full_word = false;
      for (const auto &c : allc) {
        if (cand_is_sentence(c) || cand_is_completion(c)) continue;
        if (c->start() == seg_start_ && c->end() == seg_end_) {
          has_full_word = true;
          break;
        }
      }
      {
        static const bool idle_dbg = [] {
          const char *e = getenv("RIME_LLM_IDLE_DBG");
          return e && e[0] == '1';
        }();
        if (idle_dbg) {
          std::string fw;
          for (const auto &c : allc)
            if (c && c->start() == seg_start_ && c->end() == seg_end_) {
              fw += "[" + c->type() + "]";
              fw += c->text();
              if (fw.size() > 160) break;
            }
          fprintf(stderr,
                  "idle: code=%s full_word=%d allc=%zu bid=%zu root=%zu fw=%s\n",
                  input_.c_str(), (int)has_full_word, allc.size(),
                  beam_ids.size(), beam_root.size(), fw.c_str());
        }
      }
      const size_t full_off = (size_t)(seg_end_ - seg_start_);
      // ── 按键内预算纠错（2026-12-11 用户令）──
      // 本键 baseline 跑完，用「每键总预算 − 本键已用」的余量，在同一线程里
      // 跑一次**尾部增量**纠错搜索；结果直接替换候选 1。超预算/超窗口即截断。
      // 门：整句模式、非形码、有 ctx 来源（unified 根行或 legacy 上文）、
      //    短码满覆盖词场景（has_full_word 且 <6 码）不动（词级选择归用户）。
      std::string corr_text;
      std::vector<rime_llm_beam::Word> corr_words;   // 修正句自己的词边界
      if (g_sentence_mode && !g_xingma &&
          (!has_full_word || input_.size() >= 6)) {
        // 开关来自方案 llm_rerank/correction（llm_apply_params 已合并 env 覆盖）。
        const bool corr_on = g_corr_on;
        static const double corr_budget = [] {
          const char *e = getenv("RIME_LLM_CORR_BUDGET_MS");
          return (e && *e) ? atof(e) : 100.0;
        }();
        const double used = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - t_sent)
                                .count();
        const double left = corr_budget - used - 8.0;   // 给 CE 收尾留 8ms
        const bool uni = !beam_ids.empty() && !beam_root.empty();
        // 2026-12-11 用户令（本轮定案）：纠错门控 = **自信度门**——beam 整句
        // 置信 pfull < τ 才跑。干净码首选句质量占比高（跳过，省 ~43ms/键）；
        // typo 码的码形被强行切成别的音节 → 竞争句分数接近、pfull 低。
        // 实测（wx1000 100 句 + personal12 150 句，2026-12-12）：
        //   clean 全码 p50 0.98（p05 0.63）；typo 全码 p10 0.45；
        //   错位进入尾部窗口的键 p50 0.33（<0.5 占 70%，<0.25 占 44%）。
        //   τ=0.30：clean 翻错率高但旗舰 tinaqi 不触发（pfull 0.3–0.5）；
        //   τ=0.50：旗舰两类 tinaqi 都修复，clean 只 +190ms/句（+5ms/键）。
        // 旧「只不可覆盖」门对可覆盖型 typo（jintiandetinaqi = jin|tian|de|
        // ti|na|qi）失效，故改判据；Coverable 保留作诊断与 A/B。
        // RIME_LLM_CORR_GATE: pfull(默认) / cover / both(pfull∨不可覆盖) /
        // always（= 旧无门行为，A/B 基线）。
        // RIME_LLM_CORR_COVER=1：额外要求「码落在音节边界」（cover=1）——
        // 抑制逐键低置信前缀（打字中未完成的音节天然 pfull 低）的白跑；
        // clean mean 1987 vs 2113ms（τ=0.5），代价是 typo30 少 1 例修复。
        static const std::string corr_gate = [] {
          const char *e = getenv("RIME_LLM_CORR_GATE");
          return std::string(e && *e ? e : "pfull");
        }();
        static const double corr_pfull_thr = [] {
          const char *e = getenv("RIME_LLM_CORR_PFULL");
          return (e && *e) ? atof(e) : 0.50;
        }();
        static const bool corr_need_cover = [] {
          const char *e = getenv("RIME_LLM_CORR_COVER");
          return e && e[0] == '1';
        }();
        static const bool corr_dbg = [] {
          const char *e = getenv("RIME_LLM_CORR_DBG");
          return e && e[0] == '1';
        }();
        bool coverable = true;
        if (corr_on && (corr_gate == "cover" || corr_gate == "both" ||
                        corr_need_cover || corr_dbg))
          coverable = rime_llm_beam::Beam::Instance().Coverable(input_);
        const bool low_conf = beam_res.pfull < corr_pfull_thr;
        bool gate_ok =
            !corr_on ? false
                     : corr_gate == "always" ? true
                     : corr_gate == "cover" ? !coverable
                     : corr_gate == "both" ? (low_conf || !coverable)
                                            : low_conf;
        if (corr_on && corr_need_cover) gate_ok = gate_ok && coverable;
        if (corr_dbg)
          fprintf(stderr,
                  "corrgate: code=%s n=%zu pfull=%.4f thr=%.2f low=%d "
                  "cover=%d gate=%s left=%.1f uni=%d top=%s\n",
                  input_.c_str(), input_.size(), beam_res.pfull,
                  corr_pfull_thr, (int)low_conf, (int)coverable,
                  corr_gate.c_str(), left, (int)uni, top.text.c_str());
        if (corr_on && !gate_ok && left >= 20.0)
          log_msg("corr: skip gate=%s pfull=%.3f thr=%.2f cover=%d code=%s "
                  "left=%.1f",
                  corr_gate.c_str(), beam_res.pfull, corr_pfull_thr,
                  (int)coverable, input_.c_str(), left);
        if (gate_ok && left >= 20.0 && (uni || beam_legacy_ctx_ok)) {
          rime_llm_beam::Beam::CorrOut co;
          const bool hit = rime_llm_beam::Beam::Instance().CorrectionRun(
              input_, beam_ctx_str, beam_ids,
              uni ? beam_root : std::vector<float>(), lat_edges, top.text,
              top.score, left, &co);
          log_msg("corr: key code=%s used=%.1f left=%.1f tail=%d hit=%d "
                  "fix='%s' gain=%.2f edits=%d ms=%.1f",
                  input_.c_str(), used, left, co.tail, (int)hit,
                  co.text.c_str(), co.gain, co.edits, co.ms);
          if (hit) { corr_text = co.text; corr_words = co.words; }
        }
      }
      if (has_full_word) {
        beam_unpinned = true;
        // 同文本（非 sentence）候选已在引擎列表 → 不重复注入；否则补一条，
        // 让它照常进准入/CE/融合/显示序。
        // 2026-12-04 修：gen_disp_text 必须清空——它进 gen_show 后会把本句
        // 从 window/tail 都排除、best_gen 槽又跳过 unpinned → LLM 句整个
        // 不可见（充电宝 实证：beam top=充电宝、engine 无、菜单无）。清空
        // 后同台语义才成立；pinned 路径照旧排除置顶句。
        gen_disp_text.clear();
        const std::string &t1u = corr_text.empty() ? top.text : corr_text;
        bool dup = false;
        for (const auto &c : allc)
          if (!cand_is_sentence(c) && c->text() == t1u) {
            dup = true;
            break;
          }
        if (!dup) {
          auto c1 = add_cand(full_off, t1u,
                             corr_words.empty() ? top.words : corr_words,
                             "ngram_group",
                             corr_text.empty() ? sent_cmt(0) : std::string());
          if (c1) allc.push_back(c1);
          if (!corr_text.empty()) gen_disp_text = corr_text;
        }
        log_msg("beam: sents=%zu top='%s' full=%d unpinned(full_word) %.1fms",
                beam_res.sentences.size(), top.text.c_str(),
                beam_res.full_confident ? 1 : 0, beam_res.ms);
      } else {
        // 候选 1：LLM 句（满覆盖）；按键内预算纠错命中时用修正句替换。
        {
          const std::string &t1 = corr_text.empty() ? top.text : corr_text;
          const auto &w1 = corr_words.empty() ? top.words : corr_words;
          // 候选 1 comment = 首句概率；纠错替换句（corr_text）无独立置信 →
          // 空 comment（不显示误导数字）。
          auto c1 = add_cand(full_off, t1, w1, "ngram_group",
                             corr_text.empty() ? sent_cmt(0) : std::string());
          if (c1) {
            beam_cands.push_back(c1);
            beam_texts.insert(t1);
            beam_texts.insert(top.text);
            add_path(t1, w1);
            if (!corr_text.empty()) {
              gen_disp_text = corr_text;
              log_msg("corr: applied code=%s top='%s' fix='%s'",
                      input_.c_str(), top.text.c_str(), corr_text.c_str());
            }
          }
        }
        // 候选 2：**槽位可配置**。2026-12-13 用户定案：**放弃自信前缀槽**
        // ——边界口径 100 句扫描 nos/t50/t70/t90 四臂逐位全同（各 215 步/
        // 259 动作），槽3 在防冗余条件下 215 步仅出场 1 次；6–10 字提交由
        // 67890 长度键接管（llm_pkeys 处理器）→ 槽3/τ 规则退役，默认档 =
        // 2sn（首句 + 第二句；第二句缺失不回退前缀）。RIME_LLM_SENT_SLOTS
        // 保留 1/2s/3ss/3sc 实验档；旧前缀档（2p/3ps/3sp）语义并入 2s/2sn。
        static const std::string slot_mode = [] {
          const char *e = getenv("RIME_LLM_SENT_SLOTS");
          return std::string(e && e[0] ? e : "2sn");
        }();
        static const double c2_tau = [] {
          const char *e = getenv("RIME_LLM_SENT_C2_TAU");
          // 候选 2 显示门（2026-12-14 用户令，不再标定）：**第二句自身概率
          // ≥ 1% 才显示**——<1% 的第二句是束搜索的边缘假设（首选句近满信
          // 时尤甚），正是「不合理第二句」的主体。旧值 0 = 恒显示；env 设
          // 0 恢复旧行为。
          return e ? atof(e) : 0.01;
        }();
        static const double c2_ratio = [] {
          const char *e = getenv("RIME_LLM_SENT_C2_RATIO");
          return e ? atof(e) : 1e9;   // 默认关（p2/p1 ≤ 1）
        }();
        struct SlotCand {
          std::string text;
          size_t off = 0;
          std::vector<rime_llm_beam::Word> words;
          std::string pct;   // 该句概率 comment（"98.6%"；sentence_p 缺失 = 空）
        };
        std::vector<SlotCand> slot_cands;
        double c2_p2 = 0.0;
        bool sec_ok = false;
        if (beam_res.sentences.size() > 1 &&
            beam_res.sentence_p.size() > 1) {
          c2_p2 = beam_res.sentence_p[1];
          const double p1 = beam_res.sentence_p[0];
          const auto &s2 = beam_res.sentences[1];
          if ((c2_p2 >= c2_tau || (p1 > 0.0 && c2_p2 >= c2_ratio * p1)) &&
              !s2.text.empty() && s2.text != top.text)
            sec_ok = true;
        }
        auto push_second = [&] {
          if (!sec_ok) return;
          SlotCand sc;
          sc.text = beam_res.sentences[1].text;
          sc.off = full_off;
          sc.words = beam_res.sentences[1].words;
          sc.pct = sent_cmt(1);
          slot_cands.push_back(std::move(sc));
        };
        // 2026-12-10 用户令：第三槽研究——第三句（条件判断，前缀档已退役）。
        // 3ss = top + 第二句 + 第三句；3sc = 第二句 + (p3≥τ ? 第三句 : 无)。
        const bool s3_ok = beam_res.sentences.size() > 2 &&
                           beam_res.sentence_p.size() > 2 &&
                           !beam_res.sentences[2].text.empty() &&
                           beam_res.sentences[2].text != top.text;
        static const double s3_tau = [] {
          const char *e = getenv("RIME_LLM_SENT_S3_TAU");
          return e ? atof(e) : 0.0;   // 0 = 有第三句就放（3sc 的起点）
        }();
        auto push_third = [&] {
          if (!s3_ok) return;
          SlotCand sc;
          sc.text = beam_res.sentences[2].text;
          sc.off = full_off;
          sc.words = beam_res.sentences[2].words;
          sc.pct = sent_cmt(2);
          slot_cands.push_back(std::move(sc));
        };
        if (slot_mode == "1") {
          ;   // 只放首句
        } else if (slot_mode == "3ss") {
          push_second();
          push_third();
        } else if (slot_mode == "3sc") {
          push_second();
          const double p3 = beam_res.sentence_p.size() > 2
                                ? beam_res.sentence_p[2]
                                : 0.0;
          if (s3_ok && p3 >= s3_tau)
            push_third();
        } else {
          // 2sn（默认）/ 2s / 2p / 3sp / 3ps：top + 第二句（前缀档退役）
          push_second();
        }
        int n_slots = 0;
        for (auto &sc : slot_cands) {
          if (sc.text.empty() || sc.text == top.text) continue;
          if (beam_texts.count(sc.text)) continue;
          auto c = add_cand(sc.off, sc.text, sc.words, "ngram_group", sc.pct);
          if (!c) continue;
          beam_cands.push_back(c);
          beam_texts.insert(sc.text);
          add_path(sc.text, sc.words);
          n_slots++;
        }
        // 多前缀候选（llm_prefix extras）已退役（2026-12-13 用户定案）：
        // 边界口径 100 句 3sp vs 纯多前缀 1 胜/1 负/88 平 Δ=0 —— 树排
        // 前缀池与规则槽完全等价，且树模型此后仅对词排序。
        log_msg("beam: sents=%zu top='%s' full=%d ntok=%d pfx='%s' slots=%s "
                "n=%d pfx=0 p2=%.3f cands=%zu %.1fms",
                beam_res.sentences.size(), top.text.c_str(),
                beam_res.full_confident ? 1 : 0, beam_res.n_tokens,
                beam_res.prefix.c_str(), slot_mode.c_str(), n_slots,
                c2_p2, beam_cands.size() + extra_cands.size(), beam_res.ms);
        // 67890 快照刷新（2026-12-13）：本键整句 beam 落地 → 首选句 +
        // 逐字码偏移（ngram_syll_vertices 同 Tab 顶点口径）。llm_pkeys
        // 处理器数字键提交时读取；快照代次 = 本键 Apply 代次。
        if (g_pkeys_on) {
          std::lock_guard<std::mutex> lk(g_pkeys_mu);
          g_pkeys_input = input_;
          g_pkeys_top = top.text;
          std::vector<rime_llm_ngram::Sentence::Word> ws;
          ws.reserve(top.words.size());
          for (const auto &w : top.words) {
            rime_llm_ngram::Sentence::Word x;
            x.word = w.text;
            x.code_end = w.code_end;
            ws.push_back(std::move(x));
          }
          // 每字码偏移（2026-12-13 二版）：词终点精确（beam pend），多字词
          // 内部用 ngram_syll_dp 的**字数约束**切分——不用
          // ngram_syll_vertices：其 lattice 路径枚举在长句上会爆出数千个
          // 非单调边界（首测 off=3586，按 8 提交出乱码文本/码错配）。
          g_pkeys_off.clear();
          g_pkeys_off.push_back(0);
          SyllLookup syl;
          auto live = live_syllabary();
          if (live) {
            syl.set = live.get();
          } else {
            const std::map<std::string, std::string> *tbl = nullptr;
            if (syll_chars_table(&tbl))
              syl.map = tbl;
          }
          size_t prev = 0;
          for (const auto &w : ws) {
            const size_t e = (size_t)w.code_end;
            if (e <= prev || e > input_.size())
              continue;   // 跳过异常词（词终点必为可用边界）
            const int n_ch = (int)utf8_len(w.word);
            if (n_ch > 1 && syl.ok()) {
              std::vector<size_t> lens;
              if (ngram_syll_dp(input_.substr(prev, e - prev), syl, n_ch,
                                &lens) &&
                  (int)lens.size() == n_ch) {
                size_t p2 = prev;
                for (size_t l : lens) {
                  p2 += l;
                  if (p2 > prev && p2 < e)
                    g_pkeys_off.push_back((int)p2);
                }
              }
              // DP 失败（纠错型词）→ 只有词终点可用：数字切进该词时钳到
              // 词起点，安全降级。
            }
            g_pkeys_off.push_back((int)e);
            prev = e;
          }
          g_pkeys_snap_gen = g_pkeys_gen;
          if (g_pkeys_dbg) {
            std::string wd;
            for (const auto &w : ws) {
              wd += w.word;
              wd += '@';
              wd += std::to_string(w.code_end);
              wd += ' ';
            }
            fprintf(stderr,
                    "pkeys: snap gen=%lld top='%s' words=%zu [%s] off=%zu [",
                    g_pkeys_snap_gen, g_pkeys_top.c_str(), ws.size(),
                    wd.c_str(), g_pkeys_off.size());
            for (size_t vi = 0; vi < g_pkeys_off.size() && vi < 40; vi++)
              fprintf(stderr, "%s%d", vi ? "," : "", g_pkeys_off[vi]);
            fprintf(stderr, "%s]\n",
                    g_pkeys_off.size() > 40 ? ",..." : "");
          }
        }
        // 候选 2 标定探针（2026-12-10，RIME_LLM_CE_PROBE=1）：p1/p2、第二句
        // 文本、前缀与终点——step_sim 侧按 code 关联，统计各阈值下第二句
        // 是否就是 gold（精度）与步数收益。
        {
          const char *cp2 = getenv("RIME_LLM_C2_PROBE");
          const char *cp3 = getenv("RIME_LLM_CE_PROBE");
          if ((cp2 && cp2[0] == '1') || (cp3 && cp3[0] == '1')) {
            fprintf(stderr,
                    "c2probe: code=%s p1=%.4f p2=%.4f s2='%s' pfx='%s' "
                    "pe=%d\n",
                    input_.c_str(),
                    beam_res.sentence_p.empty() ? 0.0
                                                : beam_res.sentence_p[0],
                    c2_p2,
                    beam_res.sentences.size() > 1
                        ? beam_res.sentences[1].text.c_str()
                        : "",
                    beam_res.prefix.c_str(), beam_res.prefix_end);
            // 非句子候选池（2026-12-10 用户令：候选 2 的第三种可能）：
            // beam 词边界池（完整全拼、share 降序）前 8——直接放词时用它。
            std::string wp;
            int kw = 0;
            for (const auto &w : beam_res.words) {
              if (kw >= 8) break;
              char wb[128];
              snprintf(wb, sizeof(wb), "%s@%d-%d:%.3f:%d",
                       w.text.c_str(), w.start, w.end, w.share,
                       w.full ? 1 : 0);
              if (!wp.empty()) wp += "|";
              wp += wb;
              kw++;
            }
            fprintf(stderr, "wpool: code=%s %s\n", input_.c_str(),
                    wp.c_str());
          }
        }
      }
    }
  }
  if (!beam_cands.empty()) {
    if (g_sentence_mode && g_sent_engine_order &&
        beam_unpinned && !g_beam_force_pin) {
      // 直通 + 短码同台（12.03-4 定案的直通形态）：不置顶——引擎序保持，
      // beam 文本与引擎候选去重（同文本保持引擎位），引擎没有的 beam 词
      // 追加在引擎候选之后（LLM 组句产出不丢、不扰动引擎序）。引擎
      // sentence 类仍让位（组句由 LLM 承担）。
      std::vector<an<Candidate>> merged;
      merged.reserve(allc.size() + beam_cands.size());
      std::set<std::string> seen(beam_texts);
      for (const auto &c : allc) {
        if (cand_is_sentence(c)) continue;
        seen.insert(c->text());
        merged.push_back(c);
      }
      for (const auto &c : beam_cands)
        if (!seen.count(c->text())) merged.push_back(c);
      allc.swap(merged);
    } else {
      std::vector<an<Candidate>> merged;
      merged.reserve(allc.size() + beam_cands.size());
      for (const auto &c : beam_cands) merged.push_back(c);
      for (const auto &c : allc) {
        if (cand_is_sentence(c)) continue;   // 有 LLM 句时不再显示引擎组句
        if (beam_texts.count(c->text())) continue;
        merged.push_back(c);
      }
      allc.swap(merged);
    }
  } else if (beam_ok) {
    // 不置顶的 LLM 句（短码满覆盖词）：引擎 sentence 仍让位，其余照常
    // 进准入/CE/融合/显示序。
    std::vector<an<Candidate>> kept;
    kept.reserve(allc.size());
    for (const auto &c : allc)
      if (!cand_is_sentence(c)) kept.push_back(c);
    allc.swap(kept);
  }

  // OOV 注入（2026-12-04，仅整句模式）：beam 词边界候选（Chime 词级 piece，
  // 单 piece = 1 token）里挑引擎没有的 (text,span) 追加进 allc——之后走
  // 既有管线：单 token 免费进 CE 窗（CE1 来自 ctx 行，零额外 decode）→
  // 融合 → span 显示序 → 同文本去重。守卫 = share（beam 路径质量占比）+
  // 文本健康 + (text,span)/文本去重；宁缺毋滥，注入 ≤ RIME_LLM_OOV_MAX。
  if (g_sentence_mode && g_oov_on && g_oov_max > 0 && beam_ok &&
      !beam_res.words.empty()) {
    auto oov_text_ok = [](const std::string &t) {
      // 纯 3 字节 UTF-8（BMP CJK/全角）：拒 ASCII 混入与奇异 piece
      if (t.empty() || t.size() % 3 != 0) return false;
      for (unsigned char ch : t)
        if (ch < 0x80) return false;
      return true;
    };
    // 排序：覆盖长度降序 → share 降序 → alpha 降序（OOV 价值按覆盖组织）
    std::vector<const rime_llm_beam::WordCand *> pool;
    pool.reserve(beam_res.words.size());
    for (const auto &w : beam_res.words) pool.push_back(&w);
    std::stable_sort(
        pool.begin(), pool.end(), [](const rime_llm_beam::WordCand *a,
                                     const rime_llm_beam::WordCand *b) {
          const int ca = a->end - a->start, cb = b->end - b->start;
          if (ca != cb) return ca > cb;
          if (a->share != b->share) return a->share > b->share;
          return a->alpha > b->alpha;
        });
    std::set<std::string> have, seen_text;
    for (const auto &c : allc)
      have.insert(c->text() + "\x1f" + std::to_string(c->start()) + "\x1f" +
                  std::to_string(c->end()));
    // 多 piece 拒注门（2026-12-04 晚研究定案）：主导句路径的短语前缀
    // concat（进行各种 ⊂ 进行各种操作…）share≈0.99 顶满所有门，wx1000
    // 实测 664 对注入期望句命中率仅 0.3%——多 piece 词若是 top1 句的
    // 文本前缀 = 片段非词，拒注；真 OOV 词与 top 句不同构（充电宝 vs
    // 充电报）不受影响。单 piece 不受限（人工 类真词保留）。
    const std::string top1 = beam_res.sentences.empty()
                                 ? std::string()
                                 : beam_res.sentences[0].text;
    int injected = 0, span_fail = 0, share_fail = 0, text_fail = 0,
        dup_fail = 0, span_dup = 0, frag_fail = 0;
    std::string dbg;
    // 同 span 注入 ≤2（LM 对同音词排不出真词——chongdianbao 实证 充电宝
    // 排在 充电八/充电拔 之后，靠数量让它进菜单由用户选）；
    std::map<std::string, int> span_inj;
    for (const auto *w : pool) {
      if (injected >= g_oov_max) break;
      // 只注从段首出发的词：引擎候选恒为 [0,k) 前缀 span，去重只在
      // start==0 有意义；中段 span 引擎没有候选、真实 UX 也不可选
      //（提交前缀后段落重启、span 归零）——放过只会注入单字噪声
      //（2026-12-04 扫描实证：民/系/卡 等全被中段放行）。cov≥4 字母
      //（≥2 全拼音节）再挡简拼缩写边的 1–2 字母碎片。
      if (w->start != 0 || w->end - w->start < 4) {
        span_fail++;
        continue;
      }
      if (g_oov_max_cov > 0 && w->end - w->start > g_oov_max_cov) {
        span_fail++;
        continue;
      }
      if (w->share < g_oov_min_share) {
        share_fail++;
        continue;
      }
      if (!oov_text_ok(w->text)) {
        text_fail++;
        continue;
      }
      if (w->pieces >= 2 && top1.size() >= w->text.size() &&
          top1.compare(0, w->text.size(), w->text) == 0) {
        frag_fail++;
        continue;  // 主导句的短语前缀片段（非词）
      }
      if (!seen_text.insert(w->text).second) {
        dup_fail++;
        continue;  // 同文本只注最强档
      }
      const int abs_s = (int)seg_start_ + w->start;
      const int abs_e = (int)seg_start_ + w->end;
      if (abs_s < seg_start_ || abs_e > seg_end_ || abs_e <= abs_s) {
        span_dup++;
        continue;
      }
      std::string key = w->text + "\x1f" + std::to_string(abs_s) + "\x1f" +
                        std::to_string(abs_e);
      if (!have.insert(std::move(key)).second) {
        dup_fail++;
        continue;  // 引擎已有同 (text,span)
      }
      const std::string sin_key = std::to_string(w->start) + "\x1f" +
                                  std::to_string(w->end);
      if (span_inj[sin_key] >= 2) {
        span_dup++;
        continue;
      }
      span_inj[sin_key]++;
      allc.push_back(an<Candidate>(
          new SimpleCandidate("llm_oov", abs_s, abs_e, w->text)));
      char ob[64];
      snprintf(ob, sizeof(ob), "%s@%d-%d:%.3f", w->text.c_str(), w->start,
               w->end, w->share);
      if (!dbg.empty()) dbg += "|";
      dbg += ob;
      injected++;
    }
    if (injected)
      log_msg("oov: inject %d [%s] code=%s", injected, dbg.c_str(),
              input_.c_str());
    else if (!pool.empty())
      log_msg("oov: none code=%s n=%zu s=%d sh=%d t=%d f=%d d=%d sd=%d",
              input_.c_str(), pool.size(), span_fail, share_fail, text_fail,
              frag_fail, dup_fail, span_dup);
  }

  // 2026-12-03：ngram 组句注入块已删（整句模式只保留 LLM beam；旧方案残留
  // ngram_group 键读取端忽略）。beam 候选在上方已注入 allc。

  // 整句模式准入（2026-11-24 用户定案，取代 2026-11-22「满覆盖优先
  // 占满评分窗」）：层1 词频在**等长词 + 子词**里统一取前 max_candidates，
  // 窗内全部真算 CE——与字词模式完全一致（等长 ≠ 概率高）。组句不占窗席、
  // 不参与评分（2026-11-24 phrase-only），显示端只置顶 ngram 序第 1。
  // FM（span 恰为活动段）判定保留给组句覆盖校验与调试 full 标志。
  bool sent_on = g_sentence_mode;
  std::vector<char> is_fm;   // 对齐 allc（sent_on 时有效）
  // 满覆盖层 beam 命中表（协议 v10，2026-12-09 控制台）：(词,start,end) →
  // rank_words 名次（0 基）。直通 + wordrank 排序块填充；最终 C 行延迟到
  // 排序后发送时复用（whit/wrank）。空 = 无命中/未启用。
  std::unordered_map<std::string, int> sent_wrank;
  // 直通分支的 L/B/C/U 调试行延迟到最终候选序之后再发（2026-12-09 修：
  // 原先在合并后立即发 → 控制台序 ≠ 菜单序，且看不到 wordrank/用户词频
  // 证据）。此标记 = 本窗需要在 Collect 末尾补发调试行。
  bool passthrough_live = false;
  // W flags（协议 v10）：本窗真正跑了满覆盖层 beam 排序 / beam 用户词频
  // 有命中 → flags 追加 wr / uf（研究侧可按窗口筛样本）。
  bool w_wordrank = false;
  bool w_uf_hit = false;
  if (sent_on) {
    is_fm.resize(allc.size(), 0);
    for (size_t i = 0; i < allc.size(); i++)
      is_fm[i] = (allc[i]->start() == seg_start_ &&
                  allc[i]->end() == seg_end_) ? 1 : 0;
  }

  // 语料 W 事件（2026-11-17）：一次满码尝试一条，含 skip 原因。
  // 只在 enabled + code_pattern 匹配时进入 Collect（Apply 已筛），
  // 部分输入码不会到这里，避免每键落一行。
  std::string wctx = normalize_ctx(ctx_);
  std::string wid = new_event_id("W", g_user_tick);
  std::vector<std::string> window_vec;
  bool w_written = false;
  std::string wstatus = "ok";
  std::string wskip;
  bool prep_hit = false;  // 上文 KV 预解码命中（调试 L 行"预解"列）
  // 本窗 CE 评分垫了「。」锚（函数级作用域：评分块快照在此置位，末尾
  // W flags 写 anchor 要用，2026-11-28）
  bool w_ctx_anchored = false;
  // 无上文（2026-11-24 用户定案）：CE 不可算，但整句模式下前缀确认照常
  // ——融合分按剩余项（β·log1p(eff) + log(uni+1) + CE 偏置）计算。
  // Apply 已保证：只有整句模式 + 前缀确认 + 组句都开且 code≥4 码时才放行
  // 到这里的空 ctx；ctx 里已含组合区已确认前缀（上一条 phrase 就是"临时
  // 上文"，确认后 ctx 非空、自动回到完整 CE 融合）。函数级作用域（末尾
  // W flags 写 nofreq 要用）。
  bool freq_only = false;

  // 异步基建收割点（2026-11-22）：每次 Collect 先收割最近完成的异步评分
  //（回填缓存 + 挂账补写）——同指纹重复 query（翻页/候选窗重建）即命中
  // 0 LLM。收割与本次 query 自身的指纹无关（收割的是历史任务成果）。
  async_harvest();

  if (sent_on && g_sent_engine_order) {
    // ═══ 整句引擎原生直通（2026-12-06 用户定案）═══
    // beam 组句 + 自信前缀已完成置顶合并（allc = beam 候选 + 引擎原序其余
    // 候选）；无层1 词频、无准入窗切分、无 CE 评分、无融合分排序、无 span
    // 显示序重排——候选按引擎原序原范围整体透传（candidates_ 全量，tail
    // 空）。W 行 flags=nofreq（研究侧剔 CE 算术）。S|engine_order 供调试
    // 窗识别。字词模式与本分支无关（sent_on=false 走原准入/评分管线）。
    for (size_t i = 0; i < allc.size(); i++)
      candidates_.push_back(allc[i]);
    window_vec = texts_of(candidates_, 20);
    freq_only = true;   // 末尾 W flags = nofreq
    live_send(std::string("S|") + now_hms() + "|engine_order|" +
              live_esc(input_) + "|" + src_);
    // 调试可观测性（2026-12-07 用户报障修复 / 2026-12-09 重做）：
    // L/B/C/U 行一律**延迟到最终候选序之后**发送（见 Collect 末尾的
    // passthrough_live 块）——原实现此处按合并序（engine 原序）立即发 C，
    // 满覆盖层 beam 排序后菜单序改变 → 控制台行序 ≠ 候选框序，且 wordrank
    // 命中/用户词频证据当时尚未算出来。此处只置标记。
    passthrough_live = g_debug_fusion;
  } else if (allc.size() >= 2 && g_loaded.load()) {
    // CE 偏置表：融合段共用一次读取（有符号，不参与
    // 窗口准入）；无文件 = 休眠。
    cb_on = ce_bias_table(&cb_tbl);
    ce_share_table(&share_tbl);   // 字-音节 CE 偏置（按方案缓存）
    std::vector<size_t> idx(allc.size());
    std::vector<double> s1(allc.size());
    for (size_t i = 0; i < allc.size(); i++) {
      idx[i] = i;
      // 词码对记账（2026-11-13）: eff/uni 查询键 = (候选, span 切片码)
      // ——2026-11-27 两级回退第一步：键与账本存储键 (词, 词段码) 同构
      // （整句模式旧键整段码命中 0.2–1.4%）；miss 由 user_freq_eff /
      // user_unigram_term 内部走词级聚合回退（A/B RIME_LLM_FREQ_AGG=0）。
      const std::string qc = cand_query_code(allc[i], input_, seg_start_);
      s1[i] = g_freq_beta * std::log(1.0 + user_freq_eff(allc[i]->text(), qc)) +
              user_unigram_term(allc[i]->text(), qc);
    }
    std::stable_sort(idx.begin(), idx.end(),
                     [&s1](size_t a, size_t b) { return s1[a] > s1[b]; });
    // 2026-12-10 用户令：准入 = 层 1 序前 20 个候选（每步最多 20 行 decode，
    // CE2+CE3 两步；CE1 来自 ctx 根行免费），**再补上所有「CE 免费」的候选**：
    // 候选的 token 前缀若全部落在前 N 个候选已 decode 的行集合里（或本身
    // 1 token），它的 CE 不需要任何额外 decode → 同样进窗参与融合排序。
    // 免费属性由 token 前缀集合结构判定，评分端不会多 decode 一行。
    // 整句模式：引擎自带 sentence 候选不占 CE 席（候选 1 由 LLM 句承担）。
    const size_t n_ce = (size_t)(g_ce_cands > 0 ? g_ce_cands : 10);
    // 窗口准入（2026-11-24 统一口径）：层1 词频在等长词+子词里统一取前
    // 预算进窗（与字词模式一致）。组句不占窗席、不评分，也不进 tail——
    // 它们由显示端单独置顶。**只排除显示置顶的那 1 条**（2026-11-24 真机
    // 报障：旧实现按 top-20 全部文本排除，与组句同名的引擎候选整条消失）。
    // 2026-11-30 修：排除的必须是**满覆盖注入**（gen_disp_text）——旧口径
    // 用 gen_texts[0]（含半句），jintiantq 的半句「今天」会被吞掉（既被抬到
    // 首位、又从窗口/tail 消失）；半句只用于前缀概率，不得占句子槽。
    const std::string gen_show = gen_disp_text;
    {
      // token 化收集池一次（≤64 条；与评分端口径一致，空文本按 1 个 0 处理）
      std::vector<std::vector<llama_token>> pool_toks(allc.size());
      for (size_t i = 0; i < allc.size(); i++)
        pool_toks[i] = tokenize(allc[i]->text().c_str());
      std::vector<bool> in_win(allc.size(), false);
      size_t n_win = 0;
      for (size_t k = 0; k < idx.size() && n_win < n_ce; k++) {
        size_t c = idx[k];
        if (!gen_show.empty() && allc[c]->text() == gen_show) {
          log_msg("admit: EXCL gen_show '%s'", allc[c]->text().c_str());
          continue;
        }
        if (beam_texts.count(allc[c]->text())) {
          log_msg("admit: EXCL beam_texts '%s'", allc[c]->text().c_str());
          continue;   // LLM 句/前缀固定置顶，不参与 CE
        }
        if (sent_on && cand_is_sentence(allc[c])) {
          log_msg("admit: EXCL sentence '%s'", allc[c]->text().c_str());
          continue;
        }
        in_win[c] = true;
        n_win++;
      }
      // 前 N 个候选会 decode 的前缀行（长度 1..3；行 d 预测第 d+1 个 token）
      std::set<std::vector<llama_token>> rows;
      for (size_t c = 0; c < allc.size(); c++) {
        if (!in_win[c])
          continue;
        const auto &t = pool_toks[c];
        for (size_t d = 1; d < t.size() && d < 4; d++)
          rows.insert(std::vector<llama_token>(t.begin(), t.begin() + d));
      }
      // 免费候选：1 token（CE1 来自 ctx 行）或所有所需前缀行都已存在
      for (size_t k = 0; k < idx.size(); k++) {
        size_t c = idx[k];
        if (in_win[c])
          continue;
        if (!gen_show.empty() && allc[c]->text() == gen_show)
          continue;
        if (beam_texts.count(allc[c]->text()))
          continue;
        if (sent_on && cand_is_sentence(allc[c]))
          continue;
        const auto &t = pool_toks[c];
        if (t.empty())
          continue;
        bool free = true;
        for (size_t d = 1; d < t.size() && d < 4; d++) {
          if (!rows.count(std::vector<llama_token>(t.begin(), t.begin() + d))) {
            free = false;
            break;
          }
        }
        if (free)
          in_win[c] = true;
      }
      // 引擎序保底（2026-12-05 层1 衰减实证后加）：引擎首位非 sentence/
      // completion 候选必进评分窗。层1 eff 400s 时间常数 35 分钟衰到 ≈0
      //（真机实测 我 eff1.9@11:51 → ≈0@16:12），s1 序会让新提交的错词
      //（握 eff=1 → s1≈10）把久未打的高频词挤出前 N——空席外的免费通道
      // 只救 1-token 候选，多 token 首选仍会沉尾。窗满即超员 1 席
      //（与免费候选一样是软预算；CE 行多为共享前缀，增量 decode ≈0）。
      // CE 算出后引擎首选的排序交给 CE（我 vs 握 的 case CE 完胜）。
      if (!engine_vec.empty() && !engine_vec[0].empty()) {
        for (size_t c = 0; c < allc.size(); c++) {
          if (allc[c]->text() != engine_vec[0])
            continue;
          if (beam_texts.count(allc[c]->text()))
            break;   // 置顶候选已在窗前，无需保底
          if (sent_on && cand_is_sentence(allc[c]))
            continue;   // 同文本的 sentence 包装跳过（找普通词条）
          if (cand_is_completion(allc[c]))
            continue;
          if (!in_win[c]) {
            in_win[c] = true;
            log_msg("admit: ENG-TOP '%s' 保底进窗", allc[c]->text().c_str());
          }
          break;
        }
      }
      for (size_t k = 0; k < idx.size(); k++) {
        size_t c = idx[k];
        if (beam_texts.count(allc[c]->text())) {
          log_msg("admit: TAIL-EXCL beam_texts '%s'",
                  allc[c]->text().c_str());
          continue;   // 置顶候选不进窗/尾块（显示端单独拼在最前）
        }
        if (in_win[c]) {
          candidates_.push_back(allc[c]);
          s1_head.push_back(s1[c]);
          win_fm.push_back(sent_on ? is_fm[c] : (char)0);
        } else if (gen_show.empty() || allc[c]->text() != gen_show) {
          tail.push_back(allc[c]);   // 窗外候选：层1 序透传
        }
      }
      // 诊断（2026-12-05 吞候选调查）：层1 前 12 的 idx 序与 s1 分
      {
        std::string dbg = "admit: idx12 =";
        for (size_t k = 0; k < idx.size() && k < 12; k++) {
          char b[96];
          snprintf(b, sizeof(b), " %s(%.2f)", allc[idx[k]]->text().c_str(),
                   k < s1.size() ? s1[idx[k]] : -999.0);
          dbg += b;
        }
        log_msg("%s", dbg.c_str());
      }
    }
    // 语料 W 的 window 字段 = 层1/TCS 准入后、重排前的评分窗（原序）。
    window_vec = texts_of(candidates_, 20);
  } else {
    // 未加载/单候选: 引擎原序（行为与两层之前一致）
    const char* reason =
        allc.size() < 2 ? "few_candidates" : not_ready_reason();
    live_send(std::string("S|") + now_hms() + "|" + reason + "|" +
              live_esc(input_) + "|" + src_);
    for (size_t i = 0; i < allc.size(); i++) {
      if (i < (size_t)(g_ce_cands > 0 ? g_ce_cands : 10))
        candidates_.push_back(allc[i]);
      else
        tail.push_back(allc[i]);
    }
    window_vec = texts_of(candidates_, 20);
    write_w(wid, src_, input_, wctx, engine_vec, window_vec, {}, g_user_tick,
            "skip", reason, false, "");
    w_written = true;
  }

  // 满覆盖准入后窗不足 2 个（不足即空着的极端形态）：无重排意义、整窗跳过
  // 评分——显式发 S 事件（此前该路径静默，调试窗口对此窗零输出）。
  // skip 名沿用 full_len_lt2（语料解析兼容）。
  if (sent_on && candidates_.size() < 2 && allc.size() >= 2) {
    live_send(std::string("S|") + now_hms() + "|full_len_lt2|" +
              live_esc(input_) + "|" + src_);
    write_w(wid, src_, input_, wctx, engine_vec, window_vec, {}, g_user_tick,
            "skip", "full_len_lt2", false, "");
    w_written = true;
  }

  if (candidates_.size() >= 2 && g_loaded.load() &&
      !(sent_on && g_sent_engine_order)) {
    // rerank with LLM (ctx_ computed by LlmFilter::Apply: TSF context
    // text, or commit history fallback when TSF is unavailable)
    std::string ctx = normalize_ctx(ctx_);
    // 统一规则（2026-12-04）：n0/1 字 → ["。」（ctx_ids_with_conf unified
    // 分支），CE 照算——不再 freq_only。
    freq_only = ctx.empty() && !g_ctx_unified;

    // reset 代次（编辑键/切窗）：只用于调试事件（插件版由 processor 在编辑键
    // 回调记 reset 行；源码版无 lua 层，在下次 Collect 见到代次变化时补记，
    // 首见不记免启动噪音）。评分缓存已删，此处不再失效任何状态。
    int gen = 0;
    if (const RimeApi *api = rime_get_api())
      if (api->context_reset_generation)
        gen = api->context_reset_generation();
    if (gen != s_seen_gen) {
      if (g_debug_fusion && s_seen_gen != -1)
        live_send(std::string("R|") + now_hms() + "|代次 " +
                  std::to_string(s_seen_gen) + "→" + std::to_string(gen) +
                  " (编辑键/切窗)");
      s_seen_gen = gen;
    }

    double ev_ms = 0;
    std::vector<int> order;                     // candidate indices, score desc
    std::vector<double> score_of(candidates_.size(), 0.0);  // 词频融合重放用
    std::vector<char> has_score(candidates_.size(), 0);
    std::vector<std::array<double, 5>> ce3_of(  // CE 五分量原始值（调试展开
        candidates_.size(), {NAN, NAN, NAN, NAN, NAN});  // c1..c4+尾长项）

    std::vector<char> dbg_full(candidates_.size(), 0);

    // 候选 token 边界段显（协议 v7，"词"列 标志→单token原样 / cmak→cm/ak）：
    // 与 candidates_ 对齐；只在下方 token 化处填（ctx 不足/评分跳过时留空
    // → 查看器显示原词）
    std::vector<std::string> seg_of(candidates_.size());

    // 推理用上文尾部文本（协议 v4，调试窗口灰显；快照路径从 snap 读）
    std::string ctx_used;
    // 句子 CE 明细（协议 v8 T 行）：snap 在下方嵌套块内声明，这里提升到
    // 块作用域以便块外调试发射（L 后逐句 T 行）使用。
    std::vector<std::string> sent_seg_list;
    std::vector<double> sent_sum_list;
    std::vector<std::string> sent_tok_list;
    std::vector<char> sent_sel_list;
    {
      // 增量前缀窗口（2026-12-02）：应用上文（不含组合区）由 win_ids_for
      // 维护（锚+追加，cap=32），组合区已确认前缀单独完整追加；ctx_probe
      // 就是评分实际使用的 ids（含「。」锚），在引擎线程算好交给 worker。
      std::string conf;
      if (g_prefix_confirm && engine_ && engine_->context())
        conf = normalize_ctx(ConfirmedPrefixText(engine_->context()));
      std::string app_ctx = ctx;
      if (!conf.empty() && app_ctx.size() >= conf.size() &&
          app_ctx.compare(app_ctx.size() - conf.size(), conf.size(), conf) == 0)
        app_ctx.resize(app_ctx.size() - conf.size());
      bool ctx_anchored = false;
      std::vector<llama_token> ctx_probe =
          ctx_ids_with_conf(app_ctx, conf, &ctx_anchored, &ctx_used);
      if (freq_only) {
        // 无上文：CE 不可算 → 融合只剩词频剩余项（β·log1p(eff) +
        // log(uni+1) + CE 偏置）。order 先置层1 序（identity），下方
        // 融合块按 fused 重排；W 记 flags=nofreq（status=ok）。
        order.resize(candidates_.size());
        for (size_t i = 0; i < order.size(); i++) order[i] = (int)i;
        live_send(std::string("S|") + now_hms() + "|freq_only|" +
                  live_esc(input_) + "|" + src_);
      } else if ((int)ctx_probe.size() >= g_min_tokens) {
        // ═══ 评分三路径（2026-11-22 异步基建）═══
        // 指纹 = 归一化上文 \x1f 候选 \x1e 拼接（2026-11-23 再追加子词
        // 清单 \x1d——复用分与候选集同快照；与插件版同构；上下文/候选变化
        // 自然失效，无需失效链）。①缓存命中（同指纹重复 query，0 LLM）
        // ②字词模式 submit+wait（immediate 跳去抖 + 250ms 上限）
        // ③整句模式 submit+wait（immediate + 短预算 g_sentence_wait_ms，
        //   2026-11-23 修：原"投递即走"使 LLM 结果上不了屏）；超时回落
        //   挂账 pending，由后续 Collect 收割回填。
        std::vector<std::string> cand_texts;
        cand_texts.reserve(candidates_.size());
        for (size_t ci = 0; ci < candidates_.size(); ci++)
          cand_texts.push_back(candidates_[ci]->text());
        // 窗口评分口径 = 3-token（2026-11-24 统一窗口后恒为 3-token：
        // 等长词与子词同池比较，必须同口径；组句不再参与评分——phrase-only
        // 定案，组句只提供文本与"自信前缀"概率）。
        // 句子 CE（2026-11-30，分支 B）：满覆盖组句与词级同任务评。
        std::vector<std::string> sent_src;
        if (sent_ce_on) {
          // 固定 top-3（2026-12-01 用户定案）：4 音节以下不启动 ngram 组句
          // （min_syllables=5），旧「短码 5 句」的触发窗口极短；且 3 句实测
          // 也可能 ~80ms，叠上词级 CE 偶发卡顿。统一 3 句，守住 150ms 预算。
          const size_t cap = 3;
          for (size_t gi = 0; gi < gen_fulls.size() && gi < cap; gi++)
            sent_src.push_back(gen_fulls[gi].text);
        }
        std::string fp = async_fingerprint(ctx, cand_texts, {}, sent_src);

        AsyncRes snap;
        bool have_snap = false;
        auto cit = g_async_cache.find(fp);
        if (cit != g_async_cache.end()) {
          if (async_res_usable(cit->second)) {
            snap = cit->second;
            have_snap = true;
          } else {
            g_async_cache.erase(cit);  // 半残快照：弃用（同指纹可重新评分）
          }
        }
        // 同指纹任务已在飞（挂账中）：不重复投递——连打时每键覆盖任务槽
        // 会让评分永远算不完。继续显示层 1 序，等结果落地后由刷新链/
        // 下一次 Collect 收割上屏。
        const bool inflight = !have_snap && g_async_pending.count(fp) > 0;
        if (!have_snap && !inflight) {
          // immediate：窗口 3-token 在键预算内（150ms）完成即上屏
          std::string sfp =
              async_submit(ctx, cand_texts, {}, true, sent_src, ctx_probe,
                           ctx_anchored, ctx_used, 3,
                           beam_res.paths, hand);
          if (sfp.empty()) {
            wstatus = "skip";
            wskip = "async_failed";  // 任务不成立（理论上文/窗已过守卫）
            live_send(std::string("S|") + now_hms() + "|async_failed|" +
                      live_esc(input_) + "|" + src_);
          } else {
            AsyncRes res;
            const int wait_ms = sent_on ? g_sentence_wait_ms : 250;
            if (async_wait(sfp, wait_ms, res)) {
              if (async_res_usable(res)) {
                g_async_cache[sfp] = res;
                if (g_async_cache.size() > 16)
                  g_async_cache.clear();
                snap = res;
                have_snap = true;
              } else {
                // 半残窗（2026-12-05）：整窗 skip 透传，不写 ok
                wstatus = "skip";
                wskip = "score_failed";
                live_send(std::string("S|") + now_hms() + "|score_failed|" +
                          live_esc(input_) + "|" + src_);
              }
            } else if (sent_on) {
              // 整句模式预算内未完成：回退挂账 pending（本轮层 1 序），
              // 评分结果由后续 Collect 的收割点补写语料（W ok /
              // flags=async + P 行），同指纹重查可命中缓存。
              AsyncPending pend;
              pend.wid = wid;
              pend.code = input_;
              pend.wctx = wctx;
              pend.engine_vec = engine_vec;
              pend.window_vec = window_vec;
              pend.qcode_vec.reserve(window_vec.size());
              for (size_t wi = 0; wi < window_vec.size(); wi++)
                pend.qcode_vec.push_back(
                    wi < candidates_.size()
                        ? cand_query_code(candidates_[wi], input_, seg_start_)
                        : input_);
              pend.share_vec.reserve(window_vec.size());
              for (size_t wi = 0; wi < window_vec.size(); wi++) {
                double sd = 0.0;
                if (share_tbl && wi < candidates_.size())
                  sd = ce_share_delta(*share_tbl,
                                      candidates_[wi]->text(),
                                      candidates_[wi]->start(),
                                      candidates_[wi]->end(), input_,
                                      seg_start_);
                pend.share_vec.push_back(sd);
              }
              pend.tick = g_user_tick;
              pend.src = src_;
              pend.sent_on = true;
              g_async_pending[sfp] = pend;
              if (g_async_pending.size() > 32)
                g_async_pending.clear();
              wstatus = "skip";
              wskip = "async_pending";
              live_send(std::string("S|") + now_hms() + "|async_pending|" +
                        live_esc(input_) + "|" + src_);
            } else {
              // 字词模式：同步等待评分完成（等价既有同步评分——当前词
              // 重排零回归；wait 超时 = skip，评分线程继续跑完发布，
              // 后续 Collect 可经收割点回收进缓存）
              wstatus = "skip";
              wskip = "async_timeout";
              live_send(std::string("S|") + now_hms() + "|async_timeout|" +
                        live_esc(input_) + "|" + src_);
            }
          }
        } else if (inflight) {
          wstatus = "skip";
          wskip = "async_pending";
          live_send(std::string("S|") + now_hms() + "|async_pending|" +
                    live_esc(input_) + "|" + src_);
        }

        if (have_snap && snap.scores.size() == candidates_.size() &&
            snap.cand_texts.size() == candidates_.size()) {
          ev_ms = snap.ev_ms;
          prep_hit = snap.prep_hit;
          ctx_used = snap.ctx_used;
          w_ctx_anchored = snap.ctx_anchored;
          // ═══ 句子 CE 显示重排（2026-11-30，分支 B）═══
          // 只在满覆盖组句里取 sum_ce 最小的一条置顶；前缀确认链不动。
          // 无 sent（超时/关开关/旧路径）→ 保持 ngram 序第 1。
          if (sent_ce_on && gen_fulls.size() >= 2 && !snap.sent_sums.empty()) {
            const rime_llm_ngram::Sentence *best = nullptr;
            double bv = 0;
            for (const auto &f : gen_fulls) {
              for (size_t k = 0; k < snap.sent_texts.size() &&
                                 k < snap.sent_sums.size(); k++) {
                if (snap.sent_texts[k] != f.text)
                  continue;
                double v = snap.sent_sums[k];
                if (v > 0 && (!best || v < bv)) {
                  best = &f;
                  bv = v;
                }
              }
            }
            if (best && best->text != gen_disp_text) {
              for (auto &c : allc) {
                if (c->text() != gen_disp_text)
                  continue;
                if (ngram_syll_on()) {
                  std::vector<size_t> vts;
                  ngram_syll_vertices(input_, best->words, nullptr, &vts);
                  std::string pre = ngram_preedit(engine_, input_, vts);
                  c = New<NgramGroupPhrase>(seg_start_, seg_end_, best->text,
                                            pre, std::move(vts));
                } else {
                  c = an<Candidate>(new SimpleCandidate(
                      "ngram_group", seg_start_, seg_end_, best->text));
                }
                break;
              }
              gen_disp_text = best->text;
              if (!g_ng_paths.empty()) {
                NgPathRec rec;
                rec.text = best->text;
                rec.code = input_;
                for (const auto &w : best->words)
                  rec.words.emplace_back(w.word, w.code_end);
                g_ng_paths.back() = std::move(rec);
              }
              log_msg("sent_ce: pick '%s' sum=%.3f", best->text.c_str(), bv);
            }
          }
          // 协议 v8：句子 CE 明细落到块作用域（gen_disp_text 已是最终显示句）
          sent_seg_list.clear();
          sent_sum_list.clear();
          sent_tok_list.clear();
          sent_sel_list.clear();
          for (size_t k = 0; k < snap.sent_texts.size() &&
                             k < snap.sent_sums.size(); k++) {
            std::string scsv;
            if (k < snap.sent_tok_ce.size())
              for (size_t j = 0; j < snap.sent_tok_ce[k].size(); j++) {
                if (j) scsv += ',';
                scsv += live_num(snap.sent_tok_ce[k][j]);
              }
            sent_sum_list.push_back(snap.sent_sums[k]);
            sent_seg_list.push_back(k < snap.sent_segs.size()
                                        ? snap.sent_segs[k] : std::string());
            sent_tok_list.push_back(std::move(scsv));
            sent_sel_list.push_back(snap.sent_texts[k] == gen_disp_text ? 1 : 0);
          }
          // 2026-11-24：按**文本**映射（指纹顺序无关，候选序会随融合变化）
          std::map<std::string, size_t> sidx;
          for (size_t k = 0; k < snap.cand_texts.size(); k++)
            sidx.emplace(snap.cand_texts[k], k);
          for (size_t i = 0; i < candidates_.size(); i++) {
            auto it = sidx.find(candidates_[i]->text());
            if (it == sidx.end()) {
              score_of[i] = -1e10;
              has_score[i] = false;
              ce3_of[i] = std::array<double, 5>{NAN, NAN, NAN, NAN, NAN};
              continue;
            }
            const size_t k = it->second;
            score_of[i] = snap.scores[k];
            has_score[i] = snap.scores[k] > -1e9;
            ce3_of[i] = snap.ce3.size() == snap.scores.size()
                            ? snap.ce3[k]
                            : std::array<double, 5>{NAN, NAN, NAN, NAN, NAN};
            if (k < snap.segs.size())
              seg_of[i] = snap.segs[k];
          }
          std::vector<int> ord(candidates_.size());
          for (size_t i = 0; i < ord.size(); i++)
            ord[i] = (int)i;
          std::stable_sort(ord.begin(), ord.end(), [&](int a, int b) {
            return score_of[(size_t)a] > score_of[(size_t)b];
          });
          order = std::move(ord);
        } else if (have_snap) {
          // 快照长度失配（防御，正常不可达——fp 绑定同候选集）
          wstatus = "skip";
          wskip = "score_failed";
          live_send(std::string("S|") + now_hms() + "|score_failed|" +
                    live_esc(input_) + "|" + src_);
          debug_write_raw(wid + "|X|scope=score|msg=scores length mismatch",
                          false);
        }
      } else {
        wstatus = "skip";
        wskip = "ctx_short";
        live_send(std::string("S|") + now_hms() + "|ctx_short|" +
                  live_esc(input_) + "|" + src_);
        debug_write_raw(wid + "|X|scope=ctx|msg=ctx_tokens=" +
                            std::to_string((int)ctx_probe.size()) +
                            " min=" + std::to_string(g_min_tokens),
                        false);
      }
    }

    // CE 序名次 (诊断): 此刻 order = 评分序 (缓存命中 = 缓存的评分序)
    std::vector<int> ce_rank(candidates_.size(), 0);
    for (size_t k = 0; k < order.size(); k++)
      ce_rank[(size_t)order[k]] = (int)k + 1;

    // 对数词频融合 (freq_beta, 2026-09-02; 词频 Rime 时间衰减 2026-08-21):
    // fused = score + β·log(1+eff)。score = 原始 LLM 分 (−CE, 对数概率域),
    // eff = librime algo::formula_d 指数衰减计数 (τ=800 tick, tick=每词提交
    // +1, 引擎调频同源) — 近期常打的词权重高, 久未使用的自动消退。
    // 对数域加法 = 词频无上限: 强个人高频词可翻盘 CE 分差 (工业输入法通行
    // 结构, 替代旧凸组合 (1-w)·minmax+w·eff/(eff+k) 的结构性封顶)。
    // β=1.5 标定 (本机打字真实候选窗回放, 事前 eff 口径): 真实窗子集
    // β∈[1,2] 平台 +0.38pp, 大 β 为标签偏好假象; 改错数随 β 单调下降
    // (高频首选获自保护)。失败哨兵/缺分不参与融合, 保序排尾。
    // 应用于评分/缓存顺序之上、两码整句段之前 (与插件版一致);
    // 缓存只存分数序, 融合每次按当前衰减重放。稳定排序保同分原序 (CE 序)。
    // 融合分叠加 CE 偏置（有符号：负=降噪 / 正=抬分，fade 一视同仁；
    // 2026-11-21 解耦后无正分——固定候选归 pin_filter.lua 全局重排）。
    // debug.txt 行尾 修正%+g，C 行尾追加 sdelta（与插件版一致）。
    std::vector<double> fused_of(candidates_.size(), -1e308);
    std::vector<double> pen_of(candidates_.size(), 0.0);  // A5 惩罚（debug q 列）
    if (order.size() > 1) {
      // 无 CE 分候选的融合（2026-11-13 用户定案，取代"回退后两项和"）:
      // CE 取窗内已算 CE 的**最低分**（score = −CE 负值域，最低分 = 最差
      // 证据 → 该候选排到窗底但保留与层1 的正常耦合）。旧语义（融合=层1
      // 分）会让无 CE 候选以 S1=0 压过全部负分候选跳首选——aki 实况窗
      // 两例实证。触发器随时代更替：当年 = tokenizer 打不出「𬤊」（2026-
      // 11-15 llama 升级后已可表示——2026-11-21 全词典 8133 单字核查，
      // 99.7% 单 token、余 24 字 2 token，无一不可表示）；现在 = 评分批
      // 次 decode 失败的逐候选哨兵分（score_batch step2/3 失败路径 +
      // 失败自愈）。全窗无有效 CE 时回退层1 分（加 0）。
      double min_valid = 1e308;
      for (int i : order)
        if (has_score[i] && score_of[i] < min_valid)
          min_valid = score_of[i];
      // A5（2026-11-27）：匹配可信度惩罚 δ 强度与方案反查表一次性备好
      const double cred_dlt = cred_delta();
      const std::string cred_sid = (engine_ && engine_->schema())
                                       ? engine_->schema()->schema_id()
                                       : std::string();
      std::vector<std::pair<double, int>> fused;  // (total, idx)
      fused.reserve(order.size());
      for (int i : order) {
        double t;
        if (has_score[i]) {
          const std::string qc =
              cand_query_code(candidates_[i], input_, seg_start_);
          t = score_of[i] +
              g_freq_beta * std::log(1.0 + user_freq_eff(
                                  candidates_[i]->text(), qc)) +
              user_unigram_term(candidates_[i]->text(), qc);
          // A5 匹配可信度惩罚（≤0；多字、有 CE 生效——单字 = T1 管辖不双罚，
          // 无 CE 分支不叠，与 CE 偏置同门）
          if (cred_dlt > 0.0)
            pen_of[(size_t)i] = cand_cred_penalty(candidates_[i], qc, cred_sid);
          t += cred_dlt * pen_of[(size_t)i];
        } else {
          double s1v = i < s1_head.size() ? s1_head[i] : -1e308;
          t = s1v + (min_valid < 1e308 ? min_valid : 0.0);
        }
        // CE 偏置（有符号；正负都照加，fade 一视同仁）。
        // **只对已算 CE 的候选生效**（2026-11-24 用户定案）：CE 偏置修的是
        // CE 的系统性偏差，无 CE 分（评分失败/无上文 freq_only）时无从修，
        // 加了反而凭空改词频序。
        if (cb_on && has_score[i]) {
          double d = ce_bias_delta(cb_tbl, candidates_[i]->text(), input_);
          if (d != 0.0)
            t += d;
        }
        // 字-音节 CE 偏置（T1 = log P(读音|字)，λ=1）：单字候选按输入码
        // 对应的读音占比打折；同样只在已算 CE 时生效。
        if (share_tbl && has_score[i]) {
          double sd = ce_share_delta(*share_tbl, candidates_[i]->text(),
                                     candidates_[i]->start(),
                                     candidates_[i]->end(), input_,
                                     seg_start_);
          if (sd != 0.0)
            t += sd;
        }
        fused_of[i] = t;
        fused.emplace_back(t, i);
      }
      std::stable_sort(fused.begin(), fused.end(),
                       [](const std::pair<double, int> &a,
                          const std::pair<double, int> &b) {
                         return a.first > b.first;
                       });
      order.clear();
      for (auto &x : fused)
        order.push_back(x.second);
    }

    // ═══ 前缀软确认：合并单一路线（2026-11-24 定案）═══
    // 组句给文本（top-20 按 lead 分组 softmax，P(lead) ≥ 0.95）∧ 该文本是
    // 窗口融合序第 1（span 对齐、文本一致）→ 挂起。窗口路径 A（margin）与
    // 句级 CE 序分支退役：融合序位次本身就是 CE(+词频) 的全序比较，再叠
    // margin 净收益反降（研究库）；θ 与单字倍数不需要。组句返回空（码切在
    // 音节中间，占 39.5%）的窗不再自动确认。**守卫 = 音节单位**（2026-11-24
    // 标定 + 真机定案）：确认后**剩余 ≥2 音节**（单字 lead 的"余 1 例外"
    // 已退役——`xiazai` 在 xia 确认「下」会把 2 字词拆成单字+单字）——组句
    // 句子字数 = 音节数，码数在简拼/双拼/混拼下不是通用单位。链式确认逐次
    // 重新判门（下一次刷新/Collect 在更短的码上重算，不沿用旧 pending）。
    // **绝对置信度门（2026-11-25 研究定案）**：**有效上文 <4 字 → 一律
    // 不确认**（12,000 句实测：0/1/2/3 字精度 90.9/98.2/99.0/99.3%，显著
    // 低于 ≥4 字的 99.8%）；≥4 字 → 窗口第 1 候选的首 token CE ≤
    // g_prefix_ce1；CE 未就绪 → 不确认。g_prefix_ce1=0 关闭整块
    // （回到 2026-11-24 行为；环境变量 A/B）。
    if (g_debug_fusion && !gen_texts.empty())
      log_error("pfx: enter gen=%zu order=%zu", gen_texts.size(),
                order.size());
    if (g_prefix_dyn) {
      // ═══ 候选侧动态前缀（2026-12-01）═══
      // 研究口径：eval/calib/prefix_dyn_gate.py（big 单域、原生 sentence、
      // MNN CE、59 特征）。候选 t = 窗口内 start==段首、收在段内的精确候选
      // （排除 sentence/completion，L≥2 且剩余 ≥2 音节）；q = P(真值以 t
      // 开头)；决策 = q ≥ τ 的候选里取最长（同长取 q 大）。**不看 CE 序**
      // （CE 求和偏短词）。CE 序只作为特征（t_rank_ce / ss12 / wm）。
      if (g_prefix_confirm && g_sentence_mode && !gen_texts.empty() &&
          !order.empty()) {
        double gmx = -1e308;
        for (const auto &t : gen_texts) {
          auto it = gen_info.find(t);
          if (it != gen_info.end() && it->second.score > gmx)
            gmx = it->second.score;
        }
        if (gmx > -1e307) {
          double gtot = 0.0;
          size_t max_sent = 0;
          std::set<std::string> lead_set;
          for (const auto &t : gen_texts) {
            auto it = gen_info.find(t);
            if (it == gen_info.end()) continue;
            gtot += std::exp(it->second.score - gmx);
            max_sent = (std::max)(max_sent, utf8_len(t));
            if (!it->second.lead.empty()) lead_set.insert(it->second.lead);
          }
          auto ce_sum_of = [&](size_t ci, int *ntok) {
            double s = 0.0;
            int nt = 0;
            for (int k = 0; k < 3; k++) {
              double c = ce3_of[ci][(size_t)k];
              if (c == c && c > -1e8) {
                s += kCeW[k] * c;
                nt++;
              }
            }
            *ntok = nt;
            return s;
          };
          std::vector<std::pair<double, size_t>> ceord;
          for (int oi : order) {
            size_t ci = (size_t)oi;
            if (!has_score[ci] || ci >= ce3_of.size()) continue;
            int nt = 0;
            double cs = ce_sum_of(ci, &nt);
            if (nt > 0) ceord.emplace_back(cs, ci);
          }
          std::stable_sort(ceord.begin(), ceord.end(),
                           [](const std::pair<double, size_t> &a,
                              const std::pair<double, size_t> &b) {
                             return a.first < b.first;
                           });
          std::string eff_ctx = ctx_;
          if (engine_ && engine_->context()) {
            std::string conf = ConfirmedPrefixText(engine_->context());
            if (!conf.empty()) eff_ctx += conf;
          }
          const size_t eff_chars = utf8_len(eff_ctx);
          const size_t n_pool = candidates_.size();
          int n_single = 0;
          for (const auto &cp : candidates_)
            if (utf8_len(cp->text()) == 1) n_single++;
          // 对拍原始行（RIME_LLM_PREFIX_DYN_DUMP）：窗口 = order（已排除
          // 显示置顶的满覆盖句）、候选池（相对段起点的 span + CE）、组句。
          if (FILE *rfp = dyn_dump_file()) {
            std::string raw = "dynraw: " + dyn_sanitize(input_);
            raw += "|" + std::to_string(seg_start_) + "|" +
                   std::to_string(seg_end_) + "|" +
                   std::to_string(eff_chars) + "|" +
                   std::to_string(n_pool) + "|win=";
            for (size_t k = 0; k < order.size(); k++) {
              if (k) raw += ",";
              raw += std::to_string(order[k]);
            }
            raw += "|pool=";
            for (size_t i = 0; i < candidates_.size(); i++) {
              if (i) raw += ";";
              const auto &c = candidates_[i];
              raw += std::to_string(i) + ":" + dyn_sanitize(c->text()) +
                     ":" + std::to_string(c->start() - seg_start_) + ":" +
                     std::to_string(c->end() - seg_start_) + ":" + c->type();
              for (int k = 0; k < 3; k++) {
                double v = (has_score[i] && i < ce3_of.size())
                               ? ce3_of[i][(size_t)k] : -1e9;
                char nb[32];
                snprintf(nb, sizeof nb, ",%.9g", (v == v) ? v : -1e9);
                raw += nb;
              }
            }
            raw += "|gen=";
            for (size_t k = 0; k < gen_texts.size(); k++) {
              auto it = gen_info.find(gen_texts[k]);
              if (it == gen_info.end()) continue;
              raw += (k ? ";" : "");
              char b2[64];
              snprintf(b2, sizeof b2, "~%.9g~", it->second.score);
              raw += dyn_sanitize(gen_texts[k]) + b2 +
                     dyn_sanitize(it->second.lead) + "~" +
                     std::to_string(it->second.lead_end -
                                    (int)seg_start_);
            }
            fprintf(rfp, "%s\n", raw.c_str());
            fflush(rfp);
          }
          // 第一遍：资格 + 组句侧统计（mass / cnt / st）+ 句首词边界
          // （2026-12-01 新特征：t 落在首词内部 vs 跨过首词）
          struct DStat {
            size_t ci, tl, t_end, st, cnt;
            double mass, mass_parent;
            double mass_ge, mass_lt;   // 首词覆盖 t（lead_end≥t_end）/ 未覆盖
            size_t n_ge;               // 前者条数
            int b_le;                  // 最高分支持句的 lead_end（-1 = 无支持）
            std::string b_lead;        // 该句的首词
          };
          std::vector<DStat> sts;
          for (int oi : order) {
            size_t ci = (size_t)oi;
            if (!has_score[ci] || ci >= ce3_of.size()) continue;
            const auto &c = candidates_[ci];
            if (c->start() != seg_start_) continue;
            if (c->end() <= seg_start_ || c->end() >= seg_end_) continue;
            if (cand_is_sentence(c) || cand_is_completion(c)) continue;
            const std::string &t = c->text();
            const size_t tl = utf8_len(t);
            if (tl < 2) continue;
            double mass_t = 0.0, mass_par = 0.0;
            double mass_ge = 0.0, mass_lt = 0.0;
            size_t st_t = 0, cnt_t = 0, n_ge = 0;
            double best_sc_t = -1e308;
            int b_le = -1;
            std::string b_lead;
            const std::string parent = utf8_drop_last(t);
            for (const auto &gt : gen_texts) {
              auto it = gen_info.find(gt);
              if (it == gen_info.end()) continue;
              const double sc = it->second.score;
              if (gt.size() >= t.size() &&
                  gt.compare(0, t.size(), t) == 0) {
                const double wt = std::exp(sc - gmx);
                mass_t += wt;
                cnt_t++;
                // lead_end 是输入码的绝对偏移（sentence_lead_end）
                if (it->second.lead_end >= (int)c->end()) {
                  mass_ge += wt;
                  n_ge++;
                } else {
                  mass_lt += wt;
                }
                if (sc > best_sc_t) {   // 句长取**最高分**支持句（训练口径）
                  best_sc_t = sc;
                  st_t = utf8_len(gt);
                  b_le = it->second.lead_end;
                  b_lead = it->second.lead;
                }
              }
              if (!parent.empty() && gt.size() >= parent.size() &&
                  gt.compare(0, parent.size(), parent) == 0)
                mass_par += std::exp(sc - gmx);
            }
            if (st_t == 0) st_t = max_sent;   // 无句子支持 → 句长上限兜底
            if (tl + 2 > st_t) continue;      // 剩余 <2 音节（守卫）
            sts.push_back({ci, tl, (size_t)(c->end() - seg_start_), st_t,
                           cnt_t, mass_t, mass_par, mass_ge, mass_lt, n_ge,
                           b_le, b_lead});
          }
          if (!sts.empty()) {
            size_t max_l = 0;
            for (const auto &s : sts) max_l = (std::max)(max_l, s.tl);
            // 窗口级聚合（2026-12-01 新特征；与研究侧 aug_window 同构）：
            // pv = 逐候选 P(t)，ptot = Σp，p_max/p_long/ent 由它导出
            std::vector<double> pv(sts.size(), 0.0);
            std::vector<double> v_prank(sts.size(), 0.0);
            std::vector<double> v_nlong(sts.size(), 0.0);
            std::vector<double> v_pmaxlong(sts.size(), 0.0);
            double p_sum = 0.0, p_max = 0.0, p_long = 0.0, p_ent = 0.0;
            for (size_t k = 0; k < sts.size(); k++) {
              pv[k] = gtot > 0.0 ? sts[k].mass / gtot : 0.0;
              p_sum += pv[k];
              if (pv[k] > p_max) p_max = pv[k];
              if (sts[k].tl == max_l && pv[k] > p_long) p_long = pv[k];
            }
            const double p_tot = p_sum > 0.0 ? p_sum : 1.0;
            for (size_t k = 0; k < sts.size(); k++) {
              const double qq = pv[k] / p_tot;
              if (qq > 0.0) p_ent -= qq * std::log(qq);
            }
            for (size_t k = 0; k < sts.size(); k++) {
              for (size_t j = 0; j < sts.size(); j++) {
                if (pv[j] > pv[k]) v_prank[k] += 1.0;
                if (sts[j].tl > sts[k].tl) {
                  v_nlong[k] += 1.0;
                  if (pv[j] > v_pmaxlong[k]) v_pmaxlong[k] = pv[j];
                }
              }
            }
            FILE *dfp = dyn_dump_file();
            struct Passed {
              size_t ci, tl;
              double q;
            };
            std::vector<Passed> passed;
            for (size_t kk = 0; kk < sts.size(); kk++) {
              const auto &s = sts[kk];
              const size_t ci = s.ci;
              const auto &c = candidates_[ci];
              const std::string &t = c->text();
              const size_t tl = s.tl;
              int nt = 0;
              const double ce_t = ce_sum_of(ci, &nt);
              if (nt == 0) continue;
              const double ce1raw = ce3_of[ci][0];
              const double ce2raw = ce3_of[ci][1];
              const double ce3raw = ce3_of[ci][2];
              const double ce1v =
                  (ce1raw == ce1raw && ce1raw > -1e8) ? ce1raw : -1.0;
              const double ce2v =
                  (ce2raw == ce2raw && ce2raw > -1e8) ? ce2raw : -1.0;
              const double ce3v =
                  (ce3raw == ce3raw && ce3raw > -1e8) ? ce3raw : -1.0;
              const size_t kNone2 = (size_t)-1;
              size_t r2i = kNone2, rank_ce = 0;
              for (size_t k = 0; k < ceord.size(); k++) {
                if (ceord[k].second == ci) rank_ce = k;
                if (r2i == kNone2 &&
                    candidates_[ceord[k].second]->text() != t)
                  r2i = ceord[k].second;
              }
              double r2_ce = 0.0, r2_ce1 = -1.0, wm = 0.0;
              int r2_nt = 0;
              size_t r2_chars = 0;
              if (r2i != kNone2) {
                int n2 = 0;
                r2_ce = ce_sum_of(r2i, &n2);
                r2_nt = n2;
                double c1 = ce3_of[r2i][0];
                r2_ce1 = (c1 == c1 && c1 > -1e8) ? c1 : -1.0;
                r2_chars = utf8_len(candidates_[r2i]->text());
                wm = r2_ce - ce_t;
              }
              const double p = gtot > 0.0 ? s.mass / gtot : 0.0;
              double best_other = -1e308;
              for (const auto &gt : gen_texts) {
                auto it = gen_info.find(gt);
                if (it == gen_info.end()) continue;
                if (gt.size() >= t.size() &&
                    gt.compare(0, t.size(), t) == 0)
                  continue;
                if (it->second.score > best_other)
                  best_other = it->second.score;
              }
              double dv =
                  (best_other > -1e307) ? (gmx - best_other) : 30.0;
              if (dv > 40.0) dv = 40.0;
              const double top_score = (std::min)(-gmx, 60.0);
              int n_same_span = 0;
              const size_t t_end_abs = c->end();
              for (const auto &e : ceord)
                if (candidates_[e.second]->end() == t_end_abs)
                  n_same_span++;
              double cf_min = 1e9, cf_sum = 0.0;
              int cf_n = 0;
              for (size_t b = 0; b < t.size();) {
                unsigned char ch = (unsigned char)t[b];
                size_t cl = (ch < 0x80) ? 1
                           : (ch >= 0xF0) ? 4
                           : (ch >= 0xE0) ? 3 : 2;
                std::string one = t.substr(b, cl);
                b += cl;
                double fv = DynPrefixCharFreq(one);
                cf_sum += fv;
                cf_n++;
                if (fv < cf_min) cf_min = fv;
              }
              // ss12：同 end 的 CE 簇（锚 = t）
              struct SsE {
                double ce, ce1;
                bool is_lead, has1;
                std::string txt;
              };
              std::vector<SsE> S;
              for (const auto &e : ceord) {
                size_t cj = e.second;
                if (candidates_[cj]->end() != t_end_abs) continue;
                double v1 = ce3_of[cj][0];
                bool h1 = (v1 == v1) && v1 >= 0.0;
                S.push_back({e.first, h1 ? v1 : 0.0,
                             candidates_[cj]->text() == t, h1,
                             candidates_[cj]->text()});
              }
              bool lead_in = false;
              for (const auto &x : S) lead_in = lead_in || x.is_lead;
              if (!lead_in)
                S.push_back({ce_t, ce1v >= 0.0 ? ce1v : 0.0, true,
                             ce1v >= 0.0, t});
              std::stable_sort(S.begin(), S.end(),
                               [](const SsE &a, const SsE &b) {
                                 if (a.ce != b.ce) return a.ce < b.ce;
                                 return a.txt < b.txt;
                               });
              double ssx[12] = {0, 0, 0, 0, 0, 0, 1.0, 0, 0, 1.0, 0, 0};
              ssx[0] = (double)S.size();
              if (ceord.size() >= 2 && !S.empty()) {
                size_t lead_pos = 0;
                double mn = S[0].ce, mx2 = S[0].ce;
                double near_n = 0.0;
                for (size_t k = 0; k < S.size(); k++) {
                  if (S[k].is_lead) lead_pos = k;
                  if (S[k].ce < mn) mn = S[k].ce;
                  if (S[k].ce > mx2) mx2 = S[k].ce;
                  if (S[k].ce <= ce_t + 1.0) near_n += 1.0;
                }
                double sumw = 0.0, leadw = 0.0;
                for (const auto &x : S) {
                  double w = std::exp(-(x.ce - mn));
                  sumw += w;
                  if (x.is_lead) leadw = w;
                }
                size_t lead_c = kNone2;
                std::vector<size_t> cs;
                for (size_t k = 0; k < S.size(); k++)
                  if (S[k].has1) cs.push_back(k);
                std::stable_sort(cs.begin(), cs.end(),
                                 [&](size_t a, size_t b) {
                                   if (S[a].ce1 != S[b].ce1)
                                     return S[a].ce1 < S[b].ce1;
                                   return S[a].txt < S[b].txt;
                                 });
                for (size_t k = 0; k < cs.size(); k++)
                  if (S[cs[k]].is_lead) {
                    lead_c = k;
                    break;
                  }
                double ent = 0.0;
                for (const auto &x : S) {
                  double pv = std::exp(-(x.ce - mn)) /
                              (std::max)(sumw, 1e-300);
                  if (pv > 0.0) ent -= pv * std::log(pv);
                }
                double wgap = S.size() > 1 ? S[1].ce - ce_t : 0.0;
                double gap1 = 0.0;
                if (lead_c != kNone2 && cs.size() > 1)
                  gap1 = S[cs[1]].ce1 - S[cs[lead_c]].ce1;
                ssx[0] = (double)S.size();
                ssx[1] = (double)lead_pos;
                ssx[2] = (lead_c != kNone2) ? (double)lead_c : -1.0;
                ssx[3] = wgap;
                ssx[4] = gap1;
                ssx[5] = ent;
                ssx[6] = leadw / (std::max)(sumw, 1e-300);
                ssx[7] = mx2 - mn;
                ssx[8] = S.size() > 1 ? S[1].ce - S[0].ce : 0.0;
                ssx[9] = (lead_pos == 0) ? 1.0 : 0.0;
                ssx[10] = near_n;
                ssx[11] = wgap / (mx2 - mn + 1e-6);
              }
              double x[kDynPrefixFeatN];
              int xi = 0;
              x[xi++] = p;
              x[xi++] = std::log((std::max)(p, 1e-6) /
                                 (std::max)(1.0 - p, 1e-6));
              x[xi++] = dv;
              x[xi++] = top_score;
              x[xi++] = (double)lead_set.size();
              x[xi++] = (double)s.cnt;
              x[xi++] = (double)gen_texts.size();
              x[xi++] = (double)s.st;
              x[xi++] = (double)tl;
              x[xi++] = (double)(s.st - tl);
              x[xi++] = (double)s.t_end;
              x[xi++] = (double)tl / (std::max)((double)s.t_end, 1.0);
              x[xi++] = wm;
              x[xi++] = (double)ceord.size();
              x[xi++] = (double)n_pool;
              x[xi++] = (double)(seg_end_ - seg_start_);
              x[xi++] = (double)eff_chars;
              x[xi++] = ce1v;
              x[xi++] = ce2v;
              x[xi++] = ce3v;
              x[xi++] = ce_t;
              x[xi++] = (double)nt;
              x[xi++] = (double)tl / (std::max)((double)nt, 1.0);
              x[xi++] = ce_t / (std::max)((double)nt, 1.0);
              x[xi++] = ce_t / (std::max)((double)tl, 1.0);
              x[xi++] = nt > 1 ? 1.0 : 0.0;
              x[xi++] = r2_ce1;
              x[xi++] = r2_ce;
              x[xi++] = (double)r2_nt;
              x[xi++] = r2_ce / (std::max)((double)r2_nt, 1.0);
              x[xi++] = (double)(r2_nt - nt);
              x[xi++] = (ce1v >= 0.0)
                            ? ce1v / (std::max)((double)tl, 1.0) : -1.0;
              x[xi++] = (double)r2_chars;
              x[xi++] = r2_chars == 1 ? 1.0 : 0.0;
              x[xi++] = (r2i != kNone2 && ce1v >= 0.0 && r2_ce1 >= 0.0)
                            ? (r2_ce1 - ce1v) : 0.0;
              x[xi++] = (double)n_single;
              x[xi++] = (double)n_same_span;
              x[xi++] = n_single / (std::max)((double)n_pool, 1.0);
              x[xi++] = cf_n ? cf_min : -13.0;
              x[xi++] = cf_n ? cf_sum / cf_n : -13.0;
              x[xi++] = (double)tl;                    // l_syl
              x[xi++] = (double)rank_ce;               // t_rank_ce
              x[xi++] = (double)sts.size();            // n_elig
              x[xi++] = tl == max_l ? 1.0 : 0.0;       // is_longest
              x[xi++] = (double)s.cnt /
                        (std::max)((double)gen_texts.size(), 1.0);
              x[xi++] = (s.mass_parent > 0.0 && tl > 1)
                            ? s.mass / s.mass_parent : 0.0;   // p_ratio
              x[xi++] = (double)(s.st - tl);           // rem_syl
              for (int k = 0; k < 12; k++) x[xi++] = ssx[k];
              // ── 17 维新特征（2026-12-01；顺序 = 研究侧 FEATS_NEW）──
              x[xi++] = gtot > 0.0 ? s.mass_ge / gtot : 0.0;   // le_ge_p
              x[xi++] = gtot > 0.0 ? s.mass_lt / gtot : 0.0;   // le_lt_p
              x[xi++] = (double)s.n_ge /                         // le_ge_n
                        (std::max)((double)gen_texts.size(), 1.0);
              x[xi++] = s.b_le >= 0                              // sw_gap
                            ? (double)((int)c->end() - s.b_le) : 0.0;
              x[xi++] = (s.b_le >= 0 && s.b_lead == t)           // is_best_lead
                            ? 1.0 : 0.0;
              x[xi++] = v_prank[kk];                             // p_rank
              x[xi++] = v_nlong[kk];                             // n_longer
              x[xi++] = v_pmaxlong[kk];                          // p_max_longer
              x[xi++] = p_long - p;                               // p_gap_long
              x[xi++] = p >= p_max - 1e-15 ? 1.0 : 0.0;           // p_argmax
              x[xi++] = v_prank[kk] - (double)rank_ce;            // p_ce_gap
              x[xi++] = p / p_tot;                                // p_share
              x[xi++] = p_ent;                                    // p_ent
              x[xi++] = p > 0.0                                  // p_norm
                            ? std::pow(p, 1.0 / (std::max)((double)tl, 1.0))
                            : 0.0;
              x[xi++] = (double)tl / (std::max)((double)max_l, 1.0);
              double dlf = 0.0;                                  // in_dict/dict_lf
              const bool in_dict = DynPrefixWordLog(t, &dlf);
              x[xi++] = in_dict ? 1.0 : 0.0;
              x[xi++] = in_dict ? dlf : 0.0;
              const double q = DynPrefixModelScore(x);
              if (dfp) {
                std::string dump;
                char nb[64];
                for (int k = 0; k < kDynPrefixFeatN; k++) {
                  snprintf(nb, sizeof nb, k ? "\t%.9g" : "%.9g", x[k]);
                  dump += nb;
                }
                fprintf(dfp, "dynpfx: %s\t%d\t%s\t%.9g\t%s\n",
                        dyn_sanitize(input_).c_str(), (int)s.t_end,
                        dyn_sanitize(t).c_str(), q, dump.c_str());
              }
              if (q >= g_prefix_dyn_tau) passed.push_back({ci, tl, q});
            }
            if (!passed.empty()) {
              size_t bi = 0;
              for (size_t k = 1; k < passed.size(); k++) {
                if (passed[k].tl > passed[bi].tl ||
                    (passed[k].tl == passed[bi].tl &&
                     passed[k].q > passed[bi].q))
                  bi = k;
              }
              const auto &bc = candidates_[passed[bi].ci];
              const size_t rem_off = (size_t)(bc->end() - seg_start_);
              const bool rem_full =
                  code_full_syllables(input_.substr(rem_off));
              if (rem_full) {
                std::lock_guard<std::mutex> lk(g_pending_confirm_mu);
                g_pending_confirm.valid = true;
                g_pending_confirm.tries = 0;
                g_pending_confirm.input = input_;
                g_pending_confirm.seg_start = seg_start_;
                g_pending_confirm.text = bc->text();
                g_pending_confirm.end_pos = bc->end();
              }
              if (g_debug_fusion)
                log_error("pfx: dyn pending='%s' len=%zu q=%.4f "
                          "rem_full=%d elig=%zu passed=%zu max_l=%zu",
                          bc->text().c_str(), passed[bi].tl, passed[bi].q,
                          (int)rem_full, sts.size(), passed.size(), max_l);
            } else if (g_debug_fusion) {
              log_error("pfx: dyn none elig=%zu max_l=%zu tau=%.3f",
                        sts.size(), max_l, g_prefix_dyn_tau);
            }
          } else if (g_debug_fusion) {
            log_error("pfx: dyn no eligible order=%zu gen=%zu",
                      order.size(), gen_texts.size());
          }
        }
      }
    } else if (g_prefix_confirm && g_sentence_mode && !gen_texts.empty() &&
        !order.empty()) {
      // ① lead 概率质量（top-20 softmax，按 lead 分组）
      double mx = -1e308;
      for (const auto &t : gen_texts) {
        auto it = gen_info.find(t);
        if (it != gen_info.end() && it->second.score > mx)
          mx = it->second.score;
      }
      if (mx > -1e307) {
        std::map<std::string, double> mass;
        std::map<std::string, int> le_of;
        std::map<std::string, std::string> txt_of;   // 该 lead 的最高分句
        double tot = 0.0;
        for (const auto &t : gen_texts) {   // gen_texts = ngram 序（分数降序）
          auto it = gen_info.find(t);
          if (it == gen_info.end() || it->second.lead.empty())
            continue;
          double w = std::exp(it->second.score - mx);
          tot += w;
          mass[it->second.lead] += w;
          le_of.emplace(it->second.lead, it->second.lead_end);
          txt_of.emplace(it->second.lead, t);   // 首见 = 最高分句
        }
        const std::string *lead = nullptr;
        double best = -1.0;
        for (const auto &kv : mass) {   // std::map 有序 → 同质量取文本序
          if (kv.second > best) {
            best = kv.second;
            lead = &kv.first;
          }
        }
        // 模型门取代 P≥0.95 硬门（2026-11-25 用户定案）：P 只作特征之一，
        // 这里只留训练域下界 p≥0.5（cohort 只在该区间标定）。模型关闭时
        // 仍用旧 P 阈值。ta 族黑名单同在此处拦掉（结构性同音歧义）。
        const double p_gate = g_prefix_model_on ? 0.5 : g_prefix_confirm_p;
        if (g_debug_fusion && lead && tot > 0.0) {
          if (best / tot < p_gate)
            log_error("pfx: p below gate lead='%.16s' p=%.3f pgate=%.2f",
                      lead->c_str(), best / tot, p_gate);
          else if (g_prefix_tablock_on && PrefixTaBlocked(*lead))
            log_error("pfx: ta blocked lead='%.16s' p=%.3f",
                      lead->c_str(), best / tot);
        }
        if (lead && tot > 0.0 && best / tot >= p_gate &&
            !(g_prefix_tablock_on && PrefixTaBlocked(*lead))) {
          int le = le_of[*lead];
          size_t want_end = seg_start_ + (size_t)le;
          // ② 音节守卫：句子字数 = 音节数；**剩余必须 ≥2 音节**
          //（2026-11-24 真机定案：单字 lead 的"余 1 例外"退役——`xiazai`
          // 想在 xia 就确认「下」，剩 zai 只能出单字，「下载」这个 2 字词
          // 被拆开；标定：该例外仅 +112 触发，去掉后精度 95.48%/召回
          // 40.23%/K=5 1935，几乎无损）
          size_t sl = utf8_len(*lead);
          size_t st = utf8_len(txt_of[*lead]);
          size_t sr = st >= sl ? st - sl : 0;
          if (le >= 0 && want_end < seg_end_ && st >= sl && sr >= 2) {
            // ②b 绝对置信度门（2026-11-25 研究定案）：窗口融合序第 1 的
            // 首 token CE（原始正 CE）≤ g_prefix_ce1；模型可用时取代该门
            //（分数 ≥ 开火）。**「有效上文 <4 字一律不确认」已于 2026-11-30
            // 删除**：该下限出自 2026-11-25 的无模型 99% 口径；τ=0.903
            //（98.5% 目标）下它是净损失（行级混合域挡掉 345 行 = 331 对/
            // 14 错、精度仅 +0.04pp；漏斗 +73 触发/+69 正确、K=5 净键 +49）。
            // 空上文无 CE → has_score/ce1 自然拦住（只关确认，排序照旧）。
            // g_prefix_ce1 = 0 时关闭整块（回到 2026-11-24）。
            bool conf_ok = true;
            double ce1_v = NAN, d_v = NAN, model_p = NAN;
            size_t eff_chars = 0;
            if (g_prefix_ce1 > 0.0 || g_prefix_model_on) {
              std::string eff_ctx = ctx_;
              if (engine_ && engine_->context()) {
                std::string conf = ConfirmedPrefixText(engine_->context());
                if (!conf.empty()) eff_ctx += conf;
              }
              eff_chars = utf8_len(eff_ctx);
              // 2026-11-26 用户定案：整句显示序恢复「先长后短」后，结构证据
              // 不再要求融合序第 1，而是「lead 的同字数档首选」（1 字档 /
              // 多字档）——树模型仍吃完整窗口特征，信息不减少。
              size_t cf_i = (size_t)order[0];
              {
                size_t lead_chars = utf8_len(*lead);
                for (int oi : order) {
                  size_t nc = utf8_len(candidates_[(size_t)oi]->text());
                  if ((nc == 1) == (lead_chars == 1)) {
                    cf_i = (size_t)oi;
                    break;
                  }
                }
              }
              // 特征锚点 = lead 本身（不是同档首选）：模型特征在训练侧就是
              // 以 lead 为中心算的；结构证据另用 cf_i。
              size_t i1 = cf_i;
              for (int oi : order)
                if (candidates_[(size_t)oi]->text() == *lead) {
                  i1 = (size_t)oi;
                  break;
                }
              if (g_prefix_model_on) {
                // ── 模型门（2026-11-25）：41 特征 → 分数 ≥ τ ──
                if (!(has_score[i1] && i1 < ce3_of.size())) {
                  conf_ok = false;    // CE 未就绪 → 不判
                } else {
                  auto ce_sum = [&](size_t ci, int *ntok) {
                    double s = 0.0;
                    int nt = 0;
                    for (int k = 0; k < 3; k++) {
                      double c = ce3_of[ci][(size_t)k];
                      if (c == c && c > -1e8) { s += kCeW[k] * c; nt++; }
                    }
                    *ntok = nt;
                    return s;
                  };
                  // 评分窗 CE 序（升 ce；同分保持 order 序 = 研究侧稳定排序）
                  std::vector<std::pair<double, size_t>> ceord;
                  for (size_t oi = 0; oi < order.size(); oi++) {
                    size_t ci = (size_t)order[oi];
                    if (!has_score[ci] || ci >= ce3_of.size()) continue;
                    int nt = 0;
                    double cs = ce_sum(ci, &nt);
                    if (nt > 0) ceord.emplace_back(cs, ci);
                  }
                  std::stable_sort(ceord.begin(), ceord.end(),
                                   [](const std::pair<double, size_t> &a,
                                      const std::pair<double, size_t> &b) {
                                     return a.first < b.first;
                                   });
                  int lead_nt = 0;
                  double lead_ce = ce_sum(i1, &lead_nt);
                  if (lead_nt == 0) {
                    conf_ok = false;
                  } else {
                    const size_t kNone = (size_t)-1;
                    size_t r2i = kNone;
                    for (const auto &e : ceord)
                      if (candidates_[e.second]->text() != *lead) {
                        r2i = e.second;
                        break;
                      }
                    double r2_ce = 0.0, r2_ce1 = -1.0, wm = 0.0;
                    int r2_nt = 0;
                    size_t r2_chars = 0;
                    if (r2i != kNone) {
                      int nt2 = 0;
                      r2_ce = ce_sum(r2i, &nt2);
                      r2_nt = nt2;
                      double c1r2 = ce3_of[r2i][0];
                      r2_ce1 = (c1r2 == c1r2) ? c1r2 : -1.0;
                      r2_chars = utf8_len(candidates_[r2i]->text());
                      wm = r2_ce - lead_ce;
                    }
                    // 组句侧
                    double top_s = -1e308;
                    std::string top_lead;
                    if (!gen_texts.empty()) {
                      auto gi = gen_info.find(gen_texts[0]);
                      if (gi != gen_info.end()) {
                        top_s = gi->second.score;
                        top_lead = gi->second.lead;
                      }
                    }
                    double best_other = -1e308;
                    int cnt_lead = 0;
                    for (const auto &t : gen_texts) {
                      auto it = gen_info.find(t);
                      if (it == gen_info.end()) continue;
                      if (it->second.lead == *lead) cnt_lead++;
                      if (!top_lead.empty() && it->second.lead != top_lead &&
                          it->second.score > best_other)
                        best_other = it->second.score;
                    }
                    double dv = (top_s > -1e307 && best_other > -1e307)
                                    ? top_s - best_other : 30.0;
                    if (dv > 40.0) dv = 40.0;
                    double top_score = (top_s > -1e307) ? -top_s : 60.0;
                    if (top_score > 60.0) top_score = 60.0;
                    const double p = best / tot;
                    double c1 = ce3_of[i1][0], c2 = ce3_of[i1][1],
                           c3v = ce3_of[i1][2];
                    const double ce1f = (c1 == c1) ? c1 : -1.0;
                    const double ce2f = (c2 == c2) ? c2 : -1.0;
                    const double ce3f = (c3v == c3v) ? c3v : -1.0;
                    int n_single = 0, n_same_span = 0;
                    const size_t lead_end_abs = seg_start_ + (size_t)le;
                    for (const auto &cp : candidates_) {
                      if (utf8_len(cp->text()) == 1) n_single++;
                      if (cp->end() == lead_end_abs) n_same_span++;
                    }
                    double cf_min = 1e9, cf_sum = 0.0;
                    int cf_n = 0;
                    for (size_t b = 0; b < lead->size();) {
                      unsigned char ch = (unsigned char)(*lead)[b];
                      size_t cl = (ch < 0x80) ? 1
                                 : (ch >= 0xF0) ? 4
                                 : (ch >= 0xE0) ? 3 : 2;
                      std::string one = lead->substr(b, cl);
                      b += cl;
                      double fv = PrefixCharFreq(one);
                      cf_sum += fv;
                      cf_n++;
                      if (fv < cf_min) cf_min = fv;
                    }
                    const size_t lead_len = sl;
                    const double ntok = (double)lead_nt;
                    double x[kPrefixFeatN];
                    int xi = 0;
                    x[xi++] = p;
                    x[xi++] = std::log((std::max)(p, 1e-6) /
                                       (std::max)(1.0 - p, 1e-6));
                    x[xi++] = dv;
                    x[xi++] = top_score;
                    x[xi++] = (double)mass.size();
                    x[xi++] = (double)cnt_lead;
                    x[xi++] = (double)gen_texts.size();
                    x[xi++] = (double)st;
                    x[xi++] = (double)lead_len;
                    x[xi++] = (double)sr;
                    x[xi++] = (double)le;
                    x[xi++] = (double)lead_len / (std::max)((double)le, 1.0);
                    x[xi++] = wm;
                    x[xi++] = (double)ceord.size();
                    x[xi++] = (double)candidates_.size();
                    x[xi++] = (double)(seg_end_ - seg_start_);
                    x[xi++] = (double)eff_chars;
                    x[xi++] = ce1f;
                    x[xi++] = ce2f;
                    x[xi++] = ce3f;
                    x[xi++] = lead_ce;
                    x[xi++] = ntok;
                    x[xi++] = (double)lead_len / (std::max)(ntok, 1.0);
                    x[xi++] = lead_ce / (std::max)(ntok, 1.0);
                    x[xi++] = lead_ce / (std::max)((double)lead_len, 1.0);
                    x[xi++] = ntok > 1.0 ? 1.0 : 0.0;
                    x[xi++] = r2_ce1;
                    x[xi++] = r2_ce;
                    x[xi++] = (double)r2_nt;
                    x[xi++] = r2_ce / (std::max)((double)r2_nt, 1.0);
                    x[xi++] = (double)(r2_nt - lead_nt);
                    x[xi++] = ce1f / (std::max)((double)lead_len, 1.0);
                    x[xi++] = (double)r2_chars;
                    x[xi++] = r2_chars == 1 ? 1.0 : 0.0;
                    x[xi++] = r2_ce1 - ce1f;
                    x[xi++] = (double)n_single;
                    x[xi++] = (double)n_same_span;
                    x[xi++] = lead_len == 1 ? 1.0 : 0.0;
                    x[xi++] = (double)n_single /
                              (std::max)((double)candidates_.size(), 1.0);
                    x[xi++] = cf_n ? cf_min : -13.0;
                    x[xi++] = cf_n ? cf_sum / cf_n : -13.0;
                    // ── CE 分布特征 ss12（2026-11-25，与研究侧 dist_feats 同构）──
                    // S = 评分窗内有 CE ∧ end == lead_end_abs 的候选簇（lead 必收）；
                    // 「簇内次优」= CE 升序第 2 个；质量 = softmax(−CE)（减常数不变）
                    struct SsEnt {
                      double ce, ce1;
                      bool is_lead, has1;
                      std::string txt;
                    };
                    std::vector<SsEnt> ss;
                    for (const auto &e : ceord) {
                      if (candidates_[e.second]->end() != lead_end_abs) continue;
                      double v1 = ce3_of[e.second][0];
                      bool h1 = (v1 == v1) && v1 >= 0.0;
                      ss.push_back({e.first, h1 ? v1 : 0.0,
                                    candidates_[e.second]->text() == *lead, h1,
                                    candidates_[e.second]->text()});
                    }
                    bool lead_in_ss = false;
                    for (const auto &s : ss) lead_in_ss = lead_in_ss || s.is_lead;
                    if (!lead_in_ss)
                      ss.push_back({lead_ce, ce1f >= 0.0 ? ce1f : 0.0, true,
                                    ce1f >= 0.0, *lead});
                    // 并列按文本打破（与 Python/插件同一规则，勿用迭代顺序）
                    std::stable_sort(ss.begin(), ss.end(),
                                     [](const SsEnt &a, const SsEnt &b) {
                                       if (a.ce != b.ce) return a.ce < b.ce;
                                       return a.txt < b.txt;
                                     });
                    double ss_n = (double)ss.size(), ss_rank_w = 0.0,
                           ss_rank_1 = 0.0, ss_wgap = 0.0, ss_1gap = 0.0,
                           ss_ent = 0.0, ss_pmass = 1.0, ss_range = 0.0,
                           ss_top2 = 0.0, ss_best = 1.0, ss_near = 0.0,
                           ss_gratio = 0.0;
                    if (ceord.size() < 2) {
                      ss_n = (double)ceord.size();  // 研究侧 len(win)<2 分支
                    } else if (!ss.empty()) {
                      ss_rank_1 = -1.0;
                      size_t lead_pos = 0;
                      double mn = ss[0].ce, mx = ss[0].ce;
                      for (size_t t = 0; t < ss.size(); t++) {
                        if (ss[t].is_lead) lead_pos = t;
                        if (ss[t].ce < mn) mn = ss[t].ce;
                        if (ss[t].ce > mx) mx = ss[t].ce;
                        if (ss[t].ce <= lead_ce + 1.0) ss_near += 1.0;
                      }
                      double sumw = 0.0, leadw = 0.0;
                      for (const auto &s : ss) {
                        double w = std::exp(-(s.ce - mn));
                        sumw += w;
                        if (s.is_lead) leadw = w;
                      }
                      ss_rank_w = (double)lead_pos;
                      ss_wgap = ss.size() > 1 ? ss[1].ce - lead_ce : 0.0;
                      ss_top2 = ss.size() > 1 ? ss[1].ce - ss[0].ce : 0.0;
                      ss_range = mx - mn;
                      ss_pmass = leadw / (std::max)(sumw, 1e-300);
                      ss_best = (lead_pos == 0) ? 1.0 : 0.0;
                      ss_gratio = ss_wgap / (mx - mn + 1e-6);
                      for (const auto &s : ss) {
                        double pv = std::exp(-(s.ce - mn)) /
                                    (std::max)(sumw, 1e-300);
                        if (pv > 0.0) ss_ent -= pv * std::log(pv);
                      }
                      std::vector<size_t> cs;
                      for (size_t t = 0; t < ss.size(); t++)
                        if (ss[t].has1) cs.push_back(t);
                      std::stable_sort(cs.begin(), cs.end(),
                                       [&](size_t a, size_t b) {
                                         if (ss[a].ce1 != ss[b].ce1)
                                           return ss[a].ce1 < ss[b].ce1;
                                         return ss[a].txt < ss[b].txt;
                                       });
                      size_t lead_c = kNone;
                      for (size_t t = 0; t < cs.size(); t++)
                        if (ss[cs[t]].is_lead) {
                          lead_c = t;
                          break;
                        }
                      if (lead_c != kNone) {
                        ss_rank_1 = (double)lead_c;
                        if (cs.size() > 1)
                          ss_1gap = ss[cs[1]].ce1 - ss[cs[lead_c]].ce1;
                      }
                    }
                    x[xi++] = ss_n;
                    x[xi++] = ss_rank_w;
                    x[xi++] = ss_rank_1;
                    x[xi++] = ss_wgap;
                    x[xi++] = ss_1gap;
                    x[xi++] = ss_ent;
                    x[xi++] = ss_pmass;
                    x[xi++] = ss_range;
                    x[xi++] = ss_top2;
                    x[xi++] = ss_best;
                    x[xi++] = ss_near;
                    x[xi++] = ss_gratio;
                    model_p = PrefixModelScore(x);
                    conf_ok = model_p >= g_prefix_tau;
                    if (getenv("RIME_LLM_PREFIX_DUMP")) {   // 特征对拍用
                      std::string dump;
                      char nb[64];
                      for (int k = 0; k < kPrefixFeatN; k++) {
                        snprintf(nb, sizeof nb, k ? "	%.9g" : "%.9g", x[k]);
                        dump += nb;
                      }
                      snprintf(nb, sizeof nb, "	%.9g", model_p);
                      dump += nb;
                      log_error("pfxdump: %s", dump.c_str());
                    }
                  }
                }
              } else if (has_score[i1] && i1 < ce3_of.size()) {
                ce1_v = ce3_of[i1][0];
                conf_ok = (ce1_v == ce1_v) && ce1_v <= g_prefix_ce1;
              } else {
                conf_ok = false;   // CE 未就绪 → 不确认（比按层1 序确认安全）
              }
            }
            // ③ 同 span 首选 ∧ 文本一致（文本一致铁律）
            // 2026-11-26：整句显示序恢复「先长后短」，不能再用融合序第 1。
            // 2026-11-26 用户定案③：按 span == [seg_start, seg_start+le) 取
            // 第一个候选（取代「同字数档」）——确认只对 lead 覆盖的那段码
            // 负责；旧「同字数」会跨切分比较（明朝 0..8 vs 明察 0..7），同
            // span 上 1 字/多字也可并存（西安=xi+an vs 县=xian）→ 一并比。
            // A/B：RIME_LLM_GATE_SPAN=0 → 回同字数档。
            // 2026-11-26 用户定案②：**音节不完整的单字不参与**
            // （打 `shen` 时 `生`=sheng 的前缀即使 CE 更好也不能占位）；
            // 全是不完整音节字 → 不确认（宁可不确认不可错确认）。
            static const char *env_gate_span = getenv("RIME_LLM_GATE_SPAN");
            const bool span_pick = !(env_gate_span && env_gate_span[0] == '0' &&
                                     env_gate_span[1] == '\0');
            size_t i1 = (size_t)order[0];
            bool picked = false;
            // 诊断计数（2026-11-27，P0-2 真机实测用）：同 span 首位被联想
            // 占住（skip）／跳过后确认仍成立（skipok）。只在 debug_fusion
            // 时落 pfx 行，无行为影响；标定完成后可与金丝雀行一并移除。
            bool comp_skipped = false, span_seen = false;
            {
              size_t lead_chars = utf8_len(*lead);
              for (int oi : order) {
                const auto &cand = candidates_[(size_t)oi];
                const bool hit =
                    span_pick
                        ? (cand->start() == seg_start_ &&
                           cand->end() == want_end)
                        : ((utf8_len(cand->text()) == 1) ==
                           (lead_chars == 1));
                if (!hit)
                  continue;
                // 联想/补全不占「同 span 首选」这一格（2026-11-27 用户定案）：
                // 它的词条码比输入长、只是猜测；占位会让同 span 的精确词
                // 永远等不到确认机会。A/B（同字数档）路径保持旧行为。
                if (span_pick) {
                  if (!span_seen && cand_is_completion(cand))
                    comp_skipped = true;
                  span_seen = true;
                  if (cand_is_completion(cand))
                    continue;
                }
                if (lead_chars == 1 &&
                    cand_is_prefix_only(cand->text(), cand->start(),
                                        cand->end(), input_, seg_start_))
                  continue;
                i1 = (size_t)oi;
                picked = true;
                break;
              }
            }
            const auto &c1 = candidates_[i1];
            if (g_debug_fusion && comp_skipped)
              log_error("pfx: spancompletion %s",
                        (picked && c1->text() == *lead &&
                         c1->start() == seg_start_ && c1->end() == want_end &&
                         conf_ok)
                            ? "skipok"
                            : "skip");
            // 2026-11-30 修：剩余码必须能完整切成音节才挂起确认。纯简拼
            // 剩余（tq/ss/aa）在真机上 Select 后空格被吞、段状态泄漏。
            const std::string rem = input_.substr((size_t)le);
            const bool rem_full = code_full_syllables(rem);
            if (!rem_full && g_debug_fusion)
              log_error("pfx: guard rem='%s' not full syllables",
                        rem.c_str());
            if (picked && c1->text() == *lead &&
                c1->start() == seg_start_ &&
                c1->end() == want_end && conf_ok && rem_full) {
              std::lock_guard<std::mutex> lk(g_pending_confirm_mu);
              g_pending_confirm.valid = true;
              g_pending_confirm.tries = 0;
              g_pending_confirm.input = input_;
              g_pending_confirm.seg_start = seg_start_;
              g_pending_confirm.text = c1->text();
              g_pending_confirm.end_pos = c1->end();
              if (g_debug_fusion)
                log_error("pfx: pending='%s' end=%d p=%.3f syll=%zu+%zu "
                          "ce1=%.2f d=%.1f ctx=%zu mp=%.4f tau=%.4f",
                          c1->text().c_str(), (int)c1->end(), best / tot, sl,
                          sr, ce1_v, d_v, eff_chars, model_p,
                          g_prefix_model_on ? g_prefix_tau : 0.0);
            } else if (g_debug_fusion) {
              if (c1->text() == *lead && c1->start() == seg_start_ &&
                  c1->end() == want_end)
                log_error("pfx: conf fail lead='%.16s' ce1=%.2f d=%.1f "
                          "ctx=%zu mp=%.4f ce1_thr=%.1f tau=%.4f",
                          lead->c_str(), ce1_v, d_v, eff_chars, model_p,
                          g_prefix_ce1, g_prefix_tau);
              else
                log_error("pfx: rank1 '%s' != lead '%.16s' p=%.3f",
                          c1->text().c_str(), lead->c_str(), best / tot);
            }
          } else if (g_debug_fusion) {
            log_error("pfx: guard lead='%.16s' syll=%zu+%zu need=2",
                      lead->c_str(), sl, sr);
          }
        }
      }
    }

    // 两码整句最终置顶块已删（2026-11-22 整句模式定案）：满覆盖候选已在
    // 层1 准入时结构性占满评分窗（窗内全 FM，见上方准入块），融合序即
    // 满覆盖组内序——旧保险块对最终序恒 no-op，连同词长==⌊码长/2⌋ 判据
    // 一并退役。调试 full 标志（协议字段：win=1 行 FM 与否）由窗准入的
    // win_fm 直接标记。
    if (g_sentence_mode) {
      for (size_t i = 0; i < dbg_full.size() && i < win_fm.size(); i++)
        dbg_full[i] = win_fm[i] ? true : false;
    }

    // debug P + 逐候选 D（2026-11-17）：只写语料没有的特征/耗时；
    // 词、候选序、上下文都在语料 W 行，靠 W-id 关联，不重复记录。
    if (g_debug_fusion) {
      debug_write_p(wid, ev_ms, prep_hit);
    }
    if (g_debug_fusion && !order.empty()) {
      for (size_t k = 0; k < order.size(); k++) {
        int i = order[k];
        // 无上文（freq_only）时融合不含 CE、只含词频剩余项 → 也要显示真实
        // eff/fb/u1（2026-11-24：旧代码 !has_score 一律写 0，验算对不上）
        const bool has_terms = has_score[i] || freq_only;
        const std::string qc =
            cand_query_code(candidates_[i], input_, seg_start_);
        double eff = has_terms
                         ? user_freq_eff(candidates_[i]->text(), qc)
                         : 0;
        double fb = has_terms ? g_freq_beta * std::log1p(eff) : 0;
        double u1 = has_terms
                        ? user_unigram_term(candidates_[i]->text(), qc)
                        : 0;
        // CE 偏置只随 CE 分生效（无 CE 时融合里没有它，行尾也写 0）；
        // 含 (词,码) 表 + 字-音节读音先验两项之和（显示端只认总修正）。
        double sdelta = 0.0;
        if (has_score[i]) {
          if (cb_on)
            sdelta += ce_bias_delta(cb_tbl, candidates_[i]->text(), input_);
          if (share_tbl)
            sdelta += ce_share_delta(*share_tbl, candidates_[i]->text(),
                                     candidates_[i]->start(),
                                     candidates_[i]->end(), input_,
                                     seg_start_);
        }
        double ce = has_score[i] ? score_of[i] : -1e308;
        double ce1 = -1e308, ce2 = -1e308, ce3v = -1e308;
        if (has_score[i] && i < (int)ce3_of.size()) {
          ce1 = ce3_of[(size_t)i][0];
          ce2 = ce3_of[(size_t)i][1];
          ce3v = ce3_of[(size_t)i][2];
        }
        int full = (g_sentence_mode && i < (int)win_fm.size() &&
                    win_fm[(size_t)i]) ? 1 : 0;
        debug_write_d(wid, (int)k + 1, ce, ce1, ce2, ce3v, eff, fb, u1, full,
                      fused_of[i], sdelta, ce_rank[i], (int)k + 1,
                      i < (int)pen_of.size() ? pen_of[(size_t)i] : 0.0);
      }
    }
    // 实时调试 C 行（2026-11-10；2026-11-11 协议 v3：同时发"原始计数"与
    // "得分项"两套——衰减计数(eff)/累计次数(uni) 是证据，词频得分(β·log1p(eff))
    // /累计得分(log p1) 是真正进融合的项；尾接 CE 三分量 ce1/ce2/ce3（未乘
    // kCeW 权重，查看器常显）：窗口候选按最终序（ce/fused/cerank 取自重排
    // 状态）+ 层1 尾窗透传（win=0，无 CE 分），上限 20 行。order 空时（评分
    // 整体失败）窗口按引擎序全 win=1 无分。v5（2026-11-14）行尾再追加修正
    // 分 pf = CE 偏置的负幅度（0 = 未命中/正分；旧查看器兼容）——总分已含 −λ, 查看器
    // 总分格据此补 −λ 标注恢复逐项验算（append-only, 旧查看器忽略）。
    // v7（2026-11-21）行尾再追加 seg = token 边界段显（"词"列：单 token 词
    // 原样、真实多 token 词段间 '/'、2 token 拼成的字合并整字——token 化
    // 在下方评分窗候选循环统一做，尾窗透传无 token 化 → 空串，查看器显示
    // 原词）。同日查看器显示口径（协议零改动部分）：修正分专属列删除
    // （命中时折进 CE 格数值 + 公式尾项，本端 ce/sdelta 照发不合并）。
    // L 头行也在此发（评分/融合后 ev_ms 才是终值；尾部字段 prep = 上文 KV
    // 预解码命中、v4 追加 ctx_used = 推理实际使用的上文尾部文本（调试窗口
    // 灰显前缀）。
    // 第 3 字段原为评分缓存 HIT/MISS——缓存已删（2026-11-11），保留字段位置
    // 发 "-"：旧查看器显示"评缓 -"，新查看器不显示该列。
    // n_seen 字段已删（2026-11-17：不参与打分, 连记录一并取消）；查看器按
    // 字段数兼容旧行（>12 取第 13 字段，否则第 12 字段 = ctx_used）。
    if (g_debug_fusion) {
      char msb[16];
      snprintf(msb, sizeof(msb), "%.0f", ev_ms);
      live_send(std::string("L|") + now_hms() + "|" + live_esc(input_) + "|-|" +
                src_ + "|" +
                live_esc(ctx) + "|" + std::to_string((long long)g_user_tick) +
                "|" + msb + "|1|" +
                std::to_string((int)candidates_.size()) + "|" +
                (prep_hit ? "1" : "0") + "|" +
                live_esc(ctx_used));
      // v9（2026-12-04）：整句模式 beam 摘要——查看器「整句模式区」数据源
      //（pinned 的 beam 句/自信前缀不在 C 行流里，此前调试窗看不到）。
      // B|time|code|top句|pfull|full_confident|自信前缀|prefix_end
      if (sent_on && beam_ok) {
        live_send(std::string("B|") + now_hms() + "|" + live_esc(input_) +
                  "|" +
                  live_esc(beam_res.sentences.empty()
                               ? std::string()
                               : beam_res.sentences[0].text) +
                  "|" + live_num(beam_res.pfull) + "|" +
                  (beam_res.full_confident ? "1" : "0") + "|" +
                  live_esc(std::string()) + "|" +   // 前缀槽退役（2026-12-13）：字段留空保持协议位
                  std::to_string(beam_res.prefix_end));
      }
      // v8（2026-11-30）：句子 CE 表——查看器独立区域三列（组句 / 总 CE /
      // CE 求和式）。行序 = sent_texts（ngram 序，行预算内最多 5 条）；
      // 字段：T|time|code|seg|sum|ce_csv|sel（sel=1 = 当前显示置顶的组句）。
      // 组句列 seg 与词列同口径（token 段间 '/'）。
      if (sent_ce_on) {
        for (size_t k = 0; k < sent_sum_list.size(); k++) {
          live_send(std::string("T|") + now_hms() + "|" + live_esc(input_) +
                    "|" + live_esc(sent_seg_list[k]) + "|" +
                    live_num(sent_sum_list[k]) + "|" + sent_tok_list[k] + "|" +
                    (k < sent_sel_list.size() && sent_sel_list[k] ? "1" : "0"));
        }
      }
      std::map<std::string, int> eng_rank;  // 引擎原序（首现位置）
      for (size_t i = 0; i < allc.size(); i++)
        if (!eng_rank.count(allc[i]->text()))
          eng_rank[allc[i]->text()] = (int)i + 1;
      int emitted = 0;
      // src_idx = ce3_of 下标（层2 窗内候选）；-1 = 尾窗/无评分分量
      auto live_c = [&](const an<Candidate> &c, int src_idx,
                        const std::string &ce, const std::string &fused,
                        int cerank, int fin, int full, int win) {
        if (emitted >= 20)
          return;
        emitted++;
        const std::string qc = cand_query_code(c, input_, seg_start_);
        double eff = user_freq_eff(c->text(), qc);
        double fb = g_freq_beta * std::log1p(eff);
        double u1 = user_unigram_term(c->text(), qc);
        // v5: 旧 pf = 负分幅度（仅扣分，0=未命中），保留给旧查看器；
        // v6 (2026-11-17): 行尾追加有符号 sdelta（+200/+100/-5/0）。
        double sdelta = 0.0;
        if (cb_on)
          sdelta += ce_bias_delta(cb_tbl, c->text(), input_);
        if (share_tbl)
          sdelta += ce_share_delta(*share_tbl, c->text(), c->start(), c->end(),
                                   input_, seg_start_);
        double pf = sdelta < 0.0 ? -sdelta : 0.0;
        std::string ce1, ce2, ce3s, ce4s, tws;
        if (src_idx >= 0 &&
            src_idx < (int)ce3_of.size()) {
          ce1 = live_num(ce3_of[(size_t)src_idx][0]);
          ce2 = live_num(ce3_of[(size_t)src_idx][1]);
          ce3s = live_num(ce3_of[(size_t)src_idx][2]);
          // v9（2026-12-04）：ce4 / 尾长项（NAN = 未算，live_num 出空串）
          ce4s = live_num(ce3_of[(size_t)src_idx][3]);
          tws = live_num(ce3_of[(size_t)src_idx][4]);
        }
        auto er = eng_rank.find(c->text());
        // v7: seg = token 边界段显——尾窗透传（src_idx=-1）无 token 化 → 空串
        std::string seg = (src_idx >= 0 && src_idx < (int)seg_of.size())
                              ? seg_of[(size_t)src_idx] : std::string();
        live_send("C|" +
                  std::to_string(er != eng_rank.end() ? er->second : 0) +
                  "|" + live_esc(c->text()) + "|" + live_num(fb + u1) + "|" +
                  ce + "|" + live_num(eff) + "|" +
                  std::to_string(user_uni_count(c->text(), input_)) + "|" + fused +
                  "|" + std::to_string(full) + "|" + std::to_string(cerank) +
                  "|" + std::to_string(fin) + "|" + std::to_string(win) +
                  "|" + ce1 + "|" + ce2 + "|" + ce3s + "|" +
                  live_num(fb) + "|" + live_num(u1) + "|" +
                  live_num(pf) + "|" + live_num(sdelta) + "|" +
                  live_esc(seg) + "|" + ce4s + "|" + tws + "|" +
                  live_esc(c->type()));
                  // v3: 词频得分/累计得分; v5: 修正分 pf; v6: 有符号 sdelta;
                  // v7: token 边界段显 seg（"词"列按真实 token 边界分段）
                  // v9 (2026-12-04): 尾追 ce4 / 尾长项 / 候选 type（llm_oov
                  // = OOV 注入词；旧查看器按字段数兼容，新查看器解析）
      };
      if (!order.empty()) {
        std::vector<int> fin_rank(candidates_.size(), 0);
        for (size_t k = 0; k < order.size(); k++)
          fin_rank[(size_t)order[k]] = (int)k + 1;
        for (int i : order)
          live_c(candidates_[(size_t)i], i,
                 has_score[(size_t)i] ? live_num(score_of[(size_t)i]) : "",
                 live_num(fused_of[(size_t)i]), ce_rank[(size_t)i],
                 fin_rank[(size_t)i], dbg_full[(size_t)i] ? 1 : 0, 1);
        int base = (int)candidates_.size();
        for (size_t j = 0; j < tail.size(); j++)
          live_c(tail[j], -1, "", "", 0, base + (int)j + 1, 0, 0);
      } else {
        for (size_t i = 0; i < candidates_.size(); i++)
          live_c(candidates_[i], (int)i, "", "", 0, (int)i + 1, 0, 1);
        int base = (int)candidates_.size();
        for (size_t j = 0; j < tail.size(); j++)
          live_c(tail[j], -1, "", "", 0, base + (int)j + 1, 0, 0);
      }
    }
    // 字词菜单特征 dump（2026-12-13，逐词选择 LTR 数据集）：每键一次
    // Collect 输出一块（头 + 最终显示序逐候选行），协议与 sdump 同构（探针
    // 按 code 聚合 block）。词模式采集（beam 关）时 CE1-3 = 字词评分窗实算
    // 分量——无 beam 整句、无免费路径 CE，候选词 CE 一二三全部自算
    // （2026-12-13 用户令：训练/生产同口径）。生产默认关：
    // RIME_LLM_WORD_DUMP=1 才输出，零成本。
    //   wdump_h  code n_all sm ncand ntail ctx_used
    //   wdump    code fin i_in text start end span type win cov full cerank
    //            ce1 ce2 ce3 sdelta ntok
    //   fin = 最终显示序（层2 融合序 + 尾窗透传）；i_in = 引擎输入序下标
    //   （尾窗 = -1）；cov = CE 在位（评分窗且 has_score）；full = 满覆盖
    //   窗内；cerank = 组内 CE 名次；ntok = token 数。
    static const bool word_dump = [] {
      const char *e = getenv("RIME_LLM_WORD_DUMP");
      return e && e[0] == '1';
    }();
    if (word_dump) {
      auto esc_tab_w = [](std::string s) {
        for (auto &ch : s)
          if (ch == '\t' || ch == '\n' || ch == '\r') ch = ' ';
        return s;
      };
      fprintf(stderr, "wdump_h\t%s\t%zu\t%d\t%zu\t%zu\t%s\n",
              input_.c_str(), candidates_.size() + tail.size(),
              g_sentence_mode ? 1 : 0, candidates_.size(), tail.size(),
              esc_tab_w(ctx_used).c_str());
      std::vector<int> wfin(candidates_.size() + tail.size(), 0);
      const int wbase = (int)candidates_.size();
      if (!order.empty()) {
        for (size_t k = 0; k < order.size(); k++)
          wfin[(size_t)order[k]] = (int)k + 1;
        for (size_t j = 0; j < tail.size(); j++)
          wfin[candidates_.size() + j] = wbase + (int)j + 1;
      } else {
        for (size_t i = 0; i < candidates_.size(); i++)
          wfin[i] = (int)i + 1;
        for (size_t j = 0; j < tail.size(); j++)
          wfin[candidates_.size() + j] = wbase + (int)j + 1;
      }
      auto wdump_row = [&](const an<Candidate> &c, int fin, int i_in, int win,
                           int cov, int full, int cerank, double c1, double c2,
                           double c3, double sdelta, int ntok) {
        const long long s = (long long)c->start();
        const long long e2 = (long long)c->end();
        const long long sp =
            (s >= (long long)seg_start_ && e2 > s &&
             (size_t)e2 <= input_.size() + 1)
                ? e2 - (long long)seg_start_
                : (long long)utf8_len(c->text());
        fprintf(stderr,
                "wdump\t%s\t%d\t%d\t%s\t%d\t%d\t%lld\t%s\t%d\t%d\t%d\t%d\t"
                "%.4f\t%.4f\t%.4f\t%.4f\t%d\n",
                input_.c_str(), fin, i_in, esc_tab_w(c->text()).c_str(),
                (int)s, (int)e2, sp,
                c->type().empty() ? "-" : esc_tab_w(c->type()).c_str(), win,
                cov, full, cerank, c1, c2, c3, sdelta, ntok);
      };
      for (size_t i = 0; i < candidates_.size(); i++) {
        const an<Candidate> &c = candidates_[i];
        const bool cov = i < has_score.size() && has_score[i];
        double c1 = 0.0, c2 = 0.0, c3 = 0.0;
        if (cov && i < ce3_of.size()) {
          c1 = ce3_of[i][0];
          c2 = ce3_of[i][1];
          c3 = ce3_of[i][2];
        }
        // CE 偏置（2026-12-13 用户令入特征）：与 D 行同式——(词,码) 折扣 +
        // 单字字-音节折扣，仅 CE 在位候选（偏置只随 CE 分生效）
        double sd = 0.0;
        if (cov) {
          if (cb_on)
            sd += ce_bias_delta(cb_tbl, c->text(), input_);
          if (share_tbl)
            sd += ce_share_delta(*share_tbl, c->text(), c->start(), c->end(),
                                 input_, seg_start_);
        }
        auto toks = tokenize(c->text().c_str());
        wdump_row(c, wfin[i], (int)i, 1, cov ? 1 : 0,
                  (i < dbg_full.size() && dbg_full[i]) ? 1 : 0,
                  i < ce_rank.size() ? ce_rank[i] : 0, c1, c2, c3, sd,
                  (int)toks.size());
      }
      for (size_t j = 0; j < tail.size(); j++) {
        auto toks = tokenize(tail[j]->text().c_str());
        wdump_row(tail[j], wfin[candidates_.size() + j], -1, 0, 0, 0, 0,
                  0.0, 0.0, 0.0, 0.0, (int)toks.size());
      }
    }
    if (!order.empty()) {
      // 应用顺序 (缓存命中与真实评分共用): 未匹配候选(新候选)落尾部
      std::vector<an<Candidate>> reranked;
      std::vector<bool> used(candidates_.size(), false);
      for (int i : order)
        if (i >= 0 && (size_t)i < candidates_.size() && !used[i]) {
          reranked.push_back(candidates_[i]);
          used[i] = true;
        }
      for (size_t i = 0; i < candidates_.size(); i++)
        if (!used[i])
          reranked.push_back(candidates_[i]);
      candidates_ = std::move(reranked);
    }
  }

  // ═══ 最终序（2026-11-24 phrase-only，评分/未评分/加载中等所有路径共用）═══
  // 组句 ngram 序首选 1 条置顶（句子不参与 CE 重排）→ 窗口融合序（等长词与
  // 子词统一概率序）→ 窗外层1 序。三块输出（FM 窗 / FM 窗外 / PM 块）与
  // "匹配在前、部分在后"不变量随之退役（用户 2026-11-24 定案）。
  std::string wcomp;   // v9 联想类标（窗内;最终序），W 行尾字段
  {
    an<Candidate> best_gen;
    // 2026-11-30 修（用户定案「句子候选只显示一个，且必须是满句」）：
    // 唯一句子槽 = **满覆盖**（end == seg_end）且**非联想/补全**
    //（`cand_is_completion`；精确词条的字数 == 音节数）的候选。
    // ① ngram 满覆盖注入（gen_disp_text；sent_ce 选优已替换到该对象上）
    //    优先——有组句用组句。
    // ② 无组句（短码 <3 音节 / 组句空）：按**融合序**取首个满段精确候选
    //    （candidates_ = 窗内融合序，tail = 窗外层1 序）。短音节时句子就是
    //    词，由 CE + 用户词频融合决定，不再用引擎原序。
    // ③ 都没有（尾部不是完整音节序列，如 jintiantv）→ 不伪造句子，退回
    //    引擎序。
    // 旧版 sent_ce 关闭时用 gen_texts[0] 把**半句**（jintiantq 的「今天」
    // cover 7/9）抬到首位，压掉引擎满句「今天天气」——已修。
    if (g_sentence_mode && beam_cands.empty() && !beam_unpinned) {
      if (!gen_disp_text.empty()) {
        for (const auto &c : allc)
          if (c->text() == gen_disp_text) {
            best_gen = c;
            break;
          }
      }
      if (!best_gen) {
        for (const auto &c : candidates_) {
          if (c->start() == seg_start_ && c->end() == seg_end_ &&
              !cand_is_completion(c)) {
            best_gen = c;
            break;
          }
        }
      }
      if (!best_gen) {
        for (const auto &c : tail) {
          if (c->start() == seg_start_ && c->end() == seg_end_ &&
              !cand_is_completion(c)) {
            best_gen = c;
            break;
          }
        }
      }
    }
    std::vector<an<Candidate>> out;
    out.reserve(candidates_.size() + tail.size() + 2);
    if (!beam_cands.empty() &&
        !(g_sentence_mode && g_sent_engine_order && beam_unpinned &&
          !g_beam_force_pin)) {
      // 统一整句：候选 1（LLM 句）/ 候选 2（自信前缀 / 第二句）固定置顶；
      // 直通 + 短码同台例外：beam 词已在引擎序里（去重），不前置。
      for (const auto &c : beam_cands) out.push_back(c);
    } else if (best_gen) {
      out.push_back(best_gen);
    }
    // v9 类标（2026-11-27）：联想候选在**窗内（融合序）/ 最终序**中的 1 基
    // 位次。此刻 candidates_ 仍是窗口融合序 → 先采一份；排序后再采最终序。
    const std::string comp_w = comp_positions(candidates_);
    if (g_sentence_mode && !g_sent_engine_order) {
      // 显示序（2026-11-27 用户定案）：按**原生类型优先级**分层——
      //   ① span（候选覆盖到的输入字符数 = end() - seg_start_）降序 = 前长后短；
      //   ② 同 span 内**精确在前、联想/补全在后**（镜像原生 userdb predictive
      //      rotate：长词联想之前须先出严格匹配）；
      //   ③ 同层内保持既有次序：窗内 = 融合序、窗外 = 层1 序；1 字再分整读层
      //      （2026-11-26 定案①，tier 不进融合分）。
      // 旧版用「字数」代理 span：联想词字数 = 覆盖音节数 + 1 → 被字数序顶到
      // 窗口首位（fudandaxue 出「复旦大学站」压「复旦大学」：语料 27.5% vs
      // 原生引擎 4.5%）；尾块原为纯层1 序（51% 的联想词掉到 #3 之后）。
      // 现在窗口与尾块用同一个键（窗内排前 = 同层内 CE 优先），尾块也有先长
      // 后短。字词模式（非整句）不走此块，行为不变。
      std::vector<an<Candidate>> seq;
      seq.reserve(candidates_.size() + tail.size() + extra_cands.size());
      for (auto &c : candidates_)
        if (!beam_texts.count(c->text())) seq.push_back(c);
      for (auto &c : tail)
        if (!beam_texts.count(c->text())) seq.push_back(c);
      for (auto &c : extra_cands) seq.push_back(c);
      // 2026-12-10 用户令：OOV 注入词与同层候选一起排序（生成侧已收窄到
      // 完整全拼词，不再是 share 顶格的缩写片段/同音变体，无需恒尾）。
      // 单字块内再按整读层分两段（对齐 seq）
      std::vector<char> tier1(seq.size(), 0);   // 1 = 前缀简拼 / 纠错
      {
        const std::map<std::string, std::string> *syl = nullptr;
        if (syll_chars_table(&syl)) {
          for (size_t i = 0; i < seq.size(); i++) {
            if (utf8_len(seq[i]->text()) != 1)
              continue;
            const long long s = (long long)seq[i]->start();
            const long long e = (long long)seq[i]->end();
            const long long s0 = s - (long long)seg_start_;
            const long long e0 = e - (long long)seg_start_;
            if (s0 < 0 || e0 <= s0 || (size_t)e0 > input_.size())
              continue;
            std::string key;
            if (!syll_judge(*syl, seq[i]->text(),
                            input_.substr((size_t)s0, (size_t)(e0 - s0)),
                            &key))
              tier1[i] = 1;
          }
        }
      }
      std::vector<long long> span(seq.size(), 0);
      std::vector<char> comp(seq.size(), 0);
      for (size_t i = 0; i < seq.size(); i++) {
        comp[i] = cand_is_completion(seq[i]) ? 1 : 0;
        const long long s = (long long)seq[i]->start();
        const long long e = (long long)seq[i]->end();
        const long long sp = e - (long long)seg_start_;
        // span 不可用（无 start/_end 的候选）→ 退回字数
        span[i] = (s >= (long long)seg_start_ && e > s &&
                   (size_t)e <= input_.size() + 1)
                      ? sp
                      : (long long)utf8_len(seq[i]->text());
      }
      std::vector<size_t> di(seq.size());
      for (size_t i = 0; i < di.size(); i++)
        di[i] = i;
      std::stable_sort(di.begin(), di.end(), [&](size_t a, size_t b) {
        if (span[a] != span[b])
          return span[a] > span[b];
        if (comp[a] != comp[b])
          return comp[a] < comp[b];
        const bool oa = utf8_len(seq[a]->text()) == 1;
        const bool ob = utf8_len(seq[b]->text()) == 1;
        if (oa && ob && tier1[a] != tier1[b])
          return tier1[a] < tier1[b];
        return false;
      });
      // OOV 摆放臂（2026-12-11 消融）：class_tail = 同类（同 span 层）末尾
      if (g_oov_order == "class_tail") oov_place_class_tail(di, seq, span);
      for (size_t i : di)
        out.push_back(seq[i]);
    } else if (g_sentence_mode && g_sent_engine_order && g_sent_wordrank &&
               beam_ok && !beam_res.rank_words.empty()) {
      // 层内 beam 排序（2026-12-09 用户令；2026-12-10 扩到全窗口）：
      // **类型分层仍是第一优先级**——span（覆盖输入字符数）降序 → 同 span
      // 精确在联想/补全前 → 单字整读在前缀简拼/纠错前；**层间顺序不变**，
      // 只在层内把 LLM beam 到的字词按 rank_words 名次前置，未命中保持
      // 引擎原序。收集窗口内所有候选（不只满覆盖）都参与层内重排；OOV
      // 注入词与同层候选一起排序（2026-12-10），候选 1/2 恒置顶。零额外
      // 推理：只用 beam 已有的 rank_words 池。
      // 命中表（hoisted，协议 v10 C 行 whit/wrank 复用）：键 = (词,start,end)
      // 绝对坐标——beam 的 rank_words 偏移与候选 start()/end() 同坐标系
      // （都是整个 input_）。旧写法用 (0, full_off) 只在首段正确，续段
      // （自信前缀确认后 seg_start_>0）恒 miss。
      sent_wrank.clear();
      sent_wrank.reserve(beam_res.rank_words.size() * 2);
      for (size_t i = 0; i < beam_res.rank_words.size(); i++) {
        const auto &w = beam_res.rank_words[i];
        std::string k = w.text;
        k += '\x1f';
        k += std::to_string(w.start);
        k += '\x1f';
        k += std::to_string(w.end);
        sent_wrank.emplace(std::move(k), (int)i);
      }
      // 免费 / 低价 CE（2026-12-10 方案 A + 同日晚扩面，用户令「OOV 同台
      // 竞技必须给证据；免费词 CE 补入，CE2 不绑 OOV 条件」）：
      //   ① token 序列 = beam 终态路径（Result.paths）前缀 → 路径每步绝对
      //      CE（beam 已付过 decode，零成本）；
      //   ② 单 token 候选 → CE1 取 ctx 根行（beam_root_keep，零 decode；
      //      n=1 时加权式恰为 CE1）——**所有 span** 的同起点候选都覆盖，
      //      不再只限满覆盖层；
      //   ③ 未覆盖的 2+ token 候选 → 批量补算 CE2/CE3：一次 step 一个
      //      decode 批（≈8.7ms/步，与候选数弱相关），env
      //      RIME_LLM_SENT_CESTEPS=0/2/3/4（0=关）。
      //      2026-12-11 用户令曾默认 2（CE3 消融零收益、不值 6–9ms/键）；
      //      2026-12-13 用户令改回**默认 3**——树模型改用逐词选择数据训练
      //      （无 beam 整句、无免费 CE），候选词 CE 一二三必须全部实算，
      //      服务端特征与训练同口径，CE3 每键 +6–9ms 换 ce3 特征在位。
      // A/B：RIME_LLM_SENT_FREECE=0 关免费行；RIME_LLM_SENT_MIX=1 层间混排。
      static const bool free_ce = [] {
        const char *e = getenv("RIME_LLM_SENT_FREECE");
        return !(e && e[0] == '0');
      }();
      // 2026-12-10 用户令：CE2 不再绑 OOV 条件，未覆盖的 2+ token 候选尽量
      // 都补。2026-12-11 用户令默认 3→2（CE3 消融零收益）；2026-12-13 用户令
      // 回**默认 3**：逐词选择树训练/服务同口径，候选词 CE 一二三全算
      // （2=只收 2-token，3/4 收全部 2+ token，见下方队列条件）。
      static const int ce_fill_steps = [] {
        const char *e = getenv("RIME_LLM_SENT_CESTEPS");
        int v = e ? atoi(e) : 3;
        if (v < 0) v = 0;
        if (v > 4) v = 4;
        return v;
      }();
      static const size_t ce_fill_maxq = [] {
        const char *e = getenv("RIME_LLM_SENT_CE_MAXQ");
        int v = e ? atoi(e) : 32;
        if (v < 0) v = 0;
        return (size_t)v;
      }();
      // 0 成本近似（2026-12-10 实验）：多 token 未覆盖候选按「逐 token CE1
      // 加权和」估 CE（根行分布，忽略词内条件）——验证能否替代批量 decode。
      static const bool ce1_sum = [] {
        const char *e = getenv("RIME_LLM_SENT_CE1SUM");
        return e && e[0] == '1';
      }();
      // 树模型特征 dump（2026-12-10，离线 LTR 数据集构造用）：每个同窗
      // 候选一行，**排序前 seq 序**（引擎/注入输入序）——含 span/类型/层/
      // CE/beam 名次/token 数，供离线训练；生产默认关，零成本。
      static const bool sent_dump = [] {
        const char *e = getenv("RIME_LLM_SENT_DUMP");
        return e && e[0] == '1';
      }();
      const std::string top_text =
          beam_res.sentences.empty() ? std::string()
                                     : beam_res.sentences[0].text;
      // ctx 根行归一化量（单 token CE1 共用一次 O(vocab) 扫描）
      const int ce_vs = g_vocab ? llama_vocab_n_tokens(g_vocab) : 0;
      float beam_ce_m = 0;
      double beam_ce_lse = 0;
      bool ce_root_ok = false;
      if (free_ce && ce_vs > 0 && (int)beam_root_keep.size() >= ce_vs) {
        logits_normalizer(beam_root_keep.data(), ce_vs, beam_ce_m, beam_ce_lse);
        ce_root_ok = true;
      }
      const std::map<std::string, std::string> *syl = nullptr;
      syll_chars_table(&syl);
      std::vector<an<Candidate>> seq;
      auto classify = [&](const an<Candidate> &c) {
        if (beam_texts.count(c->text())) return;   // 已置顶（候选 1/2）
        // OOV 注入词与同层候选一起排序（2026-12-10 用户令）：生成侧已收窄
        // 到完整全拼词，不再是缩写片段/同音洪水，无需恒尾。
        seq.push_back(c);
      };
      for (auto &c : candidates_) classify(c);
      for (auto &c : tail) classify(c);
      for (auto &c : extra_cands) seq.push_back(c);   // 多前缀候选进池排序
      static const bool wr_dbg = [] {
        const char *e = getenv("RIME_LLM_SENT_WORDRANK_DBG");
        return e && e[0] == '1';
      }();
      if (wr_dbg)
        fprintf(stderr, "wr: seg=%zu..%zu n=%zu\n", seg_start_, seg_end_,
                seq.size());
      if (!seq.empty()) {
        w_wordrank = true;
        std::vector<long long> span(seq.size(), 0);
        std::vector<char> comp(seq.size(), 0), tier(seq.size(), 0);
        std::vector<char> hit(seq.size(), 0);
        std::vector<char> cov(seq.size(), 0);     // 免费行 CE 命中
        std::vector<char> istop(seq.size(), 0);   // beam 首选句
        std::vector<double> cev(seq.size(), 0.0); // 加权 CE（仅 cov）
        std::vector<int> rankv(seq.size(), 0);
        std::vector<int> ntok(seq.size(), 0);     // token 数（dump 特征）
        std::vector<char> inq(seq.size(), 0);     // 进 CE 补算队列（dump 诊断）
        std::vector<std::vector<llama_token>> ce_fill_toks;  // CE2+ 补算队列
        std::vector<size_t> ce_fill_idx;
        // CE 分量（2026-12-10 LTR 扩展特征）：免费路径/根行 CE1/批量补算
        // 三来源原始分量；cesrc = 0 免费·根行 / 1 补算 / 2 无证据。
        std::vector<std::array<double, 5>> cec(seq.size());
        for (auto &a : cec) a.fill(0.0);
        std::vector<char> cesrc(seq.size(), 2);
        for (size_t i = 0; i < seq.size(); i++) {
          const an<Candidate> &c = seq[i];
          comp[i] = cand_is_completion(c) ? 1 : 0;
          if (free_ce && !top_text.empty() && c->text() == top_text)
            istop[i] = 1;
          const long long s = (long long)c->start();
          const long long e = (long long)c->end();
          // span 不可用（无 start/_end 的候选）→ 退回字数（同 11-27 显示序）
          span[i] = (s >= (long long)seg_start_ && e > s &&
                     (size_t)e <= input_.size() + 1)
                        ? e - (long long)seg_start_
                        : (long long)utf8_len(c->text());
          std::string k = c->text();
          k += '\x1f';
          k += std::to_string(s);
          k += '\x1f';
          k += std::to_string(e);
          auto it = sent_wrank.find(k);
          if (it != sent_wrank.end()) {
            hit[i] = 1;
            rankv[i] = it->second;
          }
          if (syl && utf8_len(c->text()) == 1) {
            const long long s0 = s - (long long)seg_start_;
            const long long e0 = e - (long long)seg_start_;
            if (s0 >= 0 && e0 > s0 && (size_t)e0 <= input_.size()) {
              std::string key;
              if (!syll_judge(*syl, c->text(),
                              input_.substr((size_t)s0, (size_t)(e0 - s0)),
                              &key))
                tier[i] = 1;
            }
          }
          // CE 证据（仅同起点候选：跨起点的 CE 依赖前序词，不可比）：
          // 路径前缀 → 免费全式；单 token → 根行 CE1；其余 2+ token 攒批。
          std::vector<llama_token> toks;
          if (free_ce || sent_dump) {
            toks = tokenize(c->text().c_str());
            ntok[i] = (int)toks.size();
          }
          if (free_ce && s == (long long)seg_start_ && !toks.empty()) {
              // 2026-12-14 用户令（单字排序）：**beam 读音表读不出这个音 → 不发
              // CE 证据**。引擎 dict 里存在权重 0% 的多余读音（luna：还 xuan
              // 0%，主读 hai/huan），这类候选在 beam 词表里没有该读音边，但
              // 根行 CE1 只看「字频」不看「该音是否可能」→ 层内 CE 升序把
              // 还 顶到 xuan 第 2（实测 CE 8.86 最低，玄/选 10.8/11.0）。与
              // unk 守卫同类：LM 判不了这个读音 = 无证据（cov=0 保持引擎序）。
              const bool lex_ok = [&]() {
                const long long s0 = s - (long long)seg_start_;
                const long long e0 = e - (long long)seg_start_;
                if (s0 < 0 || e0 <= s0 || (size_t)e0 > input_.size())
                  return true;
                return rime_llm_beam::Beam::Instance().SupportsReading(
                    c->text(), input_.substr((size_t)s0, (size_t)(e0 - s0)));
              }();
              int hitp = -1;
              for (size_t p = 0; p < beam_res.paths.size() && hitp < 0; p++) {
                const auto &pr = beam_res.paths[p];
                if (toks.size() > pr.tids.size()) continue;
                bool eq = true;
                for (size_t kk = 0; kk < toks.size(); kk++)
                  if (pr.tids[kk] != (int)toks[kk]) {
                    eq = false;
                    break;
                  }
                if (eq) hitp = (int)p;
              }
              if (hitp >= 0) {
                const auto &pr = beam_res.paths[(size_t)hitp];
                const int n = (int)toks.size();
                double ce = 0.0;
                if (n >= 1) ce += pr.ces[0];
                if (n >= 2) ce += 1.10 * pr.ces[1];
                if (n >= 3) ce += 0.60 * pr.ces[2];
                if (n > 3) ce += 0.20 * (double)(n - 3);
                cov[i] = 1;
                cev[i] = ce;
                for (size_t k = 0; k < 3 && k < pr.ces.size(); k++)
                  cec[i][k] = pr.ces[k];
                cesrc[i] = 0;
              } else if (toks.size() == 1 && ce_root_ok && lex_ok &&
                         toks[0] != unk_token_id()) {
                // 单 token：加权式 = CE1（无尾长项）；根行解码 beam 已付。
                // 2026-12-14 用户令（单字排序）：**unk 不算 CE 证据**——词表
                // 外字 tokenize 成 unk（单 token），CE1(unk) 恒定（实测
                // luna kuan 髖寛窾梡 全 9.32）且低于常用字（宽 11.23），CE
                // 升序键会把全部词表外字顶到常用字前面（宽被埋两页外）。
                // 词表外 = LM 无法判字 → 无证据（cov=0），保持引擎原序。
                const double c1 = ce_target(beam_root_keep.data(), (int)toks[0],
                                            beam_ce_m, beam_ce_lse);
                cov[i] = 1;
                cev[i] = c1;
                cec[i][0] = c1;
                cesrc[i] = 0;
              } else if (ce1_sum && ce_root_ok && lex_ok &&
                         !toks_have_unk(toks)) {
                // 0 成本近似：逐 token 取根行 CE1 加权和（kCeW 同式，>3
                // token 走 0.20/步尾长项）。词内条件被忽略，仅作排序证据。
                // unk 同 CE1 分支排除（2026-12-14）。
                double ce = 0.0;
                const size_t nt = toks.size();
                for (size_t kk = 0; kk < nt; kk++) {
                  if (kk >= 3) {
                    ce += 0.20;
                    continue;
                  }
                  const double c = ce_target(beam_root_keep.data(),
                                             (int)toks[kk], beam_ce_m,
                                             beam_ce_lse);
                  ce += (kk == 0 ? 1.0 : (kk == 1 ? 1.10 : 0.60)) * c;
                }
                cov[i] = 1;
                cev[i] = ce;
              } else if (ce_fill_steps >= 2 && !beam_ctx_keep.empty() &&
                         ce_fill_toks.size() < ce_fill_maxq && lex_ok &&
                         !toks_have_unk(toks) &&
                         (int)toks.size() <= (int)utf8_len(c->text()) &&
                         (ce_fill_steps >= 3
                              ? (int)toks.size() >= 2
                              : (int)toks.size() == 2)) {
                // ce_steps=2 只收 2-token（score_batch 的 step3 对 ≥3
                // token 候选恒执行，混入会与 2 步尾长项重复计权）；≥3 步
                // 收全部 2+ token（n>steps 走 0.20/步尾长项，与方案 A 同式）。
                // 2026-12-14 用户令（单字排序）：**byte 后备不算 CE 证据**
                // ——token 数 > 字数 = 候选含词表外字（逐字节 3 token）。
                // 字节续的逐步代价天然偏低，加权 CE 会系统性低于真词表字
                // （实测 luna kuan：髖寛窾梡 全 9.32 < 宽 11.23），CE 升序
                // 键由此把生僻/异体字排到常用字前面（宽被埋两页外）。词表
                // 外字 = LM 无法判字 → 无证据（cov=0），保持引擎原序且排在
                // 有证据者之后。unk 混入的多字词同排除。
                ce_fill_toks.push_back(std::move(toks));
                ce_fill_idx.push_back(i);
                inq[i] = 1;
              }
          }
        }
        if (!ce_fill_toks.empty()) {
          // CE2+ 补算（2026-12-10 用户令：不绑 OOV 条件，2-token 未覆盖候
          // 选尽量都补；步数由 RIME_LLM_SENT_CESTEPS 定，score_batch 每步
          // 一次批 decode ≈8.7ms，尾长项按 0.20/步 线性补齐）。
          const auto ce_t0 = std::chrono::high_resolution_clock::now();
          auto *ce_mem = llama_get_memory(g_ctx);
          for (int sq = 1; sq <= 16; sq++)   // 直通 beam 合批遗留 1..16
            llama_memory_seq_rm(ce_mem, sq, 0, -1);
          std::vector<double> ce_fill_sc;
          std::vector<std::array<double, 5>> ce_fill_cec;
          if (score_batch(beam_ctx_keep, ce_fill_toks, ce_fill_sc,
                          &ce_fill_cec, nullptr, nullptr, 0, ce_fill_steps,
                          nullptr, nullptr)) {
            for (size_t q = 0; q < ce_fill_sc.size() && q < ce_fill_idx.size();
                 q++) {
              if (ce_fill_sc[q] <= -1e9) continue;
              const size_t i = ce_fill_idx[q];
              cov[i] = 1;
              cev[i] = -ce_fill_sc[q];   // score = -加权 CE
              if (q < ce_fill_cec.size()) cec[i] = ce_fill_cec[q];
              cesrc[i] = 1;
            }
          }
          const char *cpd = getenv("RIME_LLM_CE_PROBE");
          if (cpd && cpd[0] == '1') {
            const auto ce_t1 = std::chrono::high_resolution_clock::now();
            fprintf(stderr, "cefill:   batch q=%zu steps=%d %.1fms\n",
                    ce_fill_toks.size(), ce_fill_steps,
                    std::chrono::duration<double, std::milli>(ce_t1 - ce_t0)
                        .count());
          }
        }
        // ── LTR 扩展特征（2026-12-10 用户令：旧 76 维前缀研究的可加项）──
        // 全部零新推理：只用 beam 句子/置信、已有 CE 证据与 rank_words。
        // 与 dump 同源（xe 数组），训练/推理列序完全一致。
        const size_t ns = seq.size();
        const size_t n_gen = beam_res.sentences.size();
        std::vector<int> tlen(ns, 0);
        for (size_t i = 0; i < ns; i++)
          tlen[i] = (int)utf8_len(seq[i]->text());
        const int top_len = (int)utf8_len(top_text);
        std::vector<double> p_t(ns, 0.0);
        std::vector<int> cnt_t(ns, 0), best_len(ns, 0);
        for (size_t i = 0; i < ns; i++) {
          const std::string &t = seq[i]->text();
          for (size_t s = 0; s < n_gen; s++) {
            const std::string &st = beam_res.sentences[s].text;
            if (st.size() >= t.size() && st.compare(0, t.size(), t) == 0) {
              p_t[i] += s < beam_res.sentence_p.size()
                            ? beam_res.sentence_p[s]
                            : 0.0;
              cnt_t[i]++;
              const int sl = (int)utf8_len(st);
              if (sl > best_len[i]) best_len[i] = sl;
            }
          }
        }
        int max_sent_len = 0;
        for (auto &s : beam_res.sentences) {
          const int sl = (int)utf8_len(s.text);
          if (sl > max_sent_len) max_sent_len = sl;
        }
        double p_tot = 0.0, p_max = 0.0;
        int max_tlen = 0;
        for (size_t i = 0; i < ns; i++) {
          p_tot += p_t[i];
          if (p_t[i] > p_max) p_max = p_t[i];
          if (tlen[i] > max_tlen) max_tlen = tlen[i];
        }
        double p_ent = 0.0;
        if (p_tot > 0.0)
          for (size_t i = 0; i < ns; i++) {
            const double q = p_t[i] / p_tot;
            if (q > 0.0) p_ent -= q * std::log(q);
          }
        std::vector<double> wshare(ns, 0.0);
        for (size_t i = 0; i < ns; i++) {
          if (!hit[i]) continue;
          const size_t wi = (size_t)rankv[i];
          if (wi < beam_res.rank_words.size())
            wshare[i] = beam_res.rank_words[wi].share;
        }
        double wshare_mx = 0.0, wshare_sec = 0.0;
        for (double v : wshare) {
          if (v > wshare_mx) {
            wshare_sec = wshare_mx;
            wshare_mx = v;
          } else if (v > wshare_sec) {
            wshare_sec = v;
          }
        }
        // 同终点 CE 分布（ss，旧 ss12 的可部署子集）：同一 end（同段码）内
        // 竞争候选的 CE 质量/熵/间距。注意与全窗 ce_rank/gap 口径不同。
        std::vector<double> ss_pmass(ns, 0.0), ss_ent(ns, 0.0),
            ss_wgap(ns, 0.0), ss_near(ns, 0.0), ss_range(ns, 0.0),
            ss_top2gap(ns, 0.0), ss_gap_ratio(ns, 0.0), ss_rankw(ns, 0.0),
            ss_n(ns, 0.0);
        for (size_t i = 0; i < ns; i++) {
          if (!cov[i]) continue;
          std::vector<double> g;
          for (size_t j = 0; j < ns; j++)
            if (cov[j] && seq[j]->end() == seq[i]->end())
              g.push_back(cev[j]);
          std::sort(g.begin(), g.end());
          ss_n[i] = (double)g.size();
          const double mn = g.front();
          double sw = 0.0;
          for (double v : g) sw += std::exp(-(v - mn));
          if (sw <= 0.0) sw = 1.0;
          ss_pmass[i] = std::exp(-(cev[i] - mn)) / sw;
          double ent = 0.0;
          for (double v : g) {
            const double q = std::exp(-(v - mn)) / sw;
            if (q > 0.0) ent -= q * std::log(q);
          }
          ss_ent[i] = ent;
          ss_range[i] = g.back() - g.front();
          ss_rankw[i] =
              (double)(std::lower_bound(g.begin(), g.end(), cev[i]) -
                       g.begin());
          if (g.size() > 1) ss_top2gap[i] = g[1] - g[0];
          double wgap = 0.0;
          for (double v : g) {
            if (v == cev[i]) continue;
            const double d = v - cev[i];
            if (d > 0.0 && (wgap == 0.0 || d < wgap)) wgap = d;
          }
          ss_wgap[i] = wgap;
          ss_gap_ratio[i] = ss_range[i] > 0.0 ? wgap / ss_range[i] : 0.0;
          int n_near = 0;
          for (double v : g)
            if (v <= cev[i] + 1.0) n_near++;
          ss_near[i] = (double)n_near;
        }
        // 统一扩展向量（列序 = dump 列序 = 重训后模型列序）
        std::vector<std::array<double, kLtrExtN>> xe(ns);
        for (size_t i = 0; i < ns; i++) {
          auto &e = xe[i];
          e.fill(0.0);
          const bool has = cov[i] != 0;
          e[0] = has ? cec[i][0] : 0.0;
          e[1] = has ? cec[i][1] : 0.0;
          e[2] = has ? cec[i][2] : 0.0;
          e[3] = (double)(std::max)(0, ntok[i] - 3);
          e[4] = has ? cev[i] / (double)(std::max)(ntok[i], 1) : 0.0;
          e[5] = has ? cev[i] / (double)(std::max)(tlen[i], 1) : 0.0;
          e[6] = ntok[i] > 0 ? (double)tlen[i] / (double)ntok[i] : 0.0;
          e[7] = (has && cesrc[i] == 1) ? 1.0 : 0.0;
          e[8] = p_t[i];
          e[9] = n_gen > 0 ? (double)cnt_t[i] / (double)n_gen : 0.0;
          e[10] = (double)n_gen;
          int prank = 0, nlong = 0;
          double pmax_long = 0.0;
          for (size_t j = 0; j < ns; j++) {
            if (p_t[j] > p_t[i]) prank++;
            if (tlen[j] > tlen[i]) {
              nlong++;
              if (p_t[j] > pmax_long) pmax_long = p_t[j];
            }
          }
          e[11] = (double)prank;
          e[12] = p_tot > 0.0 ? p_t[i] / p_tot : 0.0;
          e[13] = p_ent;
          e[14] = p_t[i] > 0.0
                      ? std::pow(p_t[i], 1.0 / (double)(std::max)(tlen[i], 1))
                      : 0.0;
          e[15] = (double)nlong;
          e[16] = pmax_long;
          e[17] = pmax_long - p_t[i];
          e[18] = (p_max > 0.0 && p_t[i] >= p_max - 1e-15) ? 1.0 : 0.0;
          e[19] = (double)(std::max)(
              0, (best_len[i] > 0 ? best_len[i] : max_sent_len) - tlen[i]);
          e[20] = max_tlen > 0 ? (double)tlen[i] / (double)max_tlen : 0.0;
          e[21] = (double)tlen[i] / (double)(std::max)((int)span[i], 1);
          const std::string &t = seq[i]->text();
          e[22] = (!top_text.empty() && t.size() < top_text.size() &&
                   top_text.compare(0, t.size(), t) == 0)
                      ? 1.0
                      : 0.0;
          e[23] = top_len > 0 ? (double)tlen[i] / (double)top_len : 0.0;
          e[24] = wshare[i];
          e[25] = wshare[i] - (wshare[i] == wshare_mx ? wshare_sec : wshare_mx);
          e[26] = ss_n[i];
          e[27] = ss_pmass[i];
          e[28] = ss_ent[i];
          e[29] = ss_wgap[i];
          e[30] = ss_near[i];
          e[31] = ss_range[i];
          e[32] = ss_top2gap[i];
          e[33] = ss_gap_ratio[i];
          e[34] = ss_rankw[i];
        }
        // 树模型特征 dump（2026-12-10，离线 LTR 数据集构造）：
        //   sdump_h  code nseq npaths p1 p2 pfull full_confident prefix_end prefix top
        //   sdump    code i text start end span type comp tier hit brank cov ce istop ntok
        //            seg_start inq  xe=<逗号分隔 35 个扩展特征>
        //   xe 列序（= 重训后模型列序，索引 36..70）：
        //     ce1 ce2 ce3 ce_tail ce_per_tok ce_per_char chars_per_tok ce_src
        //     p_t cnt_t n_gen p_rank p_share p_ent p_norm n_longer p_max_longer
        //     p_gap_long p_argmax srem tl_ratio t_chars_cov is_prefix_of_top
        //     prefix_cover_ratio wshare wshare_gap ss_n ss_pmass ss_ent ss_wgap
        //     ss_near ss_range ss_top2gap ss_gap_ratio ss_lead_rank_w
        // 行序 = 排序前 seq（引擎/注入输入序）；i 即输入名次（模型特征，非
        // 现行策略输出名次）。生产默认关（RIME_LLM_SENT_DUMP=1 才输出）。
        if (sent_dump) {
          auto esc_tab = [](std::string s) {
            for (auto &ch : s)
              if (ch == '\t' || ch == '\n' || ch == '\r') ch = ' ';
            return s;
          };
          const double p1 = beam_res.sentence_p.size() > 0
                                ? beam_res.sentence_p[0]
                                : 0.0;
          const double p2 = beam_res.sentence_p.size() > 1
                                ? beam_res.sentence_p[1]
                                : 0.0;
          const double p3 = beam_res.sentence_p.size() > 2
                                ? beam_res.sentence_p[2]
                                : 0.0;
          const std::string s2 = beam_res.sentences.size() > 1
                                     ? beam_res.sentences[1].text
                                     : std::string();
          const std::string s3 = beam_res.sentences.size() > 2
                                     ? beam_res.sentences[2].text
                                     : std::string();
          fprintf(stderr,
                  "sdump_h\t%s\t%zu\t%zu\t%.6f\t%.6f\t%.6f\t%d\t%d\t%s\t%s"
                  "\t%zu\t%zu\t%d\t%s\t%s\t%.6f\n",
                  input_.c_str(), seq.size(), beam_res.paths.size(), p1, p2,
                  beam_res.pfull, beam_res.full_confident ? 1 : 0,
                  beam_res.prefix_end, esc_tab(beam_res.prefix).c_str(),
                  esc_tab(top_text).c_str(), ce_fill_toks.size(),
                  beam_ctx_keep.size(), ce_fill_steps,
                  esc_tab(s2).c_str(), esc_tab(s3).c_str(), p3);
          for (size_t i = 0; i < seq.size(); i++) {
            const std::string ty = seq[i]->type();
            // 扩展特征一并 dump（列序 = xe 数组；训练/推理同源）
            std::string xs;
            xs.reserve((size_t)kLtrExtN * 8);
            for (int k = 0; k < kLtrExtN; k++) {
              if (k) xs += ',';
              xs += std::to_string(xe[i][k]);
            }
            fprintf(stderr,
                    "sdump\t%s\t%zu\t%s\t%d\t%d\t%lld\t%s\t%d\t%d\t%d\t%d"
                    "\t%d\t%.4f\t%d\t%d\t%lld\t%d\t%s\n",
                    input_.c_str(), i, esc_tab(seq[i]->text()).c_str(),
                    (int)seq[i]->start(), (int)seq[i]->end(), span[i],
                    ty.empty() ? "-" : esc_tab(ty).c_str(), (int)comp[i],
                    (int)tier[i], (int)hit[i], rankv[i], (int)cov[i], cev[i],
                    (int)istop[i], ntok[i], (long long)seg_start_, (int)inq[i],
                    xs.c_str());
          }
        }
        // 2026-12-10 LTR 树模型排序（用户令：把 span/类型/CE/beam 命中/置信/
        // 用户词频全部作为特征交给 LambdaMART，替代手写分层）。曾默认开
        // （12-10 公平复核 with-uf 81.3% vs no-uf 77.3%）。
        // **2026-12-13 用户令：树实验取消，退回手写规则**——逐词选择大样本
        // （3000 句留出）显示树 vs 手写规则打平（96.54% vs 96.45%，动作差
        // 4/3328），无 CE 偏置的树收益不足。默认**关** = 手写分层（span
        // 降序层优先，层内 istop/cov/加权 CE/hit/beam 名次，即做树前状态）。
        // A/B：RIME_LLM_SENT_LTR=1 重开树。输入名次 i/i_norm/i_rev 会退化
        // 为“模仿引擎序”，从未入模。
        static const bool ltr_on = [] {
          const char *e = getenv("RIME_LLM_SENT_LTR");
          return e && e[0] == '1';
        }();
        std::vector<double> ltr_sc;
        if (ltr_on) {
          const size_t n = seq.size();
          ltr_sc.assign(n, 0.0);
          std::vector<int> ce_order(n);
          std::vector<double> cov_ces;
          cov_ces.reserve(n);
          for (size_t i = 0; i < n; i++) {
            ce_order[i] = (int)i;
            if (cov[i]) cov_ces.push_back(cev[i]);
          }
          std::stable_sort(ce_order.begin(), ce_order.end(),
                           [&](int a, int b) {
                             if (cov[a] != cov[b]) return cov[a] > cov[b];
                             if (cov[a] && cev[a] != cev[b])
                               return cev[a] < cev[b];
                             return a < b;
                           });
          std::sort(cov_ces.begin(), cov_ces.end());
          const double ce_min = cov_ces.empty() ? 0.0 : cov_ces[0];
          const double ce_sec = cov_ces.size() > 1 ? cov_ces[1] : ce_min;
          std::vector<int> ce_rank(n, 0);
          for (size_t r = 0; r < ce_order.size(); r++)
            ce_rank[(size_t)ce_order[r]] = (int)r;
          long long span_max = 0;
          for (auto s : span) span_max = (std::max)(span_max, s);
          const double p1 =
              beam_res.sentence_p.size() > 0 ? beam_res.sentence_p[0] : 0.0;
          const double p2 =
              beam_res.sentence_p.size() > 1 ? beam_res.sentence_p[1] : 0.0;
          // 离线流式用户词频（add_uf_stream.py 同口径）：词级 word_agg 的
          // 衰减 eff / 累计 cum；uf_eff_gap = 本候选 − 组内最强竞争者。
          std::vector<double> uf_eff(n, 0.0), uf_uni(n, 0.0), uf_hit(n, 0.0);
          for (size_t i = 0; i < n; i++) {
            const std::string &wt = seq[i]->text();
            const double e = word_agg_eff(wt);
            const long long c = word_agg_cum(wt);
            uf_eff[i] = std::log1p(e);
            uf_uni[i] = std::log(1.0 + (double)c);
            uf_hit[i] = (e > 0.0 || c > 0) ? 1.0 : 0.0;
          }
          double uf_mx = 0.0;
          for (double u : uf_eff) uf_mx = (std::max)(uf_mx, u);
          double uf_sec = 0.0;
          bool uf_has_lower = false;
          for (double u : uf_eff) {
            if (u < uf_mx) {
              uf_sec = uf_has_lower ? (std::max)(uf_sec, u) : u;
              uf_has_lower = true;
            }
          }
          if (!uf_has_lower) uf_sec = uf_mx;
          for (size_t i = 0; i < n; i++) {
            const auto &c = seq[i];
            const int tl = (int)utf8_len(c->text());
            int n_gt = 0, n_eq = 0;
            for (auto s : span) {
              if (s > span[i]) n_gt++;
              if (s == span[i]) n_eq++;
            }
            // 前 kLtrFeatBase = 现役模型列；扩展列接在后面（重训后
            // kLtrFeatN 覆盖全量时 kLtrScore 自动读到 xe）。
            std::vector<double> x((size_t)kLtrFeatExtN, 0.0);
            x[kLtrF_span] = (double)span[i];
            x[kLtrF_tlen] = (double)tl;
            x[kLtrF_ntok] = (double)ntok[i];
            x[kLtrF_is_single] = tl == 1 ? 1.0 : 0.0;
            x[kLtrF_is_multi] = tl >= 2 ? 1.0 : 0.0;
            x[kLtrF_type_id] = (double)kLtrTypeId(c->type().c_str());
            x[kLtrF_comp] = (double)comp[i];
            x[kLtrF_tier] = (double)tier[i];
            x[kLtrF_hit] = (double)hit[i];
            x[kLtrF_brank] = (double)rankv[i];
            x[kLtrF_brank_cap] = (double)(std::min)(rankv[i], 32);
            x[kLtrF_cov] = (double)cov[i];
            x[kLtrF_ce] = cov[i] ? cev[i] : 0.0;
            x[kLtrF_ce_missing] = cov[i] ? 0.0 : 1.0;
            x[kLtrF_istop] = (double)istop[i];
            x[kLtrF_start] = (double)c->start();
            x[kLtrF_seg_start] = (double)seg_start_;
            x[kLtrF_span_rank] = (double)n_gt;
            x[kLtrF_span_max_gap] = (double)(span_max - span[i]);
            x[kLtrF_n_span_gt] = (double)n_gt;
            x[kLtrF_n_span_eq] = (double)n_eq;
            x[kLtrF_n] = (double)n;
            x[kLtrF_ce_rank] = (double)ce_rank[i];
            x[kLtrF_ce_min_gap] = cov[i] ? cev[i] - ce_min : 0.0;
            x[kLtrF_ce_second_gap] =
                cov[i] ? std::fabs(cev[i] - ce_sec) : 0.0;
            x[kLtrF_uf_eff] = uf_eff[i];
            x[kLtrF_uf_uni] = uf_uni[i];
            x[kLtrF_uf_hit] = uf_hit[i];
            x[kLtrF_uf_eff_gap] =
                uf_eff[i] - (uf_eff[i] == uf_mx ? uf_sec : uf_mx);
            x[kLtrF_p1] = p1;
            x[kLtrF_p2] = p2;
            x[kLtrF_pfull] = beam_res.pfull;
            x[kLtrF_full_confident] = beam_res.full_confident ? 1.0 : 0.0;
            x[kLtrF_prefix_end] = (double)beam_res.prefix_end;
            x[kLtrF_code_p_len] = (double)input_.size();
            x[kLtrF_ctxk] = (double)beam_ctx_keep.size();
            for (int k = 0; k < kLtrExtN; k++)
              x[(size_t)(kLtrFeatBase + k)] = xe[i][k];
            ltr_sc[i] = kLtrScore(x.data());
          }
        }
        // 2026-12-10 层间混排实验（env）：span 分层取消，同起点有 CE 证据
        // 的候选按「加权 CE + λ·覆盖字符数」跨层比较（λ = MIX_LEN nats/字，
        // >0 惩罚长词、<0 奖励长词；0 = 纯 CE）。无 CE 证据者恒在覆盖者后。
        static const bool mix_layer = [] {
          const char *e = getenv("RIME_LLM_SENT_MIX");
          return e && e[0] == '1';
        }();
        static const double mix_len = [] {
          const char *e = getenv("RIME_LLM_SENT_MIX_LEN");
          return e ? atof(e) : 0.0;
        }();
        std::vector<size_t> di(seq.size());
        for (size_t i = 0; i < di.size(); i++) di[i] = i;
        std::stable_sort(di.begin(), di.end(), [&](size_t a, size_t b) {
          if (ltr_on) {
            if (ltr_sc[a] != ltr_sc[b]) return ltr_sc[a] > ltr_sc[b];
            return false;
          }
          if (mix_layer) {
            if (istop[a] != istop[b]) return istop[a] > istop[b];
            if (comp[a] != comp[b]) return comp[a] < comp[b];
            if (utf8_len(seq[a]->text()) == 1 &&
                utf8_len(seq[b]->text()) == 1 && tier[a] != tier[b])
              return tier[a] < tier[b];
            if (cov[a] != cov[b]) return cov[a] > cov[b];
            if (cov[a] && cov[b]) {
              const double sa = cev[a] + mix_len * (double)span[a];
              const double sb = cev[b] + mix_len * (double)span[b];
              if (sa != sb) return sa < sb;
            }
            if (hit[a] != hit[b]) return hit[a] > hit[b];
            if (rankv[a] != rankv[b]) return rankv[a] < rankv[b];
            return false;
          }
          if (span[a] != span[b]) return span[a] > span[b];
          if (comp[a] != comp[b]) return comp[a] < comp[b];
          // tier 只在单字之间比较（整读层 vs 前缀简拼/纠错层）
          if (utf8_len(seq[a]->text()) == 1 && utf8_len(seq[b]->text()) == 1 &&
              tier[a] != tier[b])
            return tier[a] < tier[b];
          // 2026-12-10 方案 A：层内 CE（免费行）优先于 beam 命中名次——
          // beam 首选句恒为该层第一；其余命中免费行者按加权 CE 升序；
          // 未覆盖者保持在已覆盖者之后（无证据不前移）。
          if (istop[a] != istop[b]) return istop[a] > istop[b];
          if (cov[a] != cov[b]) return cov[a] > cov[b];
          if (cov[a] && cov[b] && cev[a] != cev[b]) return cev[a] < cev[b];
          if (hit[a] != hit[b]) return hit[a] > hit[b];
          if (rankv[a] != rankv[b]) return rankv[a] < rankv[b];
          return false;
        });
        // OOV 摆放臂（2026-12-11 消融）：class_tail = 同类（同 span 层）末尾
        // ——非 OOV 保持树/层内的相对序，注入词只摆位、不参与名次竞争。
        if (g_oov_order == "class_tail") oov_place_class_tail(di, seq, span);
        for (size_t i : di) out.push_back(seq[i]);
        // ── 调试模式候选 comment（2026-12-14 用户令）──
        // 只在 debug_fusion 开时写（生产零成本、界面零变化）。内容：
        //   ① 类型（层）——层是排序的第一优先级键，比分数的优先级高：
        //      span 数 + 标记 c=联想/补全 p=前缀简拼·纠错层 *=beam首选句
        //   ② 分数分解（四分量，与融合式同源）：
        //      CE = 加权 CE（无 CE 证据 → -）、b = CE 偏置（词/字-音节表）、
        //      f = 衰减用户词频分 β·log1p(eff)、u = 累计词频分
        //   句子候选（beam 组句）在同样四分量前加 P=句子概率。
        if (g_debug_fusion) {
          for (size_t i : di) {
            const std::string &t = seq[i]->text();
            const std::string qc = cand_query_code(seq[i], input_, seg_start_);
            double sdelta = 0.0;
            if (cov[i]) {
              if (cb_on) sdelta += ce_bias_delta(cb_tbl, t, input_);
              if (share_tbl)
                sdelta += ce_share_delta(*share_tbl, t, seq[i]->start(),
                                         seq[i]->end(), input_, seg_start_);
            }
            const double f = g_freq_beta * std::log(1.0 + user_freq_eff(t, qc));
            const double u = user_unigram_term(t, qc);
            // 是否 beam 组句候选（候选 1/2/3）→ 带该句概率
            std::string ptag;
            for (size_t k = 0; k < beam_res.sentences.size() &&
                               k < beam_res.sentence_p.size();
                 k++) {
              if (beam_res.sentences[k].text != t) continue;
              const double p = beam_res.sentence_p[k];
              if (p >= 0.0 && p <= 1.0001) {
                char pb[16];
                snprintf(pb, sizeof(pb), "P%.1f%% ", p * 100.0);
                ptag = pb;
              }
              break;
            }
            char ltag[24];
            if (!ptag.empty())
              snprintf(ltag, sizeof(ltag), "S");
            else
              snprintf(ltag, sizeof(ltag), "L%lld%s%s%s", span[i],
                       comp[i] ? "c" : "", tier[i] ? "p" : "",
                       istop[i] ? "*" : "");
            char cm[240];
            if (cov[i])
              snprintf(cm, sizeof(cm), "%s%s CE%.2f b%+.2f f%+.2f u%+.2f",
                       ptag.c_str(), ltag, cev[i], sdelta, f, u);
            else
              snprintf(cm, sizeof(cm), "%s%s CE- b%+.2f f%+.2f u%+.2f",
                       ptag.c_str(), ltag, sdelta, f, u);
            seq[i]->set_dbg_comment(cm);
          }
        }
        const char *cp = getenv("RIME_LLM_CE_PROBE");
        if (cp && cp[0] == '1') {   // 层内 CE 证据（2026-12-10 实验诊断）
          fprintf(stderr, "cefill: code=%s root=%d steps=%d n=%zu\n",
                  input_.c_str(), ce_root_ok ? 1 : 0, ce_fill_steps,
                  seq.size());
          for (size_t i : di)
            fprintf(stderr, "cefill:   %-6s span=%lld cov=%d ce=%.2f hit=%d "
                            "rank=%d\n",
                    seq[i]->text().c_str(), span[i], (int)cov[i], cev[i],
                    (int)hit[i], rankv[i]);
        }
      }
      if (wr_dbg) {
        fprintf(stderr, "wr out:");
        for (size_t i = 0; i < out.size() && i < 12; i++)
          fprintf(stderr, " %s", out[i]->text().c_str());
        fprintf(stderr, "\n");
      }
    } else {
      for (auto &c : candidates_)
        out.push_back(c);
      for (auto &c : tail)
        out.push_back(c);
    }
    candidates_.swap(out);
    // 2026-12-10 用户令：收集上限（kMaxCollect=200 / 10ms）之外的候选**按
    // 引擎原序补回菜单尾部**，不再丢弃。独立预算防简拼深枚举回归 2026-11-22
    // 卡死（全量枚举单码秒级）：默认 10ms / 512 条，env 可调；=0 关。
    //   RIME_LLM_DRAIN（默认 1）/ RIME_LLM_DRAIN_MS（10）/ RIME_LLM_DRAIN_MAX（512）
    static const bool drain_on = [] {
      const char *e = getenv("RIME_LLM_DRAIN");
      return !(e && e[0] == '0');
    }();
    static const int drain_ms = [] {
      const char *e = getenv("RIME_LLM_DRAIN_MS");
      int v = e ? atoi(e) : 10;
      return v < 0 ? 0 : v;
    }();
    static const size_t drain_max = [] {
      const char *e = getenv("RIME_LLM_DRAIN_MAX");
      int v = e ? atoi(e) : 512;
      return v <= 0 ? (size_t)512 : (size_t)v;
    }();
    if (drain_on) {
      const auto drain_t0 = std::chrono::steady_clock::now();
      size_t added = 0;
      while (added < drain_max) {
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - drain_t0)
                .count() > (long long)drain_ms)
          break;
        auto cand = translation_ ? translation_->Peek() : nullptr;
        if (!cand) break;
        translation_->Next();
        if (cand_text_garbage(cand->text())) continue;
        candidates_.push_back(cand);
        added++;
      }
      log_msg("drain: added=%zu total=%zu", added, candidates_.size());
      const char *dp = getenv("RIME_LLM_CE_PROBE");
      if (dp && dp[0] == '1')
        fprintf(stderr, "drain: %.1fms added=%zu total=%zu\n",
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - drain_t0)
                    .count(),
                added, candidates_.size());
    }
    // 2026-11-30 修（万象词典下整句模式「相同的字显示多个」）：sent_ce
    // 换选后的组句文本 B 往往同时存在于引擎池（万象 2.18M 词条把整句
    // 也收了）——注入只替换了初始显示句 A，B 的引擎候选仍在。最终按
    // 文本去重、保首现（置顶组句在最前），避免同一文本出现两次。
    {
      const size_t before = candidates_.size();
      std::vector<an<Candidate>> ded;
      std::set<std::string> used;
      ded.reserve(candidates_.size());
      for (auto &c : candidates_) {
        if (!used.insert(c->text()).second)
          continue;
        ded.push_back(c);
      }
      if (ded.size() != before) {
        candidates_.swap(ded);
        log_msg("ngram: dedupe %d→%d", (int)before,
                (int)candidates_.size());
      }
    }
    if (g_sentence_mode && !gen_texts.empty())
      log_msg("ngram: display gen_kept=%d total=%d", best_gen ? 1 : 0,
              (int)candidates_.size());
    wcomp = comp_w + ";" + comp_positions(candidates_);
  }
  // ── 直通调试行（协议 v10，2026-12-09）：L/B/U/C 一律按**最终候选序**发送
  // （candidates_ 已完成满覆盖层 beam 排序与同文本去重）——控制台行序 =
  // 候选框序，且能看到 wordrank 命中与用户词频先验证据。
  //  · B 尾追 uf_on|uf_tick|uf_hits|uf_bonus|rank_n（beam 用户词频状态）
  //  · U 每命中词一条：i|word|slice|eff|bonus（首选路径 token）
  //  · C 尾追 whit|wrank|wtier：满覆盖层 beam 命中 / rank_words 名次（1 基）/
  //    单字非整读层标记（与排序 tier 同口径）
  if (passthrough_live) {
    live_send(std::string("L|") + now_hms() + "|" + live_esc(input_) + "|-|" +
              src_ + "|" + live_esc(wctx) + "|" +
              std::to_string((long long)g_user_tick) + "|0|1|" +
              std::to_string((int)candidates_.size()) + "|" +
              (prep_hit ? "1" : "0") + "|");
    if (beam_ok) {
      double ubonus = 0.0;
      for (const auto &h : beam_res.uf_hits) ubonus += h.bonus;
      char ub[32];
      snprintf(ub, sizeof(ub), "%.2f", ubonus);
      live_send(std::string("B|") + now_hms() + "|" + live_esc(input_) + "|" +
                live_esc(beam_res.sentences.empty()
                             ? std::string()
                             : beam_res.sentences[0].text) +
                "|" + live_num(beam_res.pfull) + "|" +
                (beam_res.full_confident ? "1" : "0") + "|" +
                live_esc(std::string()) + "|" +   // 前缀槽退役（2026-12-13）：字段留空保持协议位
                std::to_string(beam_res.prefix_end) + "|" +
                (beam_res.uf_on ? "1" : "0") + "|" +
                std::to_string((long long)beam_res.uf_tick) + "|" +
                std::to_string((int)beam_res.uf_hits.size()) + "|" + ub + "|" +
                std::to_string(beam_res.rank_words.size()));
      int ui = 0;
      for (const auto &h : beam_res.uf_hits) {
        if (++ui > 8) break;
        std::string slice;
        if (h.start >= 0 && h.end > h.start &&
            (size_t)h.end <= input_.size())
          slice = input_.substr((size_t)h.start, (size_t)(h.end - h.start));
        char eb[32], bb[32];
        snprintf(eb, sizeof(eb), "%.1f", h.eff);
        snprintf(bb, sizeof(bb), "%.2f", h.bonus);
        live_send(std::string("U|") + now_hms() + "|" + live_esc(input_) + "|" +
                  std::to_string(ui) + "|" + live_esc(h.text) + "|" +
                  live_esc(slice) + "|" + eb + "|" + bb);
      }
    }
    const std::map<std::string, std::string> *syl = nullptr;
    syll_chars_table(&syl);
    int emitted = 0;
    for (size_t i = 0; i < candidates_.size() && emitted < 20; i++) {
      const an<Candidate> &c = candidates_[i];
      emitted++;
      const bool full_c = (c->start() == seg_start_ && c->end() == seg_end_ &&
                           !cand_is_sentence(c));
      int whit = 0, wrank = 0;
      {
        // 命中判定不限满覆盖（层内重排对全窗口生效）
        std::string k = c->text();
        k += '\x1f';
        k += std::to_string((long long)c->start());
        k += '\x1f';
        k += std::to_string((long long)c->end());
        auto it = sent_wrank.find(k);
        if (it != sent_wrank.end()) {
          whit = 1;
          wrank = it->second + 1;
        }
      }
      int wtier = 0;
      if (syl && utf8_len(c->text()) == 1) {
        const long long s0 = (long long)c->start() - (long long)seg_start_;
        const long long e0 = (long long)c->end() - (long long)seg_start_;
        if (s0 >= 0 && e0 > s0 && (size_t)e0 <= input_.size()) {
          std::string key;
          if (!syll_judge(*syl, c->text(),
                          input_.substr((size_t)s0, (size_t)(e0 - s0)),
                          &key))
            wtier = 1;
        }
      }
      live_send("C|" + std::to_string((int)i + 1) + "|" + live_esc(c->text()) +
                "|" + std::string() + "|" + std::string() + "|" +
                std::string() + "|" + std::string() + "|" + std::string() +
                "|" + (full_c ? "1" : "0") + "|" +
                std::to_string((int)i + 1) + "|" + std::to_string((int)i + 1) +
                "|1|" + std::string() + "|" + std::string() + "|" +
                std::string() + "|" + std::string() + "|" + std::string() +
                "|" + std::string() + "|" + std::string() + "|" +
                std::string() + "|" + std::string() + "|" + std::string() +
                "|" + live_esc(c->type()) + "|" + std::to_string(whit) + "|" +
                std::to_string(wrank) + "|" + std::to_string(wtier));
    }
    // CE 覆盖探针（2026-12-10 分析用，RIME_LLM_CE_PROBE=1）：对最终候选序
    // 前 12 个候选，查其 token 序列是否为 beam 终态路径（Result.paths，含
    // 每步绝对 CE）的前缀——前缀命中 = CE 可零 decode 免费取得。输出
    // ntok / cov（命中路径下标，-1=未覆盖）/ 已覆盖步骤的 CE 和。
    static const bool ce_probe = [] {
      const char *e = getenv("RIME_LLM_CE_PROBE");
      return e && e[0] == '1';
    }();
    if (ce_probe && beam_ok) {
      fprintf(stderr, "ceprobe: code=%s npaths=%zu\n", input_.c_str(),
              beam_res.paths.size());
      int e2 = 0;
      for (size_t i = 0; i < candidates_.size() && e2 < 12; i++, e2++) {
        const an<Candidate> &c = candidates_[i];
        auto toks = tokenize(c->text().c_str());
        int cov = -1;
        double ce = 0.0;
        for (size_t p = 0; p < beam_res.paths.size() && cov < 0; p++) {
          const auto &pr = beam_res.paths[p];
          if (pr.tids.size() < toks.size()) continue;
          bool eq = true;
          for (size_t j = 0; j < toks.size(); j++)
            if (pr.tids[j] != (int)toks[j]) {
              eq = false;
              break;
            }
          if (!eq) continue;
          cov = (int)p;
          for (size_t j = 0; j < toks.size() && j < pr.ces.size(); j++)
            ce += pr.ces[j];
        }
        fprintf(stderr,
                "ceprobe: %2d %-8s ntok=%zu cov=%d ce=%.2f type=%s\n",
                (int)i + 1, c->text().c_str(), toks.size(), cov, ce,
                c->type().c_str());
      }
    }
  }
  // 67890 菜单过滤（2026-12-13 用户定案，RIME_LLM_PKEYS=0 可关）：文本
  // 恰为首选句前 6–10 字的**词层**候选从菜单剔除——数字键可达，省一个
  // 候选位、后续名次前移、培养 6–0 习惯。首句自身（文本 == top）不动；
  // 全码句子候选不受影响（长度 6–10 字的文本不可能同时覆盖全码）。
  if (beam_ok && g_pkeys_on && !beam_res.sentences.empty()) {
    const std::string t0 = beam_res.sentences[0].text;
    if (!t0.empty()) {
      candidates_.erase(
          std::remove_if(candidates_.begin(), candidates_.end(),
                         [&](const an<Candidate> &c) {
                           if (!c || c->text() == t0) return false;
                           const size_t n = c->text().size();
                           if (n == 0 || n >= t0.size()) return false;
                           if (t0.compare(0, n, c->text()) != 0)
                             return false;
                           const size_t ch = (size_t)utf8_len(c->text());
                           return ch >= 6 && ch <= 10;
                         }),
          candidates_.end());
    }
  }
  if (beam_ok && !beam_res.uf_hits.empty()) w_uf_hit = true;
  if (!w_written) {
    // W flags（2026-11-28 加锚标记）：nofreq（无 CE）/ anchor（本窗 CE
    // 评分上文恰 1 token 被垫「。」锚）；多值逗号分隔（挂账回填路径为
    // "async,anchor"）——研究侧按 flags 直接判口径，不再靠 ts 分界推断。
    // 协议 v10（2026-12-09）追加：wr = 本窗跑了满覆盖层 beam 排序；
    // uf = beam 用户词频先验在首选路径上有命中。
    std::string wfl = freq_only ? "nofreq" : (w_ctx_anchored ? "anchor" : "");
    if (w_wordrank) wfl += wfl.empty() ? "wr" : ",wr";
    if (w_uf_hit) wfl += wfl.empty() ? "uf" : ",uf";
    if (w_rebeam) wfl += wfl.empty() ? "rb" : ",rb";
    if (w_rebeam_corr) wfl += wfl.empty() ? "rbc" : ",rbc";
    if (w_corr_forced) wfl += wfl.empty() ? "cfc" : ",cfc";
    const char *wflags = wfl.c_str();
    write_w(wid, src_, input_, wctx, engine_vec, window_vec,
            texts_of(candidates_, 20), g_user_tick, wstatus, wskip, prep_hit,
            wflags, wcomp);
    w_written = true;
  }
}

// ============================================================
// LlmFilter
// ============================================================

static void on_context_changed(const char *text);  // defined below

LlmFilter::LlmFilter(const Ticket &ticket) : Filter(ticket) {
  // 方案子目录（2026-11-22 四件全分）：先固定当前方案 ID——H 行/账本/
  // CE 偏置表/语料的路径解析都依赖它，必须早于本构造内的任何写入
  if (engine_ && engine_->schema())
    llm_set_schema_id(engine_->schema()->schema_id());
  // read LLM config from the scheme's llm_rerank section.
  // The filter's position in the filter pipeline is scheme-defined, so the
  // config lives in the scheme: the LLM-enabled scheme is maintained in the
  // rime-llm-ime project, while the published generic scheme stays clean.
  if (Config *config = engine_->schema()->config()) {
    // schema llm_rerank 节快照（部署期固定，改配置 = 改方案 + 重新部署）
    LlmParamSet &p = g_schema_params;
    p = LlmParamSet();
    string s;
    if (config->GetString("llm_rerank/model_path", &s) && !s.empty()) {
      p.has_model_path = true;
      p.model_path = s;
    }
    bool b = false;
    if (config->GetBool("llm_rerank/enabled", &b)) {
      p.has_enabled = true;
      p.enabled = b;
    }
    if (config->GetBool("llm_rerank/debug_fusion", &b)) {
      p.has_debug_fusion = true;
      p.debug_fusion = b;
    }
    if (config->GetBool("llm_rerank/xingma", &b)) {
      p.has_xingma = true;
      p.xingma = b;
    }
    // 2026-12-12 用户令：控制台「整句纠错」开关（缺键默认开）。
    if (config->GetBool("llm_rerank/correction", &b)) {
      p.has_correction = true;
      p.correction = b;
    }
    int v = 0;
    std::string sv;
    if (config->GetString("llm_rerank/code_pattern", &sv)) {
      p.has_code_pattern = true;
      p.code_pattern = sv;
    }
    if (config->GetInt("llm_rerank/min_code_len", &v)) { p.has_min_code_len = true; p.min_code_len = v; }
    if (config->GetInt("llm_rerank/max_code_len", &v)) { p.has_max_code_len = true; p.max_code_len = v; }
    // expected_length_weight 不再读取（2026-11-07 由 two_code_sentence 取代；
    // 方案残留旧行忽略，保存时由 GUI 剥除）。freq_beta 同（2026-11-05）。
    if (config->GetInt("llm_rerank/min_tokens", &v)) { p.has_min_tokens = true; p.min_tokens = v; }
    if (config->GetInt("llm_rerank/max_tokens", &v)) { p.has_max_tokens = true; p.max_tokens = v; }
    // 2026-12-10 用户令：字词模式 CE 固定 20 行/步（CE2+CE3 两步），候选数
    // 退出配置面——旧键 ce_cands 只解析不生效（方案残留行忽略），ce_budget /
    // max_candidates 同旧语义废弃（token 预算已废）。
    if (config->GetInt("llm_rerank/ce_cands", &v)) {
      (void)v;   // 旧键：2026-12-10 退出配置面（字词恒 20 行/步）
    } else if (config->GetInt("llm_rerank/ce_budget", &v)) {
      (void)v;
    } else if (config->GetInt("llm_rerank/max_candidates", &v)) {
      (void)v;
    }
    // 组句束宽（2026-12-07 sent_beam 配置项，仅整句模式消费）：读入钳
    // [4,32]（2026-12-14 修正：本处原 [4,8] 未随 apply_params 一起放宽——
    // b12/b16 扫描臂被静默钳回 8，束宽上限结论作废；GUI 参数行仍钳 [4,8]）
    if (config->GetInt("llm_rerank/sent_beam", &v)) {
      p.has_sent_beam = true;
      p.sent_beam = v < 4 ? 4 : (v > 32 ? 32 : v);
    }
    if (config->GetInt("llm_rerank/cpu_cores", &v)) { p.has_cpu_cores = true; p.cpu_cores = v; }
    // bool b 复用上方 enabled/debug_fusion 的声明（同作用域）
    // 整句模式（2026-11-22 取代 two_code_sentence）：新键优先；旧键只在新键
    // 缺席时兜底一次——真机旧方案 two_code_sentence: true 直升整句模式，
    // 保存后自然换新键（硬忽略会让已启用整句的机器静默退化）
    if (config->GetBool("llm_rerank/sentence_mode", &b)) {
      p.has_sentence = true; p.sentence_mode = b;
    } else if (config->GetBool("llm_rerank/two_code_sentence", &b)) {
      p.has_sentence = true; p.sentence_mode = b;
    }
    // 2026-12-03：前缀自动确认 / N-gram 组句 / native_sent / prefix_dyn 随
    // 统一整句模式（LLM beam）整体退役——旧方案里的这四个键读取端忽略，
    // llm_apply_params 恒置 false。保存时由 GUI 写 false。
    // 输出字形门（2026-11-23 晚修）：组句词表 = 万象简体，只在方案输出
    // 简体时注入。判据 = `engine/filters` 里确有 simplifier（排除 s2t 反向
    // 转换）。**不能只看 simplifier/option_name**：朙月 luna_pinyin 的
    // simplifier 无 option_name = opencc 默认 t2s 恒转换（实测候选恒简体），
    // option_name 为空却被旧判据当成繁体方案 → 组句静默关闭。option_name
    // 存在时（luna_pinyin_simp 的 zh_simp 这类显式开关）在注入点再按开关
    // 当前状态 gate——开关可运行时切换，不能在部署期固定。
    g_simplified_scheme = false;
    g_simplifier_option.clear();
    if (an<ConfigList> filters = config->GetList("engine/filters")) {
      for (size_t i = 0; i < filters->size(); ++i) {
        an<ConfigValue> fv = As<ConfigValue>(filters->GetAt(i));
        if (!fv) continue;
        const string &fname = fv->str();
        if (fname == "simplifier" ||
            (fname.size() > 11 && fname.compare(0, 11, "simplifier@") == 0)) {
          g_simplified_scheme = true;
          break;
        }
      }
      if (g_simplified_scheme &&
          config->GetString("simplifier/opencc_config", &sv) &&
          sv.find("s2t") != string::npos)
        g_simplified_scheme = false;  // 简→繁转换不算"输出简体"
      if (g_simplified_scheme &&
          config->GetString("simplifier/option_name", &sv))
        g_simplifier_option = sv;
    }
    llm_apply_params();
    {
      // 门控诊断（2026-11-23 晚，真机排查）：每个 session 构造一行，确认
      // 服务进程里读到的配置与 filters 列表。debug_fusion 关时不写。
      // rawpfx 已删（2026-11-24：prefix_confirm 并入 ngram_group，pfx 恒随 ng）
      bool raw_sent = false, raw_ng = false;
      config->GetBool("llm_rerank/sentence_mode", &raw_sent);
      (void)raw_ng;   // ngram_group 已退役，不再读取
      an<ConfigList> fl = config->GetList("engine/filters");
      an<ConfigValue> fv0 = fl ? As<ConfigValue>(fl->GetAt(0)) : nullptr;
      log_msg("gate: sent=%d pfx=%d ngram=%d simp=%d rawsent=%d rawng=%d "
              "nfilters=%d f0='%s' opt='%s'",
              (int)g_sentence_mode, (int)g_prefix_confirm, (int)g_ngram_group,
              (int)g_simplified_scheme, (int)raw_sent, (int)raw_ng,
              fl ? (int)fl->size() : -1,
              fv0 ? fv0->str().c_str() : "", g_simplifier_option.c_str());
    }
    std::string sid;
    if (engine_->schema())
      sid = engine_->schema()->schema_id();
    write_h(sid.empty() ? "unknown" : sid, g_model_path);
  }
  // hook engine commit sink: pre-decode the upcoming context after commit
  commit_conn_ = engine_->sink().connect(
      [this](const std::string &text) { OnCommit(text); });
  // 前缀软确认执行（2026-11-23）：挂到 context update_notifier——PushInput
  // 时 composition 仍是上一轮（menu 已填充），filter 阶段 seg.menu 恒 null
  if (engine_ && engine_->context())
    update_conn_ = engine_->context()->update_notifier().connect(
        [this](Context *ctx) { OnContextUpdate(ctx); });
  // register context-change callback: pre-decode on every TSF caret text
  // delivery (covers window switch / model-load cases with no commit)
  const RimeApi *api2 = rime_get_api();
  if (api2 && api2->set_context_changed_callback)
    api2->set_context_changed_callback(&on_context_changed);
  if (g_enabled)
    load_model_async();
  else {
    log_msg("config: enabled=false, LLM rerank disabled");
    // release a previously loaded model: enabled was toggled off via re-deploy
    unload_model();
  }
}

LlmFilter::~LlmFilter() {
  commit_conn_.disconnect();
  update_conn_.disconnect();
}

// ============================================================
// request async pre-decode of a raw context text (normalize +
// tokenize + prepare on a detached thread; dedup inside prepare)
// ============================================================
static void request_prepare(const std::string &raw_ctx) {
  if (raw_ctx.empty())
    return;
  std::thread([raw_ctx]() {
    std::string ctx = normalize_ctx(raw_ctx);
    // 2026-12-02：窗口经增量前缀状态（与 Collect/OnCommit 同一套口径）；
    // 光标移动/外部编辑在这里表现为重锚，提交/退格表现为追加/共同前缀。
    auto ctx_ids = ctx_ids_with_conf(ctx, "");
    if (ctx_ids.empty())
      return;

    // bump request seq so any older in-flight prepare skips itself
    int seq = ++g_prep_seq;
    std::thread([ctx_ids, seq]() { prepare(ctx_ids, seq); }).detach();
  }).detach();
}

// 提交后预热下一窗（2026-12-02）：应用上文（g_win_app，不含组合区）+ 提交
// 文本 = 提交后的应用上文；超 cap 时在这里把“重置到末 max_ctx”的 20-token
// prefill 后台做掉（否则落在下一键的评分路径上）。预测错（外部编辑）由下一
// 窗的实际上文自动纠正，最多白做一次 prefill。
static void plan_commit_text(const std::string &commit_text) {
  if (!g_loaded.load() || g_ctx_cap <= 0)
    return;
  std::string add = normalize_ctx(commit_text);
  if (add.empty())
    return;
  std::string app;
  {
    std::lock_guard<std::mutex> lk(g_win_mu);
    if (g_win_app.empty())
      return;   // 还没有过窗口（首词）：交给下一键
    app = g_win_app + add;
  }
  auto ids = win_ids_for(app);   // 推进状态：增长 / 超 cap 重置到末 max_ctx
  if (ids.empty())
    return;
  int seq = ++g_prep_seq;
  std::thread([ids, seq]() { prepare(ids, seq); }).detach();
  log_msg("plan: commit ctx_tok=%d cap=%d seq=%d", (int)ids.size(), g_ctx_cap,
          seq);
}

// ============================================================
// context-change callback: fired by rime_api whenever the TSF
// frontend delivers a new caret text (set_context_text). This
// covers pre-decode for the FIRST word after a window switch or
// after the model finished loading - cases where the context
// changes but no commit happens, so OnCommit never fires.
// prepare() dedups identical ctx, so per-key invocations are free.
// ============================================================
static void on_context_changed(const char *text) {
  if (!g_loaded.load() || g_loading.load())
    return;
  // Throttle: continuous doc updates (CEF scroll/lyrics/animation) can
  // fire this callback dozens of times per second; only the first within
  // the window runs (later updates are covered by the next callback or
  // the OnCommit poll). 100ms vs 300ms: a prep miss costs a full S1
  // (30-50ms) on the next word - measured 15/1395 score lines had
  // prep=0 under fast typing with the 300ms window. request_prepare
  // dedups identical ctx anyway, so the window only guards thread
  // spawn overhead; 100ms suffices.
  static std::atomic<long long> s_last_prep_ms{0};
  long long now =
#ifdef _WIN32
      (long long)GetTickCount64();
#else
      0;  // non-Windows: no throttling (unused path)
#endif
  if (now > 0 && now - s_last_prep_ms.load() < 100)
    return;
  s_last_prep_ms.store(now);
  request_prepare(text ? text : "");
}

// ═══ 整句词频归因（2026-11-26）═══
// 整句模式一次 commit 上屏的是整个句子，把整句记成词条 = 键永不复现
//（实测 luna_pinyin 账本 8.4% 条目 ≥6 字；多段提交键还错配为「整句文本⊕
// 尾段码」——词频信号全丢）。改为按「组合区已确认段」逐词归因：普通段/
// 确认词 = 单词条，组句段 = 组句词路径（g_ng_paths）按段码切片。
// 校验全过才归因，否则回退旧行为——宁可不归因不错记。
struct AttrSegRec {   // commit 瞬间的一个已确认段
  std::string text;
  std::string code;   // 该段覆盖的输入码切片（不可得 = 空）
};

static bool pure_lower_code(const std::string &c) {
  return !c.empty() &&
         c.find_first_not_of("abcdefghijklmnopqrstuvwxyz") == std::string::npos;
}

// commit 瞬间的已确认段条带。OnCommit 从 ConcreteEngine::OnCommit 发出、
// 在 Context::Commit 的 Clear() 之前——composition 与 input 此刻可读
// （与简码补录同窗口）；段坐标以同一瞬间的 input 为准，天然自洽。
static std::vector<AttrSegRec> collect_attr_strip(Context *ctx) {
  std::vector<AttrSegRec> out;
  if (!ctx)
    return out;
  const std::string &input = ctx->input();
  for (const Segment &seg : ctx->composition()) {
    if (seg.status < Segment::kSelected)
      continue;
    auto cand = seg.GetSelectedCandidate();
    if (!cand || cand->text().empty())
      continue;
    AttrSegRec s;
    s.text = cand->text();
    if (seg.start < seg.end && seg.end <= input.size())
      s.code = input.substr(seg.start, seg.end - seg.start);
    out.push_back(std::move(s));
  }
  return out;
}

struct AttrWordRec {
  std::string w;
  std::string code;
};

// 校验 + 归因。返回 false = 校验失败 → 调用方回退旧行为。校验：
//   ① Σ段文本 == 提交文本（字节级）；
//   ② 含中文段的段码为纯小写字母（标点/英文段跳过不记账）；
//   ③ full_code 与 live 输入码一致或其后缀（live 纯小写非空时）；
//   ④ 组句段词路径覆盖校验（偏移严格递增、末端 == 段码长）。
static bool build_commit_attribution(
    const std::string &commit_text, const std::vector<AttrSegRec> &strip,
    const std::string &live_code, std::vector<AttrWordRec> *out,
    std::string *full_code, std::string *path_field) {
  if (strip.empty())
    return false;
  std::string concat, fc;
  for (const auto &seg : strip) {
    concat += seg.text;
    if (text_has_cjk_utf8(seg.text)) {
      if (!pure_lower_code(seg.code))
        return false;
      fc += seg.code;
    }
  }
  if (concat != commit_text || fc.empty())
    return false;
  if (!live_code.empty() && pure_lower_code(live_code) && live_code != fc &&
      (live_code.size() > fc.size() ||
       fc.compare(fc.size() - live_code.size(), live_code.size(),
                  live_code) != 0))
    return false;
  out->clear();
  for (const auto &seg : strip) {
    if (!text_has_cjk_utf8(seg.text))
      continue;
    const NgPathRec *path = nullptr;
    for (size_t i = g_ng_paths.size(); i > 0; --i) {
      const NgPathRec &r = g_ng_paths[i - 1];
      if (r.text == seg.text && r.code == seg.code && !r.words.empty()) {
        path = &r;
        break;
      }
    }
    if (path) {
      int prev = 0;
      bool okp = true;
      std::vector<AttrWordRec> sliced;
      for (const auto &w : path->words) {
        if (w.second <= prev || w.second > (int)seg.code.size()) {
          okp = false;
          break;
        }
        sliced.push_back(
            {w.first, seg.code.substr(prev, (size_t)w.second - prev)});
        prev = w.second;
      }
      if (okp && prev == (int)seg.code.size()) {
        for (auto &a : sliced)
          if (text_has_cjk_utf8(a.w))
            out->push_back(std::move(a));
      } else {
        out->push_back({seg.text, seg.code});  // 路径异常 → 单词条兜底
      }
    } else {
      out->push_back({seg.text, seg.code});
    }
  }
  if (out->empty())
    return false;
  *full_code = fc;
  path_field->clear();
  for (size_t i = 0; i < out->size(); ++i) {
    if (i)
      *path_field += "/";
    *path_field += out->at(i).w + ":" + out->at(i).code;
  }
  return true;
}

void LlmFilter::OnCommit(const std::string &commit_text) {
  // 组合已提交：任何挂起确认立即失效（不得跨组合重试/泄漏段状态）。
  ClearPendingConfirm();
  // 异步基建（2026-11-22）：先收割（上屏时本词评分多半已完成——立即落账，
  // 场景内最后一词也有 ok 行，语料断言/词码对 ref 不依赖"下一次 query"），
  // 再取消（提交后上文变化，中断在跑的评分——代次递增 + 清任务槽，
  // score_batch Step 边界生效；挂账条目随代次废弃）。结果槽内未收割的
  // 旧成果不受 cancel 影响。
  async_harvest();
  async_cancel();
  // 提交后立即预热下一窗（2026-12-02 增量前缀）：不等待 TSF 文本刷新——
  // 应用上文 + 本次提交文本就是提交后的上文；超 cap 的重置在后台完成。
  plan_commit_text(commit_text);
  // Commit-history fallback accumulation (engine thread):
  // reset-generation sync first (edit keys / window switch invalidate the
  // old accumulation), then append this commit.
  const RimeApi *api = rime_get_api();
  if (api && api->context_reset_generation) {
    int gen = api->context_reset_generation();
    if (gen != g_fallback_gen_seen) {
      g_fallback_buffer.clear();
      g_fallback_gen_seen = gen;
    }
  }
  g_fallback_buffer += commit_text;
  // 用户词频累计 (freq_beta 对数融合; 仅含中文的词, 每 20 词落盘)。
  // 词码对记账（2026-11-13）: bump 键 = (词, 最近窗码 g_last_input——
  // commit 时 input 已清空, Collect 构造时快照; 消费即清, 非输入路径
  // 的 commit 不误记旧码)。debug commit 行: eff/tick/脏计数 bump 前后。
  std::string code = g_last_input;
  g_last_input.clear();
  bool has_cjk = false;
  for (unsigned char ch : commit_text)
    if (ch >= 0x80) {
      has_cjk = true;
      break;
    }
  // [简码/顶屏码补录]（2026-11-21）: 这类提交不触发重排、无 Collect 快照
  // （g_last_input 空）。本 sink 从 ConcreteEngine::OnCommit 发出、仍在
  // Context::Commit 的 Clear() 之前——此刻 context()->input() 即本次提交
  // 的完整输入码（简码 1-2 码也完整）。纯小写字母才采（标点/ASCII 不采）。
  if (code.empty() && has_cjk) {
    const std::string &live = engine_->context()->input();
    if (!live.empty() && live.size() <= 64 &&
        live.find_first_not_of("abcdefghijklmnopqrstuvwxyz") ==
            std::string::npos)
      code = live;
  }
  // 账本查询自带懒加载（2026-11-17 合并单账本），无需显式 ensure
  int dirty_before = g_user_stats_dirty;
  // [整句词频归因]（2026-11-26）：校验通过 → 词级条目入账（组句段按组句
  // 词路径切词、普通段/确认词单词条），N 词共享提交级 tick；整句键**不再**
  // 入账。C 行 = 整句原样 + v8 path 尾字段（码 = 各段码拼接 = 完整提交码，
  // 修掉旧「整句文本⊕尾段码」错配）。校验失败 → 回退旧行为（整句键入账）。
  std::vector<AttrWordRec> attr_words;
  std::string attr_full_code, attr_path;
  bool attr_ok = false;
  if (g_sentence_attr_on && has_cjk && engine_ && engine_->context()) {
    Context *ctxc = engine_->context();
    std::vector<AttrSegRec> strip = collect_attr_strip(ctxc);
    attr_ok = build_commit_attribution(commit_text, strip, ctxc->input(),
                                       &attr_words, &attr_full_code,
                                       &attr_path);
    if (attr_ok)
      log_msg("attr: n=%d code='%s' path='%s'", (int)attr_words.size(),
              attr_full_code.c_str(), attr_path.c_str());
  }
  if (attr_ok) {
    // 2026-12-10 用户令：tick **逐词** +1（τ=400 以词为单位）。整句提交的
    // N 个词按顺序各占一个 tick，不再共享提交级 tick——否则衰减时钟以
    // “句”为单位，与 400 的词单位标定不对应。commit 事件尾 tick = 最后
    // 一个词的 tick（C 行/RF 栈用）。
    std::vector<long long> wticks;
    wticks.reserve(attr_words.size());
    for (size_t wi = 0; wi < attr_words.size(); wi++) {
      ++g_user_tick;
      wticks.push_back(g_user_tick);
    }
    const long long tick1 = g_user_tick;
    std::vector<std::pair<std::string, std::string>> word_pairs;
    word_pairs.reserve(attr_words.size());
    for (const auto &aw : attr_words)
      word_pairs.emplace_back(aw.w, aw.code);
    // 常开语料 C 事件（整句原样 + 归因路径；ref 后缀匹配尾段窗）
    std::string cid = write_c(commit_text, attr_full_code, tick1, has_cjk,
                              attr_path);
    commit_stack_push(commit_text, attr_full_code, tick1, cid,
                      std::move(word_pairs), wticks);  // 回撤退款（组记录）
    for (size_t wi = 0; wi < attr_words.size(); wi++) {
      const auto &aw = attr_words[wi];
      const long long wt = wticks[wi];
      double eb = user_freq_eff(aw.w, aw.code);
      // 2026-12-09 用户令：整句模式恢复逐词入账（beam token 先验数据源）。
      user_stats_bump_at(aw.w, aw.code, wt);
      double ea = user_freq_eff(aw.w, aw.code);
      if (g_debug_fusion) {
        debug_write_e(cid, eb, ea, dirty_before);
        // 实时调试 E 行（2026-11-10）：commit 落账，词级归因逐词一行
        live_send(std::string("E|") + now_hms() + "|" + live_esc(aw.w) +
                  "|" + live_num(eb) + "|" + live_num(ea) + "|" +
                  std::to_string(wt - 1) + "|" + std::to_string(wt));
      }
    }
  } else {
    double eff_before = has_cjk ? user_freq_eff(commit_text, code) : 0;
    user_stats_bump(commit_text, code);
    double eff_after = has_cjk ? user_freq_eff(commit_text, code) : 0;
    long long tick_after = g_user_tick;
    // 常开语料 C 事件（提交词/码/名次；ref 指向同码 W）
    std::string cid = write_c(commit_text, code, tick_after, has_cjk);
    commit_stack_push(commit_text, code, tick_after, cid);  // 回撤退款
    if (g_debug_fusion && has_cjk) {
      debug_write_e(cid, eff_before, eff_after, dirty_before);
      // 实时调试 E 行（2026-11-10）：commit 落账（eff/tick 前后值）
      live_send(std::string("E|") + now_hms() + "|" + live_esc(commit_text) +
                "|" + live_num(eff_before) + "|" + live_num(eff_after) + "|" +
                std::to_string(g_user_tick - 1) + "|" +
                std::to_string((long long)g_user_tick));
    }
  }
  // bound the fallback buffer: LLM context is at most ~20 tokens
  // (1-2 chars/token = 40 chars), keep only the most recent 64 UTF-8
  // bytes, aligned to character boundaries
  if (g_fallback_buffer.size() > 64) {
    size_t cut = g_fallback_buffer.size() - 64;
    while (cut < g_fallback_buffer.size() &&
           (static_cast<unsigned char>(g_fallback_buffer[cut]) & 0xC0) == 0x80)
      ++cut;  // skip UTF-8 continuation bytes
    g_fallback_buffer.erase(0, cut);
  }

  // The TSF frontend refreshes the context text asynchronously: right after
  // the commit key, the cached context still lacks the committed text. Poll
  // until it changes (usually <150ms), then pre-decode it in a background
  // thread so the next candidate window hits the prepared KV/logits.
  // (Note: the set_context_text callback also triggers request_prepare,
  // so this poll is a fallback for apps that deliver the update late.)
  if (!g_loaded.load() || g_loading.load())
    return;

  bool tsf_valid = api && api->context_text_valid && api->context_text_valid();
  // commit-history fallback string, computed on the engine thread (append
  // 已完成, 该值即含本词); 总是填充 — WPS 受限窗口的 prepare 分支也要用
  std::string fallback = g_fallback_buffer;

  std::thread([this, tsf_valid, fallback]() {
#ifdef _WIN32
    // 前台 writer（WPS/Word）：COM 是该场景的上文真源 —— kick 后短等
    // (~50ms 覆盖 5.5ms 读链) 取快照做 prepare，与 score 的 COM 同源命中。
    // COM 不可用 → fallback (hist)：WPS 场景 TSF 文本 lagging，poll 它做
    // prepare 只会与 score 不同源 → prep 恒 miss、每词全量 S1（既有缺陷，
    // 2026-09-10 修复）；Word 场景 COM 失败（失焦注册坑）时 hist 亦同源。
    if (g_com_ctx_enabled && comctx::foreground_office() != comctx::OfficeKind::NONE) {
      comctx::kick();
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      std::string com = comctx::snapshot(800);
      if (!com.empty()) {
        request_prepare(com);
        return;
      }
      if (!fallback.empty())
        request_prepare(fallback);
      return;
    }
#endif
    std::string cur_ctx;
    if (tsf_valid) {
      std::string old_ctx = GetContextTextGlobal();
      cur_ctx = old_ctx;
      for (int i = 0; i < 30; i++) {  // up to ~600ms
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        cur_ctx = GetContextTextGlobal();
        if (cur_ctx != old_ctx)
          break;
      }
      if (cur_ctx.empty() || cur_ctx == old_ctx)
        return;  // no change -> score full pass covers it
    } else {
      // TSF unavailable: commit history is already up to date
      cur_ctx = fallback;
      if (cur_ctx.empty())
        return;
    }
    request_prepare(cur_ctx);
  }).detach();
}

std::pair<std::string, std::string> LlmFilter::GetContextTextPair() const {
  const RimeApi *api = rime_get_api();

#ifdef _WIN32
  // 鼠标点击检测（2026-09-11 深夜用户定案：鼠标移动主要靠点击检测——
  // 任何点击=光标可能移动→清历史兜底，不做例外排除——候选窗/工具栏
  // 点击也清，上下文宁短不错。GetAsyncKeyState LSB=自本进程上次查询
  // 以来按下过，专为轮询设计；首次调用建立基线防进程历史点击误报。
  // 真文通道 tsf/COM 不受影响，只影响兜底。与插件版 lua click_happened
  // 同源同语义）
  {
    static bool s_click_inited = false;
    short b = GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) |
              GetAsyncKeyState(VK_MBUTTON);
    if (s_click_inited && (b & 1)) {
      g_fallback_buffer.clear();
      // 2026-09-12 信号层统一：点击也成对失效 COM 快照 + kick 重读——
      // 快照是旧时刻真文，点击移光标后同样冒充（标题不变挡不住同文档内
      // 移位）。点击候选窗选词场景：commit kick 刚刷新的正确快照被废，
      // kick ~50ms 后读回同样正确的文本（点击已处理完、含新上屏词），
      // 自愈无净损。
      comctx::invalidate();
      comctx::kick();
    }
    s_click_inited = true;
  }
#endif

  // 鼠标移动光标 = reset（补充通道）：新鲜 TSF 送达与历史上屏互不为
  // 尾部 = 光标被移走（无点击的位移/送达层信号）→ 清历史基座。与上方
  // 点击检测互补，真文通道不受影响。
  if (api && api->get_context_text) {
    const char *t = api->get_context_text();
    unsigned long long tage =
        api->context_text_age_ms ? api->context_text_age_ms() : ~0ULL;
    if (t && *t && tage < 5000 &&
        !ctx_logic::tail_consistent(g_fallback_buffer, t))
      g_fallback_buffer.clear();
  }

  // 受限窗口粘性降级 (2026-08-18 八轮, 用户决策): 见 g_ctx_limited 声明处
  // 注释。判据只有 lagging 一条, 其余信号刻意不粘:
  //  - 空文本/transient 空: 好应用提交后也会瞬时采空, 粘了会误降级;
  //  - stale (新鲜度过期): 好应用鼠标移动光标后必然出现 (设计上已知
  //    误判, 靠 fresh 窗口绕过), 粘了会在好应用误降级;
  //  - 中途出现的"全会话文本"不解除降级: 其内容 ≈ 本会话上屏历史 (七轮
  //    日志实证), 解除无质量收益, 只会重新引入徽章闪烁。
  if (api && api->context_reset_generation) {
    int gen = api->context_reset_generation();
    if (gen != g_limited_gen_seen) {
      // 受限标记留存（2026-09-11 简化定案）：reset 后仍处 Office 前台
      //（WPS 内部 DocumentMgr 切换：格/标签移动、编辑键）→ 保留受限
      // 判定，历史由 g_fallback_gen_seen 同步清空；离开 Office 前台
      //（真切窗）→ 清除重新评估。残余：WPS→微软 Word 同类名切换时
      // 受限会带过去，Word 落历史直到下次真切换（可接受）。
#ifdef _WIN32
      if (g_ctx_limited &&
          comctx::foreground_office() == comctx::OfficeKind::NONE)
        g_ctx_limited = false;
#else
      g_ctx_limited = false;
#endif
      // 编辑键/切窗（reset 代次）：与历史清空成对失效 COM 快照 + kick
      // 延迟重读（2026-09-12 信号层统一）——此块在下方 COM 消费之前，
      // 保证代次变化的首次调用就不会采信旧快照；kick ~50ms 后读到新
      // 真文，第二词起恢复。TSF 推送制事件自愈无需此信号。
#ifdef _WIN32
      comctx::invalidate();
      comctx::kick();
#endif
      g_limited_gen_seen = gen;
    }
  }

  // COM 文档模型旁路（前台门控，2026-09-10 定案——取代此前 lagging 触发）:
  // lagging 是后果判定（TSF 表现出受限），不能作为 COM 消费门控——无 COM
  // 的 lagging 应用会误用后台 WPS/Word 的文档文本；前台类名是身份判定，
  // 与 COM 读的 ActiveDocument（该应用的活动文档）语义精确对齐。前台
  // writer 命中时 COM 优先（文档真文含既有内容；WPS 的 TSF 在全会话/
  // composition 间闪烁，COM 是其超集，弃 TSF 无损）；COM 空（文档关闭/
  // 附着中/Word 冷启动失焦注册坑 KB238610）→ 落下面既有链。
  // 下方 lagging 粘性机制保留但与 COM 解耦：无 COM 的 lagging 应用仍由
  // 它兜底历史。
#ifdef _WIN32
  if (g_com_ctx_enabled && comctx::foreground_office() != comctx::OfficeKind::NONE) {
    comctx::ensure_started();
    std::string com = comctx::snapshot(2500);
    if (!com.empty())
      return {com, "com"};
  }
#endif

  if (g_ctx_limited) {
    // 受限窗口：上文只来自历史——TSF 永不直接消费（受限 store 快照不
    // 跟光标走，2026-09-11 定局实验：格内鼠标移位后首词拿到旧光标尾
    // 巴）。鼠标移动清历史由顶部全应用检测负责（含同窗内移动的送达
    // 感知）；WPS 格/标签移动由 focus:switch reset 清历史（受限标记
    // 留存，见上方代次同步）。历史空（reset/移位后首词）→ 不推理。
    std::string hist = CommitHistoryText();
    if (!hist.empty())
      return {hist, "rime"};
    return {"", "rime"};
  }

  if (api && api->get_context_text) {
    const char *text = api->get_context_text();
    if (text && *text) {
      std::string hist = CommitHistoryText();
      if (!hist.empty()) {
        // 滞后检测 (WPS): TSF 文本是历史尾部子串且明显更短 → 应用只暴露
        // 最近 composition (实测连续打 N 个"测试"只采到 2 字符) → 粘性降
        // 级: 本窗口后续全部直接用历史上文, 标 AI·历史 (2026-08-18 用户
        // 最终决策, 取代此前"标 tsf"的过渡方案)
        if (ctx_logic::lagging(text, hist)) {
          g_ctx_limited = true;
          return {hist, "rime"};
        }
        // 新鲜度判定: 5s 内送达的 TSF 文本直接可信——"fallback 尾部须在
        // TSF 文本中"的重合判据在光标移动后打词时必然误判 (新词在光标后,
        // 不在打词前采集的文本中)。新鲜送达 = 采集链路工作正常。
        bool fresh = api->context_text_age_ms &&
                     api->context_text_age_ms() < 5000;
        // 残留检测: 陈旧 TSF 文本可能属于其他应用; 光标前文本必然包含最近
        // 上屏词 (hist 尾部), 不含 → 过期 → 用 fallback
        if (!fresh && ctx_logic::stale(text, hist))
          return {hist, "rime"};
      }
      return {text, "tsf"};  // TSF caret text available
    }
    if (api->context_text_valid && api->context_text_valid()) {
      // TSF collection works but the current text is empty. Two cases:
      //  - transient empty: right after a commit the async TSF refresh
      //    (debounce + IPC) has not landed yet, or a selection-change
      //    collection caught an unstable selection → use the commit
      //    history fallback (synchronous sink) so the candidate window
      //    still re-ranks (2nd word never re-ranked, 3rd word onwards did);
      //  - genuinely empty for >1.5s (caret at document start / all
      //    deleted): the fallback words sit AFTER the caret, they are not
      //    context → skip rerank (2026-08-13: moving to document start
      //    still showed AI·历史 badge before this fix).
      unsigned long long age = api->context_text_age_ms
                                   ? api->context_text_age_ms()
                                   : ~0ULL;
      std::string hist = CommitHistoryText();
      if (ctx_logic::transient_empty(hist, age))
        return {hist, "rime"};
      return {"", "tsf"};
    }
  }
  // TSF never collected (app does not support TSF text access):
  // fall back to this session's commit history.
  return {CommitHistoryText(), "rime"};
}

std::string LlmFilter::CommitHistoryText() const {
  // Reset generation sync: after edit keys (BackSpace/Delete/navigation/
  // Enter) or a window switch the frontend bumps the generation via
  // reset_context_text(); the old accumulation is discarded and the
  // fallback restarts from the next commit.
  const RimeApi *api = rime_get_api();
  if (api && api->context_reset_generation) {
    int gen = api->context_reset_generation();
    if (gen != g_fallback_gen_seen) {
      g_fallback_buffer.clear();
      g_fallback_gen_seen = gen;
    }
  }
  return g_fallback_buffer;
}

std::string LlmFilter::GetContextTextGlobal() {
  const RimeApi *api = rime_get_api();
  if (!api || !api->get_context_text)
    return "";
  const char *text = api->get_context_text();
  return text ? text : "";
}

// 组合区已确认段文本（status >= kSelected）按顺序拼接（2026-11-23，§11.8）：
// 前缀软确认后这些词是确定 token，LLM 的 ctx 必须包含它们
//（CE(整句) = CE(P|C) + CE(R|C+P)，P 是常数项）。
static std::string ConfirmedPrefixText(Context *ctx) {
  std::string out;
  if (!ctx) return out;
  for (const Segment &seg : ctx->composition()) {
    if (seg.status < Segment::kSelected) continue;
    if (auto cand = seg.GetSelectedCandidate()) out += cand->text();
  }
  return out;
}

// 执行上一轮挂起的前缀软确认（下一次 Apply 入口调用）：输入前缀/段起点
// 未变才执行；menu 按文本找候选 → ctx->Select（Segment::Close 截段 →
// Forward → Compose 只重译剩余）。返回 true = 执行了确认（本键 translation
// 是确认前旧段的，调用方应跳过重排直接透传）。
static bool RunPendingConfirm(Context *ctx) {
  if (!ctx || g_in_confirm) return false;
  PendingConfirm pc;
  {
    std::lock_guard<std::mutex> lk(g_pending_confirm_mu);
    if (!g_pending_confirm.valid) return false;
    pc = g_pending_confirm;
  }
  auto clear_pending = []() {
    std::lock_guard<std::mutex> lk(g_pending_confirm_mu);
    g_pending_confirm.valid = false;
  };
  // 可重试失败（组合区暂空/菜单未就绪）：保留挂起等下一次刷新，但**限次**
  // ——上限 8 次后放弃，避免"刷新→重译→再刷新"的持续循环（2026-11-24）。
  auto bump_retry = []() {
    std::lock_guard<std::mutex> lk(g_pending_confirm_mu);
    if (!g_pending_confirm.valid) return;
    if (++g_pending_confirm.tries >= 8) {
      g_pending_confirm.valid = false;
      if (g_debug_fusion) log_error("pfx: exec abort retry limit");
    }
  };
  const std::string &inp = ctx->input();
  if (pc.input.empty() || inp.size() < pc.seg_start + pc.input.size()) {
    if (g_debug_fusion) log_error("pfx: exec abort input mismatch");
    clear_pending();
    return false;
  }
  if (inp.compare(pc.seg_start, pc.input.size(), pc.input) != 0) {
    if (g_debug_fusion) log_error("pfx: exec abort input differs");
    clear_pending();
    return false;
  }
  // 2026-11-24：组合区暂时为空 / 菜单未就绪 = **可重试**（刷新路径每 120ms
  // 会再来一次），保留挂起——此前在入口就清掉挂起，真机表现为"只有第一个
  // 词自动确认，之后永远 pending 不执行"。
  if (ctx->composition().empty()) {
    bump_retry();
    return false;
  }
  Segment &seg = ctx->composition().back();
  if (seg.start != pc.seg_start) {
    if (g_debug_fusion)
      log_error("pfx: exec abort seg_start=%d/%d", (int)seg.start,
                (int)pc.seg_start);
    clear_pending();
    return false;
  }
  if (!seg.menu) {
    bump_retry();
    return false;
  }
  size_t n = seg.menu->Prepare(16);
  for (size_t i = 0; i < n; i++) {
    auto c = seg.menu->GetCandidateAt(i);
    if (c && c->text() == pc.text) {
      g_in_confirm = true;
      ctx->Select(i);
      g_in_confirm = false;
      if (g_debug_fusion)
        log_error("pfx: exec select '%s' idx=%d", pc.text.c_str(), (int)i);
      clear_pending();
      return true;
    }
  }
  if (g_debug_fusion)
    log_error("pfx: exec abort '%s' not in top %d", pc.text.c_str(),
              (int)n);
  clear_pending();
  return false;
}

// 方案 a（2026-11-27 用户定案）：server 收到续打键、尚未交给 rime 时调用
// （RimeExecPendingConfirmImpl 经此落地）——此刻 input 未变、组合已沉降，
// exec 的语义 = 确认前缀、剩余键继续。与刷新路径共用 RunPendingConfirm
// 全部守卫（input 校验 / seg 校验 / 8 次重试上限 / g_in_confirm）。
bool g_llm_pending_confirm_exec(Context *ctx) {
  return RunPendingConfirm(ctx);
}

// 前缀软确认执行（2026-11-23）：在 PushInput 触发的 update_notifier 里做。
// 此时 composition 是上一轮的、seg.menu 已由 TranslateSegments 填充，Select
// 安全（Compose 只 set_composition，不再触发 update_notifier，无递归）。
void LlmFilter::OnContextUpdate(Context *ctx) {
  if (!ctx || g_in_confirm) return;
  // 测试钩子（仅排障）：选第一个只覆盖前缀的候选，验证 Select 链路
  if (g_test_prefix_confirm) {
    if (ctx->composition().empty()) return;
    Segment &seg = ctx->composition().back();
    log_error("tc: in=%s seg=[%d,%d) st=%d menu=%d", ctx->input().c_str(),
              (int)seg.start, (int)seg.end, (int)seg.status,
              seg.menu ? 1 : 0);
    if (seg.status >= Segment::kSelected || !seg.menu) return;
    size_t n = seg.menu->Prepare(16);
    for (size_t i = 0; i < n; i++) {
      auto cand = seg.menu->GetCandidateAt(i);
      if (i < 4)
        log_error("tc: c%zu end=%d text=%.24s", i,
                  cand ? (int)cand->end() : -1,
                  cand ? cand->text().c_str() : "");
      if (cand && cand->end() > seg.start && cand->end() < seg.end) {
        g_in_confirm = true;
        ctx->Select(i);
        g_in_confirm = false;
        return;
      }
    }
    return;
  }
  // 只在刷新路径执行（2026-11-23 晚修）：PushInput 触发的 notifier 里
  // ctx->Select 会让 process_key 中途改组合区——真机 = 该键无响应、TSF 卡死。
  if (g_prefix_confirm &&
      g_refresh_depth.load(std::memory_order_relaxed) > 0)
    RunPendingConfirm(ctx);
}

an<Translation> LlmFilter::Apply(an<Translation> translation,
                                 CandidateList *candidates) {
  if (!translation)
    return translation;
  // 67890 快照代次失效（2026-12-13）：每次 Apply 使旧快照失效，只有本键
  // 整句模式 Collect 的 beam 落地才重新有效（见下方 g_pkeys_snap_gen）。
  {
    std::lock_guard<std::mutex> lk(g_pkeys_mu);
    ++g_pkeys_gen;
  }

  // llm_rerank 子目录确保（2026-11-21 记录文件收进子目录）：进程内一次。
  // 与 enabled 无关——固定候选 lua（pin_candidates.tsv 仍在根目录）的
  // 一次性迁移假定该子目录可被尽早建出；记录文件 resolve 内也会兜底建。
  // 2026-11-22 分方案后：只确保根目录，方案层由 llm_file_path_ex 建。
  static bool llm_subdir_ensured = false;
  if (!llm_subdir_ensured) {
    llm_subdir_ensured = true;
    const RimeApi *api0 = rime_get_api();
    if (api0 && api0->get_user_data_dir) {
      const char *ud0 = api0->get_user_data_dir();
      if (ud0 && *ud0) {
        char root0[MAX_PATH];
        snprintf(root0, sizeof(root0), "%s\\llm_rerank", ud0);
        llm_dir_ensure(root0);
      }
    }
  }

  // 方案 ID 跟随（2026-11-22 分目录）：session 内固定，变更检查微秒级
  if (engine_ && engine_->schema())
    llm_set_schema_id(engine_->schema()->schema_id());

  // 词码对记账/语料 C 的码快照：必须在本函数**所有**早退路径之前更新。
  // 此前只在 LlmRerankTranslation 构造时赋值——ctx_empty/model_loading/
  // pattern 早退会留下上一个词的码，导致下一个提交的 C 行码错配。
  // 2026-11-22 整句模式取码：活动段切片。librime 只对未确认的最后一段
  // 做翻译（TranslateSegments），故活动段 = composition.back()；多段续打
  // （前段已选定）时 code_pattern/词频键/语料 code 随切片，单段组合 =
  // 全串（双拼与既有行为逐位一致）。候选 span 是对**原始 input** 的，
  // FM 判定须与段边界 [seg_start, seg_end) 比较，切片随构造参数传递。
  size_t seg_start = 0, seg_end = engine_->context()->input().length();
  {
    const Composition &comp = engine_->context()->composition();
    if (!comp.empty()) {
      const Segment &seg = comp.back();
      // 2026-11-24 修（真机报障：确认第一个词后切错/乱候选/不再确认）：
      // `ctx->Select` 之后 `Context::input()` 只保留**未确认部分**，而段的
      // start/end 仍是**原串坐标** → `seg.end > input.size()` 即坐标错位。
      // 此时把活动段当作"整个当前 input"（基址归零）——候选 span 也是相对
      // 当前 input 的，FM 比较随之一致。
      if (seg.end > seg_end) {
        seg_start = 0;
        // seg_end 保持 = 当前 input 长度
      } else if (seg.end > seg.start && seg.end <= seg_end &&
                 seg.start < seg_end) {
        seg_start = seg.start;
        seg_end = seg.end;
      }
    }
  }
  const std::string code =
      engine_->context()->input().substr(seg_start, seg_end - seg_start);
  g_last_input = code;
  if (g_pkeys_dbg)
    fprintf(stderr, "pkeys: apply gen=%lld code='%s' seg=%zu-%zu\n",
            g_pkeys_gen, code.c_str(), seg_start, seg_end);

  // 参数在部署期快照（方案 llm_rerank 节）——改配置需重新部署，无热重载
  if (!g_enabled)
    return translation;  // enabled=false -> pass-through

#ifdef _WIN32
  // COM 旁路线程提前启动（2026-09-10 用户定案：统一 WPS 徽章，消除 lagging
  // 首中词回落 AI·历史 的冷启动窗口）。开销核算（讨论定案）：未装 WPS =
  // CLSID 解析失败线程即退，零开销；WPS 在而无文档 = GetActiveObject 连败
  // 8s 退避（微秒级本地 ROT 查询）；有文档 = 2s 周期 × ~5.5ms 读链 ≈ 0.3%
  // CPU。好应用打字不受影响——COM 消费被粘性降级门控，好应用走 TSF 分支。
  if (g_com_ctx_enabled)
    comctx::ensure_started();
#endif

  {
    // 触发条件（2026-09-30）：编码串全串匹配 code_pattern（与 speller/
    // auto_select_pattern 同引擎同语义）。空模式 = 不限制。
    // 2026-11-22 整句模式：匹配对象 = 活动段切片 code（多段续打正确）。
    bool matched = true;
    if (!g_code_pattern.empty()) {
      matched = g_code_re_ok && boost::regex_match(code, g_code_re);
    }
    if (!matched) {
      // 实时调试（2026-11-10）：跳过原因 S 行——"为什么没触发"是调试窗口
      // 的主要用途之一（pattern / ctx_empty / model_loading / few_candidates）
      live_send(std::string("S|") + now_hms() + "|pattern|" +
                live_esc(code) + "|-");
      return translation;  // code outside code_pattern
    }
  }

  // context source: TSF caret text, or commit history fallback
  auto [ctx, src] = GetContextTextPair();
  // 输入闸（2026-11-25 学万象 limit_repeated；2026-11-27 放宽 128，见
  // g_gate_len 处注释）：单段码超阈值或连续重复 ≥8 → 不重排（不收集/
  // 不推理），按引擎原序透传；闸门命中直接返回原 translation（与插件版
  // 同构）。
  if (code.size() > static_cast<size_t>(g_gate_len) ||
      has_repeat_run(code, 8)) {
    const char *why = code.size() > static_cast<size_t>(g_gate_len)
                          ? "code_too_long"
                          : "code_repeat";
    std::string wid = new_event_id("W", g_user_tick);
    write_w(wid, src, code, ctx, {}, {}, {}, g_user_tick, "skip", why, false,
            "");
    live_send(std::string("S|") + now_hms() + "|" + why + "|" +
              live_esc(code) + "|" + src);
    return translation;
  }
  // 组合区已确认前缀追加到 ctx（2026-11-23，§11.8 协同）：已确认词是确定
  // token，LLM 上下文必须包含；P 在末尾、截断取末 max_ctx token 时不会被
  // 挤掉（仅 P 自身超长才会被截尾）。
  if (g_prefix_confirm) {
    std::string conf = ConfirmedPrefixText(engine_->context());
    if (!conf.empty()) ctx += conf;
  }
  if (ctx.empty()) {
    // 无上文（2026-11-24 用户定案）：CE 不可算，但整句模式下前缀确认仍要跑
    // ——融合分按剩余项（β·log1p(eff) + log(uni+1) + CE 偏置）计算，
    // 组句 lead 仍与窗口融合序第 1 比较（Collect 内 freq_only 分支）。
    // 组合区已确认前缀已在上面追加进 ctx：确认过 1 个 phrase 后 ctx 非空，
    // 下一键自动回到完整 CE 融合（"选一次 phrase 就有了临时上文"）。
    // 其余开关组合保持旧行为（skip ctx_empty）。
    // 2026-12-03 统一整句模式：LLM beam 自带「。，」锚/上文前缀，空上文照常
    // 出句（freq_only 只影响引擎候选的 CE 融合）。
    const bool freq_only_ok = g_sentence_mode;
    // 统一规则（2026-12-04）：0/1 字 → ["。」（ctx_ids_with_conf 的
    // unified 分支产出），CE 照算——不再按空上文跳过。
    if (!freq_only_ok && !g_ctx_unified) {
      // 常开语料：满码但无上文的 skip 事件（W 行，status=skip）
      std::string wid = new_event_id("W", g_user_tick);
      write_w(wid, src, code, "", {}, {}, {}, g_user_tick, "skip", "ctx_empty",
              false, "");
      live_send(std::string("S|") + now_hms() + "|ctx_empty|" +
                live_esc(code) + "|" + src);
      return translation;  // no context, keep original order
    }
  }

  if (!g_loaded.load()) {
    const char* reason = not_ready_reason();
    std::string wid = new_event_id("W", g_user_tick);
    write_w(wid, src, code, ctx, {}, {}, {}, g_user_tick, "skip", reason,
            false, "");
    live_send(std::string("S|") + now_hms() + "|" + reason + "|" +
              live_esc(code) + "|" + src);
    return translation;  // model not ready, keep original order
  }

  return New<LlmRerankTranslation>(translation, code, seg_start, seg_end,
                                   ctx, src, engine_);
}

}  // namespace rime

// 原生组句调试导出（2026-12-01 Phase 2 数据构建）：放在本 TU 而不是
// rime_api_impl.h——后者按 flavor 多次包含，include translator_commons 会
// 导致 WeaselServer 启动崩溃（0xC0000005）。此处直接用本文件的
// cand_sentence / sentence_lead_end。
extern "C" RIME_API Bool RimeGetCandidateSentenceInfo(
    RimeSessionId session_id, int index, char* lead_buf, size_t lead_buf_size,
    double* weight, int* words, int* lead_end) {
  using namespace rime;
  an<Session> session(Service::instance().GetSession(session_id));
  if (!session)
    return False;
  Context* ctx = session->context();
  if (!ctx || !ctx->HasMenu())
    return False;
  auto cand = ctx->composition().back().menu->GetCandidateAt((size_t)index);
  if (!cand)
    return False;
  const Sentence* sent = cand_sentence(cand);
  if (!sent || sent->type() != "sentence")
    return False;
  if (weight)
    *weight = sent->weight();
  if (words)
    *words = static_cast<int>(sent->components().size());
  if (lead_buf && lead_buf_size > 0) {
    const std::string lead =
        sent->components().empty() ? "" : sent->components()[0].text;
    snprintf(lead_buf, lead_buf_size, "%s", lead.c_str());
  }
  if (lead_end)
    *lead_end = sentence_lead_end(sent);
  return True;
}

// ── 双句差异高亮（2026-12-10 用户令，源码版 UI）──────────────────────
// 第一/第二候选都是组句槽位（type sentence/ngram_group）时，返回第二候选
// 文本中与第一候选不同的字符区间（Unicode 码点，0 基，形如 "2,1;5,2"），
// UI 侧只给这些字换颜色。只标不同的字（LCS 对齐，公共字不动）；第二槽是
// "前缀"（首句严格前缀）→ 无差异返回 False；差异 >8 字（两句话基本无关）
// 也返回 False，避免大面积变色。实现放本 TU（同 SentenceInfo 的 ODR 约束）。
namespace {
bool utf8_to_codepoints(const std::string &s, std::vector<uint32_t> *out) {
  out->clear();
  size_t i = 0;
  while (i < s.size()) {
    unsigned char c = (unsigned char)s[i];
    uint32_t cp = 0;
    int n = 0;
    if (c < 0x80) {
      cp = c;
      n = 1;
    } else if ((c & 0xE0) == 0xC0) {
      cp = c & 0x1F;
      n = 2;
    } else if ((c & 0xF0) == 0xE0) {
      cp = c & 0x0F;
      n = 3;
    } else if ((c & 0xF8) == 0xF0) {
      cp = c & 0x07;
      n = 4;
    } else {
      return false;
    }
    if (i + (size_t)n > s.size())
      return false;
    for (int k = 1; k < n; k++) {
      unsigned char cc = (unsigned char)s[i + (size_t)k];
      if ((cc & 0xC0) != 0x80)
        return false;
      cp = (cp << 6) | (cc & 0x3F);
    }
    out->push_back(cp);
    i += (size_t)n;
  }
  return true;
}
}  // namespace

extern "C" RIME_API Bool RimeGetCandidateDiff(RimeSessionId session_id,
                                              int index, char *span_buf,
                                              size_t span_buf_size) {
  using namespace rime;
  if (!span_buf || span_buf_size == 0)
    return False;
  span_buf[0] = 0;
  if (index <= 0)
    return False;
  an<Session> session(Service::instance().GetSession(session_id));
  if (!session)
    return False;
  Context *ctx = session->context();
  if (!ctx || !ctx->HasMenu())
    return False;
  auto base = ctx->composition().back().menu->GetCandidateAt(0);
  auto cand = ctx->composition().back().menu->GetCandidateAt((size_t)index);
  if (!base || !cand)
    return False;
  // 组句槽位判定：simplified/uniquified/shadow 包装（简繁/去重）剥到真身
  // 再看 type——与 cand_is_sentence 同口径；文本仍用包装后的显示文本。
  auto sent_like = [](const an<Candidate> &c) {
    std::string t = c->type();
    if (t == "uniquified" || t == "shadow" || t == "simplified") {
      auto gs = Candidate::GetGenuineCandidates(c);
      if (gs.empty() || !gs.front())
        return false;
      t = gs.front()->type();
    }
    return t == "sentence" || t == "ngram_group";
  };
  if (!sent_like(base) || !sent_like(cand))
    return False;
  const std::string ta = base->text();
  const std::string tb = cand->text();
  if (ta.empty() || tb.empty() || ta == tb)
    return False;
  std::vector<uint32_t> ca, cb;
  if (!utf8_to_codepoints(ta, &ca) || !utf8_to_codepoints(tb, &cb))
    return False;
  // 第二槽是"前缀"时 = 首句的严格前缀 → 没有"不同字"可标
  if (cb.size() < ca.size() && std::equal(cb.begin(), cb.end(), ca.begin()))
    return False;
  const int n = (int)ca.size(), m = (int)cb.size();
  if (n == 0 || m == 0 || n > 64 || m > 64)
    return False;
  // LCS 对齐：b 中未匹配的码点 = 不同字（公共字保持原色）
  std::vector<std::vector<short>> dp((size_t)n + 1,
                                     std::vector<short>((size_t)m + 1, 0));
  for (int i = 1; i <= n; i++)
    for (int j = 1; j <= m; j++)
      dp[(size_t)i][(size_t)j] =
          ca[(size_t)i - 1] == cb[(size_t)j - 1]
              ? (short)(dp[(size_t)i - 1][(size_t)j - 1] + 1)
              : (std::max)(dp[(size_t)i - 1][(size_t)j],
                           dp[(size_t)i][(size_t)j - 1]);
  std::vector<char> same((size_t)m, 0);
  int i = n, j = m;
  while (i > 0 && j > 0) {
    if (ca[(size_t)i - 1] == cb[(size_t)j - 1]) {
      same[(size_t)j - 1] = 1;
      i--;
      j--;
    } else if (dp[(size_t)i - 1][(size_t)j] >=
               dp[(size_t)i][(size_t)j - 1]) {
      i--;
    } else {
      j--;
    }
  }
  std::vector<std::pair<int, int>> spans;
  int diff = 0;
  for (int k = 0; k < m; k++) {
    if (same[(size_t)k])
      continue;
    diff++;
    if (!spans.empty() && spans.back().first + spans.back().second == k)
      spans.back().second++;
    else
      spans.emplace_back(k, 1);
  }
  if (diff == 0 || diff > 8)
    return False;
  std::string out;
  char buf[32];
  for (auto &sp : spans) {
    snprintf(buf, sizeof(buf), "%s%d,%d", out.empty() ? "" : ";", sp.first,
             sp.second);
    out += buf;
  }
  if (out.size() + 1 > span_buf_size)
    return False;
  memcpy(span_buf, out.c_str(), out.size() + 1);
  return True;
}

// 67890 长度键标尺（2026-12-13，源码版 UI）：候选 1 = LLM 首句且 67890
// 快照活跃时，把「第 6-10 字」的码点区间写成 "start,count"（0 基，即
// "5,min(5,n-5)"），前端用独立颜色绘制（同第二句差异字的 HIGHLIGHTED
// 属性通道——长度键 6-0 的视觉标尺）。句长 <6 或候选 1 非快照首句 →
// False。与 RimeGetCandidateDiff 同模式：session 菜单实读 + 快照比对。
extern "C" RIME_API Bool RimeGetCandidatePkeys(RimeSessionId session_id,
                                               int index, char *span_buf,
                                               size_t span_buf_size) {
  using namespace rime;
  if (!span_buf || span_buf_size == 0)
    return False;
  span_buf[0] = 0;
  if (index != 0)
    return False;
  std::string top;
  {
    std::lock_guard<std::mutex> lk(g_pkeys_mu);
    if (!g_pkeys_on || g_pkeys_snap_gen != g_pkeys_gen || g_pkeys_top.empty())
      return False;
    top = g_pkeys_top;
  }
  an<Session> session(Service::instance().GetSession(session_id));
  if (!session)
    return False;
  Context *ctx = session->context();
  if (!ctx || !ctx->HasMenu())
    return False;
  auto cand = ctx->composition().back().menu->GetCandidateAt(0);
  if (!cand)
    return False;
  if (cand->text() != top)
    return False;
  std::vector<uint32_t> ca;
  if (!utf8_to_codepoints(top, &ca))
    return False;
  const int n = (int)ca.size();
  if (n < 6)
    return False;
  const int count = n >= 10 ? 5 : n - 5;
  const int need = 12;  // "5,5" + NUL
  if ((size_t)need > span_buf_size)
    return False;
  snprintf(span_buf, span_buf_size, "5,%d", count);
  return True;
}

// 无头探针一次性翻译（2026-12-14，束宽扫描全量口径）：整码 set_input
// 单次重翻译 = 「全量重算」语义（`` 键同款：set_input 全新输入 →
// Segmentation 全新 → 单次 Collect 出整句 beam）。返回 False = 会话缺失。
extern "C" RIME_API Bool RimeSetSessionInput(RimeSessionId session_id,
                                             const char *code) {
  using namespace rime;
  if (!code || !code[0])
    return False;
  an<Session> session(Service::instance().GetSession(session_id));
  if (!session)
    return False;
  Context *ctx = session->context();
  if (!ctx)
    return False;
  ctx->set_input(code);
  return True;
}
