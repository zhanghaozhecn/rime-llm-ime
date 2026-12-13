// llm_beam.h — LLM 整句 beam（Route A）移植：词级 SNLM + Rime 音节格。
//
// 2026-12-03 用户定案「统一整句模式」：整句候选 1 = LLM beam 首选句，
// 候选 2 = 全自信时的第二句 / 不全自信时的最长自信前缀（前缀可跨多个
// token/词）。不再使用 ngram 组句、句子 CE、前缀自动确认。
//
// 算法与 probe-scratch/chime_conv/routea12l.cpp 同构：音节同步 bucket +
// 逐 beam 惰性 KV（parent_seq + pending）、同文本 logaddexp 合并、闭句标点
// 加分（。，？！）、前缀 "。" + 上文尾部。音节格优先用 script_translator
// 发布的 RimeLattice（全拼/简拼/模糊音/双拼同源），缺失时按全拼音节集
// 自建（与原型一致）。
//
// 置信（规则，不依赖 ngram）：沿首选路径逐 token 记录「首选边相对最优
// 异边」的 log 概率差；从头连续 ≥ 阈值（默认 3.0 nats）的 token 数为
// 自信长度。全部 token 自信 = 整句自信。
#ifndef RIME_GEAR_LLM_BEAM_H_
#define RIME_GEAR_LLM_BEAM_H_

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "llama.h"

