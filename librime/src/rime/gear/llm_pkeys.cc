// llm_pkeys.cc — 67890 长度键处理器实现（2026-12-13 用户定案）。
// 首选句快照与逐字码偏移由 llm_filter.cc 的 llm_pkeys_query 导出（整句
// 模式 beam 落地才有效，代次防护）；本文件只做按键判定与提交。
#include <rime/gear/llm_pkeys.h>

#include <rime/candidate.h>
#include <rime/context.h>
#include <rime/engine.h>
#include <rime/key_event.h>
#include <rime/menu.h>
#include <rime/translation.h>

namespace rime {

// 首选句快照查询（定义在 llm_filter.cc，同一 rime.dll，namespace rime）。
// 返回 false = 数字键不劫持（开关关 / 代次失效 / 无整句快照）。
bool llm_pkeys_query(std::string *top, std::vector<int> *off);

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

}  // namespace

LlmPkeysProcessor::LlmPkeysProcessor(const Ticket& ticket)
    : Processor(ticket) {}

ProcessResult LlmPkeysProcessor::ProcessKeyEvent(const KeyEvent& key_event) {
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
