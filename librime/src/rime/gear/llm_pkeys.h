// llm_pkeys.h — 67890 长度键 + 全量重算键处理器（2026-12-13 用户定案，源码版专属）。
//
// 数字 6/7/8/9/0 = 提交当前首选句前 6/7/8/9/10 个字。计数基准 = 当前组合
// 区首选句（已确认上文之后）：连按 6–0、或先选若干次词再按 6–0，都从新
// 首句第 1 字数起（提交后剩余码重组句，快照随新 Collect 刷新）。数字 > 句
// 长时钳制为整句提交。字词模式 / 非句子首选 / RIME_LLM_PKEYS=0 时不劫持，
// 数字键走原生选候选语义。全量重算键来自方案 llm_rerank/rebeam_key
// （留空 = 关闭；2026-12-14 用户令，纠错并入全量重算）。
//
// 机制：构造单候选 FifoTranslation 的临时 Menu 替换活动段，再
// ConfirmCurrentSelection()——复用 Segment::Close 的部分提交路径（候选
// end() < 段 end → 段缩短 + kPartialSelectionTag，剩余码重组句，与词选择
// 同一条路）。临时 Menu 只影响将被关闭的活动段，不出现在任何菜单页里，
// 与「菜单过滤 6–10 字首句前缀词」配套。
#ifndef RIME_LLM_PKEYS_H_
#define RIME_LLM_PKEYS_H_

#include <rime/processor.h>

#include <string>

namespace rime {

class LlmPkeysProcessor : public Processor {
 public:
  explicit LlmPkeysProcessor(const Ticket& ticket);

  ProcessResult ProcessKeyEvent(const KeyEvent& key_event) override;

 private:
  // 额外选重键（原全量重算键，2026-12-15 改语义）：方案 llm_rerank/
  // rebeam_key（缺键 = 默认反引号 `，显式空串 = 关闭）；兼容旧测试旋钮
  // RIME_LLM_REBEAM=1（默认反引号）/0（关）/其它 = 直接指定键。
  bool rebeam_on_ = false;
  bool sentence_mode_ = false;
  int rebeam_keycode_ = 0;
  int rebeam_modifier_ = 0;
  std::string rebeam_spec_;
};

}  // namespace rime

#endif  // RIME_LLM_PKEYS_H_