namespace rime_llm_beam {

// 一条音节边（与 llm_filter 的 LlmLatticeEdge 同坐标系；type 为组句器
// 边类：0 全拼 / 1 简拼-补全 / 2 模糊）。
struct LatEdge {
  int start = 0;
  int end = 0;
  std::string syllable;
  int type = 0;
};

struct Word {
  std::string text;
  int code_end = 0;   // 该词覆盖到 code[0..code_end) 结束
};

struct Sentence {
  std::string text;
  std::vector<Word> words;
  double score = 0.0;
};

// 编码约束词候选（2026-12-04 统一解码 Step C；2026-12-04 晚 OOV 注入扩展）：
// beam 逐步扩展的每个 token 都是 trie 终端的词级 piece 完成项——单 piece
// 直接成词，另沿假设回看拼 2..`RIME_LLM_OOV_PIECES` 个相邻 piece 成多
// piece 词（充电|宝 → 充电宝，零额外 decode）；filter 终审后注入候选列表。
struct WordCand {
  std::string text;
  int start = 0;      // 覆盖 code 起点
  int end = 0;        // 覆盖 code 终点
  double alpha = 0.0; // 路径质量 h.total()（跨路径 logaddexp 合并）
  double share = 0.0; // alpha / 末位置桶总质量（0..1；剪枝截尾 → 略偏高）
  int pieces = 1;     // 构成 piece 数（多 piece = 相邻 token 拼接）
  // 2026-12-10：该词码是否完整全拼（途经音节边全 type 0）。OOV 池只收
  // full=true；rank_words（层内提权池）不过滤——简拼输入也要能提权。
  bool full = true;
};

// CE step1 合批（2026-12-05）：filter 在 beam Run 前把评分窗候选的
// step1 行（首 token，KV 已 seq_cp 到 worker seq）交进来，搭 beam 首个
// 位置 decode 的同一批次——省掉 score_batch 单独 decode step1 的一道
// ~8.7ms 权重流式地板。seq/token/pos 由调用方定（worker seq 分区 1..16，
// pos = ctx_len）；beam 只负责把行附进批次并在 decode 后抓取 logits 与
// CE_LSE(max,lse)。
struct ExtraRow {
  int seq = 0;
  int token = 0;
  int pos = 0;
};
struct ExtraOut {
  bool decoded = false;               // 合批 decode 真的发生且成功
  std::vector<float> rmax;            // 每行 CE_LSE max
  std::vector<double> rlse;           // 每行 CE_LSE lse
  std::vector<std::vector<float>> logits;  // 每行全词表 logits（抓取副本）
};

// 用户词频先验命中（2026-12-09 控制台协议 v10）：首选路径上实际吃到
// bonus 的 token（只记 bonus>0 的多字词；单字/未命中不出现）。
struct UserHit {
  std::string text;    // token 词面
  int start = 0;       // 覆盖 code 起点（绝对偏移，与 rank_words 同坐标）
  int end = 0;         // 覆盖 code 终点
  double eff = 0.0;    // 查询 eff（已按 uf_tick 衰减，两级查询同层1口径）
  float bonus = 0.0f;  // 实际加到 token 边 chan 上的 nats（β·log1p(eff)，cap 后）
};

struct Result {
  bool ok = false;
  std::vector<Sentence> sentences;   // 分数降序、文本去重
  bool full_confident = false;       // 首选句整句自信
  std::string prefix;                // 首选句的最长自信**严格前缀**（可空）
  int prefix_end = 0;                // prefix 覆盖的 code 偏移
  int n_tokens = 0;                  // 首选句 token 数
  double pfull = 0.0;                // 整句置信 p_末（调试 GUI B 行，2026-12-04）
  // 每句置信（2026-12-10 用户令，候选 2 = 前缀 vs 第二句的标定依据）：
  // 与 sentences 对齐；p_i = 终态位置快照里该句文本的 LM 质量 / 总质量
  // （与 pj 同口径，p_1 应 ≈ pfull）。候选 2 决策用 sentence_p[1]。
  std::vector<double> sentence_p;
  std::vector<WordCand> words;       // 词边界候选（share 降序、(text,start,end)
                                     // logaddexp 合并、每 span ≤4、cap 16）
  // 满覆盖重排词池（2026-12-09 用户令）：与 words 同源（merged 后 share 降序），
  // 但每 span ≤8、cap 64——供 filter 把「LLM beam 到的字词」在同类型层内
  // 提权；OOV 仍只用 words 池，两池互不影响。
  std::vector<WordCand> rank_words;
  // 用户词频先验调试（2026-12-09 控制台协议 v10）：开关 / 查询 tick /
  // 镜像条目数（(词,码) 记录总数）+ 首选路径命中词。空账本 = on 但 hits 空。
  bool uf_on = false;
  long long uf_tick = 0;
  size_t uf_entries = 0;
  std::vector<UserHit> uf_hits;
  // 免费行扩容（2026-12-05）：终态活性假设导出——词候选 token 序列为某条
  // 路径**前缀**时，score_batch 直接取 ces[k] 当 CE 分量（与 ce_target 同
  // 式：动态行 lse 折算的绝对 CE），该候选不进 decode 行计划。beam 与
  // score_batch 的 ubatch 形状不同 → 数值有低位的浮点差（同 KV 内容），
  // 融合序不受影响。
  struct PathRow {
    std::vector<int> tids;
    std::vector<double> ces;
  };
  std::vector<PathRow> paths;
  double ms = 0.0;
  // 首选句累计纠错编辑数（2026-12-11 按键内预算纠错）：>0 = 首位假设途经
  // 编辑边（只在纠错搜索里非零；按键 baseline 路径恒 0）。
  int top_edits = 0;
};

// 词典读音表条目（2026-12-04 llm_dict_lex 推导产物）：token id → 音节
// 序列读音（方案词典 canonical 码，如 terra 的 zhong1；形码 = 2 码块）。
struct LexEntry {
  int tid = 0;
  std::vector<std::string> syls;  // 音节序列（trie 路径 = 逐音节子节点）
  // 2026-12-07 整句读音/规范形先验（log P，负值；0 = 无惩罚）。
  // llm_dict_lex 从 sentence_bias.tsv 查得：单字 token 用字+读音，
  // 多字 token 用词+码（词级优先）。
  float prior = 0.0f;
};

class Beam {
 public:
  static Beam &Instance();

