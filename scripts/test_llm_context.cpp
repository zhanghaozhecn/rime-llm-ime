// test_llm_context.cpp — 上文来源判定纯逻辑回归测试 (gold 断言)
//
// 覆盖 librime/src/rime/gear/llm_filter.cc 中 ctx_logic 命名空间的判定：
//   滞后检测 (WPS)、残留检测 (UTF-8 边界对齐)、空文本分类 (transient vs 真空)
// 这些判定是源码版最独有、改动最频繁的逻辑 (2026-08-13/14 多次真机修复)，
// 抽取为不依赖引擎/模型的纯函数独立测试，防止未来改动破坏行为。
//
// 注意：本文件复制 ctx_logic（源码版无 librime 测试基础设施可挂载），
// 修改 llm_filter.cc 的判定必须同步本文件并重跑。
//
// 编译:
//   cl /O2 /std:c++17 /EHsc /DNDEBUG /utf-8 test_llm_context.cpp /Fe:test_llm_context.exe
// 运行: test_llm_context.exe   (退出码 0=全部通过)
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace ctx_logic {

// 与 llm_filter.cc 的 ctx_logic 完全一致（改判定必须同步）
inline bool lagging(const std::string &tsf, const std::string &hist) {
  if (tsf.empty() || hist.empty())
    return false;  // 空文本不在滞后检测范围内 (调用侧已排除非空 TSF)
  size_t tlen = tsf.size();
  return tlen * 2 < hist.size() && hist.size() > tlen &&
         hist.compare(hist.size() - tlen, tlen, tsf) == 0;
}

inline std::string hist_tail(const std::string &hist, size_t max_bytes) {
  // std::min<size_t>: 显式模板参数, 与 llm_filter.cc 保持一致
  size_t n = std::min<size_t>(max_bytes, hist.size());
  size_t start = hist.size() - n;
  while (start < hist.size() &&
         (static_cast<unsigned char>(hist[start]) & 0xC0) == 0x80)
    ++start;  // 跳过 continuation bytes, 取完整字符
  return hist.substr(start);
}

inline bool stale(const std::string &tsf, const std::string &hist) {
  std::string tail = hist_tail(hist, 8);
  return !tail.empty() && tsf.find(tail) == std::string::npos;
}

inline bool ends_with(const std::string &h, const std::string &t) {
  return t.size() <= h.size() &&
         h.compare(h.size() - t.size(), t.size(), t) == 0;
}
inline bool tail_consistent(const std::string &h, const std::string &t) {
  return ends_with(h, t) || ends_with(t, h);
}

inline bool transient_empty(const std::string &hist,
                            unsigned long long age_ms) {
  return age_ms < 1500 && !hist.empty();
}

// ── 应用身份 (2026-12-22): 与 llm_filter.cc 的 ctx_logic 完全一致 ──
inline bool same_app(const std::string &marked, const std::string &now) {
  return marked.empty() || now.empty() || marked == now;
}
enum class Vendor { MS, WPS, UNKNOWN };
inline Vendor vendor_of_image(const std::string &image_lower) {
  size_t slash = image_lower.find_last_of("/\\");
  std::string name = slash == std::string::npos ? image_lower
                                                 : image_lower.substr(slash + 1);
  if (name == "winword.exe" || name == "powerpnt.exe")
    return Vendor::MS;
  if (name == "wps.exe" || name == "wpp.exe")
    return Vendor::WPS;
  return Vendor::UNKNOWN;
}

}  // namespace ctx_logic

using ctx_logic::ends_with;
using ctx_logic::hist_tail;
using ctx_logic::lagging;
using ctx_logic::same_app;
using ctx_logic::stale;
using ctx_logic::tail_consistent;
using ctx_logic::transient_empty;
using ctx_logic::vendor_of_image;
using ctx_logic::Vendor;

static int g_fail = 0;

