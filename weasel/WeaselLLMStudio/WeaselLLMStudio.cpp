// WeaselLLMStudio.cpp — LLM 控制台（设置+调试 二合一窗口，2026-11-16 用户指令：
// "将配置窗口和调试窗口二合一，以便提高调试效率……原来的 2 个窗口代码保留，
//  新窗口另外写一个文件"；同日定案"写在一个界面里，不要切换"）。
//
// **单界面并排**（无 Tab 无切换）：本文件由 scripts\gen_studio.py 从两个现有
// 源码机械拼装生成——勿手改拼装区，改两原文件后重跑生成器。
//   左列【设置】= WeaselLLMSetup.cpp 原控件/逻辑逐行保留（620 设计宽，
//              页原点偏移 g_cfg_x/g_cfg_y 由 mk/mk_group/mk_hint/mk_help
//              统一注入，页内相对几何零变化）；
//   右列【调试】= WeaselLLMDebug.cpp 原协议栈/数据模型逐行保留，坐标重排
//              为纵向堆叠（网格 6 列宽度不动，2026-11-21 修正分列删除）：状态行+暂停/置顶/清空 →
//              信息行 → 上文行 → 候选网格(250 高) → 合并流(188：推理项 ◆
//              可点开详情 + 灰字日志行，两块合一 2026-11-17) → 整句模式区
//              (180：2026-12-05 协议 v9 三列 槽位/文本/置信，B 行驱动——
//              原句子 CE 两列随 T 行退役) → 页脚。符号改名避开设置页同名：
//              IDC_STATUS→IDC_DSTATUS、set_status→dbg_status、g_font*→
//              d_font*、TIMER_DRAIN→DBG_TIMER_ID=5（原 1 与下载定时器
//              DL_TIMER_ID 冲突）；
//   壳层     = 两窗口消息处理并集。Enter 默认按钮沿用原设置页口径 =
//              『保存并生效』（右列两个表均为只读 ListView，不参与）。
// 布局：客户区 1548×782 设计像素（用户 3120@200% 屏 = 1560 逻辑宽，恰好
// 放下；100% 屏 1548px < 1920）。左列 8..628，右列 644..1540。
// 构建：scripts\build_llm_studio.bat（cl 直编，模式同 build_llm_setup.bat）。
// 核对钩子：WEASEL_LLM_STUDIO_DPI（强制按指定 DPI 排版；依次回退
// WEASEL_LLM_SETUP_DPI、WEASEL_LLM_DEBUG_DPI、系统 DPI）。
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <richedit.h>
#include <objbase.h>
#include <gdiplus.h>   // 抗锯齿圆（GDI 的 Ellipse/RoundRect 无 AA，小圆锯齿明显）
#include <string>
#include <vector>
#include <deque>
#include <mutex>
#include <atomic>
#include <thread>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cwchar>

#pragma comment(lib, "comctl32.lib")  // 悬停提示（tooltips_class32）+ ListView
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "gdiplus.lib")   // 「?」圆徽标 / 按钮圆角（系统组件）
#pragma comment(lib, "advapi32.lib")  // RegGetValue（WeaselRoot 定位部署器）
// 视觉样式（Common Controls v6）：否则按钮/勾选框呈 Win2000 经典浮雕样式
#pragma comment(linker, "\"/manifestdependency:type='win32' \
name='Microsoft.Windows.Common-Controls' version='6.0.0.0' \
processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

// ---- 二合一：设置页页原点（设备像素；由壳层 WM_CREATE 赋值）----
static int g_cfg_x = 0;   // 左列 x 起点（ts(8)）
static int g_cfg_y = 0;   // 左列 y 起点（ts(8)，顶对齐）
// ---- 控件 ID ----
#define IDC_ENABLED      1001
#define IDC_MODEL        1002
#define IDC_BROWSE       1003
// 1004 = 原「打开用户文件夹」（2026-10-01 按用户要求删除按钮，ID 留空不再使用）
#define IDC_MSTATUS      1005
#define IDC_MSTATUS_HINT 1006   // 模型状态第二行（灰色小字）
#define IDC_DOWNLOAD     1007   // 下载模型（2026-10-01 用户定案：从安装器移到配置 GUI）
// 数值参数（列1/列2 各自顺序）
#define IDC_MIN_CODE     1011
#define IDC_MAX_CODE     1012
#define IDC_MIN_TOK      1013
#define IDC_MAX_TOK      1014
#define IDC_CORES        1015
#define IDC_CODE_PAT     1016   // 编码匹配正则（2026-09-30 取代 min/max_code_len）
#define IDC_BENCH        1017   // 实测线程数（2026-10-01 用户定案：与插件版同位置）
// 模式（2026-12-03 定案 2 档 → 2026-12-08 用户令摊平为 3 档互斥单选）：
//   0 字词 / 1 音码整句（全拼/带调/方言）/ 2 形码整句（码由字形派生）
// 原「形码」复选框（仅整句模式可用）改为第三档单选，与字词同级。
#define IDC_MODE_WORD    1032
#define IDC_MODE_SENT    1033   // 音码整句（sentence_mode: true）
#define IDC_MODE_XM_SENT 1037   // 形码整句（sentence_mode: true + xingma: true）
#define IDC_REBEAM       1038   // 全量重算键（rebeam_key；留空=关闭；仅整句显示）
#define IDC_C2_TAU       1039   // 第二句显示阈值（sent_c2_tau；0-1 默认 0.01；仅整句显示）
#define IDC_C2_TAU_LBL   1040
#define IDC_C2_TAU_HELP  1041
#define IDC_REBEAM_LBL   1042
#define IDC_REBEAM_HELP  1043
#define IDC_CODE_PAT_LBL 1044   // 编码匹配行（2026-12-15：仅字词模式显示）
#define IDC_CODE_PAT_HELP 1045
#define IDC_CLOUD_HINT   1046   // 异步计算条开关（cloud_hint；默认开；仅整句显示）
#define IDC_CLOUD_HINT_HELP 1047
#define IDC_DEBUG        1023
#define IDC_MAX_CAND     1024
#define IDC_MAX_CAND_LBL 1036   // 参数行标签（2026-12-07 sent_beam：随模式切换文本）
// 方案接入（2026-09-29 GUI 化，语义同 installer\schema_add.ps1）
#define IDC_SCHEMA       1031
#define IDC_SCHEMAREM    1034
#define IDC_SCHEMSTAT    1035
#define IDC_SAVE         1101
#define IDC_CLOSE        1102
#define IDC_STATUS       1103

struct Params {
  bool enabled = false;
  // 编码匹配正则（2026-09-30 取代 min_code_len/max_code_len）：全串匹配，
  // 语义同 Rime speller/auto_select_pattern。默认恰 4 码。
  std::string code_pattern = ".{4}";
  // min_tokens 不再暴露给用户（2026-09-30 定案：最少上文 token 恒为 1，
  // 代码内默认值保留，yaml/schema 里的旧行读取时忽略、写入时不再产出）
  // max_tokens（上文 token 上限）2026-12-03 起退出 GUI：代码内默认 20，
  // yaml 旧行仍解析、写入不再产出。
  int max_tokens = 20, cpu_cores = 4;
  bool sentence_mode = false;      // 整句模式：满覆盖候选进评分窗（2026-11-22 泛化
                                   // 自 two_code_sentence 两码整句满长规则）
  bool has_sentence_mode = false;  // 方案节里出现过新键（旧键兜底只在新键缺席时）
  // 形码方案（2026-12-08 用户定案）：码由字形派生 → 不做词典繁→简转换、
                                   // 不套异形词表；方言类/全拼类/带调全拼类不选。
                                   // GUI 面 = 模式第三档「形码整句」（同日摊平）。
  bool xingma = false;
  bool has_xingma = false;
                                   // 模式开启时显示/生效（PM 首选多字词且只覆盖
                                   // 前缀 → 下一键自动选入组合区）
  // N-gram 组句候选（2026-11-23 第②段）：只在整句模式 + 方案输出简体时
  // 生效；2026-11-24 起有复选框（勾选/保存时检测万象资产并给安装提示）。
  bool ngram_group = false;
  bool has_ngram_group = false;
  // 前缀自动确认（2026-11-30 恢复独立键）：缺省 true（旧方案不写该键 =
  // 跟随 ngram_group，行为不变）；模式 2 显式 false（只组句/句子 CE）。
  bool prefix_confirm = true;
  bool has_prefix_confirm = false;
  // freq_beta 已删（2026-11-05 标定产物退出用户配置面 → β=12 内置常数，两版统一；
// v3 2026-11-06 六维联合标定：β12/τ400；用户 bigram 项 2026-11-08 退役，
// 融合项只剩累计 Unigram log(0.5·p1)）
  // 2026-12-13 用户令：字词模式 CE 固定 32 行/步（CE1-3 三步，CE1 免费），
  // 退出用户配置面（旧 ce_cands 键只读忽略、保存不再写出）。
  // 组句束宽（2026-12-07 sent_beam 配置项，仅整句模式消费；直通后整句唯一
  // LLM 成本）：钳 [4,8]，缺键回落 env RIME_LLM_SENT_BEAM → 4（2026-12-13
  // 用户令默认 4，原 6）。GUI 参数行只在整句档显示「组句束宽」。
  int sent_beam = 4;
  bool has_sent_beam = false;
  // 第二句显示阈值（2026-12-15 用户令 sent_c2_tau 配置项）：第二句自身概率
  // p2 ≥ 阈值才显示；值域 [0,1]，默认 0.01（0 = 恒显示旧行为）。
  double sent_c2_tau = 0.01;
  bool has_sent_c2_tau = false;
  // 额外选重键（2026-12-15 用户令，原全量重算键）：全量精算改为每键后台
  // 自动执行、结果进隐藏槽位（独立提示条，不占常规候选框），本键选取精算句。
  // 默认反引号 `；显式空串 = 关闭自动精算与选重。
  std::string rebeam_key = "`";
  // 异步计算条开关（2026-12-15 用户令 cloud_hint，仅整句模式显示/生效）：
  // 默认开；关 = 只隐藏独立提示条，后台自动精算与精算选重键仍照常工作。
  bool cloud_hint = true;
  bool debug_fusion = false;
  std::wstring model_path;  // 显示值（空 = 默认路径）
};
static Params g_p;
// 方案下拉的"已加载项"序号 + 抑制标志（2026-10-01：切换方案时若有未保存改动，
// 选"否"要把下拉拨回这一项且不再触发重读）
static std::wstring g_loaded_name;   // 当前已读入界面的方案文件名（切换取消时按名拨回）
static bool g_sel_guard = false;
static HWND g_hwnd;
static HFONT g_font;
static HFONT g_font_hint;  // 灰色小字（状态副行 / 底部动态注）
static HFONT g_font_help;  // 「?」徽标里的问号（小号加粗）
static int g_ui_height = 0; // make_ui() 算出的内容总高（设备像素；用于定窗口高）
// 悬停提示：g_tip = tooltips_class32 窗口；g_tips 存文案（deque：push_back
// 不搬移已有元素，c_str() 指针长期有效——vector 会因扩容失效）
static HWND g_tip = NULL;
static std::deque<std::wstring> g_tips;
static ULONG_PTR g_gdip = 0;   // GDI+ 令牌（wWinMain 里 Startup；0 = 没起来 → 退回 GDI 画法）

// ---- 工具 ----
// Rime 用户文件夹（= 小狼毫右键"用户文件夹"；方案与模型都在这里）。
// 优先级：环境变量 RIME_LLM_USER_DIR（便携/测试显式指定）→ 注册表 RimeUserDir
//（便携模式/自定义位置的小狼毫写的就是它）→ %APPDATA%\Rime
//（2026-10-01：此前硬编码 APPDATA，便携部署下 GUI 显示的默认路径会与运行期不符）
static std::wstring rime_user_dir() {
  wchar_t env[MAX_PATH] = L"";
  if (GetEnvironmentVariableW(L"RIME_LLM_USER_DIR", env, MAX_PATH) && env[0] &&
      GetFileAttributesW(env) != INVALID_FILE_ATTRIBUTES)
    return std::wstring(env);
  HKEY k = NULL;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Rime\\Weasel", 0, KEY_READ, &k) ==
      ERROR_SUCCESS) {
    wchar_t v[MAX_PATH] = L"";
    DWORD cb = sizeof(v), type = 0;
    LONG r = RegQueryValueExW(k, L"RimeUserDir", NULL, &type, (LPBYTE)v, &cb);
    RegCloseKey(k);
    if (r == ERROR_SUCCESS && type == REG_SZ && v[0] &&
        GetFileAttributesW(v) != INVALID_FILE_ATTRIBUTES)
      return std::wstring(v);
  }
  wchar_t dir[MAX_PATH];
  if (!GetEnvironmentVariableW(L"APPDATA", dir, MAX_PATH))
    return std::wstring();
  return std::wstring(dir) + L"\\Rime";
}

// 旧全局配置 %APPDATA%\Rime\llm_rerank.yaml（2026-09-30 起废弃：配置回归
// 方案 llm_rerank 节）。**只作一次性迁移**——方案节里没有 model_path 时，
// 用它把老用户已配好的模型路径带进界面，保存即写入方案节。
// （实现放在 trim/utf8_to_wide 之后：见下方 legacy_model_path）

static std::wstring default_model_path() {
  // 默认 = RIME 用户文件夹根（2026-08-31 用户澄清：指小狼毫右键的用户
  // 文件夹——方案配置所在处，模型直接放根、不套子文件夹；8-27 曾误用
  // %USERPROFILE%\gguf_models\。自定义位置在 GUI/schema 里显式填）
  // 2026-10-01：改用 rime_user_dir()（注册表 RimeUserDir 优先），与运行期
  // 默认（deployer().user_data_dir）在便携部署下保持一致
  std::wstring dir = rime_user_dir();
  if (!dir.empty()) return dir + L"\\chime12l-q4km.gguf";
  return L"chime12l-q4km.gguf";
}

static std::wstring shown_model() {
  return g_p.model_path.empty() ? default_model_path() : g_p.model_path;
}

// 绝对路径判定（③ 用）：X:\ / X:/ / \\server\share
static bool is_abs_path(const std::wstring& p) {
  if (p.size() >= 3 && iswalpha(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/'))
    return true;
  if (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\') return true;
  return false;
}

static std::string wide_to_utf8(const std::wstring& w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, NULL, 0, NULL, NULL);
  std::string s(n > 0 ? n - 1 : 0, '\0');
  if (n > 0)
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, NULL, NULL);
  return s;
}
static std::wstring utf8_to_wide(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, NULL, 0);
  std::wstring w(n > 0 ? n - 1 : 0, L'\0');
  if (n > 0)
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
  return w;
}
static std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  size_t b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}

// YAML 标量转义（2026-09-30，code_pattern 引入）：
// 含特殊字符（{[}]:,#&*!|>%@`"' 空格 或反斜杠）时用**单引号**包起——
// 双引号标量里 \d 这类非法转义在 YAML 里会直接报错，单引号则原样保留正则。
static std::string yaml_scalar(const std::string& s) {
  if (!s.empty() && s.find_first_of("{}[]:,#&*!|>%@`\"' \\") == std::string::npos)
    return s;  // 安全裸标量
  std::string q = "'";
  for (char ch : s) {
    if (ch == '\'') q += "''";  // 单引号内的单引号写两遍
    else q += ch;
  }
  return q + "'";
}

// 旧全局配置的一次性迁移读取（%APPDATA%\Rime\llm_rerank.yaml，已废弃）。
// 只在该方案**没有 llm_rerank 节**时调用：把老用户配好的参数带进界面，
// 点『接入 LLM』即写进方案节——运行期（llm_filter）完全不读这个文件。
static bool load_legacy_params(Params* p) {
  std::wstring dir = rime_user_dir();
  if (dir.empty()) return false;
  FILE* f = NULL;
  _wfopen_s(&f, (dir + L"\\llm_rerank.yaml").c_str(), L"rb");
  if (!f) return false;
  char line[512];
  while (fgets(line, sizeof(line), f)) {
    std::string ln = trim(line);
    if (ln.empty() || ln[0] == '#') continue;
    size_t c = ln.find(':');
    if (c == std::string::npos) continue;
    std::string key = trim(ln.substr(0, c));
    std::string val = trim(ln.substr(c + 1));
    if (val.empty() || val[0] == '#') continue;
    if (val[0] == '"' || val[0] == '\'') {
      size_t e = val.find(val[0], 1);
      val = (e == std::string::npos) ? val.substr(1) : val.substr(1, e - 1);
    } else {
      size_t h = val.find('#');
      if (h != std::string::npos) val = trim(val.substr(0, h));
    }
    if (val.empty()) continue;
    if (key == "enabled") p->enabled = (val == "true");
    else if (key == "code_pattern") p->code_pattern = val;
    // expected_length_weight 已退役（2026-11-07 → 布尔开关），不迁移
    else if (key == "max_tokens") p->max_tokens = atoi(val.c_str());
    // ce_cands 2026-12-13 退出配置面（字词固定 32 行/步），旧行忽略
    else if (key == "sent_beam") {
      int v = atoi(val.c_str());
      p->sent_beam = v < 4 ? 4 : (v > 32 ? 32 : v);
    }
    else if (key == "rebeam_key") p->rebeam_key = val;
    else if (key == "sent_c2_tau") {
      char* end = NULL;
      double d = strtod(val.c_str(), &end);
      if (end && end != val.c_str()) {
        p->sent_c2_tau = d < 0.0 ? 0.0 : (d > 1.0 ? 1.0 : d);
      }
    }
    // 旧键 ce_budget / max_candidates 语义已废弃（2026-12-03），忽略。
    else if (key == "cpu_cores") p->cpu_cores = atoi(val.c_str());
    else if (key == "debug_fusion") p->debug_fusion = (val == "true");
    else if (key == "model_path") {
      for (auto& ch : val)
        if (ch == '/') ch = '\\';
      p->model_path = utf8_to_wide(val);
    }
  }
  fclose(f);
  return true;
}

// ---- 方案内 llm_rerank: 配置节读写（2026-09-30 用户定案：两版统一回归
// Rime 原生做法——配置作为节写在方案 schema.yaml 里，取消源码版全局
// %APPDATA%\Rime\llm_rerank.yaml）----
// 节内键序：enabled / code_pattern / sent_beam / sent_c2_tau / rebeam_key（可选）/
// cpu_cores / sentence_mode / xingma（可选）/ debug_fusion / model_path ——
// 两版方案配置节相同，仅组件行不同。
// （2026-12-14 用户令：旧「整句纠错」correction 键退场——纠错并入
//   全量重算；入口 = 本节的 rebeam_key，空/缺键 = 不开全量重算）
// （max_tokens 2026-12-03 退出 GUI：代码内固定 20，旧行读入后不再写出）
// （ce_cands 2026-12-13 退出 GUI：字词固定 32 行/步，旧行读入后不再写出）
// （freq_beta 已删 2026-11-05：标定产物退出配置面；旧方案残留行读取时忽略）
static const char* kCfgSection = "llm_rerank:";

// 节起始行下标（-1 = 无节）
static int llm_section_start(const std::vector<std::string>& lines) {
  for (size_t i = 0; i < lines.size(); ++i)
    if (!lines[i].compare(0, strlen(kCfgSection), kCfgSection)) return (int)i;
  return -1;
}

// 解析节内 key: value 到 g_p；返回是否有节。旧键（min/max_code_len、
// min_tokens、com_context）有意忽略——保存时自然消失。
static bool parse_llm_section(const std::vector<std::string>& lines) {
  int start = llm_section_start(lines);
  if (start < 0) return false;
  for (size_t i = start + 1; i < lines.size(); ++i) {
    const std::string& raw = lines[i];
    if (raw.empty()) continue;
    if (raw[0] != ' ' && raw[0] != '\t') break;  // 节结束（下一个顶层键）
    std::string ln = trim(raw);
    if (ln.empty() || ln[0] == '#') continue;
    size_t c = ln.find(':');
    if (c == std::string::npos) continue;
    std::string key = trim(ln.substr(0, c));
    std::string val = trim(ln.substr(c + 1));
    if (val.empty() || val[0] == '#') continue;   // 注释占位行（空 model_path）
    if (val[0] == '"' || val[0] == '\'') {        // 引号去壳（单/双都要）
      size_t e = val.find(val[0], 1);
      val = (e == std::string::npos) ? val.substr(1) : val.substr(1, e - 1);
    } else {
      size_t h = val.find('#');
      if (h != std::string::npos) val = trim(val.substr(0, h));
    }
    if (val.empty()) continue;
    if (key == "enabled") g_p.enabled = (val == "true");
    else if (key == "code_pattern") g_p.code_pattern = val;
    else if (key == "min_code_len" || key == "max_code_len" ||
             key == "min_tokens" || key == "com_context" ||
             key == "freq_beta" ||
             key == "expected_length_weight") { /* 旧键忽略（freq_beta 2026-11-05、
                                                  elw 2026-11-07 退出配置面） */ }
    else if (key == "sentence_mode") {
      g_p.sentence_mode = (val == "true");
      g_p.has_sentence_mode = true;
    }
    // 形码方案（2026-12-08）：关词典繁简转换 + 异形词表（仅整句模式有意义）。
    else if (key == "xingma") {
      g_p.xingma = (val == "true");
      g_p.has_xingma = true;
    }
    // correction 旧键：2026-12-14 用户令纠错并入全量重算（入口 = rebeam_key），
    // 读取端忽略、保存时不写出。
    // two_code_sentence 旧键（2026-11-22 改名 sentence_mode）：只在新键缺席时
    // 兜底一次——真机旧方案直升整句模式，保存后自然换新键（硬忽略会让
    // 已启用整句的机器静默退化）
    else if (key == "two_code_sentence") {
      if (!g_p.has_sentence_mode) g_p.sentence_mode = (val == "true");
    }
    // N-gram 组句候选（2026-11-24 起含前缀自动确认）：只在整句模式 +
    // 方案输出简体时生效。旧键 prefix_confirm 读取端忽略（2026-11-24）。
    else if (key == "ngram_group") {
      g_p.ngram_group = (val == "true");
      g_p.has_ngram_group = true;
    }
    // 前缀自动确认（2026-11-30 恢复独立键）：缺键 = 跟随 ngram_group
    else if (key == "prefix_confirm") {
      g_p.prefix_confirm = (val == "true");
      g_p.has_prefix_confirm = true;
    }
    else if (key == "max_tokens") g_p.max_tokens = atoi(val.c_str());
    // ce_cands 2026-12-13 退出配置面（字词固定 32 行/步）：旧行只读忽略
    else if (key == "sent_beam") {
      int v = atoi(val.c_str());
      g_p.sent_beam = v < 4 ? 4 : (v > 32 ? 32 : v);  // 与引擎读入钳 [4,32] 同口径
      g_p.has_sent_beam = true;
    }
    else if (key == "rebeam_key") g_p.rebeam_key = val;
    // 异步计算条开关（2026-12-15 用户令 cloud_hint）：缺键默认开。
    else if (key == "cloud_hint") g_p.cloud_hint = (val == "true");
    // 第二句显示阈值（2026-12-15 用户令 sent_c2_tau 配置项）：读入钳 [0,1]。
    else if (key == "sent_c2_tau") {
      char* end = NULL;
      double d = strtod(val.c_str(), &end);
      if (end && end != val.c_str()) {
        g_p.sent_c2_tau = d < 0.0 ? 0.0 : (d > 1.0 ? 1.0 : d);
        g_p.has_sent_c2_tau = true;
      }
    }
    // 旧键 ce_budget / max_candidates 语义已废弃（2026-12-03），忽略。
    else if (key == "cpu_cores") g_p.cpu_cores = atoi(val.c_str());
    else if (key == "debug_fusion") g_p.debug_fusion = (val == "true");
    else if (key == "model_path") g_p.model_path = utf8_to_wide(val);
  }
  // 组句束宽（2026-12-07 sent_beam）：方案缺键回落 env（A/B 旋钮）→ 4。
  // 读入范围与引擎一致 [4,32]（控制台输入保存时仍按 GUI 契约钳 [4,8]）。
  if (!g_p.has_sent_beam) {
    const char* e = getenv("RIME_LLM_SENT_BEAM");
    int v = (e && *e) ? atoi(e) : 4;
    g_p.sent_beam = (v >= 4 && v <= 32) ? v : 4;
  }
  // 第二句显示阈值（2026-12-15 sent_c2_tau）：方案缺键回落 env（A/B 旋钮）→ 0.01。
  if (!g_p.has_sent_c2_tau) {
    const char* e = getenv("RIME_LLM_SENT_C2_TAU");
    double d = (e && *e) ? atof(e) : 0.01;
    g_p.sent_c2_tau = d < 0.0 ? 0.0 : (d > 1.0 ? 1.0 : d);
  }
  return true;
}

// 节内容（含 "llm_rerank:" 行本身；model_path 为空写注释占位，与插件版同款）
static std::vector<std::string> build_llm_section() {
  std::vector<std::string> sec;
  char buf[64];
  sec.push_back(kCfgSection);
  sec.push_back(g_p.enabled ? "  enabled: true" : "  enabled: false");
  sec.push_back("  code_pattern: " + yaml_scalar(g_p.code_pattern));
  sprintf_s(buf, "  sent_beam: %d", g_p.sent_beam); sec.push_back(buf);
  sprintf_s(buf, "  sent_c2_tau: %.6g", g_p.sent_c2_tau); sec.push_back(buf);
  // 始终写出生效行（显式空串 '' = 关闭自动精算与选重；缺键 = 默认反引号）
  sec.push_back("  rebeam_key: " + yaml_scalar(g_p.rebeam_key));
  sec.push_back(g_p.cloud_hint ? "  cloud_hint: true" : "  cloud_hint: false");
  sprintf_s(buf, "  cpu_cores: %d", g_p.cpu_cores); sec.push_back(buf);
  sec.push_back(g_p.sentence_mode ? "  sentence_mode: true" : "  sentence_mode: false");
  // 形码方案（2026-12-08 用户定案）：勾选 = 词典不做繁→简转换、不套异形词表。
  if (g_p.xingma) sec.push_back("  xingma: true");
  // correction 键不再写出（2026-12-14 用户令：纠错并入全量重算，
  // 入口 = 上方 rebeam_key；旧键残留读取端忽略、保存时清除）。
  // 2026-12-03：统一整句模式（LLM beam）。ngram_group / prefix_confirm /
  // native_sent / prefix_dyn 已退役，不再写出（旧方案残留键运行期忽略）。
  sec.push_back(g_p.debug_fusion ? "  debug_fusion: true" : "  debug_fusion: false");
  if (!g_p.model_path.empty()) {
    std::string p = wide_to_utf8(g_p.model_path);
    bool quote = p.find(' ') != std::string::npos;
    for (auto& ch : p) if (ch == '\\') ch = '/';
    sec.push_back("  model_path: " + (quote ? ("\"" + p + "\"") : p));
  } else {
    sec.push_back("  # model_path: <绝对路径；默认 = " +
                  wide_to_utf8(rime_user_dir()) +
                  "\\chime12l-q4km.gguf>");
  }
  return sec;
}