  // 模型就绪后调用（load_model 线程）。ext_ctx = filter 的共享 context
  //（2026-12-04 单 context 合并，beam 分区 seq [64..255]）；ctx_mu =
  // 推理全局锁（filter 的 g_mutex）。vocab 词表须为 Chime 36,864。
  bool Init(llama_model *model, const llama_vocab *vocab, int n_threads,
            llama_context *ext_ctx, std::mutex *ctx_mu);
  // 模型卸载前调用（先于 llama_model_free）。**调用方必须已持 ctx_mu**
  //（unload_model 持 g_mutex 调入）；本函数不加锁、不释放 ctx
  //（ctx 归 filter），只解除引用。
  void Shutdown();
  void ResetCache();
  bool ready() const { return ready_.load(); }

  // 束宽配置（2026-12-07 sent_beam 配置项，与插件版同构）：运行期改宽度
  //——增量缓存键 cache.beam 使变宽自动冷跑（无需额外失效）。raw 钳 [1,32]；
  // config 层（schema sent_beam）钳 [4,8]。未调用时用 Init 的 env 兜底值。
  void SetBeam(int beam);

  // 空闲宽束宽（2026-12-13 转正）：filter 参数应用后调用（schema
  // llm_rerank/idle_beam 默认 8，0=关；env RIME_LLM_BEAM_IDLEW 覆盖，
  // 钳 [0,8]）。RunLocked 按键路径的宽缓存优先复用按此值判定（须 >
  // 当前按键束宽才实际生效）。未调用时 = 关。
  void SetIdleWide(int width);

  // 纠错编辑边开关（2026-12-09 实验）：filter 每键调用；形码/带调/非纯字母
  // 不启用。默认 false（行为与旧版逐位一致）。
  void SetCorrection(bool on);
  // 引擎 corrector 边（type 3）保留开关：只影响全拼剪枝，不生成 beam 自己的边。
  void SetCorrectionEngine(bool on);

  // 整句码是否可被当前音节表完整覆盖（2026-12-11）。**诊断/A-B 用**：
  // 生产纠错门控已改自信度门（pfull < τ，见 llm_filter.cc），本函数保留给
  // `RIME_LLM_CORR_GATE=cover/both` 与 `RIME_LLM_CORR_DBG=1` 日志。
  // beam 未就绪时返回 true。
  bool Coverable(const std::string &code) const;

  // ── 按键内预算纠错（2026-12-11 用户令）──
  // 用户澄清的「闲时」= **每键自己的时间余量**：每键计算量有多有少，少的时候
  // 拿剩余预算跑一点纠错推理，超过每键总预算（默认 100ms）就截断。
  // 实现：本键 baseline 跑完后，filter 用「预算 − 本键已用」换算尾部可重搜的
  // 位置数 tail（tail = 余量 ÷ 每位置实测成本 EMA，自校准），在同一线程里跑
  // 一次**增量**纠错搜索（复用本键刚写好的缓存，只重搜尾部 tail 个位置，带
  // 编辑边）。结果直接进本键候选表。
  //   · 不写增量缓存（cache 归按键路径；seq 池快照借用、跑完原样还原）
  //   · 每位置检查 deadline → 超预算立刻截断（粒度 = 一个 decode batch）
  //   · 只认 edits ≤ RIME_LLM_CORR_MAXEDITS（默认 1）的首选假设
  //   · 总分比 baseline 首选句高 ≥ RIME_LLM_CORR_MARGIN（默认 2.0 nats）才算命中
  // 开关 RIME_LLM_IDLE_CORR（默认 1）；形码关闭（filter 侧判定）。
  // root_logits 非空 = unified ctx 路径（ctx KV 在共享池 seq 0）；空 =
  // legacy 路径（空上文等），前缀 token 由 beam 自建（与 baseline 同源）。
  struct CorrOut {
    bool ok = false;
    std::string text;      // 修正句（未命中时也有值，供日志）
    // 修正句自己的词边界（2026-12-11 修）：filter 注入候选 1 时用它算
    // preedit/Tab 顶点。旧实现拿 baseline 首选句的 top.words 套修正文本，
    // 输入有错切（tian→ti na）时 preedit 会显示错误路径的音节切分。
    std::vector<Word> words;
    double gain = 0.0;     // 相对 baseline 首选句的总分增益（nats）
    int edits = 0;         // 首选假设累计编辑数
    int tail = 0;          // 实际重搜的尾部位置数
    double ms = 0.0;       // 本次纠错耗时
  };
  bool CorrectionRun(const std::string &code, const std::string &ctx,
                     const std::vector<uint32_t> &ctx_ids,
                     const std::vector<float> &root_logits,
                     const std::vector<LatEdge> &lattice,
                     const std::string &base_text, double base_total,
                     double budget_ms, CorrOut *out);

