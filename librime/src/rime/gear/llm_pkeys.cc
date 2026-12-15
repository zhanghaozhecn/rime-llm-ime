// llm_pkeys.cc — 67890 长度键处理器实现（2026-12-13 用户定案）。
// 首选句快照与逐字码偏移由 llm_filter.cc 的 llm_pkeys_query 导出（整句
// 模式 beam 落地才有效，代次防护）；本文件只做按键判定与提交。
#include <rime/gear/llm_pkeys.h>

#include <rime/candidate.h>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/engine.h>
#include <rime/key_event.h>
#include <rime/key_table.h>
#include <rime/menu.h>
#include <rime/schema.h>
#include <rime/translation.h>

#include <cctype>
#include <cstdlib>

namespace rime {

// 首选句快照查询（定义在 llm_filter.cc，同一 rime.dll，namespace rime）。
// 返回 false = 数字键不劫持（开关关 / 代次失效 / 无整句快照）。
bool llm_pkeys_query(std::string *top, std::vector<int> *off);

// 自动精算隐藏槽位（定义在 llm_filter.cc）：返回 0=不处理/关闭、1=计算中
// （吞键）、2=就绪（*text = 精算句）。
int llm_cloud_select_query(const std::string &cur_input, std::string *text);
void llm_cloud_clear();
void llm_cloud_set_enabled(bool on);
void llm_cloud_set_key_display(const std::string &spec);
void llm_cloud_set_hint_enabled(bool on);

namespace {

// 文本第 k 个字符（0 基）的字节偏移；k == 字符数时返回 size()。
size_t byte_offset_of_char(const std::string &s, int k) {
  size_t pos = 0;
  int ci = 0;
  while (pos < s.size() && ci < k) {
    ++ci;
    ++pos;
    while (pos < s.size() && (s[pos] & 0xC0) == 0x80)
      ++pos;   // UTF-8 续字节
  }
  return pos;
}

std::string trim_ws(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (unsigned char)s[a] <= 0x20) ++a;
  while (b > a && (unsigned char)s[b - 1] <= 0x20) --b;
  return s.substr(a, b - a);
}

// 解析方案 llm_rerank/rebeam_key：单个字符（如 `）或 Rime 键名
// （如 grave / F9）；支持带修饰的 Rime 写法（如 Control+grave）。
// 返回 false = 空/无法解析 → 不开启全量重算。
bool parse_rebeam_spec(const std::string &spec, int *keycode, int *modifier) {
  if (spec.empty()) return false;
  if (spec.size() == 1) {
    unsigned char c = (unsigned char)spec[0];
    if (c == 0) return false;
    *keycode = (int)c;
    *modifier = 0;
    return true;
  }
  KeyEvent ke(spec);
  if (ke.keycode() <= 0) return false;
  *keycode = ke.keycode();
  *modifier = ke.modifier() & kModifierMask & ~kLockMask;
  return true;
}

}  // namespace

LlmPkeysProcessor::LlmPkeysProcessor(const Ticket& ticket)
    : Processor(ticket) {
  // 2026-12-14 用户令：全量重算键改为方案配置 llm_rerank/rebeam_key，
  // 留空 = 不开全量重算（默认）。纠错编辑边已并入全量重算，不再有独立
  // correction 开关。兼容旧测试旋钮 RIME_LLM_REBEAM：1 = 默认反引号 `，
  // 0 = 强制关闭，其它非空值 = 直接指定键（A/B/探针）。
  std::string spec;
  bool key_present = false;
  if (engine_ && engine_->schema()) {
    if (Config *config = engine_->schema()->config()) {
      std::string s;
      if (config->GetString("llm_rerank/rebeam_key", &s)) {
        key_present = true;
        spec = trim_ws(s);
      }
      bool sent = false;
      if (config->GetBool("llm_rerank/sentence_mode", &sent))
        sentence_mode_ = sent;
    }
  }
  if (!key_present) spec = "`";  // 缺键 = 默认反引号（2026-12-15 用户令）
  if (const char *e = getenv("RIME_LLM_REBEAM"); e && *e) {
    if (e[0] == '0' && !e[1])
      spec.clear();
    else if (e[0] == '1' && !e[1])
      spec = "`";
    else
      spec = trim_ws(e);
  }
  rebeam_spec_ = spec;
  if (parse_rebeam_spec(spec, &rebeam_keycode_, &rebeam_modifier_))
    rebeam_on_ = true;
  llm_cloud_set_enabled(rebeam_on_);
  llm_cloud_set_key_display(rebeam_on_ ? spec : std::string());
  // 异步计算条开关（2026-12-15 用户令 cloud_hint，仅整句模式）：缺键默认开；
  // 关闭只隐藏独立提示条，后台精算与选重键仍照常工作。
  bool cloud_hint = true;
  if (engine_ && engine_->schema()) {
    if (Config *config = engine_->schema()->config()) {
      bool h = true;
      if (config->GetBool("llm_rerank/cloud_hint", &h)) cloud_hint = h;
    }
  }
  if (const char *e = getenv("RIME_LLM_CLOUD_HINT"); e && e[0] == '0' && !e[1])
    cloud_hint = false;
  llm_cloud_set_hint_enabled(cloud_hint);
}