// 原位重写节内容（节必须已存在——没节说明方案未接入 LLM）；返回是否成功
static bool update_llm_section(std::vector<std::string>* lines) {
  int start = llm_section_start(*lines);
  if (start < 0) return false;
  int end = start + 1;
  while (end < (int)lines->size() && !(*lines)[end].empty() &&
         ((*lines)[end][0] == ' ' || (*lines)[end][0] == '\t'))
    end++;
  std::vector<std::string> sec = build_llm_section();
  std::vector<std::string> out;
  out.insert(out.end(), lines->begin(), lines->begin() + start);
  out.insert(out.end(), sec.begin(), sec.end());
  out.insert(out.end(), lines->begin() + end, lines->end());
  *lines = out;
  return true;
}

static bool file_size(const std::wstring& p, unsigned long long* sz) {
  WIN32_FILE_ATTRIBUTE_DATA fa;
  if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa))
    return false;
  *sz = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
  return true;
}

// ── N-gram 组句资产检测（2026-11-24 用户定案：开关/保存时检测并提示安装）──
// 与运行期 ngram_ensure 同口径：gram 完整（约 391MB）+ dicts 六个词库齐；
// env RIME_LLM_NGRAM_PATH / RIME_LLM_NGRAM_DICT 可覆盖（与运行期一致）。
// 测试钩子 LLM_INSTALLER_FAKE_NGRAM_FILE：文件内容 "ok" = 齐；其它非空 =
static void set_status(HWND ctrl, const wchar_t* fmt, ...) {
  wchar_t buf[512];
  va_list ap;
  va_start(ap, fmt);
  _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
  va_end(ap);
  SetWindowTextW(ctrl, buf);
}

// ---- 错误日志（2026-09-30 用户定案：界面不留日志框，**只在出错时**写文件）----
// 位置 = GUI 程序所在目录（安装目录）；该目录通常需要管理员权限，写不进时
// 回退到用户文件夹 %APPDATA%\Rime。正常流程只更新状态行，不产生任何文件。
static std::wstring error_log_path() {
  static std::wstring cached;
  if (!cached.empty()) return cached;
  wchar_t exe[MAX_PATH] = L"";
  GetModuleFileNameW(NULL, exe, MAX_PATH);
  std::wstring dir = exe;
  size_t p = dir.find_last_of(L'\\');
  if (p != std::wstring::npos) dir = dir.substr(0, p);
  std::wstring cand = dir + L"\\WeaselLLMStudio_error.log";
  FILE* f = NULL;
  _wfopen_s(&f, cand.c_str(), L"ab");   // 探测可写性（追加模式不留空文件）
  if (f) {
    fclose(f);
    cached = cand;
    return cached;
  }
  std::wstring userdir = rime_user_dir();
  if (userdir.empty()) return cand;
  // 2026-11-21 起 LLM 数据/日志收进用户文件夹 llm_rerank 子目录
  std::wstring sub = userdir + L"\\llm_rerank";
  CreateDirectoryW(sub.c_str(), NULL);   // 已存在无害
  cached = sub + L"\\WeaselLLMStudio_error.log";
  return cached;
}

static void log_error(const wchar_t* fmt, ...) {
  wchar_t buf[1024];
  va_list ap;
  va_start(ap, fmt);
  _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
  va_end(ap);
  SYSTEMTIME st;
  GetLocalTime(&st);
  wchar_t head[128];
  swprintf_s(head, L"===== %04d-%02d-%02d %02d:%02d:%02d =====", st.wYear,
             st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
  std::string text = wide_to_utf8(std::wstring(head) + L"\n" + buf + L"\n");
  FILE* f = NULL;
  _wfopen_s(&f, error_log_path().c_str(), L"ab");
  if (!f) return;
  fwrite(text.data(), 1, text.size(), f);
  fclose(f);
}

// ---- 模型路径下拉框：扫描常见位置的 .gguf（Rime 用户目录 = 默认下载
// 落点；%USERPROFILE%\gguf_models = 插件版约定位置——从插件版迁移的
// 用户模型已在盘上，下拉选一下即可，不必重新下载）----
static void scan_models(HWND combo) {
  wchar_t cur[512];
  GetWindowTextW(combo, cur, 512);
  wchar_t base[MAX_PATH];
  std::wstring dirs[2];
  dirs[0] = rime_user_dir();   // 注册表 RimeUserDir 优先（便携部署）
  if (GetEnvironmentVariableW(L"USERPROFILE", base, MAX_PATH))
    dirs[1] = std::wstring(base) + L"\\gguf_models";
  int added = 0;
  for (auto& dir : dirs) {
    if (dir.empty()) continue;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.gguf").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) continue;
    do {
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
      std::wstring p = dir + L"\\" + fd.cFileName;
      if (_wcsicmp(p.c_str(), cur) == 0) continue;  // 当前值已在编辑框
      SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)p.c_str());
      if (++added >= 8) break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (added >= 8) break;
  }
}

// 模型状态行：开关开着但文件不存在是最常见的静默失败——实时反映
// （2026-10-01：小于完整体量的文件不再显示成"已就绪"——半截模型会让重排
//   静默失效且用户找不到原因）
static const unsigned long long kModelMinBytes = 100ULL * 1024 * 1024;
// A4（2026-11-21）：默认模型**精确体量** 386,751,840 B（实测）——下载转正与
// "已存在跳过"判据从 ≥100MB 收紧为精确值，半截下载不再溜进生产；
// 精确判据只约束默认模型名（自定义模型仍走 100MB 下限）
static const unsigned long long kModelExpectedBytes = 144537664ULL;
// MB 显示口径统一为十进制（与插件版 [Math]::Round(len/1e6) 同值；README"约 145 MB"
// 也是十进制——旧的 sz>>20 是 MiB，同一文件两版会显示 378/397 两个数）
static unsigned long long mb_of(unsigned long long bytes) {
  return (bytes + 500000) / 1000000;
}
static bool is_default_model_name(const std::wstring& path) {
  size_t p = path.find_last_of(L"\\/");
  std::wstring name = (p == std::wstring::npos) ? path : path.substr(p + 1);
  return _wcsicmp(name.c_str(), L"chime12l-q4km.gguf") == 0;
}
// 模型完整性判定：0=missing / 1=suspect / 2=ok（GUI 状态行 / 保存拦截 / 下载确认
// / 下载动作共用这一个口径；与插件版 Get-ModelState 同语义）
static int model_state(const std::wstring& path) {
  unsigned long long sz = 0;
  if (!file_size(path, &sz)) return 0;
  if (is_default_model_name(path) && sz < kModelExpectedBytes) return 1;
  if (sz < kModelMinBytes) return 1;
  return 2;
}
static void refresh_model_status() {
  wchar_t buf[512];
  GetDlgItemTextW(g_hwnd, IDC_MODEL, buf, 512);
  std::wstring p = buf;
  unsigned long long sz = 0;
  if (!p.empty() && file_size(p, &sz)) {
    if (model_state(p) == 1) {
      // 文案长度受 ts(140) 主状态 + ts(404) 提示的**可见宽度**约束（2026-10-09 实测：
      // 长文案会被静态控件直接截断，末尾看不见）——改文案请先量宽：
      // 「模型可疑：仅 99 MB」130px@14px ✓
      set_status(GetDlgItem(g_hwnd, IDC_MSTATUS), L"模型可疑：仅 %llu MB", mb_of(sz));
      set_status(GetDlgItem(g_hwnd, IDC_MSTATUS_HINT),
                 is_default_model_name(p)
                     ? L"应为 145 MB（疑似未下完）——点“下载模型”续传/重下"
                     : L"疑似未下完或损坏——点“下载模型”重下，或点“浏览…”换一个");
    } else {
      set_status(GetDlgItem(g_hwnd, IDC_MSTATUS), L"模型已就绪：%llu MB", mb_of(sz));
      set_status(GetDlgItem(g_hwnd, IDC_MSTATUS_HINT), L"");
    }
  } else {
    // 拆两行：主状态（正文）+ 后续操作（灰色小字）——一行放不下会被截断。
    // B3（2026-11-21）：缺失态提示补"下一步"链（与插件版同款指引）
    set_status(GetDlgItem(g_hwnd, IDC_MSTATUS), L"模型文件不存在");
    set_status(GetDlgItem(g_hwnd, IDC_MSTATUS_HINT),
               L"点“下载模型”或“浏览…”选模型，再点“保存并生效”启用重排");
  }
}

// ---- 方案接入（语义同 installer\schema_add.ps1，2026-09-29 GUI 化）----
// 幂等插入/剥离 llm_filter 组件行；先剥后插——插件版 lua 组件行与
// llm_rerank 节一并剥净（跨版自动转换）。schema 文件按 UTF-8 读写
//（原 BOM 状态保留），行尾统一 CRLF（yaml-cpp 兼容）。
static bool read_lines(const std::wstring& path, bool* had_bom,
                       std::vector<std::string>* lines) {
  FILE* f = NULL;
  _wfopen_s(&f, path.c_str(), L"rb");
  if (!f) return false;
  std::string data;
  char buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, n);
  fclose(f);
  *had_bom = data.compare(0, 3, "\xEF\xBB\xBF") == 0;
  if (*had_bom) data.erase(0, 3);
  lines->clear();
  size_t start = 0;
  while (start <= data.size()) {
    size_t e = data.find('\n', start);
    std::string ln = data.substr(start, (e == std::string::npos ? data.size()
                                                            : e) - start);
    if (!ln.empty() && ln.back() == '\r') ln.pop_back();
    lines->push_back(ln);
    if (e == std::string::npos) break;
    start = e + 1;
  }
  return true;
}

static bool write_lines(const std::wstring& path, bool had_bom,
                        const std::vector<std::string>& lines) {
  std::string data = had_bom ? "\xEF\xBB\xBF" : "";
  for (auto& ln : lines) { data += ln; data += "\r\n"; }
  FILE* f = NULL;
  _wfopen_s(&f, path.c_str(), L"wb");
  if (!f) return false;
  fwrite(data.data(), 1, data.size(), f);
  fclose(f);
  return true;
}

// 行是否为列表项 "- <item>"（允许任意缩进/空白）
static bool is_list_item(const std::string& ln, const char* item) {
  size_t i = ln.find_first_not_of(" \t");
  if (i == std::string::npos || ln[i] != '-') return false;
  i = ln.find_first_not_of(" \t", i + 1);
  if (i == std::string::npos) return false;
  size_t n = strlen(item);
  if (ln.compare(i, n, item) != 0) return false;
  i += n;
  return ln.find_first_not_of(" \t", i) == std::string::npos;
}

// ── 外部改动保护（2026-10-01 用户定案）────────────────────────────
// 文件内容指纹（FNV-1a 64）；同内容重写/触摸文件不会误报"被外部修改"
static std::wstring g_file_stamp;
static std::wstring file_stamp(const std::wstring& path) {
  FILE* f = NULL;
  _wfopen_s(&f, path.c_str(), L"rb");
  if (!f) return std::wstring();
  unsigned long long h = 1469598103934665603ULL;
  int c;
  while ((c = fgetc(f)) != EOF) {
    h ^= (unsigned char)c;
    h *= 1099511628211ULL;
  }
  fclose(f);
  wchar_t buf[32];
  swprintf_s(buf, L"%016llX", h);
  return std::wstring(buf);
}

// 剥离两版 LLM 组件行与 llm_rerank 节（含节前空行）；返回删除行数
static int strip_llm(std::vector<std::string>* lines) {
  std::vector<std::string> out;
  int removed = 0;
  bool in_cfg = false;
  for (auto& ln : *lines) {
    if (in_cfg) {
      if (!ln.empty() && !isspace((unsigned char)ln[0])) { in_cfg = false; }
      else { removed++; continue; }
    }
    if (is_list_item(ln, "lua_processor@*llm_processor") ||
        is_list_item(ln, "lua_filter@*llm_filter") ||
        is_list_item(ln, "llm_filter")) {
      removed++; continue;
    }
    // 顶格 llm_rerank: 节
    size_t first = ln.find_first_not_of(" \t");
    if (first != std::string::npos && ln.compare(first, 11, "llm_rerank:") == 0) {
      removed++;
      if (!out.empty() && out.back().empty()) { out.pop_back(); removed++; }
      in_cfg = true;
      continue;
    }
    out.push_back(ln);
  }
  if (removed) *lines = out;
  return removed;
}

// filters 块内幂等插入 "    - llm_filter"：
// uniquifier 后 → simplifier 后 → 块末；无 filters 块返回 false
static bool insert_llm_filter(std::vector<std::string>* lines,
                              std::wstring* where) {
  for (auto& ln : *lines) {
    std::string t = trim(ln);
    if (t == "llm_filter" || t == "- llm_filter") {
      *where = L"（已存在）";
      return true;
    }
  }
  int filt_start = -1, filt_end = -1, uniquifier = -1, simplifier = -1;
  bool in_filt = false;
  for (int i = 0; i < (int)lines->size(); i++) {
    const std::string& ln = (*lines)[i];
    if (!in_filt) {
      size_t first = ln.find_first_not_of(" \t");
      if (first != std::string::npos && ln[first] != ' ' && ln[first] != '\t' &&
          ln.compare(first, 8, "filters:") == 0) {
        // 仅 engine 下的 filters（缩进 ≥1）；顶格 filters: 不是 engine 键
        if (first > 0) { in_filt = true; filt_start = i; }
      }
      continue;
    }
    // 顶格键 = 块结束（注意不能用 ln[first]!=' ' 判顶格——first 来自
    // find_first_not_of，恒非空白；2026-09-29 沙箱测试抓出的真 bug）
    if (!ln.empty() && !isspace((unsigned char)ln[0])) {
      filt_end = i - 1;
      break;
    }
    if (ln.empty()) continue;  // 块尾空行：插入点不越过它
    std::string t = trim(ln);
    if (t.rfind("- ", 0) == 0) {
      std::string item = trim(t.substr(2));
      if (item == "uniquifier") uniquifier = i;
      if (simplifier < 0 && item == "simplifier") simplifier = i;
    }
    filt_end = i;
  }
  if (filt_start < 0 || filt_end < filt_start) return false;
  int at = uniquifier >= 0 ? uniquifier : simplifier;
  *where = uniquifier >= 0 ? L"uniquifier 之后"
                           : (simplifier >= 0 ? L"simplifier 之后" : L"filters 块末尾");
  lines->insert(lines->begin() + (at >= 0 ? at : filt_end) + 1, "    - llm_filter");
  return true;
}

// processors 块内幂等插入/迁移 "    - llm_pkeys"（speller 之前；无
// processors 块返回 false）。67890 长度键 + 全量重算键 rebeam_key
// （2026-12-13；默认键反引号 `，可由方案 rebeam_key 自定义）。
// 2026-12-13 -7：插入点 selector 前 → **speller 前**——rime_ice 的
// alphabet 含 `（隔音），speller 会先吃掉 `，全量重算键收不到；已在
// punctuator/selector 前的旧行迁移到 speller 前（同一次保存内完成）。
// **2026-12-14 用户令：这两个键只在整句模式需要**（字词模式不做 beam 组句，
// 67890/` 无意义）——want=false 时把已存在的该行删掉，方案保持干净。
static bool ensure_llm_pkeys(std::vector<std::string>* lines, bool want) {
  int proc_start = -1, proc_end = -1, speller = -1, existing = -1;
  for (int i = 0; i < (int)lines->size(); i++) {
    const std::string& ln = (*lines)[i];
    if (proc_start < 0) {
      size_t first = ln.find_first_not_of(" \t");
      if (first != std::string::npos && first > 0 &&
          ln.compare(first, 11, "processors:") == 0)
        proc_start = i;
      continue;
    }
    if (!ln.empty() && !isspace((unsigned char)ln[0])) { proc_end = i - 1; break; }
    if (ln.empty()) continue;
    std::string t = trim(ln);
    if (t.rfind("- ", 0) == 0) {
      std::string item = trim(t.substr(2));
      if (item == "llm_pkeys" || item.rfind("llm_pkeys ", 0) == 0 ||
          item.rfind("llm_pkeys@", 0) == 0)
        existing = i;
      else if (item == "speller" || item.rfind("speller@", 0) == 0)
        speller = i;
    }
  }
  if (proc_start < 0 || proc_end < proc_start) return false;
  // 字词模式：不需要 67890/` —— 有就删（幂等）。
  if (!want) {
    if (existing >= 0) lines->erase(lines->begin() + existing);
    return true;
  }
  // 已存在但位于 speller 之后（旧插入点）→ 迁移到 speller 之前。
  if (existing >= 0 && speller >= 0 && existing > speller) {
    std::string ln = (*lines)[existing];
    lines->erase(lines->begin() + existing);
    lines->insert(lines->begin() + speller, ln);
    return true;
  }
  if (existing >= 0) return true;
  int at = speller >= 0 ? speller : proc_end + 1;
  lines->insert(lines->begin() + at, "    - llm_pkeys  # 67890 长度键 + 全量重算键（rebeam_key）");
  return true;
}

// 方案是否需要"重建接入"（缺节 / 缺本版组件行 / 残留插件版组件行）
static bool schema_needs_rebuild(const std::vector<std::string>& lines, wchar_t* why) {
  bool has_sec = llm_section_start(lines) >= 0;
  bool has_filter = false, has_plugin = false, has_pkeys = false;
  for (auto& ln : lines) {
    std::string t = trim(ln);
    if (t == "llm_filter" || t == "- llm_filter") has_filter = true;
    if (t == "llm_pkeys" || t.rfind("- llm_pkeys", 0) == 0) has_pkeys = true;
    if (t.find("lua_processor@*llm_processor") != std::string::npos ||
        t.find("lua_filter@*llm_filter") != std::string::npos)
      has_plugin = true;
  }
  std::vector<std::wstring> parts;
  if (!has_sec) parts.push_back(L"无配置节");
  if (!has_filter) parts.push_back(L"缺 llm_filter 组件行");
  // 67890/` 组件行只在整句模式需要（2026-12-14 用户令）：字词模式下残留反而
  // 要清掉，故这里按模式判。
  if (g_p.sentence_mode && !has_pkeys)
    parts.push_back(L"缺 llm_pkeys 组件行");
  if (!g_p.sentence_mode && has_pkeys)
    parts.push_back(L"字词模式下多余的 llm_pkeys 组件行");
  if (has_plugin) parts.push_back(L"残留插件版组件行");
  std::wstring w;
  for (size_t i = 0; i < parts.size(); i++) {
    if (i) w += L"、";
    w += parts[i];
  }
  if (why) wcscpy_s(why, 128, w.c_str());
  return !w.empty();
}

// 触发重新部署：WeaselRoot 注册表定位 WeaselDeployer，15s 有界等待
//（deployer 曾在 EndMaintenance 管道应答中挂死——超时留后台不杀）；
// /deploy 静默部署不弹任何窗口（同插件版 Invoke-Redeploy 口径）。
// A2（2026-11-21）：返回部署状态——0=ok（15s 内退出）/ 1=background（超时仍在
// 后台）/ 2=manual（未定位到 Deployer）/ 3=failed（CreateProcess 失败）/ -1=测试
// 跳过。此前部署成功零信号，保存流程无从给"部署完成"反馈
static int trigger_redeploy() {
  // 测试开关：静默跳过（结果状态行不被覆盖）
  if (GetEnvironmentVariableW(L"WEASEL_LLM_SETUP_NO_REDEPLOY", NULL, 0)) return -1;
  wchar_t root[MAX_PATH] = L"";
  DWORD sz = sizeof(root);
  if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Rime\\Weasel", L"WeaselRoot",
                   RRF_RT_REG_SZ, NULL, root, &sz) != ERROR_SUCCESS || !root[0]) {
    sz = sizeof(root);
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Rime\\Weasel",
                 L"WeaselRoot", RRF_RT_REG_SZ, NULL, root, &sz);
  }
  std::wstring deployer = std::wstring(root) + L"\\WeaselDeployer.exe";
  if (!root[0] || GetFileAttributesW(deployer.c_str()) == INVALID_FILE_ATTRIBUTES) {
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT),
               L"[提示] 未定位到 WeaselDeployer，请手动：托盘小狼毫 → 重新部署");
    log_error(L"[部署] 未定位到 WeaselDeployer（WeaselRoot=%s）", root);
    return 2;
  }
  STARTUPINFOW si = {sizeof(si)};
  PROCESS_INFORMATION pi;
  // 必须带 /deploy（2026-11-16 用户报告）：裸启动时 WeaselDeployer.cpp Run()
  // 对无参数命令行走 configurator.Run() = 打开设置 UI（方案选单/风格选单
  // 两个弹窗）；/deploy = 静默 UpdateWorkspace。路径加引号防空格逐词试探。
  wchar_t cmd[MAX_PATH + 32] = L"";
  wcscpy_s(cmd, (L"\"" + deployer + L"\" /deploy").c_str());
  if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT),
               L"[提示] 自动重新部署失败，请手动：托盘小狼毫 → 重新部署");
    log_error(L"[部署] CreateProcess 失败：%s", deployer.c_str());
    return 3;
  }
  CloseHandle(pi.hThread);
  if (WaitForSingleObject(pi.hProcess, 15000) == WAIT_TIMEOUT) {
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT),
               L"重新部署仍在后台进行；若候选异常请托盘手动重新部署");
    log_error(L"[部署] WeaselDeployer 15s 未退出（仍在后台）");
    CloseHandle(pi.hProcess);
    return 1;
  }
  CloseHandle(pi.hProcess);
  return 0;
}

// 重启 WeaselServer（2026-12-07 新机报障修复，用户令）：/deploy 只更新磁盘
// 编译产物，server 内存 Schema 不刷新——C++ 侧参数（enabled/sentence_mode/
// ce_cands/sent_beam 等）必须重启 server 才生效（AGENTS「部署生效缺口」铁律），
// 新机首配必踩：安装器自启的 server 是无 LLM 参数形态，保存后照旧 = 整句/
// 重排/调试全空，且状态条「可以打字验证了」名不副实。杀旧用 taskkill（server
// 没在跑 = no-op，照常拉起）；拉起用 explorer 代启——explorer 在中完整性级别
// 运行，安装器提权场景拉出的 server 也不会提权（提权实例读非提权 WPS 的 ROT
// 被 DCOM 拒绝 → COM 上文旁路静默失效，2026-09-11 教训，同安装器
// runasoriginaluser 语义）。返回是否已拉起新 server。
static bool restart_weasel_server() {
  // 测试开关与 trigger_redeploy 同门：沙箱/无人值守不碰系统服务
  if (GetEnvironmentVariableW(L"WEASEL_LLM_SETUP_NO_REDEPLOY", NULL, 0))
    return false;
  wchar_t root[MAX_PATH] = L"";
  DWORD sz = sizeof(root);
  if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Rime\\Weasel", L"WeaselRoot",
                   RRF_RT_REG_SZ, NULL, root, &sz) != ERROR_SUCCESS || !root[0]) {
    sz = sizeof(root);
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Rime\\Weasel",
                 L"WeaselRoot", RRF_RT_REG_SZ, NULL, root, &sz);
  }
  if (!root[0]) return false;
  std::wstring exe = std::wstring(root) + L"\\WeaselServer.exe";
  if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
  STARTUPINFOW si = {sizeof(si)};
  PROCESS_INFORMATION pi;
  // 杀旧 server（正在打字会有一次输入法瞬时中断——设置动作可接受）
  // 2026-12-09 修：CreateProcessW 会改写命令行缓冲，**不能传字符串字面量**
  //（字面量在 .rdata 只读页 → 保存后 GUI 0xC0000005 闪退；deploy 已完成，
  //  表现为"部署生效了但配置窗口自己退了"）。改用可写栈数组。
  wchar_t kill_cmd[] = L"taskkill.exe /f /im WeaselServer.exe";
  if (CreateProcessW(NULL, kill_cmd, NULL, NULL,
                     FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
    WaitForSingleObject(pi.hProcess, 8000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Sleep(300);  // 等 TSF/单例互斥释放
  }
  wchar_t cmd[MAX_PATH * 2] = L"";
  swprintf_s(cmd, L"explorer.exe \"%s\"", exe.c_str());
  if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                      NULL, NULL, &si, &pi))
    return false;
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

// ── 程序文件夹（预装数据）里的方案 ──────────────────────────────
// Rime 的配置分两处：**用户文件夹** %APPDATA%\Rime（可写、优先）与**程序文件夹**
// <小狼毫安装目录>\data（预装方案 luna_pinyin / cangjie5 / bopomofo …，随安装包更新）。
// 两处的 *.schema.yaml 都要能选；但只有用户文件夹里的才算"用户的方案"：写程序
// 文件夹既需管理员、又会被下次升级覆盖 → 对预装方案一律**先复制到用户文件夹再改**
// （Rime 解析顺序本就是用户文件夹优先，这也是 Rime 官方的手改做法）。
static std::wstring rime_shared_dir() {
  static std::wstring cached;
  static bool tried = false;
  if (tried) return cached;
  tried = true;
  wchar_t root[MAX_PATH] = L"";
  DWORD sz = sizeof(root);
  if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Rime\\Weasel", L"WeaselRoot",
                   RRF_RT_REG_SZ, NULL, root, &sz) != ERROR_SUCCESS || !root[0]) {
    sz = sizeof(root);
    RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Rime\\Weasel",
                 L"WeaselRoot", RRF_RT_REG_SZ, NULL, root, &sz);
  }
  if (root[0]) {
    std::wstring d = std::wstring(root) + L"\\data";
    if (GetFileAttributesW(d.c_str()) != INVALID_FILE_ATTRIBUTES) {
      cached = d;
      return cached;
    }
  }
  // 回退：%ProgramFiles%\Rime\weasel-*\data（取字典序最大 = 最新版本）
  wchar_t pf[MAX_PATH] = L"";
  if (GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH)) {
    std::wstring pat = std::wstring(pf) + L"\\Rime\\weasel-*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
          std::wstring d = std::wstring(pf) + L"\\Rime\\" + fd.cFileName + L"\\data";
          if (GetFileAttributesW(d.c_str()) != INVALID_FILE_ATTRIBUTES) cached = d;
        }
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
  }
  return cached;
}

static const wchar_t* kSharedSuffix = L"（程序）";   // 预装方案在下拉里的后缀

static const wchar_t* base_name(const std::wstring& path);   // 定义在后（先声明）

// 方案下拉项 → 完整路径（与 combo 项一一对应）
static std::vector<std::wstring> g_schema_paths;
static std::vector<std::wstring> g_schema_names;