  // ── 空闲宽束宽（2026-12-12 原型 → 2026-12-13 转正，默认 beam8）──
  // 候选显示后（前台 beam + 纠错 + CE + 排序都完成）调用：后台 worker 以
  // width（> 当前 sent_beam）继续推进本键码，写独立宽缓存 cache_wide；
  // 每完成一个位置更新 filled（按位置落检查点），可随时被下一键截断。
  // 下一键 Collect 入口必须先调 CancelIdleWide()（cancel + join，最多等一个
  // decode 步）；宽缓存覆盖住安全冻结窗口（common − back）时，下一键用它
  // 起跑（W 宽冻结前缀），否则回落按键缓存。只支持 unified 上文路径
  // （ctx_ids/root_logits 非空）。宽度/预算由 filter 传入（schema
  // llm_rerank/idle_beam 默认 8，0=关；env RIME_LLM_BEAM_IDLEW 覆盖；
  // RIME_LLM_BEAM_IDLEW_MS 每键后台预算默认 150ms）。
  void StartIdleWide(const std::string &code, const std::string &ctx,
                     const std::vector<uint32_t> &ctx_ids,
                     const std::vector<float> &root_logits,
                     const std::vector<LatEdge> &lattice, int width,
                     double budget_ms);
  void CancelIdleWide();

  // 用户词频先验（2026-12-09 用户令）：整句模式 token 边加
  // β·log1p(eff(word, code_slice))——让 beam 组句贴合用户习惯，不新增
  // 推理预算。filter 在账本载入/增量 bump/refund 时灌入；beam 按 (词,码)
  // 精确命中，miss 回退词级聚合（与层1 同源），eff 用 UserFreqSetNow 的
  // tick 做查询式衰减（τ=400）。只作用于 ≥MINLEN 字的词 token。
  // 开关/参数：RIME_LLM_BEAM_USERFREQ（1=开）、RIME_LLM_BEAM_FREQ_BETA
  // （2.0）、RIME_LLM_BEAM_FREQ_CAP（6.0 nats）、RIME_LLM_BEAM_FREQ_MINLEN
  // （2 字）。空账本 = 零扰动。
  void UserFreqClear();
  void UserFreqPut(const std::string &word, const std::string &code,
                   double dee, long long tick);
  void UserFreqErase(const std::string &word, const std::string &code);
  void UserFreqSetNow(long long tick);

  // code = 活动段切片；ctx = 归一化上文（不含组合区）。
  // lattice 非空且与 code 同坐标系时使用它，否则按全拼音节集自建。
  bool Run(const std::string &code, const std::string &ctx,
           const std::vector<LatEdge> *lattice, Result *out);

  // 前缀交接（2026-12-04 Step B，统一上文规则）：ctx_ids = filter 权威
  // 上下文 token（与词 CE 同一序列，KV 已在共享池 seq 0 上），
  // root_logits = ctx 末位 logits（filter 的 ensure_ctx_kv 产出）。
  // beam 不再 prefill 上文——根假设 seq_cp 自 seq 0。
  bool Run(const std::string &code, const std::vector<uint32_t> &ctx_ids,
           const std::vector<float> &root_logits,
           const std::vector<LatEdge> *lattice, Result *out);

  // CE step1 合批版（2026-12-05）：extra 行搭本键**首个**位置 decode 的
  // 同批次（只附一次）；decode 成功后抓各行 logits + CE_LSE 到 extra_out。
  // 返回 false 或 extra_out->decoded=false 时调用方须回退独立 step2 decode
  // 并自行清理 extra 行的 worker seq。须持 ctx_mu 调用（合例行与 beam
  // 共享同一 ubatch，必须同一锁内）——本重载**不再自行加锁**。
  bool Run(const std::string &code, const std::vector<uint32_t> &ctx_ids,
           const std::vector<float> &root_logits,
           const std::vector<LatEdge> *lattice, Result *out,
           const std::vector<ExtraRow> *extra, ExtraOut *extra_out);