static void check(bool cond, const char *name) {
  if (cond) {
    std::printf("PASS: %s\n", name);
  } else {
    std::printf("FAIL: %s\n", name);
    ++g_fail;
  }
}

int main() {
  std::printf("== llm context-logic tests ==\n");

  // ── 滞后检测 (WPS) ──
  // WPS: 连续打 N 个"测试" TSF 只采到 2 字符 → TSF 是历史尾部且明显更短
  check(lagging("测试", "化学试剂测试"), "L1 WPS: 2字tsf是6字hist尾部且明显更短");
  check(!lagging("试剂测试", "化学试剂测试"), "L2 长度接近(4字vs6字)不判滞后");
  check(!lagging("英雄事迹", "化学试剂测试"), "L3 非尾部子串不判滞后");
  check(!lagging("测试", "测试"), "L4 hist==tsf 不判滞后 (长度相等)");
  check(!lagging("", "化学试剂测试"), "L5 空tsf不判滞后");

  // ── hist_tail UTF-8 边界对齐 ──
  // "化学试剂测试" = 6 个汉字 × 3 字节; 取 8 字节窗: 窗起点落在字符中间则
  // 前跳到完整字符起点, 返回 ≤8 字节的完整字符尾部
  check(hist_tail("化学试剂测试", 8) == "测试", "H1 8字节窗前跳到完整汉字起点(6字节)");
  check(hist_tail("化学试剂测试", 6) == "测试", "H2 6字节窗恰为2个汉字");
  check(hist_tail("abc测试", 8) == "bc测试", "H3 窗起点落在'c'('bc'非汉字) → 直接取8字节");
  check(hist_tail("", 8) == "", "H4 空历史返回空");
  check(hist_tail("测", 8) == "测", "H5 短历史取完整");

  // ── 残留检测 (陈旧 TSF 文本) ──
  // 正常: 光标前文本必含最近上屏词 (hist 尾部); 不含 → 过期 → 用历史
  check(!stale("化学试剂测试", "化学试剂测试"), "S1 TSF含hist尾部 → 不陈旧");
  check(stale("英雄事迹", "化学试剂测试"), "S2 TSF不含hist尾部 → 陈旧");
  check(!stale("前面内容剂测试", "化学试剂测试"), "S3 TSF包含tail子串 → 不陈旧");
  check(!stale("测试", "测试"), "S4 hist==tsf → 不陈旧");
  check(stale("", "化学试剂测试"), "S5 空TSF文本 → 陈旧 (无上屏词)");
  check(!stale("测试化学试剂", "测"), "S6 hist单字'测'且TSF含之 → 不陈旧");

  // ── 空文本分类 (transient vs 真空) ──
  check(transient_empty("测试", 100), "T1 commit后100ms历史非空 → transient, 用历史");
  check(!transient_empty("测试", 1500), "T2 边界age=1500 → 真空 (>=1500不用历史)");
  check(!transient_empty("测试", 5000), "T3 5s → 真空 (光标在文档开头/全删)");
  check(!transient_empty("", 100), "T4 历史空 → 不用历史");

  // ── 尾部连贯判定 (受限窗口鼠标重定位检测, 2026-09-11) ──
  // 连续打字: 受限 TSF = 最后上屏词 = hist 尾部 → 连贯 (维持长历史)
  // 鼠标移位: TSF = 新位置真文 (前缀/别处文本) → 非尾部 → 重置基座用真文
  check(ends_with("化学试剂测试", "测试"), "E1 连续打字: tsf=最后上屏词 → 连贯");
  check(ends_with("化学试剂测试", "化学试剂测试"), "E2 tsf==hist 全长 → 连贯");
  check(!ends_with("化学试剂测试", "化学试剂"), "E3 鼠标移回中部: tsf是前缀非尾部 → 不连贯");
  check(!ends_with("化学试剂测试", "英雄事迹"), "E4 鼠标移到别处: 无关文本 → 不连贯");
  check(!ends_with("测试", "化学试剂测试"), "E5 tsf比hist长 (移到更长上下文处) → 不连贯");
  check(ends_with("abc测试", "试"), "E6 单字尾部 → 连贯");
  check(ends_with("abc", ""), "E7 空tsf视作连贯 (空由其他分支处理)");

  // ── 双向尾部连贯 (鼠标移动 reset 信号, 全应用推广) ──
  // 好应用方向: tsf 全文含历史尾部 → 连贯; 受限方向: tsf=尾词=历史尾部 → 连贯
  check(tail_consistent("第一第二", "前面内容第一第二"), "C1 好应用: hist是tsf全文尾部 → 连贯");
  check(tail_consistent("第一第二第三", "第三"), "C2 受限: tsf尾词是hist尾部 → 连贯");
  check(!tail_consistent("第一第二第三", "前面内容"), "C3 鼠标移位: 互不为尾部 → 不连贯");
  check(!tail_consistent("第一第二第三", "第二"), "C4 鼠标移回中部: 前缀非尾部 → 不连贯");
  check(tail_consistent("", "任意文本"), "C5 历史空 → 连贯 (无需清)");

  // ── 应用身份 (受限标记留存, 2026-12-22) ──
  // OpusApp 同属 WPS 文字与微软 Word: WPS 打出受限后切到 Word 不得带过去
  check(same_app("c:/wps/office6/wps.exe", "c:/wps/office6/wps.exe"),
        "A1 同一 WPS 进程 (WPS 内格/标签移动) → 同应用, 受限保留");
  check(!same_app("c:/wps/office6/wps.exe", "d:/wps/office6/wps.exe"),
        "A2 映像全路径不同 (另一安装/自更新换目录) → 不同应用, 受限清除 (保守)");
  check(!same_app("c:/wps/office6/wps.exe",
                  "c:/program files/microsoft office/root/office16/winword.exe"),
        "A3 WPS→微软 Word → 不同应用, 受限清除");
  check(!same_app("c:/office16/winword.exe", "c:/wps/office6/wps.exe"),
        "A4 微软 Word→WPS 反向同样清除");
  check(same_app("", "c:/wps/office6/wps.exe"), "A5 标记时身份取不到 → 回落旧规则 (保留)");
  check(same_app("c:/wps/office6/wps.exe", ""), "A6 当前身份取不到 → 回落旧规则 (保留)");
  check(vendor_of_image("C:\\Program Files\\Microsoft Office\\Root\\Office16\\WINWORD.EXE") ==
            Vendor::UNKNOWN,
        "V1 未小写的映像不认 (调用方须先转小写) → 未知");
  check(vendor_of_image("c:/program files/microsoft office/root/office16/winword.exe") ==
            Vendor::MS, "V2 winword.exe → 微软");
  check(vendor_of_image("c:/program files/microsoft office/root/office16/powerpnt.exe") ==
            Vendor::MS, "V3 powerpnt.exe → 微软");
  check(vendor_of_image("c:/users/x/appdata/local/kingsoft/wps office/12.1.0.30321/office6/wps.exe") ==
            Vendor::WPS, "V4 wps.exe → WPS");
  check(vendor_of_image("c:/wps/wpp.exe") == Vendor::WPS, "V5 wpp.exe → WPS");
  check(vendor_of_image("c:/windows/notepad.exe") == Vendor::UNKNOWN, "V6 记事本 → 未知");
  check(vendor_of_image("") == Vendor::UNKNOWN, "V7 空 → 未知");
  check(vendor_of_image("winword.exe") == Vendor::MS, "V8 纯文件名 (无目录) → 微软");

  std::printf("\n%s (%d failures)\n", g_fail ? "SOME TESTS FAILED" : "ALL TESTS PASSED",
              g_fail);
  return g_fail ? 1 : 0;
}