static void scan_schemas() {
  HWND combo = GetDlgItem(g_hwnd, IDC_SCHEMA);
  // 记住当前选中项（按文件名，忽略「（程序）」后缀）——刷新/接入后保持，不跳回第一项
  std::wstring prev;
  int prevSel = (int)SendMessageW(combo, CB_GETCURSEL, 0, 0);
  if (prevSel >= 0 && prevSel < (int)g_schema_names.size()) prev = g_schema_names[prevSel];
  SendMessageW(combo, CB_RESETCONTENT, 0, 0);
  g_schema_paths.clear();
  g_schema_names.clear();
  std::wstring user = rime_user_dir();
  if (user.empty()) return;
  // ① 用户文件夹（无后缀）
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((user + L"\\*.schema.yaml").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
      g_schema_names.push_back(fd.cFileName);
      g_schema_paths.push_back(user + L"\\" + fd.cFileName);
      SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  // ② 程序文件夹预装方案（带「（程序）」后缀；同名以用户文件夹为准，不重复列出）
  std::wstring shared = rime_shared_dir();
  if (!shared.empty()) {
    h = FindFirstFileW((shared + L"\\*.schema.yaml").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        bool dup = false;
        for (size_t i = 0; i < g_schema_names.size(); i++)
          if (g_schema_names[i] == fd.cFileName) { dup = true; break; }
        if (dup) continue;
        g_schema_names.push_back(fd.cFileName);
        g_schema_paths.push_back(shared + L"\\" + fd.cFileName);
        SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)(std::wstring(fd.cFileName) + kSharedSuffix).c_str());
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
  }
  if (SendMessageW(combo, CB_GETCOUNT, 0, 0) > 0) {
    int restore = 0;
    if (!prev.empty()) {
      for (size_t i = 0; i < g_schema_names.size(); i++)
        if (g_schema_names[i] == prev) { restore = (int)i; break; }
    }
    SendMessageW(combo, CB_SETCURSEL, restore, 0);
  }
  // 下拉列表按最长项加宽（框内放不下没关系，列表可以更宽）——预装方案名 + 「（程序）」较长
  HDC dc = GetDC(combo);
  HGDIOBJ old = SelectObject(dc, g_font);
  int wmax = 0;
  int n = (int)SendMessageW(combo, CB_GETCOUNT, 0, 0);
  for (int i = 0; i < n; i++) {
    wchar_t item[260] = L"";
    SendMessageW(combo, CB_GETLBTEXT, i, (LPARAM)item);
    SIZE sz = {0};
    if (GetTextExtentPoint32W(dc, item, (int)wcslen(item), &sz) && sz.cx > wmax) wmax = sz.cx;
  }
  SelectObject(dc, old);
  ReleaseDC(combo, dc);
  if (wmax > 0) SendMessageW(combo, CB_SETDROPPEDWIDTH, wmax + 24, 0);
}

// 下拉里按文件名（忽略后缀）重新选中——复制到用户文件夹后用
static void select_schema_named(const std::wstring& name) {
  for (size_t i = 0; i < g_schema_names.size(); i++) {
    if (g_schema_names[i] == name) {
      SendMessageW(GetDlgItem(g_hwnd, IDC_SCHEMA), CB_SETCURSEL, i, 0);
      return;
    }
  }
}

// 写入前确保方案在用户文件夹：程序文件夹里的预装方案先复制过来（返回用户文件夹路径；
// 第二个出参标记是否发生了复制，供状态行提示）
static std::wstring ensure_user_schema(const std::wstring& path, bool* copied) {
  if (copied) *copied = false;
  std::wstring user = rime_user_dir();
  if (user.empty()) return path;
  if (_wcsnicmp(path.c_str(), (user + L"\\").c_str(), user.size() + 1) == 0) return path;
  const wchar_t* leaf = base_name(path);
  std::wstring dest = user + L"\\" + leaf;
  CreateDirectoryW(user.c_str(), NULL);
  if (!CopyFileW(path.c_str(), dest.c_str(), FALSE)) {
    log_error(L"[复制] 预装方案复制到用户文件夹失败：%s → %s", path.c_str(), dest.c_str());
    return path;   // 复制失败仍返回原路径（写盘会失败并报错，日志已留痕）
  }
  if (copied) *copied = true;
  return dest;
}

static std::wstring selected_schema_path(bool* ok) {
  int sel = (int)SendMessageW(GetDlgItem(g_hwnd, IDC_SCHEMA), CB_GETCURSEL, 0, 0);
  if (sel >= 0 && sel < (int)g_schema_paths.size()) {
    *ok = true;
    return g_schema_paths[sel];
  }
  *ok = false;
  return std::wstring();
}

// 选中的是不是程序文件夹里的预装方案（未被复制到用户文件夹）
static bool selected_is_shared() {
  int sel = (int)SendMessageW(GetDlgItem(g_hwnd, IDC_SCHEMA), CB_GETCURSEL, 0, 0);
  if (sel < 0 || sel >= (int)g_schema_paths.size()) return false;
  std::wstring user = rime_user_dir();
  if (user.empty()) return false;
  return _wcsnicmp(g_schema_paths[sel].c_str(), (user + L"\\").c_str(), user.size() + 1) != 0;
}

static const wchar_t* base_name(const std::wstring& path) {
  const wchar_t* p = wcsrchr(path.c_str(), L'\\');
  return p ? p + 1 : path.c_str();
}

static void params_to_ui();  // fwd decl（定义在下方）
static void ui_to_params();  // fwd decl（定义在下方）

// 把选中方案的 llm_rerank 节读进界面（选方案/刷新/接入/剥离后调用）。
// 无节 → 界面上是默认值 + 提示"未接入"；模型路径若方案节里没有而旧全局
// 配置里有，则带过来（一次性迁移，保存即写入方案节）。
static void load_schema_params() {
  if (!g_hwnd) return;
  bool ok = false;
  std::wstring path = selected_schema_path(&ok);
  if (!ok) {
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT),
               L"请先在下拉框选择方案文件（%%APPDATA%%\\Rime\\*.schema.yaml）");
    return;
  }
  g_p = Params();  // 先落默认值
  bool had_bom = false;
  std::vector<std::string> lines;
  bool has_section = read_lines(path, &had_bom, &lines) && parse_llm_section(lines);
  // 方案节里还没有配置 → 用旧全局 llm_rerank.yaml 一次性迁移界面值
  // （该文件已废弃：运行期不读它，只有这里为老用户带出参数）
  bool migrated = false;
  if (!has_section) migrated = load_legacy_params(&g_p);
  // 无节 = 该方案还没接入：默认勾上「启用」，让『保存并生效』一步完成接入
  // （用户取消勾选再保存 = 显式写入 enabled: false）
  if (!has_section && !migrated) g_p.enabled = true;
  if (has_section) {
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT), L"已加载 %s 的 llm_rerank 配置节",
               base_name(path));
  } else if (selected_is_shared()) {
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT),
               L"[未接入] %s 是程序文件夹里的预装方案——点『保存并生效』会先复制到用户文件夹，"
               L"再补组件行 + 配置节",
               base_name(path));
  } else if (migrated) {
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT),
               L"[未接入] %s 没有 llm_rerank 节——已带出旧全局配置的值，"
               L"点『保存并生效』写进方案",
               base_name(path));
  } else {
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT),
               L"[未接入] %s 里没有 llm_rerank 节——显示默认值（已默认勾选启用），"
               L"点『保存并生效』即接入",
               base_name(path));
  }
  params_to_ui();
  g_file_stamp = file_stamp(path);   // 外部改动保护：记下读入时的文件指纹
  g_loaded_name = base_name(path);
}

// beam 词典读音表校验/生成（2026-12-07 用户令：整句模式保存时预生成，
// 首键不再付推导成本；运行期首键路径不变，经 LoadCache 吃预生成缓存）。
// rime.dll 与本程序同目录（bin\ / 安装目录），LoadLibrary + GetProcAddress
// 按需调用；失败/缺导出 → 优雅跳过，不阻断保存。返回用户可读状态（空 =
// 未触发，如字词模式或无词典行）。
static std::wstring run_lex_ensure(const std::vector<std::string> &lines,
                                   const std::wstring &schema_path) {
  // 方案 id = 文件名主干（rime 约定 schema id == <id>.schema.yaml）。
  std::wstring stem = schema_path;
  size_t bs = stem.find_last_of(L"\\/");
  if (bs != std::wstring::npos) stem = stem.substr(bs + 1);
  size_t dot = stem.rfind(L".schema.yaml");
  if (dot != std::wstring::npos) stem = stem.substr(0, dot);
  // translator/dictionary 从刚写入的方案行解析（两段缩进键）。
  std::string dict_name;
  bool in_translator = false;
  for (const auto &l : lines) {
    if (l.empty() || l[0] == '#') continue;
    bool indented = (l[0] == ' ' || l[0] == '\t');
    if (!indented)
      in_translator = (l.compare(0, 11, "translator:") == 0);
    if (in_translator && indented) {
      const char *key = "dictionary:";
      size_t p = l.find(key);
      if (p != std::string::npos) {
        size_t v = p + strlen(key);
        while (v < l.size() && (l[v] == ' ' || l[v] == '\t')) v++;
        size_t e = v;
        while (e < l.size() && l[e] != ' ' && l[e] != '\t' && l[e] != '#' &&
               l[e] != '\r')
          e++;
        dict_name = l.substr(v, e - v);
        break;
      }
    }
  }
  if (dict_name.empty()) return L"";
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(NULL, exe, MAX_PATH);
  std::wstring dllp = exe;
  size_t ds = dllp.find_last_of(L"\\/");
  dllp = ds == std::wstring::npos ? L"rime.dll" : dllp.substr(0, ds + 1) + L"rime.dll";
  HMODULE h = LoadLibraryW(dllp.c_str());
  if (!h) h = LoadLibraryW(L"rime.dll");
  if (!h) return L"词表校验：rime.dll 加载失败（跳过）";
  typedef int (*EnsureFn)(const char *, const char *, const char *,
                          const char *, const char *, int, char *, size_t);
  EnsureFn fn = (EnsureFn)GetProcAddress(h, "RimeLlmLexEnsure");
  if (!fn) {
    FreeLibrary(h);
    return L"词表校验：rime.dll 过旧（无 RimeLlmLexEnsure，跳过）";
  }
  std::wstring udir = rime_user_dir();
  std::wstring sdir = rime_shared_dir();
  std::wstring mp = g_p.model_path.empty()
                        ? udir + L"\\chime12l-q4km.gguf"
                        : g_p.model_path;
  char st[512] = "";
  int r = fn(dict_name.c_str(),           // 方案内标识符，UTF-8 直传
             wide_to_utf8(stem).c_str(), wide_to_utf8(udir).c_str(),
             wide_to_utf8(sdir).c_str(), wide_to_utf8(mp).c_str(),
             g_p.xingma ? 1 : 0, st, sizeof(st));
  FreeLibrary(h);
  std::string note = std::string("词表：") + (st[0] ? st : "完成") +
                     (r < 0 ? "（未阻断保存）" : "");
  return utf8_to_wide(note);
}

// 保存界面参数 → 选中方案的 llm_rerank 节（节必须已存在）+ 触发重新部署
static void save_schema_params() {
  bool ok = false;
  std::wstring path = selected_schema_path(&ok);
  if (!ok) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"[失败] 请先选择方案文件");
    return;
  }
  bool copied = false;
  std::wstring name = base_name(path);
  path = ensure_user_schema(path, &copied);   // 预装方案先落到用户文件夹
  if (copied) {
    scan_schemas();
    select_schema_named(name);
  }
  bool had_bom = false;
  std::vector<std::string> lines;
  if (!read_lines(path, &had_bom, &lines)) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"[失败] 读取方案失败：%s", path.c_str());
    log_error(L"[保存] 读取方案失败：%s", path.c_str());
    return;
  }
  ui_to_params();
  // ③ 模型路径必须是绝对路径（运行期直接交给 llama——不做 %VAR% 展开、不解析
  //    相对路径，相对值会按服务进程 cwd 解析，几乎必然加载失败）
  if (!g_p.model_path.empty() && !is_abs_path(g_p.model_path)) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"[失败] 『模型路径』必须是绝对路径（如 D:\\gguf_models\\xxx.gguf）或留空用默认：%s",
               g_p.model_path.c_str());
    log_error(L"[保存] 模型路径不是绝对路径，拒绝保存：%s", g_p.model_path.c_str());
    return;
  }
  // 外部改动保护（2026-10-01）：读入后文件又被别处改过 → 先问再覆盖，避免陈旧界面值冲掉外部编辑
  // （预装方案刚被复制过来时指纹基准是程序文件夹那份，故 copied 时跳过比对）
  if (!copied && !g_file_stamp.empty() && file_stamp(path) != g_file_stamp) {
    if (MessageBoxW(g_hwnd,
                    L"方案文件已被外部修改。\n\n用界面上的值覆盖它？（选『否』= 丢弃界面改动并重新读取）",
                    L"文件已变更", MB_YESNO | MB_ICONWARNING) != IDYES) {
      load_schema_params();
      set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"已取消保存并重新读取磁盘上的方案");
      return;
    }
  }
  // 保存 = 自适应（2026-10-01 用户定案，替代原「接入 LLM」+「保存」两按钮）：
  //   缺节 / 缺本版组件行 / 残留另一版组件行 → 重建接入（剥净 + 插组件 + 按界面值写节）
  //   否则                                    → 只重写节
  // ④ A1（2026-11-21）：启用重排但模型文件缺失/可疑 → 保存前先确认。此前照样
  //    显示成功、重排静默不生效，是"装了没效果"的头号来源（插件版同款拦截，
  //    与插件版 Get-ModelState 同一口径）
  if (g_p.enabled) {
    std::wstring mp = g_p.model_path.empty() ? default_model_path() : g_p.model_path;
    wchar_t why2[640] = L"";
    unsigned long long msz = 0;
    bool bad = false;
    if (!file_size(mp, &msz)) {
      bad = true;
      swprintf_s(why2, L"模型文件不存在：%s", mp.c_str());
    } else if (model_state(mp) == 1) {
      bad = true;
      swprintf_s(why2, L"模型文件可疑（%llu MB，完整应为 145 MB）：%s", mb_of(msz),
                 mp.c_str());
    }
    if (bad) {
      wchar_t q[768];
      swprintf_s(q, L"%s\n\n启用重排将不会生效（打字保持引擎原序）。仍要保存吗？", why2);
      if (MessageBoxW(g_hwnd, q, L"模型未就绪", MB_YESNO | MB_ICONWARNING) != IDYES) {
        set_status(GetDlgItem(g_hwnd, IDC_STATUS),
                   L"已取消保存——先点“下载模型”或“浏览…”就位模型，再保存");
        return;
      }
    }
  }
  wchar_t why[128] = L"";
  bool need_rebuild = schema_needs_rebuild(lines, why);
  if (need_rebuild) {
    int removed = strip_llm(&lines);          // 剥净两版组件行 + 旧节
    std::wstring where;
    if (!insert_llm_filter(&lines, &where)) {
      set_status(GetDlgItem(g_hwnd, IDC_STATUS),
                 L"[失败] 方案内未找到 engine/filters 块，无法补齐组件行");
      log_error(L"[保存] 未找到 engine/filters 块：%s", path.c_str());
      return;
    }
    if (!ensure_llm_pkeys(&lines, g_p.sentence_mode))
      log_error(L"[保存] 未找到 engine/processors 块，67890 长度键未接入：%s",
                path.c_str());
    if (!lines.empty() && !lines.back().empty()) lines.push_back("");
    std::vector<std::string> sec = build_llm_section();
    lines.insert(lines.end(), sec.begin(), sec.end());
    (void)removed;
  } else if (!update_llm_section(&lines)) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"[失败] 重写 llm_rerank 节失败：%s", path.c_str());
    log_error(L"[保存] update_llm_section 失败：%s", path.c_str());
    return;
  }
  // 67890/` 组件行随模式走（2026-12-14 用户令）：**每次保存**都校正——整句
  // 模式补/迁移、字词模式删除。放在 update 之后，模式切换无需触发重建接入。
  if (!ensure_llm_pkeys(&lines, g_p.sentence_mode))
    log_error(L"[保存] 未找到 engine/processors 块，67890 长度键未校正：%s",
              path.c_str());
  if (!write_lines(path, had_bom, lines)) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"[失败] 写入方案失败：%s", path.c_str());
    log_error(L"[保存] 写入方案失败：%s", path.c_str());
    return;
  }
  g_file_stamp = file_stamp(path);
  load_schema_params();   // 回读：方案接入组状态行从"未接入"变"已加载"，界面与磁盘一致
  // beam 词典读音表校验/生成（2026-12-07 用户令）：整句模式保存时预生成
  //（rime.dll 同目录动态调用；字词模式/无词典行不触发）。
  std::wstring lex_note;
  if (g_p.sentence_mode) lex_note = run_lex_ensure(lines, path);
  set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"正在重新部署…");
  refresh_model_status();  // 模型路径可能刚改
  // A2（2026-11-21）：部署结果按结构化状态反馈——此前部署成功零信号（只有超时/
  // 失败有提示），用户不知道何时可以打字验证
  DWORD rd_t0 = GetTickCount();
  int rd = trigger_redeploy();
  DWORD rd_secs = (GetTickCount() - rd_t0) / 1000;
  const wchar_t* act = need_rebuild ? L"已接入并保存" : L"已保存";
  wchar_t note[256] = L"";
  if (copied && need_rebuild)
    swprintf_s(note, L"（原为程序文件夹预装方案，已复制到用户文件夹；补齐了组件行：%s）", why);
  else if (copied)
    swprintf_s(note, L"（原为程序文件夹预装方案，已复制到用户文件夹）");
  else if (need_rebuild)
    swprintf_s(note, L"（补齐了组件行：%s）", why);
  wchar_t fin[640];
  if (rd == 0) {
    bool restarted = restart_weasel_server();
    swprintf_s(fin, L"%s %s%s，部署完成（%lu 秒）%s——可以打字验证了", act,
               base_name(path), note, (unsigned long)rd_secs,
               restarted ? L"，输入法服务已重启"
                         : L"；输入法服务未重启（未定位到 WeaselServer）");
  } else if (rd == 1)
    swprintf_s(fin, L"%s %s%s；部署仍在后台进行（通常 1 分钟内生效）——若长时间无效请托盘手动重新部署",
               act, base_name(path), note);
  else if (rd == 2 || rd == 3)
    swprintf_s(fin, L"%s%s；自动重新部署未完成——请手动重新部署：托盘小狼毫 → 重新部署",
               act, note);
  else
    swprintf_s(fin, L"%s %s%s（测试模式：未重新部署）", act, base_name(path), note);
  if (!lex_note.empty()) {
    // 词表结果前置显示（单行拼接；状态条以「词表：…」开头）
    wchar_t fin2[880];
    swprintf_s(fin2, L"%s ｜ %s", lex_note.c_str(), fin);
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), fin2);
    return;
  }
  set_status(GetDlgItem(g_hwnd, IDC_STATUS), fin);
}

// on_schema_add 已删除（2026-10-01 用户定案：并入『保存并生效』的自适应重建，
// 见 save_schema_params；CLI/脚本侧的 schema_add.ps1 仍在，供无人值守安装用）


static void on_schema_remove() {
  bool ok;
  std::wstring path = selected_schema_path(&ok);
  if (!ok) {
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT),
               L"请先在下拉框选择方案文件（%APPDATA%\\Rime\\*.schema.yaml）");
    return;
  }
  if (selected_is_shared()) {
    // 程序文件夹预装方案从未被改过 → 剥离无意义，也不该动它
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT),
               L"[提示] 该方案是程序文件夹预装方案（未被修改过）——无可剥离；"
               L"若要改它请先『接入 LLM』（会复制到用户文件夹）");
    return;
  }
  bool had_bom;
  std::vector<std::string> lines;
  if (!read_lines(path, &had_bom, &lines)) {
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT), L"读取方案失败：%s", path.c_str());
    log_error(L"[剥离] 读取方案失败：%s", path.c_str());
    return;
  }
  int removed = strip_llm(&lines);
  if (!removed) {
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT),
               L"未发现 LLM 组件，方案未改动");
    return;
  }
  if (!write_lines(path, had_bom, lines))
    log_error(L"[剥离] 写入方案失败：%s", path.c_str());
  wchar_t msg[128];
  swprintf_s(msg, L"已移除 LLM 组件（含配置节）共 %d 行", removed);
  load_schema_params();  // 回默认值 + "未接入" 提示
  set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT), msg);
  int rd = trigger_redeploy();
  // 剥离同样改 C++ 参数：server 不重启则内存里 LLM 仍在跑（与保存同缺口）
  if (rd == 0 && restart_weasel_server())
    set_status(GetDlgItem(g_hwnd, IDC_SCHEMSTAT),
               L"%s；部署完成，输入法服务已重启", msg);
}

// ---- 控件读写 ----
// 模式（2026-12-03 → 2026-12-08 三互斥单选）；形码整句另置 xingma。
// 2026-12-15 用户令：整句模式不限制编码（原锁定 .{2,} 取消），编码匹配
// 配置项改为**仅字词模式显示**，切模式不再改写/禁用该输入框。
static const int kModeIds[3] = {IDC_MODE_WORD, IDC_MODE_SENT, IDC_MODE_XM_SENT};
static const int kModeCount = 3;

static int ui_mode() {
  for (int i = 0; i < kModeCount; ++i)
    if (SendMessageW(GetDlgItem(g_hwnd, kModeIds[i]), BM_GETCHECK, 0, 0) ==
        BST_CHECKED)
      return i;
  return 0;
}
static void set_ui_mode(int m) {
  if (m < 0) m = 0;
  if (m >= kModeCount) m = kModeCount - 1;
  for (int i = 0; i < kModeCount; ++i)
    SendMessageW(GetDlgItem(g_hwnd, kModeIds[i]), BM_SETCHECK,
                 i == m ? BST_CHECKED : BST_UNCHECKED, 0);
}

// 参数行（2026-12-10 用户令）：字词模式 CE 固定 32 行/步（CE1-3 三步，
// CE1 免费），该项退出配置面 → 字词档整行隐藏；整句档只留「组句束宽 sent_beam」。
static std::wstring g_slot_beam = L"4";
static void set_max_cand_row(int m) {
  const bool sent = m >= 1;
  ShowWindow(GetDlgItem(g_hwnd, IDC_MAX_CAND_LBL), sent ? SW_SHOW : SW_HIDE);
  ShowWindow(GetDlgItem(g_hwnd, IDC_MAX_CAND), sent ? SW_SHOW : SW_HIDE);
  if (!sent) return;
  SetDlgItemTextW(g_hwnd, IDC_MAX_CAND_LBL, L"组句束宽(4-8):");
  SetDlgItemTextW(g_hwnd, IDC_MAX_CAND,
                  g_slot_beam.empty() ? L"4" : g_slot_beam.c_str());
}

// 整句档专属行（2026-12-15 用户令）：全量重算键 + 第二句显示阈值仅整句模式
// 显示；字词档整行（标签/输入框/「?」徽标）隐藏。值保留在控件里，切回整句
// 原样恢复，保存时也不会丢。
static void set_sent_only_rows(int m) {
  const bool sent = m >= 1;
  const int ids[] = {IDC_REBEAM_LBL, IDC_REBEAM, IDC_REBEAM_HELP,
                     IDC_C2_TAU_LBL, IDC_C2_TAU, IDC_C2_TAU_HELP,
                     IDC_CLOUD_HINT, IDC_CLOUD_HINT_HELP};
  for (int id : ids)
    ShowWindow(GetDlgItem(g_hwnd, id), sent ? SW_SHOW : SW_HIDE);
}

// 编码匹配行（2026-12-15 用户令：仅字词模式显示；整句模式不限制编码）。
static void set_code_pat_row(int m) {
  const bool word = m < 1;
  const int ids[] = {IDC_CODE_PAT_LBL, IDC_CODE_PAT, IDC_CODE_PAT_HELP};
  for (int id : ids)
    ShowWindow(GetDlgItem(g_hwnd, id), word ? SW_SHOW : SW_HIDE);
}

// 模式切换：整句两档与字词档切换专属行显示（不再改写编码匹配文本）。
// g_prev_mode 只用于判「是否跨字词/整句边界」——音码整句 ↔ 形码整句互切
// 不换参数行槽（2026-12-08 三档摊平；否则会把 beam 值串进 ce 槽）。
static int g_prev_mode = 0;
static void on_mode_click() {
  int m = ui_mode();
  // 参数行随模式（2026-12-10）：切出整句先存 beam 槽，字词档无参数。
  if ((g_prev_mode >= 1) != (m >= 1)) {
    wchar_t cb[64] = {0};
    GetDlgItemTextW(g_hwnd, IDC_MAX_CAND, cb, 64);
    if (m < 1) g_slot_beam = cb;   // 切出整句 → 存 beam 槽
    if (g_slot_beam.empty()) g_slot_beam = L"4";
    set_max_cand_row(m);
  }
  set_sent_only_rows(m);
  set_code_pat_row(m);
  g_prev_mode = m;
}

static int logical_cores();   // 定义在下方（线程实测章节）

static void ui_to_params() {
  g_p.enabled = SendMessageW(GetDlgItem(g_hwnd, IDC_ENABLED), BM_GETCHECK, 0, 0) == BST_CHECKED;
  g_p.debug_fusion = SendMessageW(GetDlgItem(g_hwnd, IDC_DEBUG), BM_GETCHECK, 0, 0) == BST_CHECKED;
  g_p.cloud_hint = SendMessageW(GetDlgItem(g_hwnd, IDC_CLOUD_HINT), BM_GETCHECK, 0, 0) == BST_CHECKED;
  wchar_t buf[512];
  // CPU 线程数：输入钳 [1, 逻辑核]（空/0 → 默认 4；超逻辑核按逻辑核）
  {
    GetDlgItemTextW(g_hwnd, IDC_CORES, buf, 64);
    int v = (int)wcstol(buf, NULL, 10);
    const int maxc = logical_cores();
    if (v < 1) v = 4;
    if (maxc > 0 && v > maxc) v = maxc;
    g_p.cpu_cores = v;
    wchar_t cb[16];
    swprintf_s(cb, L"%d", v);
    SetDlgItemTextW(g_hwnd, IDC_CORES, cb);
  }
  // 参数行随模式（2026-12-10）：只有整句档消费框值（sent_beam 4-8）。
  GetDlgItemTextW(g_hwnd, IDC_MAX_CAND, buf, 64);
  if (ui_mode() >= 1) {
    int v = (int)wcstol(buf, NULL, 10);
    // 组句束宽内部硬限制（2026-12-07 用户定案）：[4, 8]
    g_p.sent_beam = v < 4 ? 4 : (v > 8 ? 8 : v);
  }
  // 编码匹配正则（原样收，不做数值解析；空串 = 不限制）。
  // 正则语法本身是 ASCII，按 ASCII 收窄即可（中文只在注释里，不入模式）
  GetDlgItemTextW(g_hwnd, IDC_CODE_PAT, buf, 512);
  {
    std::string pat;
    for (const wchar_t* p = buf; *p; ++p)
      if (*p < 128) pat += (char)*p;
    g_p.code_pattern = trim(pat);
  }
  // 全量重算键（rebeam_key）：单键字符或 Rime 键名，空 = 关闭全量重算。
  GetDlgItemTextW(g_hwnd, IDC_REBEAM, buf, 128);
  {
    std::string rk;
    for (const wchar_t* p = buf; *p; ++p)
      if (*p < 128) rk += (char)*p;
    g_p.rebeam_key = trim(rk);
  }
  // 第二句显示阈值（sent_c2_tau）：空/非法 → 0.01；值域钳 [0,1]，回写规范值。
  {
    GetDlgItemTextW(g_hwnd, IDC_C2_TAU, buf, 64);
    wchar_t* end = NULL;
    double d = wcstod(buf, &end);
    if (!end || end == buf) d = 0.01;
    if (d < 0.0) d = 0.0;
    if (d > 1.0) d = 1.0;
    g_p.sent_c2_tau = d;
    wchar_t cb[32];
    swprintf_s(cb, L"%.6g", d);
    SetDlgItemTextW(g_hwnd, IDC_C2_TAU, cb);
  }
  int mode = ui_mode();
  g_p.sentence_mode = (mode >= 1);
  // 形码整句（模式第三档；2026-12-08 摊平）：sentence_mode + xingma 同写。
  g_p.xingma = (mode == 2);
  // 2026-12-15 用户令：整句模式不限制编码（不再强制写 code_pattern；引擎侧
  // 整句模式忽略该键，保留字词模式配置原值即可）。
  // 2026-12-03：统一整句模式（LLM beam），ngram/前缀确认键退役。
  g_p.ngram_group = false;
  g_p.prefix_confirm = false;
  GetDlgItemTextW(g_hwnd, IDC_MODEL, buf, 512);
  std::wstring def = default_model_path();
  g_p.model_path = (wcscmp(buf, def.c_str()) == 0) ? std::wstring() : buf;
}