  // 词典读音推导源快照（2026-12-04，llm_dict_lex 消费）：token 表面 +
  // 编译期基准读音（tid → 读音列表，读音 = 音节序列）。内部短持 ctx 锁
  // 拷贝（约几 MB，一次性）。
  void SnapshotForLex(std::vector<std::string> *texts,
                      std::vector<std::vector<std::vector<std::string>>> *base);
  // 换词典读音表（llm_dict_lex 推导产物，2026-12-04）：trie 在锁外重建
  //（纯 CPU，几十 ms），ctx 锁内换指针 + 重置增量状态缓存（KV seq 复用/
  // pos_hyps 快照跨读音表不可信）。失败（空表/未就绪）返回 false，现表
  // 保持不变。
  bool ApplyLex(const std::vector<LexEntry> &entries);

  // 2026-12-08 只改先验、不换表（全拼类方案用）：把 entries 的 prior 覆盖到
  // **现有 trie** 对应 (音节路径, tid) 上，不重建结点、不动 syls/缓存——
  // 结构零扰动，只有路径分变化。entries 通常来自 llm_dict_lex::Derive（其
  // 读音与编译期基准一致时 = 纯先验注入）。空表或未就绪返回 false。
  bool ApplyPriors(const std::vector<LexEntry> &entries);

  // 2026-12-07 整句非规范形惩罚：文本 n-gram 后缀命中即扣（负值）。
  // 2026-12-08 起被词形转换取代（生成端不再发 N 行）；机制保留供 A/B。
  // 由 filter 在词典/先验表就绪后调用；空表 = 关闭。
  void SetNgrams(const std::vector<std::pair<std::string, float>> &ngrams);

  // 2026-12-08 非规范形词形转换（R 行）：beam 终态文本里的非规范形改写为
  // 规范形（部份→部分、想像→想象…）。只改表面文本、不动 beam 搜索与
  // token 序列——LM 概率质量不丢（惩罚式会引发同音墙副作用）。词对必须
  // 等长（UTF-8 字节数，LoadPriorTable 已过滤）：Sentence.words 的字节
  // span 与 prefix_end 偏移都建立在「改写不动字节位置」上。由 filter 在
  // 先验表就绪后调用；空表 = 关闭。
  void SetRewrites(
      const std::vector<std::pair<std::string, std::string>> &rewrites);

 private:
  Beam() = default;
  Beam(const Beam &) = delete;
  Beam &operator=(const Beam &) = delete;

  struct Impl;
  Impl *impl_ = nullptr;
  std::atomic<bool> ready_{false};

  bool RunLocked(const std::string &code,
                 const std::vector<uint32_t> &prefix_ids,
                 const std::vector<float> &root_logits, bool ext_prefix,
                 const std::vector<LatEdge> *lattice, Result *out,
                 const std::vector<ExtraRow> *extra = nullptr,
                 ExtraOut *extra_out = nullptr);

  // 空闲宽 worker 主体（线程内：持 ctx_mu、只写 cache_wide）。
  void WideWorkerMain();
};

// 词典读音推导源快照（vocab 直取版，2026-12-07 GUI 词表校验/生成用；
// 与 Init/SnapshotForLex 同源解析，无锁、不触碰 Beam 单例——调用方自行
// 加载/释放模型）：texts = tid→词面，base = tid→编译期基准读音列表。
// vocab 为空或词表数 != 36,864 时返回 false。
bool LexSnapshotFromVocab(
    const llama_vocab *vocab, std::vector<std::string> *texts,
    std::vector<std::vector<std::vector<std::string>>> *base);

}  // namespace rime_llm_beam

#endif  // RIME_GEAR_LLM_BEAM_H_