ProcessResult LlmPkeysProcessor::ProcessKeyEvent(const KeyEvent& key_event) {
  // 诊断（RIME_LLM_PKEYS_DBG=2）：逐键打印键码/修饰位——探针里「反引号到不了
  // grave 分支」时用来确认到达的 keycode 形态（2026-12-14）。
  {
    static const bool dbg_all = [] {
      const char *e = getenv("RIME_LLM_PKEYS_DBG");
      return e && e[0] == '2';
    }();
    if (dbg_all)
      fprintf(stderr, "pkeys: keycode=%d ctrl=%d alt=%d rel=%d\n",
              key_event.keycode(), (int)key_event.ctrl(), (int)key_event.alt(),
              (int)key_event.release());
  }
  // 额外选重键（2026-12-15 用户令）：全量精算已改为每键后台自动执行，
  // 本键只在整句模式组合态下选取隐藏精算句：就绪 → 临时单候选菜单提交；
  // 计算中/未就绪 → 吞键不等待（避免落入标点）；非整句模式 → 放行。
  const int ev_mod = key_event.modifier() & kModifierMask & ~kLockMask;
  if (rebeam_on_ && key_event.keycode() == rebeam_keycode_ &&
      ev_mod == rebeam_modifier_ && !key_event.release()) {
    Context *ctx = engine_->context();
    static const bool dbg = [] {
      const char *e = getenv("RIME_LLM_PKEYS_DBG");
      return e && e[0] == '1';
    }();
    if (ctx && ctx->IsComposing() && sentence_mode_) {
      std::string txt;
      const int st = llm_cloud_select_query(ctx->input(), &txt);
      if (dbg)
        fprintf(stderr, "pkeys: cloud spec='%s' st=%d text='%s'\n",
                rebeam_spec_.c_str(), st, txt.c_str());
      if (st == 2 && !txt.empty()) {
        auto& comp = ctx->composition();
        if (!comp.empty()) {
          Segment& seg = comp.back();
          auto cand = New<SimpleCandidate>("llm_cloud", seg.start, seg.end,
                                           txt);
          if (cand) {
            auto tr = New<FifoTranslation>();
            tr->Append(cand);
            auto m = New<Menu>();
            m->AddTranslation(tr);
            seg.menu = m;
            seg.selected_index = 0;
            if (ctx->ConfirmCurrentSelection()) {
              llm_cloud_clear();
              return kAccepted;
            }
          }
        }
      }
      return kAccepted;  // 计算中/未就绪：吞键，不等待、不输入标点
    }
    return kNoop;
  }
  // 数字键映射：'6'..'9' → 6..9 字，'0' → 10 字；带修饰/释放键不劫持。
  int k = -1;
  switch (key_event.keycode()) {
    case 0x36: k = 6; break;
    case 0x37: k = 7; break;
    case 0x38: k = 8; break;
    case 0x39: k = 9; break;
    case 0x30: k = 10; break;
    default: return kNoop;
  }
  if (key_event.ctrl() || key_event.alt() || key_event.release())
    return kNoop;

  std::string top;
  std::vector<int> off;
  bool qok = llm_pkeys_query(&top, &off);
  static const bool dbg = [] {
    const char *e = getenv("RIME_LLM_PKEYS_DBG");
    return e && e[0] == '1';
  }();
  if (dbg)
    fprintf(stderr, "pkeys: key=%d qok=%d off=%zu\n", k, (int)qok,
            off.size());
  if (!qok)
    return kNoop;
  Context *ctx = engine_->context();
  if (!ctx || ctx->composition().empty())
    return kNoop;
  Segment &seg = ctx->composition().back();
  if (!seg.menu || seg.menu->empty())
    return kNoop;
  // 槽 1 必须是快照对应的首选句（非句子首选/其它候选置顶时不劫持）。
  auto first = seg.menu->GetCandidateAt(0);
  if (dbg)
    fprintf(stderr, "pkeys: seg=%zu-%zu top='%s' menu0='%s'\n", seg.start,
            seg.end, top.c_str(),
            first ? first->text().c_str() : "(null)");
  if (!first || first->text() != top)
    return kNoop;

  const int nchars = (int)off.size() - 1;
  if (nchars <= 0 || top.size() != byte_offset_of_char(top, nchars))
    return kNoop;
  const int ke = k < nchars ? k : nchars;   // 数字 > 句长 → 钳制整句
  const int off_end = off[(size_t)ke];
  if (off_end <= 0)
    return kNoop;
  const size_t abs_end = seg.start + (size_t)off_end;
  if (abs_end <= seg.start || abs_end > seg.end)
    return kNoop;
  auto cand = New<SimpleCandidate>("llm_pkeys", seg.start, abs_end,
                                   top.substr(0, byte_offset_of_char(top, ke)));
  if (!cand)
    return kNoop;
  // 临时单候选 Menu：Segment::Close 按所选候选 end() 缩段（kPartialSelectionTag），
  // 剩余码重组句——与词选择同一条提交路径；该 Menu 随段关闭即弃。
  auto tr = New<FifoTranslation>();
  tr->Append(cand);
  auto m = New<Menu>();
  m->AddTranslation(tr);
  seg.menu = m;
  seg.selected_index = 0;
  return ctx->ConfirmCurrentSelection() ? kAccepted : kNoop;
}

}  // namespace rime