// 界面签名 / 脏标记（2026-10-01）：与"上次读入界面时"的签名比对——用于
// "打开下拉时是否重读当前文件"（有未保存改动就不覆盖用户输入）。
// 比挂 TextChanged 事件简单可靠：跨线程/程序化赋值都不会误判。
static std::wstring g_ui_sig;
static std::wstring ui_signature() {
  std::wstring s;
  s += SendMessageW(GetDlgItem(g_hwnd, IDC_ENABLED), BM_GETCHECK, 0, 0) == BST_CHECKED ? L"1" : L"0";
  s += (wchar_t)(L'0' + ui_mode());
  s += SendMessageW(GetDlgItem(g_hwnd, IDC_DEBUG), BM_GETCHECK, 0, 0) == BST_CHECKED ? L"1" : L"0";
  s += SendMessageW(GetDlgItem(g_hwnd, IDC_CLOUD_HINT), BM_GETCHECK, 0, 0) == BST_CHECKED ? L"1" : L"0";
  const int ids[] = {IDC_MODEL, IDC_CODE_PAT, IDC_REBEAM, IDC_MAX_CAND,
                     IDC_CORES, IDC_C2_TAU};
  wchar_t buf[512];
  for (int id : ids) {
    buf[0] = 0;
    GetDlgItemTextW(g_hwnd, id, buf, 512);
    s += buf;
    s += L"|";
  }
  return s;
}
static bool ui_dirty() { return g_hwnd && ui_signature() != g_ui_sig; }

static void params_to_ui() {
  SendMessageW(GetDlgItem(g_hwnd, IDC_ENABLED), BM_SETCHECK,
               g_p.enabled ? BST_CHECKED : BST_UNCHECKED, 0);
  SendMessageW(GetDlgItem(g_hwnd, IDC_DEBUG), BM_SETCHECK,
               g_p.debug_fusion ? BST_CHECKED : BST_UNCHECKED, 0);
  SendMessageW(GetDlgItem(g_hwnd, IDC_CLOUD_HINT), BM_SETCHECK,
               g_p.cloud_hint ? BST_CHECKED : BST_UNCHECKED, 0);
  SetDlgItemTextW(g_hwnd, IDC_MODEL, shown_model().c_str());
  // 编码匹配：方案值原样回填（仅字词模式显示/生效；2026-12-15 用户令）。
  SetDlgItemTextW(g_hwnd, IDC_CODE_PAT,
                  utf8_to_wide(g_p.code_pattern).c_str());
  EnableWindow(GetDlgItem(g_hwnd, IDC_CODE_PAT), TRUE);
  SetDlgItemTextW(g_hwnd, IDC_REBEAM,
                  utf8_to_wide(g_p.rebeam_key).c_str());
  {
    wchar_t cb[32];
    swprintf_s(cb, L"%.6g", g_p.sent_c2_tau);
    SetDlgItemTextW(g_hwnd, IDC_C2_TAU, cb);
  }
  wchar_t buf[64];
  struct { int id; int v; } rows[] = {
      {IDC_CORES, g_p.cpu_cores}};
  for (auto& r : rows) {
    swprintf_s(buf, L"%d", r.v);
    SetDlgItemTextW(g_hwnd, r.id, buf);
  }
  // 模式三档（2026-12-08）：字词 / 音码整句 / 形码整句
  set_ui_mode(!g_p.sentence_mode ? 0 : (g_p.xingma ? 2 : 1));
  g_prev_mode = ui_mode();
  // 参数行（2026-12-10）：只在整句档显示「组句束宽」；字词档整行隐藏。
  g_slot_beam = std::to_wstring(g_p.sent_beam);
  set_max_cand_row(g_p.sentence_mode ? 1 : 0);
  set_sent_only_rows(g_p.sentence_mode ? 1 : 0);
  set_code_pat_row(g_p.sentence_mode ? 1 : 0);
  scan_models(GetDlgItem(g_hwnd, IDC_MODEL));
  refresh_model_status();
  g_ui_sig = ui_signature();   // 脏标记基准（打开下拉是否重读当前文件）
}

// ---- 控件创建 ----
static HWND mk(int cls, const wchar_t* text, DWORD style, int x, int y, int w,
               int h, int id) {
  static const wchar_t* C[] = {L"BUTTON", L"STATIC", L"EDIT", L"COMBOBOX"};
  HWND ctl = CreateWindowW(C[cls], text,
                           WS_CHILD | WS_VISIBLE | style, x + g_cfg_x, y + g_cfg_y, w, h, g_hwnd,
                           (HMENU)(INT_PTR)id, NULL, NULL);
  SendMessageW(ctl, WM_SETFONT, (WPARAM)g_font, TRUE);
  return ctl;
}

// ── 自绘按钮（2026-10-01 用户定案：按钮换背景色、更显眼）────────────────
// 主题按钮（common controls v6 清单）**忽略** WM_CTLCOLORBTN 与任何背景色，
// 要上色只能 BS_OWNERDRAW + WM_DRAWITEM 自绘。按钮行为（点击/BM_CLICK/空格/
// Tab 焦点）仍由按钮窗口类自己处理，自绘只接管"画"。
// 悬停高亮要自己跟踪：鼠标消息发给按钮而不是父窗口 → 给每个自绘按钮挂一个
// 子类化过程（TrackMouseEvent + WM_MOUSELEAVE），否则没有 hover 反馈。
// 主按钮（保存并生效）= 深蓝白字；其余（浏览/下载模型/剥离/关闭）
// = 浅蓝深字；两版配色逐值一致（插件版 install_plugin.ps1 的 $colBtn* / $colPri*）。
static HWND g_hot_btn = NULL;   // 当前悬停的自绘按钮（NULL = 都不悬停）
static const COLORREF kBtnAccent     = RGB(45, 108, 192);   // 主按钮底色
static const COLORREF kBtnAccentHot  = RGB(62, 128, 214);
static const COLORREF kBtnAccentDown = RGB(30, 84, 156);
static const COLORREF kBtnAccentEdge = RGB(24, 70, 130);
static const COLORREF kBtnSoft       = RGB(232, 240, 250);  // 次要按钮底色
static const COLORREF kBtnSoftHot    = RGB(214, 229, 246);
static const COLORREF kBtnSoftDown   = RGB(196, 216, 240);
static const COLORREF kBtnSoftEdge   = RGB(157, 187, 220);
static const COLORREF kBtnSoftFg     = RGB(31, 78, 121);

static LRESULT CALLBACK btn_subclass(HWND h, UINT msg, WPARAM wp, LPARAM lp,
                                     UINT_PTR id, DWORD_PTR ref) {
  if (msg == WM_MOUSEMOVE) {
    if (g_hot_btn != h) {
      g_hot_btn = h;
      InvalidateRect(h, NULL, FALSE);
    }
    TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, h, 0};
    TrackMouseEvent(&tme);
  } else if (msg == WM_MOUSELEAVE) {
    if (g_hot_btn == h) {
      g_hot_btn = NULL;
      InvalidateRect(h, NULL, FALSE);
    }
  }
  return DefSubclassProc(h, msg, wp, lp);
}

// 自绘按钮工厂：带 WS_TABSTOP（键盘可达）+ BS_OWNERDRAW（走 WM_DRAWITEM）。
// **注意顺序**：创建 → tip_add → hook_button（子类化必须最后做）。tooltip 的
// TTF_SUBCLASS 同样是子类化实现，而它会**吞掉 WM_MOUSEMOVE**（不向旧过程转发）——
// 先子类化就永远收不到悬停消息（2026-10-01 实测：hover 色不变）。
static HWND mk_button(const wchar_t* text, int x, int y, int w, int h, int id) {
  return mk(0, text, WS_TABSTOP | BS_OWNERDRAW, x, y, w, h, id);
}
static void hook_button(HWND c) { SetWindowSubclass(c, btn_subclass, 1, 0); }

// 布局铁律：任何控件的矩形不得与其他控件相交——不透明子控件按 z 序
// 覆盖先画者，会把被覆盖控件的文字"局部擦除"成叠字残片（2026-08-27
// 叠字事故根因：勾选框 w430 与下行标签矩形相交 + 空状态静态框横贯首行）。
// 2026-09-30 第一次改版（"丑、自解释性不强"）：分组改 BS_GROUPBOX、
//   列宽按 tw() 实测、清单加 dpiAware（位图拉伸发虚 = 黑边框很丑的根因）。
// 2026-09-30 第二次改版（用户定案）：**一个配置项一行，说明不直出**——
//   每行 = 标签 + 输入框 + 右对齐「?」徽标，说明只在鼠标悬停时弹出
//   （tooltips_class32 + TTF_SUBCLASS，见 tip_init/tip_add/mk_help）。
// 新增控件请沿用 tw() 排栅格与 HX 徽标列；改完务必截图核对。
static HWND mk_group(const wchar_t* title, int x, int y, int w, int h);
static HWND mk_hint(const wchar_t* text, int x, int y, int w);
static HWND mk_help(int x, int y, const wchar_t* tip, int id = 0);  // 「?」徽标
static void tip_add(HWND ctl, const wchar_t* text);     // 控件挂悬停提示
static void tip_init();                                 // tooltips_class32 窗口
static int  tw(const wchar_t* s, HFONT f);   // 文字像素宽
static int  ts(int v);                        // DPI 缩放

// ---- 参数说明文案（与插件版 install_plugin.ps1 的 $tip* 逐字对齐）----
// \n 手工断行：tooltips_class32 未设最大宽度时单行会长到出屏（另有
// TTM_SETMAXTIPWIDTH 兜底自动折行）。注意路径里的 \ 要写成 \\。
static const wchar_t* const TIP_ENABLED =
    L"总开关：开 = 加载模型参与候选重排；关 = 卸载模型释放内存。\n"
    L"保存后立即生效，无需重新部署。";
static const wchar_t* const TIP_MODEL =
    L"GGUF 模型文件路径（方案 llm_rerank/model_path；控制台已隐藏该输入框，\n"
    L"可手改方案 yaml）。留空 = 用户文件夹里的默认名 chime12l-q4km.gguf。";
static const wchar_t* const TIP_BROWSE = L"浏览…：选择 .gguf 模型文件。";
static const wchar_t* const TIP_DOWNLOAD =
    L"下载模型：从 GitHub Release 断点续传（curl -C -）下载 chime12l-q4km.gguf\n"
    L"（约 145MB）。落点 = 方案已配置的模型路径；未配置则默认用户文件夹\n"
    L"\\chime12l-q4km.gguf（模型状态行会显示文件状态）。\n"
    L"失败会保留 .download 分片，再点一次即续传。";
static const wchar_t* const TIP_SCHEMA =
    L"配置就写在选中的方案文件里。下拉列出**用户文件夹** %APPDATA%\\Rime 与\n"
    L"**程序文件夹** <小狼毫目录>\\data（预装方案，带「（程序）」后缀）两处的 *.schema.yaml；\n"
    L"**打开下拉即重扫两处**（外部新增/删除方案后无需手动刷新），界面无改动时还会重读当前文件。\n"
    L"预装方案在写入前会自动复制到用户文件夹（Rime 解析顺序：用户文件夹优先）。";
static const wchar_t* const TIP_SCHEMAREM =
    L"剥离：把选中方案里的 LLM 组件行与 llm_rerank 配置节整个删掉\n"
    L"（方案回到未接入状态），并自动重新部署。\n"
    L"日常只想改参数请用『保存并生效』。";
static const wchar_t* const TIP_CODE_PAT =
    L"触发条件：编码串全串正则匹配，只有匹配上的编码才交给 LLM 重排\n"
    L"（写法与 Rime speller/auto_select_pattern 一致）。\n"
    L"默认 .{4} = 恰 4 码。例：\n"
    L"　.{4,} 4 码以上　　.{3,4} 3~4 码\n"
    L"　[abcde]{4} 指定首码　　空 = 不限制\n"
    L"含 \\ 的写法要用单引号，如 '\\d{4}'。\n"
    L"仅字词模式显示/生效；整句模式不限制输入编码（本项隐藏、不生效）。";
static const wchar_t* const TIP_MAX_TOK =
    L"（已隐藏：上文 token 上限代码内固定 20，2026-12-03 退出 GUI。）";
static const wchar_t* const TIP_MAX_CAND =
    L"整句档参数：\n"
    L"· 组句束宽 sent_beam（4-8，默认 4）：LLM beam 组句的每码位保留\n"
    L"  状态数——直通后整句唯一 LLM 成本。控制台钳 [4,8]；手改 yaml/env\n"
    L"  可到 32（实验用，控制台保存会按 4-8 写回）。\n"
    L"字词模式无配置项：CE 固定 32 行/步、CE1-3 三步（CE1 免费），\n"
    L"该项已退出配置面。";
static const wchar_t* const TIP_CORES =
    L"推理用的 CPU 线程数（默认 4，范围 1..本机逻辑核；超范围自动钳制）。\n"
    L"不要超过本机物理核；点右边的『实测线程数』可实测本机 4~8 线程的最优值。";
// 线程数实测（2026-10-01 起点 4 / 终点 8；2026-12-12 改为整句冷跑口径；
// 2026-12-14 随生产默认束宽 4 同步）
static const wchar_t* const TIP_BENCH =
    L"线程数实测：加载本机模型，实测 4~8 线程下生产整句路径的 beam4 延迟\n"
    L"（全拼整句冷跑：固定全拼句、4 路 beam、每次不走增量缓存；\n"
    L"不是字词 CE 候选段——字词模式已足够快，不再作为线程标定口径）。\n"
    L"取最优 × 1.05 以内最快的线程数，且不超过物理核。\n"
    L"本机不足 5 线程时不做实测，直接取最大线程数。\n"
    L"约 1 分钟；实测期间请勿打字（后台负载会让延迟失真）。";
// TIP_BETA 已删（2026-11-05：用户词频权重 β 退出用户配置面 → FREQ_BETA=12 内置
// 常数，与 τ 同待遇——用户没有标定能力；方案残留旧行保存时剥除）
// TIP_ELW 已删（2026-11-07：预期词长权重 elw 退役 → 布尔开关）
static const wchar_t* const TIP_TCS =
    L"整句模式 sentence_mode（默认关闭）。\n"
    L"开启后：只有覆盖整个活动段（音节数与编码一致）的候选进\n"
    L"LLM 评分窗——全拼/简拼整句的满覆盖候选优先，部分编码对应的\n"
    L"候选保持引擎序排后；两码一字方案（双拼/五笔/郑码）下与旧\n"
    L"「词长==⌊码长/2⌋」效果一致。\n"
    L"整句模式不限制输入编码（编码匹配配置项隐藏且不生效）。\n"
    L"取代 two_code_sentence 两码整句（2026-11-22）。";
static const wchar_t* const TIP_MODE =
    L"模式（三互斥单选）：\n"
    L"· 字词：只对单个词做 LLM 重排（默认）。\n"
    L"· 音码整句：全拼/带调全拼/方言等音码方案。LLM beam 直接生成整句——\n"
    L"  候选 1 = 整句首选；候选 2 = 第二句（第二句概率 ≥ 第二句阈值才显示，\n"
    L"  默认 1%；不再回退自信前缀；6–10 字前缀提交用数字键 6–0）。\n"
    L"  方案词典做繁→简归一化，套异形词改写表（方言繁体词典同样适用）。\n"
    L"· 形码整句：五笔/虎码等码由字形派生的方案——形码无繁简归一化、\n"
    L"  无异形词问题（繁简字形编码不同，如 开 fl / 開 af）。\n"
    L"整句两档不限制输入编码（编码匹配配置项隐藏且不生效），\n"
    L"且不需要 ngram/万象词库资产。";
static const wchar_t* const TIP_REBEAM =
    L"精算选重键（仅整句模式显示/生效）：每键常规排序后后台自动做一次 beam10\n"
    L"全量精算（纠错并入；独立提示条显示「计算中/精算句」，不改常规候选框）；\n"
    L"就绪后按此键提交精算句；计算中按键不等待、下一键照常输入并取消旧任务。\n"
    L"填单个字符（如 `）或 Rime 键名（如 grave / F9）；默认反引号 `。\n"
    L"显式清空 = 关闭自动精算与选重（环境变量 RIME_LLM_REBEAM=0 亦可关闭）。\n"
    L"保存时会自动补齐 llm_pkeys 组件行（speller 前）。";
static const wchar_t* const TIP_C2_TAU =
    L"第二句显示阈值（仅整句模式显示/生效；方案 sent_c2_tau）：\n"
    L"第二句自身概率 p2 ≥ 阈值才显示为候选 2（否则只保留首选句）。\n"
    L"范围 0-1，默认 0.01（1%）；0 = 恒显示第二句。\n"
    L"低概率第二句多为束搜索边缘假设（首选句近满信时尤甚）。";
static const wchar_t* const TIP_CLOUD_HINT =
    L"异步计算条（仅整句模式显示/生效；方案 cloud_hint）：\n"
    L"开启 = 每键后台自动精算时，在候选框外显示独立小提示条\n"
    L"（计算中显示「精算中…」；就绪且与首选不同显示「选重键 精算：句子」）。\n"
    L"关闭 = 只隐藏该提示条；后台自动精算与精算选重键仍照常工作。\n"
    L"默认开启（环境变量 RIME_LLM_CLOUD_HINT=0 亦可关闭）。";
static const wchar_t* const TIP_DEBUG =
    L"诊断日志：开启后向实时调试窗口推送数据（候选排序/CE/整句槽位），\n"
    L"并把事件/错误写入用户文件夹 llm_rerank\\<方案>\\rime_llm_debug.txt\n"
    L"（字词模式另写逐候选 P/D 行；整句模式逐候选信息在实时窗口，\n"
    L"不写 D 行；语料/账本/CE 偏置表同目录按方案隔离）。排障用，平时关闭。\n"
    L"实时调试窗口在托盘「LLM 控制台」右列（也可单独运行 WeaselLLMDebug.exe）。";
static const wchar_t* const TIP_SAVE =
    L"把上面的参数写进选中方案文件的 llm_rerank 配置节（键名与该节里相同），\n"
    L"随后自动触发重新部署——部署完成即生效（配置在方案里，不再有全局文件）。\n"
    L"方案还没接入（缺配置节 / 缺组件行 / 残留插件版组件行）时，\n"
    L"本按钮会先剥净再补齐组件行 + 写入配置节（原「接入 LLM」已并入这里）。";
static const wchar_t* const TIP_CLOSE = L"关闭窗口（不保存未保存的改动）。";

// 一行 = 标签 + 输入框 + 行末「?」徽标（全界面共用一个标签列宽与徽标列）
static void row_input(int& y, int label_w, const wchar_t* label, int id,
                      int box_w, DWORD style, const wchar_t* tip, int hx,
                      int label_id = 0, int help_id = 0) {
  mk(1, label, 0, ts(24), y + ts(3), label_w + ts(4), ts(20), label_id);
  HWND e = mk(2, L"", WS_BORDER | WS_TABSTOP | style, ts(24) + label_w + ts(10),
              y, ts(box_w), ts(22), id);
  tip_add(e, tip);
  mk_help(hx, y + ts(2), tip, help_id);
  y += ts(30);
}

// 自绘按钮 + 悬停提示：**顺序固定** 创建 → tip_add → hook_button（见 mk_button 注释）
static HWND mk_button_tip(const wchar_t* text, int x, int y, int w, int h, int id,
                          const wchar_t* tip) {
  HWND c = mk_button(text, x, y, w, h, id);
  tip_add(c, tip);
  hook_button(c);
  return c;
}

static void studio_base_fonts() {
  // 字体高度**必须跟着 DPI 缩放**（2026-10-09 用户真机反馈修复）：清单已声明 system
  // 感知，控件/间距/分组框全走 ts()，而字体原先是固定 14/12/13 px → 在 200% 屏上
  // 框与间距放大 2×、文字仍是 14px，整屏"输入框很大、字很小"、标签与「?」都不成比例
  // （3120×2080@200% 实测截图）。ts() 取系统 DPI，与 system 感知口径一致；
  // 96 DPI 下 ts() 恒等 → 100% 机器观感与原先完全一致。
  g_font = CreateFontW(-ts(14), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                       CLEARTYPE_QUALITY, 0, L"Segoe UI");
  g_font_hint = CreateFontW(-ts(12), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                            0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  g_font_help = CreateFontW(-ts(13), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                            0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  tip_init();

}

// 左列设置页布局（原 make_ui 主体拆出：字体/tooltip 在 studio_base_fonts()；
// 页原点偏移 g_cfg_x/g_cfg_y 由 mk/mk_group/mk_hint/mk_help 统一注入）
static void cfg_make_ui() {
  const int PAD = ts(12);   // 分组框外边距（左右对称：客户区 620 - 2×12 = 596）
  const int CW = ts(596);   // 分组框宽
  const int LX = ts(24);    // 组内左起点（PAD + 12）
  const int HX = ts(576);   // 「?」徽标列（全界面统一，行右对齐）
  const int RX = ts(566);   // 组内行内容右边界（给徽标列留位）
  int y = ts(8);

  // ═══ 方案接入（语义同 installer\schema_add.ps1）——放最前：
  // 配置写在方案里，**先选方案再改参数**（2026-09-30 用户定案，与插件版同序）═══
  {
    int gy = y; y += ts(26);
    const wchar_t* lbl = L"方案文件:";
    int lw = tw(lbl, g_font);
    mk(1, lbl, 0, LX, y + ts(3), lw + ts(4), ts(20), 0);
    int x = LX + lw + ts(10);
    // 2026-10-01 用户定案：删「刷新」（打开下拉即重扫两处方案）与「接入 LLM」
    // （并入『保存并生效』的自适应重建）；『剥离』挪到保存按钮右侧 → 本行只剩下拉
    int comboW = RX - x - ts(18);
    HWND cmb = mk(3, L"", CBS_DROPDOWNLIST | WS_TABSTOP, x, y - ts(3), comboW,
                  ts(200), IDC_SCHEMA);
    tip_add(cmb, TIP_SCHEMA);
    mk_help(HX, y + ts(2), TIP_SCHEMA);
    y += ts(30);
    mk(1, L"", 0, LX, y, ts(528), ts(18), IDC_SCHEMSTAT);
    y += ts(20);
    mk_group(L"方案接入", PAD, gy, CW, y - gy + ts(8));
  }
  y += ts(10);

  // ═══ 总控：开关 + 模型路径 ═══════════════════════════════
  {
    int gy = y; y += ts(26);
    HWND cb = mk(0, L"启用 LLM 重排", BS_AUTOCHECKBOX | WS_TABSTOP, LX, y,
                 tw(L"启用 LLM 重排", g_font) + ts(26), ts(22), IDC_ENABLED);
    tip_add(cb, TIP_ENABLED);
    mk_help(HX, y + ts(2), TIP_ENABLED);
    y += ts(30);
    const wchar_t* lbl = L"模型路径:";
    int lw = tw(lbl, g_font);
    HWND lblh = mk(1, lbl, 0, LX, y + ts(3), lw + ts(4), ts(20), 0);
    int ex = LX + lw + ts(10);
    int btnW = tw(L"浏览…", g_font) + ts(26);
    int dlW = tw(L"下载模型", g_font) + ts(26);
    // 2026-10-01 用户定案：模型下载功能两版统一，放这一行（源码版安装器不再提示下载）
    int comboW = (RX - btnW - dlW - ts(16)) - ex;
    HWND cmb = mk(3, L"", CBS_DROPDOWN | CBS_AUTOHSCROLL | WS_TABSTOP, ex,
                  y - ts(3), comboW, ts(200), IDC_MODEL);
    tip_add(cmb, TIP_MODEL);
    HWND browse = mk_button_tip(L"浏览…", ex + comboW + ts(8), y - ts(3), btnW,
                                ts(26), IDC_BROWSE, TIP_BROWSE);
    // 2026-12-02 用户定案：模型路径配置项从 GUI 移除（仍可在方案 yaml 手改）；
    // 控件保留隐藏——内部仍承载方案里已有的 model_path 并在保存时原样回写。
    ShowWindow(lblh, SW_HIDE);
    ShowWindow(cmb, SW_HIDE);
    ShowWindow(browse, SW_HIDE);
    mk_button_tip(L"下载模型", LX, y - ts(3), dlW, ts(26), IDC_DOWNLOAD,
                  TIP_DOWNLOAD);
    mk_help(HX, y + ts(2), TIP_DOWNLOAD);
    y += ts(30);
    mk(1, L"", 0, LX, y, ts(140), ts(18), IDC_MSTATUS);
    // 第二段（灰色小字，紧跟状态后）：ID 供 refresh_model_status 填字
    HWND mh = mk_hint(L"", LX + ts(144), y, ts(404));
    SetWindowLongPtrW(mh, GWLP_ID, IDC_MSTATUS_HINT);
    y += ts(20);
    mk_group(L"总控", PAD, gy, CW, y - gy + ts(8));
  }
  y += ts(10);

  // ═══ 触发条件（编码匹配 + 整句模式）═════════════════════
  // 整句模式归入本组（2026-11-22 用户定案：取消「候选排序融合」组——
  // 满覆盖准入本质是触发/准入条件；复选框不再带英文键名）
  {
    int gy = y; y += ts(26);
    int lw_trig = tw(L"编码匹配:", g_font);
    {
      int w = tw(L"精算选重键:", g_font);
      if (w > lw_trig) lw_trig = w;
      w = tw(L"第二句阈值(0-1):", g_font);
      if (w > lw_trig) lw_trig = w;
    }
    // 模式行最前（2026-12-15 用户令：调整配置项位置）；字词 / 音码整句 /
    // 形码整句三档互斥。整句两档 = LLM beam 出句（候选 1 = 首句、2 = 第二句），
    // 不再有 ngram 组句/前缀自动确认/自信前缀槽。
    {
      const wchar_t* mtxt[3] = {L"字词", L"音码整句", L"形码整句"};
      int mx = PAD + ts(12);
      mk(1, L"模式:", 0, mx, y + ts(3), ts(44), ts(20), 0);
      mx += ts(48);
      for (int i = 0; i < 3; ++i) {
        int w = tw(mtxt[i], g_font) + ts(26);
        DWORD st = BS_AUTORADIOBUTTON | WS_TABSTOP | (i == 0 ? WS_GROUP : 0);
        HWND rb = mk(0, mtxt[i], st, mx, y + ts(2), w, ts(22), kModeIds[i]);
        tip_add(rb, TIP_MODE);
        mx += w + ts(10);
      }
    }
    mk_help(HX, y + ts(4), TIP_MODE);
    y += ts(30);
    // 编码匹配行：仅字词模式显示（2026-12-15 用户令：整句模式不限制编码）。
    row_input(y, lw_trig, L"编码匹配:", IDC_CODE_PAT, 240, 0, TIP_CODE_PAT, HX,
              IDC_CODE_PAT_LBL, IDC_CODE_PAT_HELP);
    // 以下两行仅整句模式显示（2026-12-15 用户令）：
    // 精算选重键（2026-12-15 用户令）：默认反引号；显式清空 = 关闭。
    row_input(y, lw_trig, L"精算选重键:", IDC_REBEAM, 160, 0, TIP_REBEAM, HX,
              IDC_REBEAM_LBL, IDC_REBEAM_HELP);
    // 第二句显示阈值（2026-12-15 用户令）：p2 ≥ 阈值才显示，默认 0.01。
    row_input(y, lw_trig, L"第二句阈值(0-1):", IDC_C2_TAU, 80, 0, TIP_C2_TAU, HX,
              IDC_C2_TAU_LBL, IDC_C2_TAU_HELP);
    // 异步计算条开关（2026-12-15 用户令 cloud_hint）：仅整句模式显示/生效。
    {
      HWND cb = mk(0, L"异步计算条", BS_AUTOCHECKBOX | WS_TABSTOP, LX, y,
                   tw(L"异步计算条", g_font) + ts(26), ts(22), IDC_CLOUD_HINT);
      tip_add(cb, TIP_CLOUD_HINT);
      mk_help(HX, y + ts(2), TIP_CLOUD_HINT, IDC_CLOUD_HINT_HELP);
      y += ts(30);
    }
    mk_group(L"触发条件", PAD, gy, CW, y - gy + ts(8));
  }
  y += ts(10);

  // ═══ 推理规模：三个参数各一行，标签列用同一个实测宽度
  // （2026-09-30 第二次定案：融合分不再平铺公式——公式移进「?」悬停说明；
  //  2026-11-05 用户定案：删「用户词频权重」行——freq_beta 为标定产物退出
  //  配置面 → FREQ_BETA=12 内置常数；2026-11-22 用户定案：「候选排序融合」
  //  组取消——整句模式移入「触发条件」组）═══
  {
    struct { const wchar_t* label; int id; const wchar_t* tip; } rows[] = {
        {L"组句束宽(4-8):", IDC_MAX_CAND, TIP_MAX_CAND},
        {L"CPU 线程数:", IDC_CORES, TIP_CORES}};
    int lw = 0;
    for (int i = 0; i < 2; ++i) {
      int w = tw(rows[i].label, g_font);
      if (w > lw) lw = w;
    }
    // 动态标签（2026-12-07 sent_beam）整句态更宽：组句束宽(4-8):
    {
      int w = tw(L"组句束宽(4-8):", g_font);
      if (w > lw) lw = w;
    }
    int gy = y; y += ts(26);
    for (int i = 0; i < 2; ++i) {
      int row_y = y;
      row_input(y, lw, rows[i].label, rows[i].id, 64, ES_NUMBER, rows[i].tip,
                HX, rows[i].id == IDC_MAX_CAND ? IDC_MAX_CAND_LBL : 0);
      // 线程数实测（2026-10-01 用户定案）：与插件版同位置——本行输入框右侧
      // （『?』徽标列在 HX，按钮右边界远在其左，不会相交）
      if (rows[i].id == IDC_CORES) {
        int bx = ts(24) + lw + ts(10) + ts(64) + ts(8);
        mk_button_tip(L"实测线程数", bx, row_y, tw(L"实测线程数", g_font) + ts(20),
                      ts(22), IDC_BENCH, TIP_BENCH);
      }
    }
    mk_group(L"推理规模", PAD, gy, CW, y - gy + ts(8));
  }
  y += ts(10);

  // ═══ 诊断 + 保存 ═════════════════════════════════════════
  {
    HWND cb = mk(0, L"诊断日志", BS_AUTOCHECKBOX | WS_TABSTOP, LX, y,
                 tw(L"诊断日志", g_font) + ts(26), ts(22), IDC_DEBUG);
    tip_add(cb, TIP_DEBUG);
    mk_help(HX, y + ts(2), TIP_DEBUG);
    y += ts(30);
  }
  y += ts(4);
  // 2026-10-01 用户定案：①『剥离』= 保存的破坏性补充，并排放在保存右侧；
  // ② 本行按钮**同宽**（宽度按最长的"保存并生效"实测，DPI 自适应）；
  // ③ 一律自绘（mk_button）——主按钮深蓝白字，其余浅蓝深字；
  // ④ 『打开用户文件夹』已按用户要求删除（要看用户文件夹走小狼毫托盘右键的「用户文件夹」）。
  {
    const wchar_t* bottom[3] = {L"保存并生效", L"剥离", L"关闭"};
    const int ids[3] = {IDC_SAVE, IDC_SCHEMAREM, IDC_CLOSE};
    const wchar_t* tips[3] = {TIP_SAVE, TIP_SCHEMAREM, TIP_CLOSE};
    int bw = 0;
    for (int i = 0; i < 3; ++i) {
      int w = tw(bottom[i], g_font) + ts(26);
      if (w > bw) bw = w;
    }
    for (int i = 0; i < 3; ++i)   // 左起紧排
      mk_button_tip(bottom[i], LX + i * (bw + ts(8)), y, bw, ts(32), ids[i], tips[i]);
  }
  y += ts(34);
  // 状态行独占一行（保存/部署消息较长，放按钮行右侧会被截断）
  mk(1, L"", 0, LX, y, ts(540), ts(20), IDC_STATUS);
  y += ts(22);
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  wchar_t note[200];
  swprintf_s(note,
             L"保存后自动重新部署生效　|　本机逻辑核 %lu　|　出错日志：WeaselLLMStudio_error.log",
             si.dwNumberOfProcessors);
  mk_hint(note, LX, y, ts(596));
  y += ts(22);
  g_ui_height = y + ts(10);          // 内容总高（调用方据此定窗口高度）
}

// DPI 缩放：清单已声明 system 感知，此处把设计像素换算成设备像素
// （字体高度也走本函数，见 make_ui —— 漏掉字体就会出现"框大字小"）
static int ts(int v) {
  static int dpi = -1;
  if (dpi < 0) {
    dpi = 0;
    // 核对钩子（正常部署不设）：强制按指定 DPI 排版，100% 的本机也能复核 200% 布局
    // （字体同样随之缩放，所以比例真实可查）。自动化/截图核对用，见 check_gui_layout.ps1
    wchar_t env[16] = L"";
    DWORD n = GetEnvironmentVariableW(L"WEASEL_LLM_STUDIO_DPI", env, 16);
    if (n <= 0 || n >= 16)
      n = GetEnvironmentVariableW(L"WEASEL_LLM_SETUP_DPI", env, 16);
    if (n <= 0 || n >= 16)
      n = GetEnvironmentVariableW(L"WEASEL_LLM_DEBUG_DPI", env, 16);
    if (n > 0 && n < 16) dpi = _wtoi(env);
    if (dpi <= 0) {
      HDC dc = GetDC(NULL);
      dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
      if (dc) ReleaseDC(NULL, dc);
      if (dpi <= 0) dpi = 96;
    }
  }
  return MulDiv(v, dpi, 96);
}

// 文字像素宽（按实测排栅格，避免估算导致标签被截断）。
// 注意：make_ui() 在 WM_CREATE 里调用——此时 g_hwnd **尚未赋值**（它在
// CreateWindowExW 返回后才设），故用桌面 DC + 显式选字体实测，可靠。
static int tw(const wchar_t* s, HFONT f) {
  HDC dc = GetDC(NULL);
  if (!dc) return (int)wcslen(s) * 13;
  HGDIOBJ old = SelectObject(dc, f);
  SIZE sz = {0, 0};
  GetTextExtentPoint32W(dc, s, (int)wcslen(s), &sz);
  SelectObject(dc, old);
  ReleaseDC(NULL, dc);
  return sz.cx;
}

// 原生分组框（BS_GROUPBOX）：标题画在边框左上角，视觉上把参数分组
static HWND mk_group(const wchar_t* title, int x, int y, int w, int h) {
  HWND c = CreateWindowW(L"BUTTON", title,
                         WS_CHILD | WS_VISIBLE | BS_GROUPBOX, x + g_cfg_x, y + g_cfg_y, w, h,
                         g_hwnd, NULL, NULL, NULL);
  SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
  return c;
}

// 灰色小字（状态副行 / 底部动态注）
static HWND mk_hint(const wchar_t* text, int x, int y, int w) {
  // 高度也要走 ts()：写死 18 时 200% 屏上字体 24px 塞进 18px 高的框，
  // 整行文字**下半截被裁掉**（2026-10-09 用户真机反馈"最后一行显示不全"）
  HWND c = CreateWindowW(L"STATIC", text, WS_CHILD | WS_VISIBLE, x + g_cfg_x, y + g_cfg_y, w, ts(18),
                         g_hwnd, NULL, NULL, NULL);
  SendMessageW(c, WM_SETFONT, (WPARAM)g_font_hint, TRUE);
  return c;
}

// ---- 悬停提示（2026-09-30：说明只在这里出现，界面不直出）----
// tooltips_class32 + TTF_IDISHWND|TTF_SUBCLASS：由 tooltip 自己 subclass
// 目标控件收鼠标消息，父窗口不用转发任何消息。清单已声明 comctl32 v6，
// 界面上是圆角气泡样式。
static void tip_init() {
  g_tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
                          WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0,
                          g_hwnd, NULL, NULL, NULL);
  if (!g_tip) return;
  SetWindowPos(g_tip, HWND_TOPMOST, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  SendMessageW(g_tip, WM_SETFONT, (WPARAM)g_font_hint, TRUE);
  // 最大宽度 = 手工断行之外的兜底：超宽自动折行，绝不长到出屏
  SendMessageW(g_tip, TTM_SETMAXTIPWIDTH, 0, ts(480));
  SendMessageW(g_tip, TTM_SETDELAYTIME, TTDT_INITIAL, MAKELPARAM(300, 0));
}

static void tip_add(HWND ctl, const wchar_t* text) {
  if (!g_tip || !ctl || !text || !*text) return;
  g_tips.push_back(text);          // deque：指针不会被后续 push_back 搬走
  TOOLINFOW ti;
  ZeroMemory(&ti, sizeof(ti));
  ti.cbSize = sizeof(ti);
  ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
  ti.hwnd = g_hwnd;
  ti.uId = (UINT_PTR)ctl;
  ti.lpszText = (LPWSTR)g_tips.back().c_str();
  SendMessageW(g_tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
}

// 「?」徽标：SS_OWNERDRAW 小圆 + 问号，自身挂悬停提示（WM_DRAWITEM 里画）。
// 坑：静态控件**不带 SS_NOTIFY 时 WM_NCHITTEST 返回 HTTRANSPARENT**（鼠标
// 消息直接穿透给父窗口）→ tooltip 的 TTF_SUBCLASS 永远收不到 WM_MOUSEMOVE，
// 悬停没反应（2026-09-30 实测：徽标画得出、提示不出）。故必须带 SS_NOTIFY。
static HWND mk_help(int x, int y, const wchar_t* tip, int id) {
  HWND c = CreateWindowW(L"STATIC", L"?",
                         WS_CHILD | WS_VISIBLE | SS_OWNERDRAW | SS_NOTIFY, x + g_cfg_x, y + g_cfg_y,
                         ts(18), ts(18), g_hwnd, (HMENU)(INT_PTR)id, NULL, NULL);
  tip_add(c, tip);
  return c;
}

// ── GDI+ 抗锯齿形状（2026-10-01 用户定案：圆徽标有锯齿 → 要光滑圆）──────
// GDI 的 Ellipse/RoundRect 不做抗锯齿，18px 小圆的台阶肉眼可见；GDI+ 开 AntiAlias 即可。
// 只把**形状**交给 GDI+，文字仍走 GDI DrawTextW（ClearType 比 GDI+ DrawString 清楚）——
// 故 Graphics 对象放在独立作用域里，析构（Flush）之后再画字。
// 圆形/圆角矩形都走 GraphicsPath：FillPath + DrawPath，边线 1px。
static void gdip_round_path(Gdiplus::GraphicsPath* path, const RECT& r, int dia) {
  const Gdiplus::REAL rad = (Gdiplus::REAL)dia / 2.0f;
  const Gdiplus::REAL L = (Gdiplus::REAL)r.left + 0.5f, T = (Gdiplus::REAL)r.top + 0.5f;
  const Gdiplus::REAL R = (Gdiplus::REAL)r.right - 0.5f, B = (Gdiplus::REAL)r.bottom - 0.5f;
  const Gdiplus::REAL d = rad * 2.0f;
  path->AddArc(L, T, d, d, 180.0f, 90.0f);
  path->AddArc(R - d, T, d, d, 270.0f, 90.0f);
  path->AddArc(R - d, B - d, d, d, 0.0f, 90.0f);
  path->AddArc(L, B - d, d, d, 90.0f, 90.0f);
  path->CloseFigure();
}

// WM_DRAWITEM（ODT_STATIC）：画浅蓝圆底 + 深蓝问号。
// 窗口类背景是 COLOR_WINDOW（白），故先用白刷擦底再画圆。
// 圆用 GDI+ 抗锯齿（GDI+ 起不来时退回 GDI Ellipse —— 有锯齿但功能不缺）。
static void draw_help(const DRAWITEMSTRUCT* d) {
  RECT r = d->rcItem;
  FillRect(d->hDC, &r, GetSysColorBrush(COLOR_WINDOW));
  bool drawn = false;
  if (g_gdip) {
    Gdiplus::Graphics g(d->hDC);
    if (g.GetLastStatus() == Gdiplus::Ok) {
      g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
      g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);   // 半像素对齐，圆更圆
      Gdiplus::GraphicsPath path;
      gdip_round_path(&path, r, r.bottom - r.top);          // dia = 整个高度 → 正圆
      Gdiplus::SolidBrush fill(Gdiplus::Color(255, 228, 235, 244));
      Gdiplus::Pen edge(Gdiplus::Color(255, 150, 172, 200), 1.0f);
      g.FillPath(&fill, &path);
      g.DrawPath(&edge, &path);
      drawn = (g.GetLastStatus() == Gdiplus::Ok);
    }
  }
  if (!drawn) {
    HBRUSH fill = CreateSolidBrush(RGB(228, 235, 244));
    HPEN edge = CreatePen(PS_SOLID, 1, RGB(150, 172, 200));
    HGDIOBJ ob = SelectObject(d->hDC, fill);
    HGDIOBJ op = SelectObject(d->hDC, edge);
    Ellipse(d->hDC, r.left, r.top, r.right, r.bottom);
    SelectObject(d->hDC, ob);
    SelectObject(d->hDC, op);
    DeleteObject(fill);
    DeleteObject(edge);
  }
  SetBkMode(d->hDC, TRANSPARENT);
  SetTextColor(d->hDC, RGB(45, 78, 120));
  HGDIOBJ of = SelectObject(d->hDC, g_font_help);
  DrawTextW(d->hDC, L"?", 1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  SelectObject(d->hDC, of);
}

// WM_DRAWITEM（ODT_BUTTON）：圆角实底色 + 居中文字（自绘按钮见 mk_button）。
// 底/字/边三色按 主按钮×次要按钮 × 常态/悬停/按下/禁用 取；按下时文字下沉 1px。
// 圆角四角用窗口底色擦一遍，否则残留上一帧的像素。
static void draw_button(const DRAWITEMSTRUCT* d) {
  RECT r = d->rcItem;
  const bool primary = (d->CtlID == (UINT)IDC_SAVE);
  const bool dis = (d->itemState & ODS_DISABLED) != 0;
  const bool down = (d->itemState & ODS_SELECTED) != 0;
  const bool hot = (g_hot_btn == d->hwndItem);
  COLORREF bg, fg, eg;
  if (dis) {
    bg = RGB(238, 238, 238); fg = RGB(152, 152, 152); eg = RGB(205, 205, 205);
  } else if (primary) {
    bg = down ? kBtnAccentDown : (hot ? kBtnAccentHot : kBtnAccent);
    fg = RGB(255, 255, 255);
    eg = kBtnAccentEdge;
  } else {
    bg = down ? kBtnSoftDown : (hot ? kBtnSoftHot : kBtnSoft);
    fg = kBtnSoftFg;
    eg = kBtnSoftEdge;
  }
  FillRect(d->hDC, &r, GetSysColorBrush(COLOR_WINDOW));
  // 圆角形状同样走 GDI+ 抗锯齿（GDI RoundRect 的四角有台阶）；文字随后用 GDI 画。
  bool drawn = false;
  if (g_gdip) {
    Gdiplus::Graphics g(d->hDC);
    if (g.GetLastStatus() == Gdiplus::Ok) {
      g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
      g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
      Gdiplus::GraphicsPath path;
      gdip_round_path(&path, r, ts(8) * 2);   // RoundRect 的 dia=ts(8) → 半径 ts(4)
      Gdiplus::SolidBrush bgb(Gdiplus::Color(255, GetRValue(bg), GetGValue(bg), GetBValue(bg)));
      Gdiplus::Pen pen(Gdiplus::Color(255, GetRValue(eg), GetGValue(eg), GetBValue(eg)), 1.0f);
      g.FillPath(&bgb, &path);
      g.DrawPath(&pen, &path);
      drawn = (g.GetLastStatus() == Gdiplus::Ok);
    }
  }
  if (!drawn) {
    HBRUSH bgb = CreateSolidBrush(bg);
    HPEN pen = CreatePen(PS_SOLID, 1, eg);
    HGDIOBJ ob = SelectObject(d->hDC, bgb);
    HGDIOBJ op = SelectObject(d->hDC, pen);
    RoundRect(d->hDC, r.left, r.top, r.right, r.bottom, ts(8), ts(8));
    SelectObject(d->hDC, ob);
    SelectObject(d->hDC, op);
    DeleteObject(bgb);
    DeleteObject(pen);
  }
  wchar_t text[128] = L"";
  GetWindowTextW(d->hwndItem, text, 128);
  SetBkMode(d->hDC, TRANSPARENT);
  SetTextColor(d->hDC, fg);
  HGDIOBJ of = SelectObject(d->hDC, g_font);
  RECT tr = r;
  if (down) OffsetRect(&tr, 0, ts(1));
  DrawTextW(d->hDC, text, -1, &tr,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
  SelectObject(d->hDC, of);
  if (d->itemState & ODS_FOCUS) {
    RECT fr = r;
    InflateRect(&fr, -ts(4), -ts(4));
    DrawFocusRect(d->hDC, &fr);
  }
}

// ── 下载模型（2026-10-01 用户定案：功能两版统一，从安装器移到配置 GUI）──────
// 与插件版逐字同源：curl.exe（Win10 1803+ 自带）断点续传 -L -C - -o <目标>.download，
// 轮询分片大小打进度；完成后剥掉 .download 后缀转正；失败保留分片可重试续传。
// 2026-12-02：12L GGUF 以 GitHub release asset 只上传一次分发；发版时把
// asset URL 填到这里（留空 = 下载按钮提示手动放置到用户文件夹）。
static const wchar_t* const kModelUrl =
    L"https://github.com/zhanghaozhecn/rime-llm-ime/releases/download/v2026.12.02-models/chime12l-q4km.gguf";
static HANDLE g_dl_proc = NULL;
static std::wstring g_dl_tmp, g_dl_target;
// 点下载时路径框为空 = 落默认路径——完成后把实际落点回填到框里（2026-11-17
// 用户反馈：下载完成后路径框仍是空的，不知道模型下到了哪；状态行说"下载完成"
// 而模型状态区却因空框显示"文件不存在"，自相矛盾）
static bool g_dl_fill = false;
#define DL_TIMER_ID 1

static unsigned long long file_size_ull(const std::wstring& path) {
  unsigned long long sz = 0;
  return file_size(path, &sz) ? sz : 0;
}

// ② 上次遗留的 curl（关窗没杀干净 / 异常退出）会和新的一次同时写同一个分片。
// 每次起下载前记 <分片>.pid；下次起下载时按它结束旧进程（分片保留，续传接管）。
static bool terminate_pid_if_curl(DWORD pid) {
  if (!pid) return false;
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, pid);
  if (!h) return false;
  wchar_t path[MAX_PATH] = L"";
  DWORD n = MAX_PATH;
  bool is_curl = QueryFullProcessImageNameW(h, 0, path, &n) && wcsstr(path, L"curl.exe");
  DWORD code = 0;
  bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
  bool killed = false;
  if (is_curl && alive) killed = TerminateProcess(h, 1) != 0;
  CloseHandle(h);
  return killed;
}

static bool kill_stale_curl(const std::wstring& tmp) {
  std::wstring pf = tmp + L".pid";
  FILE* f = NULL;
  _wfopen_s(&f, pf.c_str(), L"rb");
  if (!f) return false;
  char buf[64] = "";
  size_t got = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  if (!got) return false;
  DWORD pid = (DWORD)strtoul(buf, NULL, 10);
  DeleteFileW(pf.c_str());
  return terminate_pid_if_curl(pid);
}

static void write_dl_pid(DWORD pid) {
  if (g_dl_tmp.empty()) return;
  FILE* f = NULL;
  _wfopen_s(&f, (g_dl_tmp + L".pid").c_str(), L"wb");
  if (!f) return;
  fprintf(f, "%lu", (unsigned long)pid);
  fclose(f);
}

static void model_download_finish(bool ok, DWORD code) {
  if (ok) {
    // A4（2026-11-21）：转正判据 = 精确字节 kModelExpectedBytes。curl 成功但体量
    // 不符（截断/服务端变更）→ 不转正、保留分片提示续传——此前 >100MB 即转正，
    // 半截模型直接溜进生产
    unsigned long long sz = file_size_ull(g_dl_tmp);
    if (sz != kModelExpectedBytes) {
      set_status(GetDlgItem(g_hwnd, IDC_STATUS),
                 L"[失败] 下载体量不符（%llu MB，应为 145 MB）——分片已保留，再点可续传",
                 mb_of(sz));
      log_error(L"[下载] 体量不符：%s（%llu 字节，应为 %llu）", g_dl_tmp.c_str(), sz,
                kModelExpectedBytes);
    } else if (!MoveFileExW(g_dl_tmp.c_str(), g_dl_target.c_str(),
                            MOVEFILE_REPLACE_EXISTING)) {
      set_status(GetDlgItem(g_hwnd, IDC_STATUS),
                 L"[失败] 分片转正失败（可能被占用），分片保留可重试");
      log_error(L"[下载] 转正失败：%s", g_dl_target.c_str());
    } else {
      if (g_dl_fill) {   // 空框点的下载：把实际落点（默认路径）填回框里再刷状态
        SetDlgItemTextW(g_hwnd, IDC_MODEL, g_dl_target.c_str());
        g_dl_fill = false;
      }
      // B2（2026-11-21）：完成文案补"下一步"（与插件版逐字同文）
      set_status(GetDlgItem(g_hwnd, IDC_STATUS),
                 L"模型下载完成——接着选方案、点『保存并生效』启用重排");
      log_error(L"[下载] 完成：%s（%llu 字节）", g_dl_target.c_str(), sz);
    }
  } else {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"[失败] 模型下载失败（curl 退出码 %lu）——分片已保留，再点可续传；"
               L"或手动下载：%s", code, kModelUrl);
    log_error(L"[下载] curl 退出码 %lu；分片保留：%s", code, g_dl_tmp.c_str());
  }
  refresh_model_status();
}

static void download_finish(bool ok, DWORD code) {
  if (g_dl_proc) { CloseHandle(g_dl_proc); g_dl_proc = NULL; }
  KillTimer(g_hwnd, DL_TIMER_ID);
  if (!g_dl_tmp.empty()) DeleteFileW((g_dl_tmp + L".pid").c_str());
  model_download_finish(ok, code);
}

static void on_download_model() {
  if (g_dl_proc) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"已有下载在进行中…");
    return;
  }
  // 2026-12-02：模型以 release asset 分发，URL 留空 = 发版前/测试构建
  if (!kModelUrl[0]) {
    std::wstring dir = rime_user_dir();
    wchar_t msg[768];
    swprintf_s(msg,
               L"当前版本未配置模型下载地址。\n\n请手动把 chime12l-q4km.gguf 放到：\n%s",
               dir.empty() ? L"%APPDATA%\\Rime\\" : dir.c_str());
    MessageBoxW(g_hwnd, msg, L"模型下载", MB_OK | MB_ICONINFORMATION);
    return;
  }
  wchar_t buf[512];
  GetDlgItemTextW(g_hwnd, IDC_MODEL, buf, 512);
  g_dl_fill = (buf[0] == 0);   // 记下"点下载时框是否为空"（完成后回填，见 g_dl_fill 注）
  std::wstring target = buf;
  if (target.empty()) {   // 留空 = 用户文件夹里的默认名（与 llm_filter 兜底一致）
    std::wstring dir = rime_user_dir();
    if (dir.empty()) {
      set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"[失败] 无法定位用户文件夹（APPDATA 缺失）");
      log_error(L"[下载] APPDATA 缺失，无法定默认落点");
      return;
    }
    target = dir + L"\\chime12l-q4km.gguf";
  }
  for (wchar_t* c = &target[0]; *c; ++c)
    if (*c == L'/') *c = L'\\';
  unsigned long long exist = 0;
  if (file_size(target, &exist)) {
    if (model_state(target) == 2) {
      if (g_dl_fill) {   // 空框点下载 + 默认位已有完整模型 = 同样把路径填回框
        SetDlgItemTextW(g_hwnd, IDC_MODEL, target.c_str());
        refresh_model_status();   // 模型状态区跟着从"不存在"翻到"已就绪"
        g_dl_fill = false;
      }
      set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"模型已存在（%llu MB），无需下载：%s",
                 mb_of(exist), target.c_str());
      return;
    }
    // ① 不完整文件不再被当成"已存在"跳过（A4 2026-11-21：默认名体量不符同样拦，
    //    半截此前 ≥100MB 就跳过）：确认后删除重下
    wchar_t q[768];
    if (is_default_model_name(target))
      swprintf_s(q, L"目标路径已有模型文件但体量不符（%llu MB，完整模型应为 145 MB）：\n%s\n\n"
                    L"删除它并重新下载？", mb_of(exist), target.c_str());
    else
      swprintf_s(q, L"目标路径已有模型文件但只有 %llu MB（疑似未下完或损坏）：\n%s\n\n"
                    L"删除它并重新下载？", mb_of(exist), target.c_str());
    if (MessageBoxW(g_hwnd, q, L"模型文件可疑", MB_YESNO | MB_ICONWARNING) != IDYES) {
      set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"已取消下载（保留现有文件）");
      return;
    }
    if (!DeleteFileW(target.c_str())) {
      set_status(GetDlgItem(g_hwnd, IDC_STATUS),
                 L"[失败] 无法删除可疑文件（可能被占用）：%s", target.c_str());
      log_error(L"[下载] 删除可疑文件失败：%s（err=%lu）", target.c_str(), GetLastError());
      return;
    }
  }
  size_t slash = target.find_last_of(L'\\');
  if (slash != std::wstring::npos) CreateDirectoryW(target.substr(0, slash).c_str(), NULL);
  g_dl_target = target;
  g_dl_tmp = target + L".download";
  // ② 同目标还有上次遗留的 curl（关窗时旧版没杀干净 / 异常退出）→ 结束它再接管，
  //    否则同一分片会有两个写入者（断点续传也救不了）
  if (kill_stale_curl(g_dl_tmp))
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"已结束上次遗留的下载进程，由本次续传接管…");
  std::wstring cmd = L"curl.exe -L -C - -s -S -o \"" + g_dl_tmp + L"\" \"" + kModelUrl + L"\"";
  std::vector<wchar_t> cl(cmd.begin(), cmd.end());
  cl.push_back(0);
  STARTUPINFOW si = {sizeof(si)};
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION pi;
  if (!CreateProcessW(NULL, cl.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL,
                      &si, &pi)) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"[失败] 无法启动 curl.exe（Win10 1803+ 自带）——可手动下载：%s", kModelUrl);
    log_error(L"[下载] CreateProcess(curl.exe) 失败：%lu", GetLastError());
    return;
  }
  CloseHandle(pi.hThread);
  g_dl_proc = pi.hProcess;
  write_dl_pid(pi.dwProcessId);
  SetTimer(g_hwnd, DL_TIMER_ID, 700, NULL);
  set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"开始下载模型 → %s（断点续传）",
             target.c_str());
}

// 进度轮询（下载期间每秒级刷新状态行；结束时收尾）
static void on_download_tick() {
  if (!g_dl_proc) { KillTimer(g_hwnd, DL_TIMER_ID); return; }
  DWORD code = 0;
  if (WaitForSingleObject(g_dl_proc, 0) == WAIT_OBJECT_0) {
    GetExitCodeProcess(g_dl_proc, &code);
    download_finish(code == 0, code);
    return;
  }
  unsigned long long expected = kModelExpectedBytes;
  unsigned long long got = file_size_ull(g_dl_tmp);
  int pct = expected ? (int)((got * 100) / expected) : 0;
  if (pct > 99) pct = 99;
  set_status(GetDlgItem(g_hwnd, IDC_STATUS),
             L"下载中… %llu MB / 145 MB（%d%%）——目标 %s", mb_of(got), pct,
             g_dl_target.c_str());
}

// ── 线程数实测（2026-10-01 起点 4 / 终点 8；2026-12-12 用户令改为
// 全拼整句冷跑：字词 CE 候选段已与生产不匹配、字词也足够快；
// 2026-12-14 束宽随生产默认 4 同步）
// 起 beam_bench.exe（与本程序同目录）子进程，读它逐行 flush 的结果文件做进度，
// 结束时弹框给表 + 推荐值，选"是"回填 CPU 线程数输入框（不落盘——仍要点
// 『保存并生效』）。推荐规则本体在 beam_bench.exe 的 `[RESULT]` 行内，
// GUI 只做「起进程 → 读结果 → 回填」，规则不会两处漂移。
// 关窗时结束子进程；异常退出留下的进程由 pid 文件接管（同 curl 的 ④ 规则）。
static const int kBenchMinCores = 5;   // 逻辑核 < 5 → 不实测，直接取最大线程数
static const int kBenchTrials = 21;    // 每档计时次数（21 × 7 档 ≈ 1 分钟）
static HANDLE g_bench_proc = NULL;
static std::wstring g_bench_out, g_bench_pid;
#define BENCH_TIMER_ID 2

// 逻辑核数。自动化测试钩子 RIME_LLM_FAKE_CORES：本机没法真的变成 4 核，
// 「不足 5 线程不实测」这条分支只能靠它验证（bench_threads.exe 读同一个变量）
static int logical_cores() {
  wchar_t buf[16] = L"";
  DWORD n = GetEnvironmentVariableW(L"RIME_LLM_FAKE_CORES", buf, 16);
  if (n > 0 && n < 16) {
    int v = _wtoi(buf);
    if (v > 0) return v;
  }
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  return (int)si.dwNumberOfProcessors;
}

static std::wstring bench_exe_path() {
  wchar_t exe[MAX_PATH] = L"";
  GetModuleFileNameW(NULL, exe, MAX_PATH);
  std::wstring p = exe;
  size_t slash = p.find_last_of(L"\\/");
  if (slash == std::wstring::npos) return std::wstring();
  std::wstring dir = p.substr(0, slash + 1);
  // 2026-12-12：优先 beam_bench.exe（生产整句口径）；旧安装缺它时回退
  // bench_threads.exe（CE 口径）保证按钮仍可用。
  if (GetFileAttributesW((dir + L"beam_bench.exe").c_str()) !=
      INVALID_FILE_ATTRIBUTES)
    return dir + L"beam_bench.exe";
  return dir + L"bench_threads.exe";
}

// 结果文件全读。**必须带 FILE_SHARE_READ|WRITE**：写入端是 bench_threads 用
// _SH_DENYNO 打开的（普通 _wfopen 会拒绝读方 → 轮询必然 "被另一进程占用"）
static std::string read_shared(const std::wstring& path) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) return std::string();
  std::string data;
  LARGE_INTEGER sz;
  if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < (1 << 20)) {
    data.resize((size_t)sz.QuadPart);
    DWORD got = 0;
    if (ReadFile(h, &data[0], (DWORD)data.size(), &got, NULL)) data.resize(got);
    else data.clear();
  }
  CloseHandle(h);
  return data;
}

// 从 `[RESULT]` 行取键值（机器可读：rec= best= best_ms= phys_cores= reason=）
static bool result_field(const std::string& text, const char* key, std::string* out) {
  std::string k = std::string(key) + "=";
  size_t p = text.rfind("[RESULT]");
  if (p == std::string::npos) return false;
  p = text.find(k, p);
  if (p == std::string::npos) return false;
  p += k.size();
  size_t e = text.find_first_of(" \r\n", p);
  *out = text.substr(p, e == std::string::npos ? std::string::npos : e - p);
  return true;
}

// 表格行（进度与结果展示）：文件里所有 `thr=` 行（含 [超物理核] 后缀 → 按 UTF-8 转宽）
static std::wstring bench_table(const std::string& text) {
  std::string table;
  size_t p = 0;
  while (true) {
    size_t ls = text.find("thr=", p);
    if (ls == std::string::npos) break;
    size_t le = text.find_first_of("\r\n", ls);
    table += "  " + text.substr(ls, le == std::string::npos ? std::string::npos : le - ls) + "\r\n";
    p = (le == std::string::npos) ? text.size() : le + 1;
  }
  return utf8_to_wide(table);
}

static bool terminate_pid_if_bench(DWORD pid) {
  if (!pid) return false;
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, pid);
  if (!h) return false;
  wchar_t path[MAX_PATH] = L"";
  DWORD n = MAX_PATH;
  bool is_mine = QueryFullProcessImageNameW(h, 0, path, &n) &&
                 (wcsstr(path, L"beam_bench.exe") ||
                  wcsstr(path, L"bench_threads.exe"));
  DWORD code = 0;
  bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
  bool killed = false;
  if (is_mine && alive) killed = TerminateProcess(h, 1) != 0;
  CloseHandle(h);
  return killed;
}

static bool kill_stale_bench() {
  if (g_bench_pid.empty()) return false;
  FILE* f = NULL;
  _wfopen_s(&f, g_bench_pid.c_str(), L"rb");
  if (!f) return false;
  char buf[64] = "";
  size_t got = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  DeleteFileW(g_bench_pid.c_str());
  if (!got) return false;
  return terminate_pid_if_bench((DWORD)strtoul(buf, NULL, 10));
}

static void write_bench_pid(DWORD pid) {
  if (g_bench_pid.empty()) return;
  FILE* f = NULL;
  _wfopen_s(&f, g_bench_pid.c_str(), L"wb");
  if (!f) return;
  fprintf(f, "%lu", (unsigned long)pid);
  fclose(f);
}

static void bench_finish(DWORD code) {
  if (g_bench_proc) { CloseHandle(g_bench_proc); g_bench_proc = NULL; }
  KillTimer(g_hwnd, BENCH_TIMER_ID);
  if (!g_bench_pid.empty()) DeleteFileW(g_bench_pid.c_str());
  EnableWindow(GetDlgItem(g_hwnd, IDC_BENCH), TRUE);
  std::string text = read_shared(g_bench_out);
  std::string rec, reason;
  if (code != 0 || !result_field(text, "rec", &rec) || !result_field(text, "reason", &reason)) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"[失败] 线程数实测失败（退出码 %lu）——换一个模型，或见 README 的线程数实测一节", code);
    log_error(L"[实测] 失败：退出码 %lu；结果文件 %s", code, g_bench_out.c_str());
    return;
  }
  int nrec = atoi(rec.c_str());
  if (reason == "low_cores") {
    SetDlgItemInt(g_hwnd, IDC_CORES, nrec, FALSE);
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"本机不足 %d 线程，已直接填入最大线程数 %d（点『保存并生效』应用）",
               kBenchMinCores, nrec);
    return;
  }
  std::string best, bestms, recms, phys, cands, mode, beam, code_len;
  result_field(text, "best", &best);
  result_field(text, "best_ms", &bestms);
  result_field(text, "rec_ms", &recms);
  result_field(text, "phys_cores", &phys);
  result_field(text, "cands", &cands);
  result_field(text, "mode", &mode);
  result_field(text, "beam", &beam);
  result_field(text, "code_len", &code_len);
  std::wstring msg;
  if (mode.rfind("beam", 0) == 0) {
    std::wstring beamw = utf8_to_wide(beam);
    msg = L"本机实测（beam" + beamw + L" 全拼整句冷跑：" + utf8_to_wide(code_len) +
          L" 码 × " + beamw +
          L" 路 beam，毫秒/句，越小越快）：\r\n\r\n" + bench_table(text) +
          L"\r\n推荐 CPU 线程数 = " + utf8_to_wide(rec) + L"（beam" + beamw +
          L" " + utf8_to_wide(recms) + L" ms；最优 " + utf8_to_wide(bestms) +
          L" ms @ " + utf8_to_wide(best) + L" 线程，物理核 " +
          utf8_to_wide(phys) + L"）。\r\n\r\n" +
          L"采用该值吗？（采用后点『保存并生效』应用）";
  } else {
    msg = L"本机实测（t_cand = " + utf8_to_wide(cands) +
          L" 个 3-token 候选 × CE2+CE3 两步的候选段毫秒数，越小越快）："
          L"\r\n\r\n" + bench_table(text) +
          L"\r\n推荐 CPU 线程数 = " + utf8_to_wide(rec) + L"（t_cand " +
          utf8_to_wide(recms) + L" ms；最优 " + utf8_to_wide(bestms) +
          L" ms @ " + utf8_to_wide(best) + L" 线程，物理核 " +
          utf8_to_wide(phys) + L"）。\r\n\r\n" +
          L"采用该值吗？（采用后点『保存并生效』应用）";
  }
  if (MessageBoxW(g_hwnd, msg.c_str(), L"线程数实测 — 推荐值",
                  MB_YESNO | MB_ICONQUESTION) == IDYES) {
    SetDlgItemInt(g_hwnd, IDC_CORES, nrec, FALSE);
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"已填入 CPU 线程数 = %d（点『保存并生效』应用）", nrec);
  } else {
    wchar_t cur[32] = L"";
    GetDlgItemTextW(g_hwnd, IDC_CORES, cur, 32);
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"已取消（保留原值 %s）", cur);
  }
}

static void on_bench_threads() {
  if (g_bench_proc) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"已有实测在进行中…");
    return;
  }
  int cores = logical_cores();
  if (cores < kBenchMinCores) {
    // 不实测，直接取最大线程数（与插件版、bench_threads 内同规则；不需要模型）
    SetDlgItemInt(g_hwnd, IDC_CORES, cores, FALSE);
    wchar_t q[256];
    swprintf_s(q, L"本机逻辑核 %d（不足 %d），不做实测。\n"
                  L"已直接填入最大线程数 %d——点『保存并生效』应用。",
               cores, kBenchMinCores, cores);
    MessageBoxW(g_hwnd, q, L"线程数实测", MB_OK | MB_ICONINFORMATION);
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"本机仅 %d 线程，已直接填入最大线程数 %d（点『保存并生效』应用）", cores, cores);
    return;
  }
  std::wstring exe = bench_exe_path();
  if (exe.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"[失败] 未找到 beam_bench.exe（应与本程序同目录）");
    log_error(L"[实测] 缺少 beam_bench.exe：%s", exe.c_str());
    return;
  }
  // 实测要加载模型：按『保存』同一口径先校验（绝对路径 / 存在 / 不像半截）
  wchar_t box[512] = L"";
  GetDlgItemTextW(g_hwnd, IDC_MODEL, box, 512);
  std::wstring model = box[0] ? std::wstring(box) : default_model_path();
  if (!is_abs_path(model)) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"[失败] 实测需要绝对路径的模型：%s", model.c_str());
    return;
  }
  unsigned long long msz = 0;
  if (!file_size(model, &msz)) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"[失败] 模型文件不存在（实测必须加载模型）：%s",
               model.c_str());
    return;
  }
  if (msz < kModelMinBytes) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"[失败] 模型文件可疑（仅 %llu MB）——先点“下载模型”或换一个", msz >> 20);
    return;
  }
  wchar_t tmp[MAX_PATH] = L"";
  DWORD tn = GetTempPathW(MAX_PATH, tmp);
  std::wstring tmpdir = (tn > 0 && tn < MAX_PATH) ? std::wstring(tmp) : std::wstring(L".\\");
  g_bench_out = tmpdir + L"rime_llm_bench_result.txt";
  g_bench_pid = tmpdir + L"rime_llm_bench.pid";
  if (kill_stale_bench())
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"已结束上次遗留的实测进程，由本次接管…");
  DeleteFileW(g_bench_out.c_str());
  // 2026-12-12 用户令：生产整句路径冷跑口径（不再传 --cands 字词数；
  // 束宽默认由 beam_bench 的 kBeamDefault 决定，2026-12-14 起 = 4）。
  std::wstring cmd = L"\"" + exe + L"\" --out \"" + g_bench_out + L"\" --trials " +
                     std::to_wstring(kBenchTrials) + L" --no-wait \"" + model + L"\"";
  std::vector<wchar_t> cl(cmd.begin(), cmd.end());
  cl.push_back(0);
  STARTUPINFOW si = {sizeof(si)};
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION pi;
  if (!CreateProcessW(NULL, cl.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL,
                      &si, &pi)) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"[失败] 无法启动 beam_bench.exe（err=%lu）",
               GetLastError());
    log_error(L"[实测] CreateProcess 失败：%lu（%s）", GetLastError(), exe.c_str());
    return;
  }
  CloseHandle(pi.hThread);
  g_bench_proc = pi.hProcess;
  write_bench_pid(pi.dwProcessId);
  SetTimer(g_hwnd, BENCH_TIMER_ID, 700, NULL);
  EnableWindow(GetDlgItem(g_hwnd, IDC_BENCH), FALSE);
  set_status(GetDlgItem(g_hwnd, IDC_STATUS),
             L"实测中…（4~%d 线程 × %d 次，beam4 全拼整句冷跑，约 1 分钟，期间请勿打字）",
             cores < 8 ? cores : 8, kBenchTrials);
}

static void on_bench_tick() {
  if (!g_bench_proc) { KillTimer(g_hwnd, BENCH_TIMER_ID); return; }
  DWORD code = 0;
  if (WaitForSingleObject(g_bench_proc, 0) == WAIT_OBJECT_0) {
    GetExitCodeProcess(g_bench_proc, &code);
    bench_finish(code);
    return;
  }
  std::string text = read_shared(g_bench_out);
  size_t p = text.rfind("thr=");
  if (p != std::string::npos) {
    size_t e = text.find_first_of("\r\n", p);
    std::string line = text.substr(p, e == std::string::npos ? std::string::npos : e - p);
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"实测中… %s", utf8_to_wide(line).c_str());
  } else {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"实测中…（4~8 线程 × %d 次，beam4 全拼整句冷跑，约 1 分钟，期间请勿打字）",
               kBenchTrials);
  }
}

static void on_browse() {
  wchar_t buf[512];
  GetDlgItemTextW(g_hwnd, IDC_MODEL, buf, 512);
  // 打开对话框对正斜杠初始路径报 FNERR_INVALIDFILENAME(0x3002) 静默失败——
  // 统一为反斜杠（显示/保存/yaml 随之一致，Windows API 两者都接受）
  for (wchar_t* c = buf; *c; ++c)
    if (*c == L'/') *c = L'\\';
  SetDlgItemTextW(g_hwnd, IDC_MODEL, buf);
  OPENFILENAMEW ofn = {sizeof(ofn)};
  ofn.hwndOwner = g_hwnd;
  ofn.lpstrFilter = L"GGUF 模型 (*.gguf)\0*.gguf\0所有文件 (*.*)\0*.*\0";
  ofn.lpstrFile = buf;
  ofn.nMaxFile = 512;
  // 选已有模型文件用打开对话框（原 Save 对话框选现有文件会弹覆盖确认）
  ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
  if (GetOpenFileNameW(&ofn)) {
    SetDlgItemTextW(g_hwnd, IDC_MODEL, buf);
    refresh_model_status();
    return;
  }
  // 打开失败：状态行给出 CommDlg 错误码，便于用户机排查
  wchar_t msg[64];
  swprintf_s(msg, L"打开对话框失败（CommDlg 错误码 %lu）",
             CommDlgExtendedError());
  set_status(GetDlgItem(g_hwnd, IDC_STATUS), msg);
  log_error(L"%s", msg);
}

// A5（2026-11-21）：下载进行中关窗 → 先确认（此前 WM_DESTROY 直接杀 curl，
// 用户可能以为下载在后台继续）。分片保留可续传，确认弹框里说明。
// IDC_CLOSE / IDCANCEL（ESC）/ WM_CLOSE（X 按钮）三条关闭路径共用。
static void close_with_confirm(HWND h) {
  if (g_dl_proc) {
    wchar_t q[512];
    swprintf_s(q, L"模型下载进行中（已下 %llu MB，分片保留可续传）。\n关闭将中止下载，确定关闭？",
               mb_of(file_size_ull(g_dl_tmp)));
    if (MessageBoxW(h, q, L"下载进行中", MB_YESNO | MB_ICONWARNING) != IDYES) return;
  }
  DestroyWindow(h);
}


// ===================【右列调试：原 WeaselLLMDebug.cpp 全量并入】===================
// ---- 调试列控件 ID（原 WeaselLLMDebug；IDC_STATUS→IDC_DSTATUS、
//      TIMER_DRAIN→DBG_TIMER_ID=5 避让设置页同名/同值定时器）----
#define IDC_DSTATUS 2001
#define IDC_INFO   2002
#define IDC_CTX    2003
#define IDC_PAUSE  2004
#define IDC_TOP    2005
#define IDC_CLEAR  2006
#define IDC_GRID   2007
#define IDC_STREAM 2008  // 合并流：推理项 + 日志（2026-11-17 定案——原 IDC_HIST/
                         // IDC_EVT 两块合一；◆ 行可点开详情、灰字日志行不可点开）
#define IDC_FOOT   2010
#define IDC_SENT   2013  // 整句模式区（2026-12-04 v9：原句子 CE 两列退役，B 行驱动三列）
#define IDC_SENTLBL 2014 // 整句模式区标题
#define DBG_TIMER_ID 5
static const wchar_t *kPipeName = L"\\\\.\\pipe\\rime_llm_live";

// ---- 小工具 ----
static std::wstring u8w(const std::string &s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), NULL, 0);
  std::wstring r(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &r[0], n);
  return r;
}

// 按 '|' 切分（保留空字段——ce 空串=无分是协议约定）
static void split8(const std::string &s, std::vector<std::string> &out) {
  out.clear();
  size_t b = 0;
  for (;;) {
    size_t p = s.find('|', b);
    if (p == std::string::npos) {
      out.push_back(s.substr(b));
      return;
    }
    out.push_back(s.substr(b, p - b));
    b = p + 1;
  }
}

// ---- 数据模型 ----
struct Row {
  // eng/s1/cerank/fin 协议保留但窗口不再单列展示（行序=最终序，见 # 列）
  std::wstring eng, word, s1, ce, eff, uni, fused, full, cerank, fin, win;
  std::wstring ce1, ce2, ce3;  // CE 三分量（未乘权重）
  std::wstring ce4, tailw;     // v9: 第四分量原始 CE / 尾长项（NAN→空）
  std::wstring type;           // v9: 候选类型（llm_oov = OOV 注入词）
  std::wstring fb, u1;         // 衰减词频分 β·log1p(eff) / 累计词频分 log p1
  std::wstring pf;             // v5: 旧修正分 λ（负分幅度, 0=未命中）
  std::wstring sdelta;         // v6: 有符号 CE 偏置（+200/+100/-5/0）
  std::wstring seg;            // v7: token 边界段显（cm/ak；空=显示原词）
  // v10（2026-12-09，整句直通）：层内 beam 命中 / 名次 / 单字非整读层
  std::wstring whit, wrank, wtier;
  // v11（2026-12-14）：直通排序键（span/comp/cov）+ 字词模式 A5 惩罚项
  std::wstring span, comp, cov, qterm;
  bool win0 = false;  // 尾窗透传（灰字）
};
// 句子 CE 行（协议 v8 T 行，2026-11-30）：组句段显 / CE（总 CE = 逐 token 求和）
// ——12.03 句子 CE 退役后 T 行不再发送；区域改由 B 行（BeamRow）驱动
struct SentRow {
  std::wstring seg, sum, csv;
  bool sel = false;   // 当前显示置顶的组句
};
// 整句模式区行（协议 v9 B 行，2026-12-04）：槽位 / 文本 / 置信
struct BeamRow {
  std::wstring slot, text, conf;
};
struct Inv {
  std::wstring t, input, cache, src, ctx, tick, ms, ready, prep, ctxused;
  std::vector<Row> rows;
  std::vector<SentRow> sent;
  std::vector<BeamRow> beam;  // v9: 整句模式区（B 行）
  // v10（2026-12-09）：beam 用户词频状态 + 首选路径命中词（U 行）
  std::wstring uf_on, uf_tick, uf_hits, uf_bonus, rank_n;
  std::vector<BeamRow> uf;
  int seq = 0;   // 推理序号：合并流行经它关联回本调用（2026-11-17）
};
static std::deque<Inv> g_invs;          // 最近 50 次调用（新的在尾）
// 合并流（2026-11-17 用户定案：原「历史」〔推理项列表，可点开详情〕与「事件」
// 〔纯日志〕两块合一）：按到达顺序排（新的在尾、跟随滚动到底），推理行 ◆
// 黑字可点开、日志行灰字不可点开——行为同前只是合到一起
struct StreamEnt {
  bool inv;            // true = 推理项行（可点开详情）
  int seq;             // inv 行 = 所属调用序号；日志行 = 0
  std::wstring text;
};
static std::deque<StreamEnt> g_stream;  // 最近 200 行
static int g_inv_seq = 0;
static int g_view = -1;                 // 当前展示下标（相对 g_invs 头）
static bool g_paused = false;

// ---- 管道读取线程 ----
static std::atomic<bool> g_stop{false};
static std::mutex g_qmu;
static std::deque<std::string> g_lines;  // 未处理行（UTF-8）
static std::atomic<bool> g_connected{false};

static void q_push(const std::string &l) {
  std::lock_guard<std::mutex> lk(g_qmu);
  g_lines.push_back(l);
}

static void reader_thread() {
  while (!g_stop.load()) {
    HANDLE p = CreateFileW(kPipeName, GENERIC_READ, 0, NULL, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, NULL);
    if (p == INVALID_HANDLE_VALUE) {
      Sleep(1000);  // 管道不存在（debug_fusion 未开/服务未跑）——慢重试
      continue;
    }
    g_connected.store(true);
    q_push("::CONNECTED");
    char buf[4096];
    std::string pend;
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    bool fin = false;
    while (!fin && !g_stop.load()) {
      OVERLAPPED ov = {};
      ov.hEvent = ev;
      ResetEvent(ev);
      DWORD got = 0;
      BOOL okb = ReadFile(p, buf, sizeof(buf), NULL, &ov);
      if (okb || GetLastError() == ERROR_IO_PENDING) {
        DWORD wr = WaitForSingleObject(ev, 1000);
        if (wr == WAIT_OBJECT_0) {
          if (!GetOverlappedResult(p, &ov, &got, FALSE) || got == 0)
            fin = true;  // 对端关闭
        } else {
          // 1s 超时：必须先取消本次在途读再回圈——任一时刻至多一个在途
          // 读。旧写法超时后不取消、下轮又挂一个新读：两个在途读共用一
          // 个事件，下一批数据完成的是**旧读**（字节被丢弃），而
          // GetOverlappedResult 查的是**新 OVERLAPPED** → INCOMPLETE 被
          // 误判为断连 → 整批 L/C 丢失后重连。打字节奏（词间停顿 >1s）
          // 每词必踩：上文/候选表/历史全冻结，只剩重连后到达的 E/R 事件
          // 行（2026-11-11 真机 + 本地 3s 间隔 4 轮假服务端复现）。
          CancelIo(p);
          if (GetOverlappedResult(p, &ov, &got, TRUE) && got > 0) {
            // 竞态窗口内数据已到（取消前读已完成）——照常处理这批字节
            pend.append(buf, buf + got);
            for (;;) {
              size_t nl = pend.find('\n');
              if (nl == std::string::npos) break;
              std::string line = pend.substr(0, nl);
              pend.erase(0, nl + 1);
              if (!line.empty() && line.back() == '\r') line.pop_back();
              if (!line.empty()) q_push(line);
            }
          }
          continue;
        }
      } else {
        fin = true;
      }
      if (!fin && got > 0) {
        pend.append(buf, buf + got);
        for (;;) {
          size_t nl = pend.find('\n');
          if (nl == std::string::npos) break;
          std::string line = pend.substr(0, nl);
          pend.erase(0, nl + 1);
          if (!line.empty() && line.back() == '\r') line.pop_back();
          if (!line.empty()) q_push(line);
        }
      }
    }
    // 收尾：取消在途读 + 关句柄
    CancelIo(p);
    if (ev) CloseHandle(ev);
    CloseHandle(p);
    g_connected.store(false);
    q_push("::DISCONNECTED");
    if (!g_stop.load()) Sleep(1000);  // 断开后 1s 重连
  }
}

// ---- UI 状态 ----
static HFONT d_font = NULL, d_font_bold = NULL, d_font_hint = NULL,
              d_font_mono = NULL;
static HWND h_status, h_info, h_ctx, h_grid, h_stream, h_sent, h_foot;
static bool g_suppress_sel = false;  // 程序化拨高亮时抑制 LBN_SELCHANGE 逻辑
static bool g_ctx_is_rich = false;  // 上文行 = RichEdit（false = 退回 STATIC，不灰显）

static void dbg_status(const wchar_t *text, bool ok) {
  SetWindowTextW(h_status, text);
  // 颜色用 STATIC 所画文字色不可直接设——用前缀符号表达状态即可（●/○）
  (void)ok;
}

// ---- 分数格 = "得分=计算过程"（2026-11-11 用户定案；底部公式行随之删除）----
// 数值字段解析：生产端 live_num/live_fmt3 对 无分/NaN 发空串 → 空即缺失
static bool num_of(const std::wstring &s, double &v) {
  if (s.empty()) return false;
  wchar_t *e = NULL;
  v = wcstod(s.c_str(), &e);
  if (e == s.c_str()) return false;
  return v == v;  // NaN → 缺失
}
static std::wstring f1(double v) {
  wchar_t b[32];
  swprintf(b, 32, L"%.1f", v);
  return b;
}
// 左补空格到指定宽（右对齐）：各数值小数位数一致时小数点即逐位对齐
static std::wstring padl(const std::wstring &s, int w) {
  if ((int)s.size() >= w) return s;
  return std::wstring((size_t)(w - (int)s.size()), L' ') + s;
}

// CE 偏置值（专属「CE偏置」列显示，2026-11-28 用户定案）：sdelta 为准，
// 旧发送端无该字段时回退 v5 的 pf（-λ）。0 或未命中 = '—' 不显示。
static bool corr_of(const Row &r, double &sd) {
  if (num_of(r.sdelta, sd)) return true;
  double pf;
  if (num_of(r.pf, pf) && pf > 0.0) {
    sd = -pf;
    return true;
  }
  return false;
}

// 动态对齐（2026-11-11 用户定案）：本次调用内每个数值组向最宽者看齐。
// 每列分两组——分数（等号左）与计算过程里的量，分别量宽。
struct ColW {
  int ce_l, ce_c;  // CE 列：分数（纯 CE，2026-11-28 拆列）/ 三分量
  int fb_l, fb_e;  // 衰减词频分列：分数 / eff（均 1 位小数）
  int u1_l, uni;   // 累计词频列：分数 / 累计次数（整数）
  int fu_l;        // 总分列：纯分值
  int sd_l;        // CE偏置列：纯分值（0/未命中 = '—' 不计量）
};
static void measure_widths(const Inv &inv, ColW &w) {
  w = {0, 0, 0, 0, 0, 0, 0, 0};
  auto mx = [](int a, int b) { return a > b ? a : b; };
  double v;
  for (auto &r : inv.rows) {
    double sd;
    if (num_of(r.ce, v)) w.ce_l = mx(w.ce_l, (int)f1(v).size());
    if (corr_of(r, sd) && sd != 0.0)
      w.sd_l = mx(w.sd_l, (int)f1(sd).size());
    if (num_of(r.ce1, v)) w.ce_c = mx(w.ce_c, (int)f1(v).size());
    if (num_of(r.ce2, v)) w.ce_c = mx(w.ce_c, (int)f1(v).size());
    if (num_of(r.ce3, v)) w.ce_c = mx(w.ce_c, (int)f1(v).size());
    if (num_of(r.ce4, v)) w.ce_c = mx(w.ce_c, (int)f1(v).size());
    if (num_of(r.fb, v)) w.fb_l = mx(w.fb_l, (int)f1(v).size());
    if (num_of(r.eff, v)) w.fb_e = mx(w.fb_e, (int)f1(v).size());
    if (num_of(r.u1, v)) w.u1_l = mx(w.u1_l, (int)f1(v).size());
    if (num_of(r.uni, v)) {
      wchar_t b[16];
      swprintf(b, 16, L"%d", (int)v);
      w.uni = mx(w.uni, (int)wcslen(b));
    }
    if (num_of(r.fused, v)) w.fu_l = mx(w.fu_l, (int)f1(v).size());
  }
}

// CE偏置格（2026-11-28 用户定案：偏置从 CE 格拆出独立列「CE偏置」）：
// 值 = sdelta 有符号分数（0/未命中 = "—" 不显示——偏置只对已算 CE 的
// 候选生效；旧发送端无 sdelta 字段时经 corr_of 回退 -pf）。
static std::wstring bias_proc(const Row &r, int wl) {
  double sd;
  if (!corr_of(r, sd) || sd == 0.0) return L"—";
  return padl(f1(sd), wl);
}

// CE 格：加权 CE 与分量（2026-11-28 用户定案：偏置拆出独立列
// 「CE偏置」后，本格恢复纯 CE——不再折修正值、不再追公式尾项）：
//   -34.7 = -(14.0 + 1.1·10.1 + 0.6·7.6)
// 验算式 = 总分 = CE格 + 衰减词频分 + 累计词频分 + CE偏置。
// 无 CE 分（尾窗/无法表示）→ 格保持 "—"。
// 公式排版（2026-11-21 用户定案）：'=' 与 '+' 两边各留一个空格。
// 生产语义 = ce = -(Σ kCeW·分量)（分量是原始交叉熵、正值；分值取负号
// 进融合），故等号右为带负号的括号和。ce2/ce3/ce4 带 kCeW 权重前缀
// （系数 = librime 标定内置常数 1.10/0.60/0.45；2026-12-07 用户令字词/
// 整句统一 CE1-3 → ce4 恒空、整项自动省略；ce1 权重恒 1 → 前缀不显示）；
// 尾长项 0.20·max(0,n-ce_steps)（v9 tailw，非 0 时追显）；分量缺（无分/
// 未参与）的项整项省略。
static std::wstring ce_proc(const Row &r, int wl, int wc) {
  double ce;
  if (!num_of(r.ce, ce)) return L"—";
  std::wstring lead = padl(f1(ce), wl);
  std::wstring t = lead + L" = -(";
  bool any = false;
  const struct {
    const wchar_t *w;  // nullptr = 权重恒 1，不显前缀
    const std::wstring *raw;
  } t3[4] = {{nullptr, &r.ce1},
             {L"1.1", &r.ce2},
             {L"0.6", &r.ce3},
             {L"0.45", &r.ce4}};
  for (auto &x : t3) {
    double v;
    if (!num_of(*x.raw, v)) continue;
    if (any) t += L" + ";
    if (x.w) {
      wchar_t b[48];
      swprintf(b, 48, L"%s·", x.w);
      t += b;
    }
    t += padl(f1(v), wc);
    any = true;
  }
  if (any) t += L")";
  double tw;
  if (num_of(r.tailw, tw) && tw != 0.0) {
    wchar_t b[48];
    swprintf(b, 48, L" + 尾%s", f1(tw).c_str());
    t += b;
    any = true;
  }
  if (!any) return lead;  // 旧协议无分量 → 只显分数
  return t;
}

// 衰减词频分格：β·log1p(eff)，β=14 内置常数
// （2026-11-14 随默认模型 0.5B 重标定，旧 β=12 为 0.8B v3 值）
static std::wstring fb_proc(const Row &r, int wl, int we) {
  double fb, eff;
  if (!num_of(r.fb, fb)) return L"—";
  std::wstring lead = padl(f1(fb), wl);
  if (!num_of(r.eff, eff)) return lead;
  return lead + L" = 14·log1p(" + padl(f1(eff), we) + L")";
}

// 累计词频格：log1p(uni)（2026-11-11 公式简化，分母为窗内常数已去除；
// 2026-11-18 显示统一 log1p(n)）
static std::wstring u1_proc(const Row &r, int wl, int wu) {
  double u1, uni;
  if (!num_of(r.u1, u1)) return L"—";
  std::wstring lead = padl(f1(u1), wl);
  if (!num_of(r.uni, uni)) return lead;
  wchar_t ub[16], b[48];
  swprintf(ub, 16, L"%d", (int)uni);
  swprintf(b, 48, L" = log1p(%s)", padl(ub, wu).c_str());
  return lead + b;
}

// 总分格：融合分纯分值（= 词频两项 + CE + CE偏置 + A5 惩罚 qterm；
// 各过程在自带格内；qterm 非 0 时尾注，尾窗透传行无融合分 → —）
static std::wstring fused_proc(const Row &r, int wl) {
  double fu;
  if (!num_of(r.fused, fu)) return L"—";
  std::wstring s = padl(f1(fu), wl);
  double q;
  if (num_of(r.qterm, q) && q != 0.0)
    s += L" (A5 " + f1(q) + L")";
  return s;
}

// 词列文本：token 边界段显（v7 seg，如 cm/ak；单 token 词服务端原样发）
// 优先，空（旧发送端/尾窗）回退原词；v9 OOV 注入词加 ◇ 前缀
static std::wstring word_txt(const Row &r) {
  std::wstring base = r.seg.empty() ? r.word : r.seg;
  if (r.type == L"llm_oov") return L"◇" + base;
  return base;
}

// 词列（协议 v10/v11）：在段显/原词前加证据标签——
//   P1    = beam 候选 1（首选句置顶槽，避免与引擎首选混淆）
//   L<s>[c] = 直通排序层：span=s 码长、c=联想/补全（v11 排序键）
//   B<n>  = beam rank_words 名次（1 基）——**仅诊断，v2026.12.14 起已不参与排序**
//   T1    = 单字前缀简拼/纠错层（排序里排在整读之后）
//   ◇     = OOV 注入词（v9，紧跟词面）
// 标签只加在格内文本、不单独占列（Studio 右列网格宽度已满）。
static std::wstring word_cell(const Inv &inv, const Row &r) {
  std::wstring pre;
  bool p1 = false;
  for (const auto &b : inv.beam)
    if (b.slot == L"候选1" && b.text == r.word) {
      p1 = true;
      break;
    }
  if (p1) pre += L"P1 ";
  if (!r.span.empty()) {
    pre += L"L" + r.span;
    if (r.comp == L"1") pre += L"c";
    pre += L" ";
  }
  if (r.whit == L"1" && !r.wrank.empty() && r.wrank != L"0")
    pre += L"B" + r.wrank + L" ";
  if (r.wtier == L"1") pre += L"T1 ";
  std::wstring base = r.seg.empty() ? r.word : r.seg;
  if (r.type == L"llm_oov") base = L"◇" + base;
  return pre + base;
}

static void fill_grid(const Inv &inv) {
  ListView_DeleteAllItems(h_grid);
  ColW w;
  measure_widths(inv, w);
  int i = 0;
  for (auto &r : inv.rows) {
    LVITEMW it = {};
    it.mask = LVIF_TEXT | LVIF_PARAM;
    it.iItem = i;  // 必须显式给位次：缺省 0 = 每次插在最顶 → 整表倒序
    int idx = i + 1;
    wchar_t nb[16];
    swprintf(nb, 16, L"%d", idx);
    it.pszText = nb;
    it.lParam = (LPARAM)(r.win0 ? 1 : 0);
    int at = ListView_InsertItem(h_grid, &it);
    std::wstring wtxt = word_cell(inv, r);  // v10 标签 + ◇ → 返回值；必须落局部——
    // cells[] 存 c_str()，内联 word_txt(r).c_str() 会悬垂（临时亡 → 词列
    // 整列空白，2026-12-04 烟雾实测）
    std::wstring fu_txt = fused_proc(r, w.fu_l);
    std::wstring ce_txt = ce_proc(r, w.ce_l, w.ce_c);
    std::wstring fb_txt = fb_proc(r, w.fb_l, w.fb_e);
    std::wstring u1_txt = u1_proc(r, w.u1_l, w.uni);
    std::wstring sd_txt = bias_proc(r, w.sd_l);
    struct { int col; const wchar_t *t; } cells[] = {
        {1, wtxt.c_str()},
        {2, fu_txt.c_str()},
        {3, fb_txt.c_str()},
        {4, u1_txt.c_str()},
        {5, ce_txt.c_str()},
        {6, sd_txt.c_str()},
    };
    for (auto &c : cells)
      ListView_SetItemText(h_grid, at, c.col, (LPWSTR)c.t);
    i++;
  }
}

// 句子 CE 列内容（协议 v8 T 行）：总 CE = 逐 token 原始 CE（1 位小数）连加
static std::wstring ce_sum_expr(const SentRow &r) {
  double sum;
  if (!num_of(r.sum, sum)) return L"—";
  std::wstring t;
  size_t b = 0;
  bool any = false;
  while (b <= r.csv.size()) {
    size_t p = r.csv.find(L',', b);
    std::wstring tok = r.csv.substr(
        b, p == std::wstring::npos ? std::wstring::npos : p - b);
    double v;
    if (num_of(tok, v)) {
      if (any) t += L" + ";
      t += f1(v);
      any = true;
    }
    if (p == std::wstring::npos) break;
    b = p + 1;
  }
  if (!any) return f1(sum);
  return f1(sum) + L" = " + t;
}

// 整句模式区（2026-12-04 v9：原「句子 CE」两列退役——12.03 句子 CE 退役
// 后 T 行不再发送，区域改由 B 行驱动：候选1 = beam 首选句 + pfull 置信
// （全自信标 ✓）；v11（2026-12-14）：候选2 = 第二句（2sn 槽位）+ p2 概率 +
// 是否实际进菜单。旧 T 行解析保留但不再驱动显示）
static void fill_sent(const Inv &inv) {
  ListView_DeleteAllItems(h_sent);
  if (inv.beam.empty() && inv.uf.empty() && inv.uf_on.empty()) {
    LVITEMW it = {};
    it.mask = LVIF_TEXT;
    it.iItem = 0;
    it.pszText = (LPWSTR)L"（本窗无整句模式输出）";
    int at = ListView_InsertItem(h_sent, &it);
    ListView_SetItemText(h_sent, at, 1, (LPWSTR)L"—");
    return;
  }
  int i = 0;
  auto add_row = [&](const BeamRow &b, bool sel) {
    LVITEMW it = {};
    it.mask = LVIF_TEXT | LVIF_PARAM;
    it.iItem = i;
    it.pszText = (LPWSTR)b.slot.c_str();
    it.lParam = (LPARAM)(sel ? 1 : 0);
    int at = ListView_InsertItem(h_sent, &it);
    ListView_SetItemText(h_sent, at, 1, (LPWSTR)b.text.c_str());
    ListView_SetItemText(h_sent, at, 2, (LPWSTR)b.conf.c_str());
    i++;
  };
  for (auto &b : inv.beam)
    add_row(b, b.slot == L"候选1");
  // 协议 v10（2026-12-09）：用户词频先验摘要 + 首选路径命中词（U 行）。
  // 摘要一行把「开关 / 命中数 / bonus 合计 / 词池大小」压进文本+置信两列。
  if (!inv.uf_on.empty()) {
    const bool on = inv.uf_on == L"1";
    double hits = 0, bonus = 0;
    num_of(inv.uf_hits, hits);
    num_of(inv.uf_bonus, bonus);
    BeamRow s;
    s.slot = L"先验";
    if (!on) {
      s.text = L"用户词频先验 关（RIME_LLM_BEAM_USERFREQ=0）";
    } else if (hits <= 0) {
      s.text = L"用户词频先验 开 · 本句无命中";
    } else {
      wchar_t b[96];
      swprintf(b, 96, L"用户词频先验 开 · 命中 %d 词 +%.2f nats",
               (int)hits, bonus);
      s.text = b;
    }
    wchar_t c[64];
    swprintf(c, 64, L"tick=%s · rank词 %s", inv.uf_tick.c_str(),
             inv.rank_n.c_str());
    s.conf = c;
    add_row(s, false);
    for (auto &u : inv.uf) add_row(u, false);
  }
}

// 上文行灰显（协议 v4 ctx_used）：'上文：' 头 + 未用前缀灰（RGB 150）+
// 推理用尾部正常色；used 空/找不到/非 RichEdit → 全文正常色
static void ctx_render(const std::wstring &ctx, const std::wstring &used) {
  std::wstring full = L"上文：" + (ctx.empty() ? L"（空）" : ctx);
  SetWindowTextW(h_ctx, full.c_str());
  if (!g_ctx_is_rich) return;
  size_t pos = used.empty() ? std::wstring::npos : full.rfind(used);
  if (pos == std::wstring::npos || pos <= 3) return;  // 无前缀可灰
  CHARFORMAT2W cf = {};
  cf.cbSize = sizeof(cf);
  cf.dwMask = CFM_COLOR;
  CHARRANGE cr;
  cr.cpMin = 3;  // '上文：' 3 字符头保持正常色
  cr.cpMax = (LONG)pos;
  SendMessageW(h_ctx, EM_EXSETSEL, 0, (LPARAM)&cr);
  cf.crTextColor = RGB(150, 150, 150);
  SendMessageW(h_ctx, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
  cr.cpMin = (LONG)pos;
  cr.cpMax = -1;
  SendMessageW(h_ctx, EM_EXSETSEL, 0, (LPARAM)&cr);
  cf.crTextColor = RGB(0, 0, 0);
  SendMessageW(h_ctx, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
}

static void update_current() {
  if (g_view < 0 || g_view >= (int)g_invs.size()) {
    SetWindowTextW(h_info, L"—");
    SetWindowTextW(h_ctx, L"上文：—");
    ListView_DeleteAllItems(h_grid);
    ListView_DeleteAllItems(h_sent);
    return;
  }
  const Inv &inv = g_invs[g_view];
  wchar_t line[512];
  swprintf(line, 512,
           L"%s  输入 %s   来源 %s   预解 %s   %sms   tick %s"
           L"   就绪 %s",
           inv.t.c_str(), inv.input.c_str(), inv.src.c_str(),
           inv.prep.empty() ? L"-" : inv.prep.c_str(), inv.ms.c_str(),
           inv.tick.c_str(), inv.ready.c_str());
  SetWindowTextW(h_info, line);
  ctx_render(inv.ctx, inv.ctxused);
  fill_grid(inv);
  fill_sent(inv);
}

// ── 合并流（2026-11-17：历史+事件两块合一）────────────────────────────
// 推理行文本：◆ 时间 输入 词1,词2,词3（前 3 词；C 行到达时补齐；有
// token 段显（v7 seg）用段显——与"词"列同口径）
static std::wstring inv_row_text(const Inv &inv) {
  std::wstring words;
  for (size_t i = 0; i < inv.rows.size() && i < 3; i++) {
    if (i) words += L",";
    words += word_txt(inv.rows[i]);
  }
  std::wstring t = L"◆ " + inv.t + L" " + inv.input;
  if (!words.empty()) t += L" " + words;
  return t;
}

// 追加一行（g_stream 是唯一事实源；未暂停时同步 ListBox 并跟随最新）
static void stream_add(bool inv, const std::wstring &text, int seq) {
  g_stream.push_back({inv, inv ? seq : 0, text});
  while (g_stream.size() > 200) g_stream.pop_front();
  if (g_paused) return;
  SendMessageW(h_stream, LB_ADDSTRING, 0, (LPARAM)text.c_str());
  int cnt = (int)SendMessageW(h_stream, LB_GETCOUNT, 0, 0);
  while (cnt > 200) {
    SendMessageW(h_stream, LB_DELETESTRING, 0, 0);
    cnt--;
  }
  // 高亮只管推理行（= 详情区所示那条）；日志行只把视图滚到尾部
  if (inv) {
    g_suppress_sel = true;
    SendMessageW(h_stream, LB_SETCURSEL, cnt - 1, 0);
    g_suppress_sel = false;
  } else {
    SendMessageW(h_stream, LB_SETTOPINDEX, cnt - 1, 0);
  }
}

// 把高亮拨回详情区正在展示的那条推理（程序化设置不触发点击逻辑）
static void stream_select_current() {
  if (g_view < 0 || g_view >= (int)g_invs.size()) return;
  int seq = g_invs[g_view].seq;
  for (int i = (int)g_stream.size() - 1; i >= 0; i--) {
    if (g_stream[i].inv && g_stream[i].seq == seq) {
      g_suppress_sel = true;
      SendMessageW(h_stream, LB_SETCURSEL, i, 0);
      g_suppress_sel = false;
      return;
    }
  }
}

// 推理行的前 3 词补齐（C 行到达时；按 seq 找流行）
static void stream_update_inv(const Inv &inv) {
  if (inv.rows.size() > 3) return;
  std::wstring txt = inv_row_text(inv);
  for (int i = (int)g_stream.size() - 1; i >= 0; i--) {
    if (g_stream[i].inv && g_stream[i].seq == inv.seq) {
      g_stream[i].text = txt;
      if (!g_paused) {
        // 原地改行的唯一可靠做法：删了重插（LB_SETITEMDATA 不能改文本）。
        // DELETESTRING 会把选中清掉（cursel → -1）→ 重插后把选中补回该行。
        int cnt = (int)SendMessageW(h_stream, LB_GETCOUNT, 0, 0);
        if (i < cnt) {
          int cur = (int)SendMessageW(h_stream, LB_GETCURSEL, 0, 0);
          SendMessageW(h_stream, LB_DELETESTRING, i, 0);
          SendMessageW(h_stream, LB_INSERTSTRING, i, (LPARAM)txt.c_str());
          g_suppress_sel = true;
          SendMessageW(h_stream, LB_SETCURSEL, (WPARAM)cur, 0);  // 重插后行号不变
          g_suppress_sel = false;
        }
      }
      break;
    }
  }
}

// 整列重建（暂停恢复 / 清空后；g_stream 是唯一事实源）
static void stream_rebuild() {
  SendMessageW(h_stream, LB_RESETCONTENT, 0, 0);
  for (auto &e : g_stream)
    SendMessageW(h_stream, LB_ADDSTRING, 0, (LPARAM)e.text.c_str());
  stream_select_current();   // 高亮回到详情区当前那条推理
}

// ---- 协议行处理（UI 线程）----
static void handle_line(const std::string &line) {
  if (line == "::CONNECTED") {
    g_connected.store(true);
    if (!g_paused) dbg_status(L"● 已连接", true);
    return;
  }
  if (line == "::DISCONNECTED") {
    g_connected.store(false);
    if (!g_paused)
      dbg_status(L"○ 连接断开，1 秒后重连…（管道不存在 = debug_fusion 未开"
                 L"或小狼毫服务未运行）",
                 false);
    return;
  }
  std::vector<std::string> f;
  split8(line, f);
  if (f.empty()) return;
  if (f[0] == "V" && f.size() >= 5 && f[1] == "rime-llm-live") {
    // 协议握手行仅作识别；版本/日期徽章自 2026-11-16 不再显示
    //（状态行保持「● 已连接」），行本身保留供协议升级判别
    return;
  }
  if (f[0] == "L" && f.size() >= 10) {
    Inv inv;
    inv.seq = ++g_inv_seq;
    inv.t = u8w(f[1]);
    inv.input = u8w(f[2]);
    inv.cache = u8w(f[3]);
    inv.src = u8w(f[4]);
    inv.ctx = u8w(f[5]);
    inv.tick = u8w(f[6]);
    inv.ms = u8w(f[7]);
    inv.ready = u8w(f[8]);
    inv.prep = f.size() > 10 ? u8w(f[10]) : L"";
    // 协议 v4（2026-11-12）：推理用尾部文本（灰显）。2026-11-17 起服务端
    // 删掉 n_seen 字段、ctx_used 前移一位——按字段数兼容：13 字段（旧 DLL）
    // 取第 13 字段，12 字段（新行）取第 12 字段；都没有 = 空（不灰显）。
    inv.ctxused = f.size() > 12 ? u8w(f[12])
                  : f.size() > 11 ? u8w(f[11]) : L"";
    // 协议 L 行第 10 字段 n（候选数，信息行 2026-11-16 起不再显示）保留忽略
    g_invs.push_back(std::move(inv));
    while (g_invs.size() > 50) {
      g_invs.pop_front();
      if (g_view > 0) g_view--;
    }
    g_view = (int)g_invs.size() - 1;
    if (!g_paused) {
      Inv &back = g_invs.back();
      stream_add(true, inv_row_text(back), back.seq);
      update_current();
    }
    return;
  }
  if (f[0] == "C" && f.size() >= 12 && !g_invs.empty()) {
    Row r;
    r.eng = u8w(f[1]);
    r.word = u8w(f[2]);
    r.s1 = u8w(f[3]);
    r.ce = u8w(f[4]);
    r.eff = u8w(f[5]);
    r.uni = u8w(f[6]);
    r.fused = u8w(f[7]);
    r.full = u8w(f[8]);
    r.cerank = u8w(f[9]);
    r.fin = u8w(f[10]);
    r.win = u8w(f[11]);
    r.win0 = (r.win == L"0");
    if (f.size() > 14) {  // 协议 v2：CE 三分量原始值（未乘权重）
      r.ce1 = u8w(f[12]);
      r.ce2 = u8w(f[13]);
      r.ce3 = u8w(f[14]);
    }
    if (f.size() > 16) {  // 协议 v3：词频得分 / 累计得分（真正进融合的两项）
      r.fb = u8w(f[15]);
      r.u1 = u8w(f[16]);
    }
    if (f.size() > 17)  // 协议 v5：旧修正分 λ（负分幅度, 0=未命中）
      r.pf = u8w(f[17]);
    if (f.size() > 18)  // 协议 v6：有符号修正分（+200/+100/-5/0）
      r.sdelta = u8w(f[18]);
    if (f.size() > 19)  // 协议 v7：token 边界段显（单token词原样；空=显示原词）
      r.seg = u8w(f[19]);
    if (f.size() > 20)  // 协议 v9：ce4 第四分量原始 CE（NAN→空）
      r.ce4 = u8w(f[20]);
    if (f.size() > 21)  // v9：尾长项 0.20·max(0,n-ce_steps)（NAN→空）
      r.tailw = u8w(f[21]);
    if (f.size() > 22)  // v9：候选类型（llm_oov = OOV 注入词）
      r.type = u8w(f[22]);
    if (f.size() > 23)  // v10：层内 beam 命中（仅整句直通分支）
      r.whit = u8w(f[23]);
    if (f.size() > 24)  // v10：rank_words 名次（1 基，0=未命中）
      r.wrank = u8w(f[24]);
    if (f.size() > 25)  // v10：单字非整读层标记（1=前缀简拼/纠错）
      r.wtier = u8w(f[25]);
    if (f.size() > 28) {  // v11：直通排序键 span|comp|cov
      r.span = u8w(f[26]);
      r.comp = u8w(f[27]);
      r.cov = u8w(f[28]);
    }
    if (f.size() > 29)  // v11：字词模式 A5 惩罚项（进总分）
      r.qterm = u8w(f[29]);
    g_invs.back().rows.push_back(std::move(r));
    if (!g_paused) {
      if (g_view == (int)g_invs.size() - 1) update_current();
      stream_update_inv(g_invs.back());   // 合并流推理行补前 3 词
    }
    return;
  }
  if (f[0] == "T" && f.size() >= 5 && !g_invs.empty()) {
    // 协议 v8（2026-11-30）：句子 CE 行——挂在当前窗（最后一条 L）。
    // 12.03 句子 CE 退役 → T 行不再发送；解析保留供旧 DLL 对拍。
    SentRow s;
    s.seg = u8w(f[3]);
    s.sum = u8w(f[4]);
    if (f.size() > 5) s.csv = u8w(f[5]);
    s.sel = (f.size() > 6 && f[6] == "1");
    g_invs.back().sent.push_back(std::move(s));
    if (!g_paused && g_view == (int)g_invs.size() - 1) update_current();
    return;
  }
  if (f[0] == "B" && f.size() >= 8 && !g_invs.empty()) {
    // 协议 v9（2026-12-04）：整句模式 beam 摘要——挂在当前窗（最后一条 L）
    BeamRow b;
    b.slot = L"候选1";
    b.text = u8w(f[3]);
    b.conf = L"pfull=" + u8w(f[4]) + (f[5] == "1" ? L" ✓自信" : L"");
    g_invs.back().beam.push_back(std::move(b));
    // 协议 v11（2026-12-14）：候选2 = 第二句（2sn 槽位；s2_text/s2_p/s2_shown）。
    // 旧 DLL 的 prefix 字段（f[6]）兼容保留兜底。
    if (f.size() > 15 && !u8w(f[13]).empty()) {
      BeamRow p;
      p.slot = L"候选2";
      p.text = u8w(f[13]);
      std::wstring pp = u8w(f[14]);
      if (!pp.empty()) pp = L"p2=" + pp;
      p.conf = pp + (f[15] == "1" ? L" 显示" : L" 未显示");
      g_invs.back().beam.push_back(std::move(p));
    } else if (!u8w(f[6]).empty()) {
      BeamRow p;
      p.slot = L"候选2";
      p.text = u8w(f[6]) + L"@0-" + u8w(f[7]);
      p.conf = L"自信前缀(旧)";
      g_invs.back().beam.push_back(std::move(p));
    }
    // 协议 v10（2026-12-09）：用户词频先验状态（尾五字段）
    if (f.size() > 12) {
      Inv &inv = g_invs.back();
      inv.uf_on = u8w(f[8]);
      inv.uf_tick = u8w(f[9]);
      inv.uf_hits = u8w(f[10]);
      inv.uf_bonus = u8w(f[11]);
      inv.rank_n = u8w(f[12]);
    }
    if (!g_paused && g_view == (int)g_invs.size() - 1) update_current();
    return;
  }
  if (f[0] == "U" && f.size() >= 8 && !g_invs.empty()) {
    // 协议 v10（2026-12-09）：首选路径上的用户词频命中词。
    // 槽位 U<序号> / 文本「词  slice」/ 置信「eff=.. +bonus」
    BeamRow u;
    u.slot = L"U" + u8w(f[3]);
    u.text = u8w(f[4]) + (f[5].empty() ? L"" : L"  " + u8w(f[5]));
    u.conf = L"eff=" + u8w(f[6]) + L"  +" + u8w(f[7]) + L" nats";
    g_invs.back().uf.push_back(std::move(u));
    if (!g_paused && g_view == (int)g_invs.size() - 1) update_current();
    return;
  }
  wchar_t tmp[512];
  if (f[0] == "S" && f.size() >= 3) {
    // 无上文（2026-11-24）：freq_only 不是"跳过"——本窗照常融合/前缀确认，
    // 只是不含 CE。用中性措辞，避免被读成"没触发重排"。
    if (u8w(f[2]) == L"freq_only") {
      swprintf(tmp, 512, L"%s 无上文：按词频融合（无 CE）（输入 %s 来源 %s）",
               u8w(f[1]).c_str(), f.size() > 3 ? u8w(f[3]).c_str() : L"",
               f.size() > 4 ? u8w(f[4]).c_str() : L"-");
    } else {
      swprintf(tmp, 512, L"%s 跳过 %s（输入 %s 来源 %s）", u8w(f[1]).c_str(),
               u8w(f[2]).c_str(), f.size() > 3 ? u8w(f[3]).c_str() : L"",
               f.size() > 4 ? u8w(f[4]).c_str() : L"-");
    }
    stream_add(false, tmp, 0);
    return;
  }
  if (f[0] == "E" && f.size() >= 7) {
    swprintf(tmp, 512, L"%s 上屏 %s  eff %s→%s  tick %s→%s", u8w(f[1]).c_str(),
             u8w(f[2]).c_str(), u8w(f[3]).c_str(), u8w(f[4]).c_str(),
             u8w(f[5]).c_str(), u8w(f[6]).c_str());
    stream_add(false, tmp, 0);
    return;
  }
  if (f[0] == "R" && f.size() >= 3) {
    swprintf(tmp, 512, L"%s 重置 %s", u8w(f[1]).c_str(), u8w(f[2]).c_str());
    stream_add(false, tmp, 0);
    return;
  }
}

// ---- UI 构建（96 DPI 设计值）----
static HWND mk_ctl(const wchar_t *cls, const wchar_t *text, DWORD style, int x,
                   int y, int w, int h, int id, HFONT f) {
  HWND c = CreateWindowW(cls, text, WS_CHILD | WS_VISIBLE | style, ts(x), ts(y),
                         ts(w), ts(h), g_hwnd, (HMENU)(INT_PTR)id, NULL, NULL);
  SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
  return c;
}

// 上文行控件 = 只读 RichEdit（2026-11-12 灰显，协议 v4）：STATIC 无分段
// 着色能力；Msftedit 动态加载（系统组件），缺失退回 STATIC（不灰显仅全文）。
// 竖滚动条承接长上文（原 STATIC 单行省略号退役）
static HWND mk_ctx(int x, int y, int w, int h, int id, HFONT f) {
  static bool msft_tried = false;
  if (!msft_tried) {
    msft_tried = true;
    LoadLibraryW(L"Msftedit.dll");
  }
  HWND c = CreateWindowW(L"RichEdit50W", L"上文：—",
                         WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY |
                             WS_VSCROLL,
                         ts(x), ts(y), ts(w), ts(h), g_hwnd,
                         (HMENU)(INT_PTR)id, NULL, NULL);
  if (c) {
    g_ctx_is_rich = true;
    SendMessageW(c, EM_SETBKGNDCOLOR, 0, RGB(255, 255, 255));
  } else {
    c = mk_ctl(L"STATIC", L"上文：—", SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS, x, y,
               w, h, id, f);
  }
  SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
  return c;
}

static void dbg_make_ui() {
  d_font = CreateFontW(-ts(13), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                       DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                       L"Microsoft YaHei UI");
  d_font_bold = CreateFontW(-ts(13), 0, 0, 0, FW_BOLD, 0, 0, 0,
                            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                            L"Microsoft YaHei UI");
  d_font_hint = CreateFontW(-ts(11), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                            L"Microsoft YaHei UI");
  // 表格等宽字体：分数格内"得分=计算过程"的各成分才能逐位对齐
  //（中文经 GDI 字体链接回退，数字/符号本身是 Consolas）；高度与插件版
  // 同为 12px（9pt）——列宽按这个步进取值，13px 会截断"衰减词频分"格
  d_font_mono = CreateFontW(-ts(12), 0, 0, 0, FW_NORMAL, 0, 0, 0,
                            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                            L"Consolas");

  h_status = mk_ctl(L"STATIC", L"等待连接…（在方案开启 llm_rerank/debug_fusion"
                                L" 并重新部署，然后打字）",
                    SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS, 652, 8, 688, 22,
                    IDC_DSTATUS, d_font);
  h_info = mk_ctl(L"STATIC", L"—", SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS, 652, 34,
                  888, 20, IDC_INFO, d_font_bold);
  h_ctx = mk_ctx(652, 58, 888, 42, IDC_CTX, d_font);
  mk_ctl(L"BUTTON", L"暂停", BS_PUSHBUTTON, 1356, 6, 64, 24, IDC_PAUSE, d_font);
  mk_ctl(L"BUTTON", L"置顶", BS_AUTOCHECKBOX, 1428, 8, 52, 22, IDC_TOP, d_font);
  mk_ctl(L"BUTTON", L"清空", BS_PUSHBUTTON, 1488, 6, 52, 24, IDC_CLEAR, d_font);

  h_grid = mk_ctl(WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | LVS_REPORT |
                                      LVS_SHOWSELALWAYS | LVS_NOSORTHEADER,
                  652, 104, 888, 250, IDC_GRID, d_font_mono);
  ListView_SetExtendedListViewStyle(
      h_grid, LVS_EX_FULLROWSELECT | LVS_EX_LABELTIP | LVS_EX_DOUBLEBUFFER);
  // 分数部分四列（2026-11-11 用户定案"分数=计算过程"）：格内 = 得分 + '=' +
  // 具体计算（成分统一 1 位小数，等宽字体逐位对齐），底部公式行随之删除；
  // 身份列 = #/词。
  // 「窗」「匹配词长」列均已删（2026-11-16 用户定案：窗内/尾窗灰字区分、
  // 满长准入优先下"有无 CE 分"即满长标志——列冗余）；
  // 「CE偏置」列恢复（2026-11-28 用户定案）：T1 字-音节偏置上线后命中不再
  // 恒 0，从 CE 格拆出独立列（2026-11-21 曾删——当时恒 0 无观察价值）；
  // 列序 = 衰减词频分→累计词频分→CE→CE偏置：前两项构成用户词频即层 1，
  // 在 CE 计算前先排序。CE 格恢复纯 CE（不再折修正值、不再追公式尾项）。
  // 列宽按 GDI 实测取（TextRenderer：数字 ~7px/字符，'·' 字体链接后
  // 14px 全角——比 WinForms 宽一倍），含 3 位整数的最坏情况余量。
  // 词 100 = token 段显带 '/'（4 token 词 4×12+3×7+边距 ≈ 77，容 5 段）；
  // 2026-11-28 拆列重分配（合计 886 < 888 Studio 右列网格宽）：
  // CE 308 = 原 380 − 修正项尾巴余量；CE偏置 80 = 值 ≤"-99.9" 5 字符 +
  // 5 字表头；其余列不变（2026-11-21 口径：衰减词频分 168 = 140 + 空格
  // 2 字符；累计词频分 140 = 112 + 容 5 位数累计次数）。
  // 插入循环上界按数组长度推导——曾把循环写死 i<10 而 11 列，第 11 列
  // 从未创建（表现为"最后一列消失"，2026-11-11 踩过）
  struct { const wchar_t *t; int w; } cols[] = {
      {L"#", 26}, {L"词", 100}, {L"总分", 64}, {L"衰减词频分", 168},
      {L"累计词频分", 140}, {L"CE", 308}, {L"CE偏置", 80}};  // 总分 64 = 纯分值
  LVCOLUMNW col = {};
  col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
  for (int i = 0; i < (int)(sizeof(cols) / sizeof(cols[0])); i++) {
    col.pszText = (LPWSTR)cols[i].t;
    col.cx = ts(cols[i].w);
    col.iSubItem = i;
    ListView_InsertColumn(h_grid, i, &col);
  }

  // 合并流（2026-11-17 用户定案）：原「历史」（推理项列表，右侧 204 宽）与
  // 「事件」（纯日志）两块合一，网格下方通栏。owner-draw 只为分色：推理行
  // ◆ 黑字、日志行灰字；选中高亮 = 详情区所示那条推理。
  h_stream = mk_ctl(L"LISTBOX", L"",
                    WS_CHILD | WS_VISIBLE | LBS_NOTIFY | WS_VSCROLL |
                        LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED |
                        LBS_HASSTRINGS,
                    652, 360, 888, 188, IDC_STREAM, d_font);
  SendMessageW(h_stream, LB_SETITEMHEIGHT, 0, (LPARAM)ts(18));
  // 整句模式区（2026-12-04 v9：原「句子 CE」两列退役——T 行不再发送；
  // 改三列 槽位/文本/置信，数据 = 协议 v9/v11 B 行：候选1 = beam 首选句 +
  // pfull、候选2 = 第二句；6–10 字提交按数字键 6–0）。
  mk_ctl(L"STATIC", L"整句模式（候选1 = beam 首选句 · 候选2 = 第二句 · 6–10 字提交按数字键 6–0）", SS_LEFT,
         652, 552, 888, 16, IDC_SENTLBL, d_font_hint);
  h_sent = mk_ctl(WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | LVS_REPORT |
                                      LVS_SHOWSELALWAYS | LVS_NOSORTHEADER,
                  652, 570, 888, 180, IDC_SENT, d_font_mono);
  ListView_SetExtendedListViewStyle(
      h_sent, LVS_EX_FULLROWSELECT | LVS_EX_LABELTIP | LVS_EX_DOUBLEBUFFER);
  {
    struct { const wchar_t *t; int w; } scols[] = {
        {L"槽位", 90}, {L"文本", 500}, {L"置信", 296}};
    LVCOLUMNW scol = {};
    scol.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
    for (int i = 0; i < (int)(sizeof(scols) / sizeof(scols[0])); i++) {
      scol.pszText = (LPWSTR)scols[i].t;
      scol.cx = ts(scols[i].w);
      scol.iSubItem = i;
      ListView_InsertColumn(h_sent, i, &scol);
    }
  }
  // 公式行/列义行已删（2026-11-11 用户定案：计算过程直接写在分数格里，
  // 无需再对照底部公式）；只剩数据源一行灰注
  h_foot = mk_ctl(L"STATIC",
                  L"数据源 \\\\.\\pipe\\rime_llm_live · 开关 = 方案 "
                  L"llm_rerank/debug_fusion（改后重新部署）· 预解 = 上文 KV 预解码"
                  L"命中 · L<s>/T1=排序层 B<n>=词池名次(仅诊断)",
                  SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS, 652, 758, 888, 16, IDC_FOOT,
                  d_font_hint);
}

// 尾窗透传行灰字（NM_CUSTOMDRAW）
static LRESULT on_grid_customdraw(NMLVCUSTOMDRAW *cd) {
  switch (cd->nmcd.dwDrawStage) {
    case CDDS_PREPAINT:
      return CDRF_NOTIFYITEMDRAW;
    case CDDS_ITEMPREPAINT:
      if (cd->nmcd.lItemlParam)
        cd->clrText = RGB(150, 150, 150);
      return CDRF_DODEFAULT;
  }
  return CDRF_DODEFAULT;
}

// 句子 CE 行：sel=1（当前显示置顶的组句）绿色（2026-11-30）
static LRESULT on_sent_customdraw(NMLVCUSTOMDRAW *cd) {
  switch (cd->nmcd.dwDrawStage) {
    case CDDS_PREPAINT:
      return CDRF_NOTIFYITEMDRAW;
    case CDDS_ITEMPREPAINT:
      if (cd->nmcd.lItemlParam)
        cd->clrText = RGB(0, 128, 0);
      return CDRF_DODEFAULT;
  }
  return CDRF_DODEFAULT;
}


// ===================【壳：合并消息处理（单界面：左设置 + 右调试）】==================
// 实际消息处理（外面再套一层 WndProc 捕获异常 → 写错误日志）
static LRESULT CALLBACK WndProcInner(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE: {
      g_hwnd = h;
      studio_base_fonts();            // g_font 三件套 + tooltip（原 make_ui 头部）
      g_cfg_x = ts(8);
      g_cfg_y = ts(8);
      cfg_make_ui();                  // 左列设置页
      dbg_make_ui();                  // 右列调试页
      scan_schemas();        // 填方案下拉（默认选第一个）
      load_schema_params();  // 读该方案的 llm_rerank 节 → 界面
      // 客户区 1548×782（右列调试内容底 = 页脚 758+16；极端字体下取设置页
      // 内容高与 782 的大者，避免左列底部被裁）
      int ch = ts(782);
      if (g_ui_height + ts(16) > ch) ch = g_ui_height + ts(16);
      RECT cr = {0, 0, ts(1548), ch};
      AdjustWindowRect(&cr, (DWORD)GetWindowLongPtrW(h, GWL_STYLE), FALSE);
      SetWindowPos(h, NULL, 0, 0, cr.right - cr.left, cr.bottom - cr.top,
                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
      std::thread(reader_thread).detach();   // 管道读取（原 WeaselLLMDebug）
      SetTimer(h, DBG_TIMER_ID, 100, NULL);
      // 忘关提醒（2026-09-04）：诊断开着会持续写盘，打开设置时点一下
      if (g_p.debug_fusion)
        set_status(GetDlgItem(h, IDC_STATUS),
                   L"提醒：诊断日志开着（用户文件夹 llm_rerank\\<方案> 子目录下"
                   L"rime_llm_debug.txt 持续增长，排障完建议关闭）");
      return 0;
    }
    case WM_COMMAND:
      if (LOWORD(wp) == IDC_MODEL &&
          (HIWORD(wp) == CBN_EDITUPDATE || HIWORD(wp) == CBN_SELCHANGE)) {
        refresh_model_status();  // 手输/下拉选择/浏览返回即刷新
        return 0;
      }
      // 切换方案 = 切换配置（配置节在方案里，2026-09-30 定案）
      if (LOWORD(wp) == IDC_SCHEMA && HIWORD(wp) == CBN_SELCHANGE) {
        if (g_sel_guard) return 0;
        // ④ 有未保存改动先问；选"否"把下拉拨回已加载的那一项，界面值原样保留
        if (ui_dirty() && MessageBoxW(g_hwnd,
                L"当前方案有未保存的改动。\n\n切换方案会丢弃这些改动，继续吗？",
                L"未保存的改动", MB_YESNO | MB_ICONWARNING) != IDYES) {
          // 按**名字**拨回而不是按序号：列表可能刚被重扫过（序号会错位）
          g_sel_guard = true;
          if (!g_loaded_name.empty()) select_schema_named(g_loaded_name);
          g_sel_guard = false;
          set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"已取消切换（保留未保存的改动）");
          return 0;
        }
        load_schema_params();
        return 0;
      }
      if (LOWORD(wp) == IDC_SCHEMA && HIWORD(wp) == CBN_DROPDOWN) {
        // 打开下拉即重扫两处方案列表（外部新增/删除方案无需手动刷新）；
        // 界面没有未保存改动时顺带重读当前文件（吸收外部编辑），有改动则只重扫列表
        scan_schemas();
        if (!ui_dirty()) load_schema_params();
        return 0;
      }
      switch (LOWORD(wp)) {
        // —— 设置列（原 WeaselLLMSetup）——
        // **必须与 Setup 的 WM_COMMAND switch 逐条同步**：本段是手写并集，
        // 曾经漏过设置列命令（2026-11-26 另一台机器实测：Studio 里控件会变，
        // 但处理器不触发——独立 Setup.exe 正常）。gen 尾部有 case 集合自检。
        case IDC_MODE_WORD:
        case IDC_MODE_SENT:
        case IDC_MODE_XM_SENT:
          on_mode_click(); return 0;
        case IDC_BROWSE: on_browse(); return 0;
        case IDC_BENCH: on_bench_threads(); return 0;
        case IDC_DOWNLOAD: on_download_model(); return 0;
        case IDC_SCHEMAREM: on_schema_remove(); return 0;
        case IDC_SAVE: save_schema_params(); return 0;
        case IDC_CLOSE: close_with_confirm(h); return 0;
        // —— 调试列（原 WeaselLLMDebug）——
        case IDC_PAUSE:
          g_paused = !g_paused;
          SetWindowTextW(GetDlgItem(h, IDC_PAUSE), g_paused ? L"继续" : L"暂停");
          if (!g_paused) {
            // 恢复：整列重建合并流（暂停期间 g_stream 照常入队、ListBox 已陈旧）
            stream_rebuild();
            update_current();
          }
          return 0;
        case IDC_TOP:
          if (SendMessageW(GetDlgItem(h, IDC_TOP), BM_GETCHECK, 0, 0))
            SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
          else
            SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
          return 0;
        case IDC_CLEAR:
          g_invs.clear();
          g_stream.clear();
          g_view = -1;
          SendMessageW(h_stream, LB_RESETCONTENT, 0, 0);
          update_current();
          return 0;
        case IDCANCEL:            // IsDialogMessage 把 ESC 映射为 IDCANCEL
          close_with_confirm(h);
          return 0;
      }
      // 合并流点击（2026-11-17）：推理行（◆）→ 详情切到该条；日志行不可点开——
      // 高亮弹回详情区当前那条（行为同合并前的历史列表，只是混进了日志行）
      if (LOWORD(wp) == IDC_STREAM && HIWORD(wp) == LBN_SELCHANGE) {
        if (g_suppress_sel) return 0;
        int sel = (int)SendMessageW(h_stream, LB_GETCURSEL, 0, 0);
        if (sel < 0 || sel >= (int)g_stream.size()) return 0;
        if (!g_stream[sel].inv) {   // 纯日志行：弹回
          stream_select_current();
          return 0;
        }
        for (int j = (int)g_invs.size() - 1; j >= 0; j--) {
          if (g_invs[j].seq == g_stream[sel].seq) {
            g_view = j;
            update_current();
            return 0;
          }
        }
        stream_select_current();   // 该推理已滚出 50 条窗口 → 保持当前视图
        return 0;
      }
      break;
    case WM_NOTIFY: {
      NMHDR *nm = (NMHDR *)lp;
      if (nm->idFrom == IDC_GRID && nm->code == NM_CUSTOMDRAW)
        return on_grid_customdraw((NMLVCUSTOMDRAW *)lp);
      // 句子 CE 表：sel 行绿色（原 WeaselLLMDebug WM_NOTIFY 同款，2026-11-30）
      if (nm->idFrom == IDC_SENT && nm->code == NM_CUSTOMDRAW)
        return on_sent_customdraw((NMLVCUSTOMDRAW *)lp);
      // CE 子项自 2026-11-11 起**常显**（原点击展开已删：NM_CLICK 的
      // iSubItem 在 report 视图里恒为 0，需 LVM_SUBITEMHITTEST 才准）。
      break;
    }
    case WM_DRAWITEM: {
      const DRAWITEMSTRUCT* d = (const DRAWITEMSTRUCT*)lp;
      // 合并流 owner-draw（2026-11-17）：只为分色——推理行 ◆ 黑字、日志行
      // 灰字；选中 = 系统高亮（同 WeaselLLMDebug 独立窗口同款绘制）
      if (d && d->CtlType == ODT_LISTBOX && d->CtlID == IDC_STREAM &&
          d->itemID != (UINT)-1) {
        std::wstring txt;
        if (d->itemID < g_stream.size()) txt = g_stream[d->itemID].text;
        bool sel = (d->itemState & ODS_SELECTED) != 0;
        bool inv = (d->itemID < g_stream.size()) && g_stream[d->itemID].inv;
        HBRUSH bg = sel ? GetSysColorBrush(COLOR_HIGHLIGHT)
                        : (HBRUSH)GetStockObject(WHITE_BRUSH);
        FillRect(d->hDC, &d->rcItem, bg);
        SetBkMode(d->hDC, TRANSPARENT);
        SetTextColor(d->hDC, sel ? GetSysColor(COLOR_HIGHLIGHTTEXT)
                                 : (inv ? RGB(0, 0, 0) : RGB(150, 150, 150)));
        RECT r = d->rcItem;
        r.left += ts(2);
        DrawTextW(d->hDC, txt.c_str(), (int)txt.size(), &r,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        if (d->itemState & ODS_FOCUS) DrawFocusRect(d->hDC, &d->rcItem);
        return TRUE;
      }
      if (d && d->CtlType == ODT_STATIC) {  // 只有「?」徽标是 owner-draw static
        draw_help(d);
        return TRUE;
      }
      if (d && d->CtlType == ODT_BUTTON) {  // 全部按钮都是自绘（mk_button）
        draw_button(d);
        return TRUE;
      }
      break;
    }
    // 静态文本/复选框默认用 COLOR_BTNFACE（灰）擦自己的底，而窗口类是
    // COLOR_WINDOW（白）→ 白底上一条条灰底（2026-10-01 用户报「label 背景
    // 是灰的」）。统一返回窗口背景刷 + 透明文字底 → 标签与整体底色一致。
    case WM_CTLCOLORSTATIC: {
      HDC dc = (HDC)wp;
      SetBkMode(dc, TRANSPARENT);
      return (LRESULT)(HBRUSH)(COLOR_WINDOW + 1);
    }
    // 自绘按钮与 BS_DEFPUSHBUTTON 抢同一个样式位（BS_TYPEMASK 低 4 位）→ 缺省
    // 按钮标记丢失，回车就没有落点。这里手动回答"IsDialogMessage 的默认按钮是
    // 谁"，回车仍然 = 『保存并生效』（原设置页 2026-10-01 口径；右列两个表
    // 都是只读 ListView，不参与）。
    case DM_GETDEFID:
      return MAKELRESULT(IDC_SAVE, DC_HASDEFID);
    case DM_SETDEFID:
      return 0;
    case WM_TIMER:
      if (wp == DL_TIMER_ID) { on_download_tick(); return 0; }
      if (wp == BENCH_TIMER_ID) { on_bench_tick(); return 0; }
      if (wp == DBG_TIMER_ID) {
        // 管道行排水（原 WeaselLLMDebug WM_TIMER）
        for (;;) {
          std::string line;
          {
            std::lock_guard<std::mutex> lk(g_qmu);
            if (g_lines.empty()) break;
            line = std::move(g_lines.front());
            g_lines.pop_front();
          }
          handle_line(line);
        }
        return 0;
      }
      break;
    case WM_CLOSE:
      close_with_confirm(h);   // A5：下载中关窗先确认（X 按钮走这里；与 Setup 同口径）
      return 0;
    case WM_DESTROY:
      KillTimer(h, DL_TIMER_ID);
      KillTimer(h, BENCH_TIMER_ID);
      KillTimer(h, DBG_TIMER_ID);
      // ② 关窗连带结束 curl：它每次都是新进程，留着会和下次下载同时写同一个分片。
      //    分片本身保留 → 下次点『下载模型』照样断点续传。
      if (g_dl_proc) { TerminateProcess(g_dl_proc, 0); CloseHandle(g_dl_proc); g_dl_proc = NULL; }
      if (!g_dl_tmp.empty()) kill_stale_curl(g_dl_tmp);
      // 线程数实测同理：子进程不带孙子进程，直接结束 + 删 pid（结果文件留着无妨）
      if (g_bench_proc) { TerminateProcess(g_bench_proc, 0); CloseHandle(g_bench_proc); g_bench_proc = NULL; }
      if (!g_bench_pid.empty()) DeleteFileW(g_bench_pid.c_str());
      // 管道读取线程收尾（原 WeaselLLMDebug）
      g_stop.store(true);
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

// 顶层异常兜底（2026-09-30：界面不留日志框，异常写 WeaselLLMStudio_error.log）
static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  try {
    return WndProcInner(h, msg, wp, lp);
  } catch (const std::exception& e) {
    log_error(L"GUI 未捕获异常（msg=0x%04X）：%S", (unsigned)msg, e.what());
  } catch (...) {
    log_error(L"GUI 未捕获异常（msg=0x%04X）：未知类型", (unsigned)msg);
  }
  set_status(GetDlgItem(h, IDC_STATUS),
             L"[失败] 界面异常，已写错误日志：WeaselLLMStudio_error.log");
  return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
  // 主线程 STA：Vista+ 打开/保存对话框内部走 COM，缺初始化会静默失败
  CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  // GDI+：圆徽标与按钮圆角的抗锯齿（失败则退回 GDI 画法，见 draw_help/draw_button）
  Gdiplus::GdiplusStartupInput gdipInput;
  GdiplusStartup(&g_gdip, &gdipInput, NULL);
  // 悬停提示 + ListView（两原窗口的初始化集并集）
  INITCOMMONCONTROLSEX icc = {sizeof(icc),
                              ICC_WIN95_CLASSES | ICC_LISTVIEW_CLASSES |
                                  ICC_STANDARD_CLASSES};
  InitCommonControlsEx(&icc);
  WNDCLASSW wc = {0};
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = WndProc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
  wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
  wc.lpszClassName = L"WeaselLLMStudio";
  RegisterClassW(&wc);
  // 初始尺寸随意（WM_CREATE 里按 1548×706 校正）
  HWND h = CreateWindowExW(WS_EX_APPWINDOW, L"WeaselLLMStudio",
                           L"LLM 控制台 — 小狼毫",
                           WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME,
                           CW_USEDEFAULT, CW_USEDEFAULT, ts(1548), ts(816),
                           NULL, NULL, inst, NULL);
  ShowWindow(h, show);
  UpdateWindow(h);
  MSG m;
  while (GetMessageW(&m, NULL, 0, 0) > 0) {
    if (!IsDialogMessageW(h, &m)) {
      TranslateMessage(&m);
      DispatchMessageW(&m);
    }
  }
  if (g_gdip) Gdiplus::GdiplusShutdown(g_gdip);
  CoUninitialize();
  return 0;
}
