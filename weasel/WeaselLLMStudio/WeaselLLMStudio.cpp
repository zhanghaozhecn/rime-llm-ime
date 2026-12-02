// WeaselLLMStudio.cpp — LLM 设置+调试 二合一窗口（2026-11-16 用户指令：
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
//              可点开详情 + 灰字日志行，两块合一 2026-11-17) → 句子 CE 表
//              (180：2026-11-30 独立三列区) → 页脚。符号改名避开设置页同名：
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
// 模式（2026-11-30 用户定案：4 个互斥单选，取代 整句模式 复选 + N-gram 复选）：
//   0 字词 / 1 整句（基础） / 2 整句（ngram+LLM重排组句） / 3 整句（ngram+前缀自动选择）
#define IDC_MODE_WORD    1032
#define IDC_MODE_SENT    1033
#define IDC_MODE_NGRAM   1036
#define IDC_MODE_PREFIX  1037
#define IDC_DEBUG        1023
#define IDC_MAX_CAND     1024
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
  // 2026-11-19 随生产模型切 Qwen3-0.6B base 同步定案（研究 ctx*=20、0.6B k*=6）：
  int max_tokens = 20, cpu_cores = 4;
  bool sentence_mode = false;      // 整句模式：满覆盖候选进评分窗（2026-11-22 泛化
                                   // 自 two_code_sentence 两码整句满长规则）
  bool has_sentence_mode = false;  // 方案节里出现过新键（旧键兜底只在新键缺席时）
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
  int max_candidates = 12;   // 语义 = CE 预算 ce_budget（2026-11-26）
  bool debug_fusion = false;
  std::wstring model_path;  // 显示值（空 = 默认路径）
};
static Params g_p;
// 方案下拉的"已加载项"序号 + 抑制标志（2026-10-01：切换方案时若有未保存改动，
// 选"否"要把下拉拨回这一项且不再触发重读）
static std::wstring g_loaded_name;   // 当前已读入界面的方案文件名（切换取消时按名拨回）
static bool g_sel_guard = false;
static HWND g_hwnd;
static HWND g_ngram_help = NULL;   // （保留占位；2026-11-30 四模式后不再使用）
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
    else if (key == "ce_budget") p->max_candidates = atoi(val.c_str());
    else if (key == "max_candidates") p->max_candidates = 2 * atoi(val.c_str());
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
// 节内键序与插件版 installer\install_plugin.ps1 的 Get-LlmCfgLines /
// Update-LlmSection **逐字一致**：enabled / code_pattern / max_tokens /
// max_candidates / cpu_cores / sentence_mode / ngram_group /
// debug_fusion / model_path —— 两版方案配置节相同，仅组件行不同。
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
    else if (key == "ce_budget") g_p.max_candidates = atoi(val.c_str());
    else if (key == "max_candidates") g_p.max_candidates = 2 * atoi(val.c_str());
    else if (key == "cpu_cores") g_p.cpu_cores = atoi(val.c_str());
    else if (key == "debug_fusion") g_p.debug_fusion = (val == "true");
    else if (key == "model_path") g_p.model_path = utf8_to_wide(val);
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
  sprintf_s(buf, "  max_tokens: %d", g_p.max_tokens); sec.push_back(buf);
  sprintf_s(buf, "  ce_budget: %d", g_p.max_candidates); sec.push_back(buf);
  sprintf_s(buf, "  cpu_cores: %d", g_p.cpu_cores); sec.push_back(buf);
  sec.push_back(g_p.sentence_mode ? "  sentence_mode: true" : "  sentence_mode: false");
  // N-gram 组句候选（2026-11-24 起含前缀自动确认）：关整句模式恒 false，
  // 与 llm_filter 运行期 gate 双保险；旧键 prefix_confirm 不再写出。
  sec.push_back((g_p.sentence_mode && g_p.ngram_group)
                    ? "  ngram_group: true"
                    : "  ngram_group: false");
  // 前缀自动确认（2026-11-30 恢复独立键）：模式 3 显式 true，其余 false；
  // 显式写出便于老方案在保存后行为确定（缺键 = 跟随 ngram_group）。
  sec.push_back((g_p.sentence_mode && g_p.ngram_group && g_p.prefix_confirm)
                    ? "  prefix_confirm: true"
                    : "  prefix_confirm: false");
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
// 缺失原因原文（沙箱测试准备不了 391MB 真资产，提示分支需要确定性）。
// 万象引擎词典路径/体量（定义在下载区；此处先声明，状态检测要用）
static std::wstring wxdict_path();
static unsigned long long wxdict_min_bytes();

// 真实检测（不看测试钩子）：下载完成后的校验必须用这一份。
static bool ngram_assets_state_real(std::wstring* why) {
  std::wstring base = rime_user_dir();
  const wchar_t* gp = _wgetenv(L"RIME_LLM_NGRAM_PATH");
  const wchar_t* dp = _wgetenv(L"RIME_LLM_NGRAM_DICT");
  std::wstring gram = (gp && *gp)
                          ? gp
                          : (base + L"\\llm_ngram\\wanxiang-lts-zh-hans.gram");
  std::wstring ddir = (dp && *dp) ? dp : (base + L"\\llm_ngram\\dicts");
  unsigned long long sz = 0;
  if (!file_size(gram, &sz)) {
    if (why) *why = L"缺少组句模型：" + gram + L"（约 391 MB）";
    return false;
  }
  if (sz < 300000000ULL) {
    wchar_t mb[32];
    swprintf_s(mb, L"%llu", sz / 1000000ULL);
    if (why)
      *why = std::wstring(L"组句模型不完整（") + mb +
             L" MB，应为约 391 MB）：" + gram;
    return false;
  }
  const wchar_t* names[] = {L"zi",   L"jichu",  L"duoyin",
                            L"diming", L"mingren", L"yiren"};
  int have = 0;
  std::wstring miss;
  for (const wchar_t* n : names) {
    unsigned long long s2 = 0;
    if (file_size(ddir + L"\\" + n + L".dict.yaml", &s2)) {
      have++;
    } else {
      if (!miss.empty()) miss += L", ";
      miss += n;
      miss += L".dict.yaml";
    }
  }
  if (have < 6) {
    wchar_t cnt[16];
    swprintf_s(cnt, L"%d", have);
    if (why)
      *why = std::wstring(L"缺少词库（") + cnt + L"/6）：" + ddir + L"\\" + miss;
    return false;
  }
  // 2026-11-30：万象引擎词典也是资产的一部分（词库与 ngram 必须配套）。
  std::wstring wxd = wxdict_path();
  unsigned long long wsz = 0;
  if (!file_size(wxd, &wsz) || wsz < wxdict_min_bytes()) {
    if (why)
      *why = std::wstring(L"缺少万象引擎词典：") + wxd + L"（约 69 MB）";
    return false;
  }
  return true;
}

// 检测入口（带测试钩子）：LLM_INSTALLER_FAKE_NGRAM_FILE 内容 "ok" = 齐；
// 其它非空 = 缺失原因原文。生产不设该变量 → 走真实检测。
static bool ngram_assets_state(std::wstring* why) {
  const wchar_t* ff = _wgetenv(L"LLM_INSTALLER_FAKE_NGRAM_FILE");
  if (ff && *ff) {
    FILE* f = _wfopen(ff, L"rb");
    if (f) {
      std::string s;
      char buf[1024];
      size_t n;
      while ((n = fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
      fclose(f);
      s = trim(s);
      if (s == "ok") return true;
      if (!s.empty()) {
        if (why) *why = utf8_to_wide(s);
        return false;
      }
    }
  }
  return ngram_assets_state_real(why);
}
static std::wstring ngram_prompt(const std::wstring& why,
                                 const std::wstring& tail) {
  return why +
         L"\n\n缺失时 N-gram 组句会自动关闭（60 秒后重试），不影响其它功能。\n"
         L"可自动下载安装（万象 LTS 语言模型 + 词库 + 万象引擎词典，并自动把\n"
         L"luna_pinyin 的词典 patch 为 wanxiang），或把上面各项手动放到对应目录。\n\n" +
         tail;
}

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

// 方案是否需要"重建接入"（缺节 / 缺本版组件行 / 残留插件版组件行）
static bool schema_needs_rebuild(const std::vector<std::string>& lines, wchar_t* why) {
  bool has_sec = llm_section_start(lines) >= 0;
  bool has_filter = false, has_plugin = false;
  for (auto& ln : lines) {
    std::string t = trim(ln);
    if (t == "llm_filter" || t == "- llm_filter") has_filter = true;
    if (t.find("lua_processor@*llm_processor") != std::string::npos ||
        t.find("lua_filter@*llm_filter") != std::string::npos)
      has_plugin = true;
  }
  std::vector<std::wstring> parts;
  if (!has_sec) parts.push_back(L"无配置节");
  if (!has_filter) parts.push_back(L"缺 llm_filter 组件行");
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
  // N-gram 组句（2026-11-24）：开启但万象资产缺失 → 保存前确认（同模型口径，
  // 避免"勾了但没生效"静默）。开关时的提示在 on_ngram_toggle。
  if (g_p.sentence_mode && g_p.ngram_group) {
    std::wstring ngwhy;
    if (!ngram_assets_state(&ngwhy)) {
      std::wstring q = ngram_prompt(ngwhy, L"仍要保存吗？");
      if (MessageBoxW(g_hwnd, q.c_str(), L"N-gram 组句资产未就绪",
                      MB_YESNO | MB_ICONWARNING) != IDYES) {
        set_status(GetDlgItem(g_hwnd, IDC_STATUS),
                   L"已取消保存——先安装万象 N-gram 组句资产（模型 + 词库），再保存");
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
    if (!lines.empty() && !lines.back().empty()) lines.push_back("");
    std::vector<std::string> sec = build_llm_section();
    lines.insert(lines.end(), sec.begin(), sec.end());
    (void)removed;
  } else if (!update_llm_section(&lines)) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"[失败] 重写 llm_rerank 节失败：%s", path.c_str());
    log_error(L"[保存] update_llm_section 失败：%s", path.c_str());
    return;
  }
  if (!write_lines(path, had_bom, lines)) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"[失败] 写入方案失败：%s", path.c_str());
    log_error(L"[保存] 写入方案失败：%s", path.c_str());
    return;
  }
  g_file_stamp = file_stamp(path);
  load_schema_params();   // 回读：方案接入组状态行从"未接入"变"已加载"，界面与磁盘一致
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
  if (rd == 0)
    swprintf_s(fin, L"%s %s%s，部署完成（%lu 秒）——可以打字验证了", act,
               base_name(path), note, (unsigned long)rd_secs);
  else if (rd == 1)
    swprintf_s(fin, L"%s %s%s；部署仍在后台进行（通常 1 分钟内生效）——若长时间无效请托盘手动重新部署",
               act, base_name(path), note);
  else if (rd == 2 || rd == 3)
    swprintf_s(fin, L"%s%s；自动重新部署未完成——请手动重新部署：托盘小狼毫 → 重新部署",
               act, note);
  else
    swprintf_s(fin, L"%s %s%s（测试模式：未重新部署）", act, base_name(path), note);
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
  trigger_redeploy();
}

// ---- 控件读写 ----
// 整句模式锁定编码匹配（2026-11-22）：勾选 → 框固定 '.{2,}' 禁用；
// 取消 → 恢复勾选前的值可编辑（params_to_ui 读入路径显式设置框状态，
// 不依赖本事件——BM_SETCHECK 不发 BN_CLICKED，无联动循环）
static std::wstring g_pat_before_sent;
// 模式（2026-11-30）：4 互斥单选；句子模式锁定编码匹配 .{2,}（同旧勾选语义）
static const int kModeIds[4] = {IDC_MODE_WORD, IDC_MODE_SENT, IDC_MODE_NGRAM,
                                IDC_MODE_PREFIX};
static int g_dl_mode = 3;   // N-gram 资产下载成功后要回填的模式（2/3）

static int ui_mode() {
  for (int i = 0; i < 4; ++i)
    if (SendMessageW(GetDlgItem(g_hwnd, kModeIds[i]), BM_GETCHECK, 0, 0) ==
        BST_CHECKED)
      return i;
  return 0;
}
static void set_ui_mode(int m) {
  if (m < 0) m = 0;
  if (m > 3) m = 3;
  for (int i = 0; i < 4; ++i)
    SendMessageW(GetDlgItem(g_hwnd, kModeIds[i]), BM_SETCHECK,
                 i == m ? BST_CHECKED : BST_UNCHECKED, 0);
  EnableWindow(GetDlgItem(g_hwnd, IDC_CODE_PAT), m >= 1 ? FALSE : TRUE);
  if (m >= 1) SetDlgItemTextW(g_hwnd, IDC_CODE_PAT, L".{2,}");
}

static void start_ngram_download();   // 定义在下载区（g_dl_* 之后）
static bool dl_busy();

// 模式切换（2026-11-30）：句子模式锁编码匹配；模式 2/3 需要万象资产，缺失
// 时询问安装——先退回「整句（基础）」，下载校验全部成功才回填所选模式。
static void on_mode_click() {
  int m = ui_mode();
  HWND pat = GetDlgItem(g_hwnd, IDC_CODE_PAT);
  if (m >= 1) {
    if (g_pat_before_sent.empty()) {
      wchar_t buf[512] = {0};
      GetDlgItemTextW(g_hwnd, IDC_CODE_PAT, buf, 512);
      if (buf[0] && wcscmp(buf, L".{2,}") != 0) g_pat_before_sent = buf;
    }
    SetDlgItemTextW(g_hwnd, IDC_CODE_PAT, L".{2,}");
    EnableWindow(pat, FALSE);
  } else {
    EnableWindow(pat, TRUE);
    if (!g_pat_before_sent.empty()) {
      SetDlgItemTextW(g_hwnd, IDC_CODE_PAT, g_pat_before_sent.c_str());
      g_pat_before_sent.clear();
    }
    return;
  }
  if (m < 2) return;
  std::wstring why;
  if (ngram_assets_state(&why)) return;   // 已就绪
  std::wstring q = ngram_prompt(
      why, L"是否现在下载安装（约 421 MB，来源 GitHub）？下载成功后该模式才会生效。");
  int ans = MessageBoxW(g_hwnd, q.c_str(), L"N-gram 组句资产未就绪",
                        MB_YESNO | MB_ICONQUESTION);
  if (ans != IDYES) {
    set_ui_mode(1);   // 未安装：退回整句（基础）
    return;
  }
  if (dl_busy()) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"已有下载在进行中，请等它完成后再装 N-gram 资产");
    set_ui_mode(1);
    return;
  }
  g_dl_mode = m;
  set_ui_mode(1);   // 下载期间先回整句（成功后再回填所选模式）
  EnableWindow(GetDlgItem(g_hwnd, kModeIds[2]), FALSE);
  EnableWindow(GetDlgItem(g_hwnd, kModeIds[3]), FALSE);
  start_ngram_download();
}

static void ui_to_params() {
  g_p.enabled = SendMessageW(GetDlgItem(g_hwnd, IDC_ENABLED), BM_GETCHECK, 0, 0) == BST_CHECKED;
  g_p.debug_fusion = SendMessageW(GetDlgItem(g_hwnd, IDC_DEBUG), BM_GETCHECK, 0, 0) == BST_CHECKED;
  wchar_t buf[512];
  struct { int id; int* v; } ints[] = {
      {IDC_MAX_TOK, &g_p.max_tokens},
      {IDC_CORES, &g_p.cpu_cores},
      {IDC_MAX_CAND, &g_p.max_candidates}};
  for (auto& r : ints) {
    GetDlgItemTextW(g_hwnd, r.id, buf, 64);
    *r.v = (int)wcstol(buf, NULL, 10);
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
  int mode = ui_mode();
  g_p.sentence_mode = (mode >= 1);
  // 整句模式锁定编码匹配（2026-11-22）：模式 ≥1 时恒 '.{2,}'
  if (g_p.sentence_mode) g_p.code_pattern = ".{2,}";
  // 模式映射（2026-11-30）：2 = 组句（LLM 重排）不确认；3 = 组句 + 前缀确认
  g_p.ngram_group = (mode >= 2);
  g_p.prefix_confirm = (mode == 3);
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
  const int ids[] = {IDC_MODEL,   IDC_CODE_PAT, IDC_MAX_TOK, IDC_MAX_CAND,
                     IDC_CORES};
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
  SetDlgItemTextW(g_hwnd, IDC_MODEL, shown_model().c_str());
  // 整句模式锁定编码匹配显示（2026-11-22）：勾选 → 框固定 '.{2,}' 禁用；
  // 未勾选 → 方案值可编辑（勾选前的原值记在 g_pat_before_sent 供恢复）
  SetDlgItemTextW(g_hwnd, IDC_CODE_PAT,
                  g_p.sentence_mode ? L".{2,}"
                                    : utf8_to_wide(g_p.code_pattern).c_str());
  EnableWindow(GetDlgItem(g_hwnd, IDC_CODE_PAT),
               g_p.sentence_mode ? FALSE : TRUE);
  wchar_t buf[64];
  struct { int id; int v; } rows[] = {
      {IDC_MAX_TOK, g_p.max_tokens},
      {IDC_CORES, g_p.cpu_cores},       {IDC_MAX_CAND, g_p.max_candidates}};
  for (auto& r : rows) {
    swprintf_s(buf, L"%d", r.v);
    SetDlgItemTextW(g_hwnd, r.id, buf);
  }
  int m = !g_p.sentence_mode ? 0
          : (!g_p.ngram_group ? 1 : (g_p.prefix_confirm ? 3 : 2));
  set_ui_mode(m);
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
static HWND mk_help(int x, int y, const wchar_t* tip);  // 「?」徽标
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
    L"GGUF 模型文件路径（留空 = 用户文件夹里的默认名）。\n"
    L"下拉列出用户文件夹与本机 gguf_models 下的模型；\n"
    L"换模型保存后会自动卸载并重载。";
static const wchar_t* const TIP_BROWSE = L"浏览…：选择 .gguf 模型文件。";
static const wchar_t* const TIP_DOWNLOAD =
    L"下载模型：ModelScope 直连断点续传（curl -C -），落点 = 左边的模型路径框\n"
    L"（留空 = 用户文件夹里的默认名 chime12l-q4km.gguf）。\n"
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
    L"整句模式开启时本项固定为 .{2,}（输入框锁定）。";
static const wchar_t* const TIP_MAX_TOK =
    L"上文长度上限：取光标前多少个 token 作为重排依据（默认 20）。\n"
    L"越大越准，但每次都更慢。";
static const wchar_t* const TIP_MAX_CAND =
    L"每次按键参与 LLM 打分的候选数上限（默认 6）。\n"
    L"一般不用改——调大更准但更慢。";
static const wchar_t* const TIP_CORES =
    L"推理用的 CPU 线程数（默认 4）。不要超过本机物理核；\n"
    L"点右边的『实测线程数』可实测本机 4~8 线程的最优值。";
// 线程数实测（2026-10-01 用户定案：起点 4 / 终点 8；不足 5 线程不实测）——
// 文案与插件版 $tipBench **逐字一致**
static const wchar_t* const TIP_BENCH =
    L"线程数实测：加载本机模型实测 4~8 线程的推理延迟，给出推荐值\n"
    L"（t_cand = 当前「候选数」个 3-token 候选的候选段延迟，预填充不计；\n"
    L"取最优 × 1.05 以内最快的线程数，且不超过物理核）。\n"
    L"本机不足 5 线程时不做实测，直接取最大线程数。\n"
    L"约 30 秒；实测期间请勿打字（后台负载会让延迟失真）。";
// TIP_BETA 已删（2026-11-05：用户词频权重 β 退出用户配置面 → FREQ_BETA=12 内置
// 常数，与 τ 同待遇——用户没有标定能力；方案残留旧行保存时剥除）
// TIP_ELW 已删（2026-11-07：预期词长权重 elw 退役 → 布尔开关）
static const wchar_t* const TIP_TCS =
    L"整句模式 sentence_mode（默认关闭）。\n"
    L"开启后：只有覆盖整个活动段（音节数与编码一致）的候选进\n"
    L"LLM 评分窗——全拼/简拼整句的满覆盖候选优先，部分编码对应的\n"
    L"候选保持引擎序排后；两码一字方案（双拼/五笔/郑码）下与旧\n"
    L"「词长==⌊码长/2⌋」效果一致。\n"
    L"开启后编码匹配固定为 .{2,}（2 码起参与重排，输入框锁定）。\n"
    L"取代 two_code_sentence 两码整句（2026-11-22）。";
static const wchar_t* const TIP_NGRAM =
    L"N-gram 组句候选 ngram_group（默认关闭；只在整句模式开启、方案输出简体时生效）。\n"
    L"用万象 LTS 语言模型 + 词库生成整句候选（top-20），候选窗只显示首选 1 条。\n"
    L"**本开关同时包含「前缀自动确认」**（2026-11-24 合并：确认信号只有组句前导词一条来源）：\n"
    L"组句前导词概率 ≥0.95、且该词就是窗口融合序第 1 名（span/文本一致；确认后剩余 ≥2 音节，\n"
    L"单字前导词例外 ≥1）时，下一次按键/刷新自动把它选入组合区（截段重译剩余码，不上屏）；\n"
    L"误确认按退格即可回退。无上文时按词频序判同一条规则。\n"
    L"需要资产：用户文件夹\\llm_ngram\\wanxiang-lts-zh-hans.gram（约 391 MB）\n"
    L"+ llm_ngram\\dicts\\（六个词库）+ wanxiang.dict.yaml（万象引擎词典，约 69 MB，\n"
    L"并自动把 luna_pinyin 的 translator/dictionary patch 为 wanxiang——词库与 ngram\n"
    L"必须配套）；缺失时自动关闭（60 秒后重试），不影响其它功能。";
static const wchar_t* const TIP_MODE =
    L"模式（互斥单选；2026-11-30 定案）：\n"
    L"· 字词：只对单个词做 LLM 3-token 重排（默认）。\n"
    L"· 整句（基础）：满覆盖候选进评分窗，编码匹配固定 .{2,}。\n"
    L"· 整句（ngram+LLM重排组句）：启用万象 N-gram 组句，组句候选按整句\n"
    L"  CE 选优置顶（句子模式每键多一次批 forward，p50 约 +25~50ms）；\n"
    L"  不做前缀自动确认。\n"
    L"· 整句（ngram+前缀自动选择）：启用万象 N-gram 组句 + 前缀自动确认\n"
    L"  （组句前导词高置信且为窗口融合序首页 → 下一键自动选入组合区）；\n"
    L"  本档**不计算句子 CE**（显示仍 ngram 序首选）。两档在合并验证前分开。\n"
    L"N-gram 两档需要万象资产（用户文件夹\\llm_ngram\\，约 421 MB）。";
static const wchar_t* const TIP_DEBUG =
    L"诊断日志：开启后每次重排都往用户文件夹的 llm_rerank\\<方案> 子目录写\n"
    L"rime_llm_debug.txt（逐候选 CE / 词频 / 词长与名次变化；语料/账本/CE 偏置表\n"
    L"同目录，按方案隔离）。排障用，平时关闭。\n"
    L"实时调试窗口：插件版随『复制文件』装到 Rime 用户文件夹\n"
    L"llm_rerank\\viewer\\open_debug_window.bat；源码版走托盘「LLM 设置+调试」。";
static const wchar_t* const TIP_SAVE =
    L"把上面的参数写进选中方案文件的 llm_rerank 配置节（键名与该节里相同），\n"
    L"随后自动触发重新部署——部署完成即生效（配置在方案里，不再有全局文件）。\n"
    L"方案还没接入（缺配置节 / 缺组件行 / 残留插件版组件行）时，\n"
    L"本按钮会先剥净再补齐组件行 + 写入配置节（原「接入 LLM」已并入这里）。";
static const wchar_t* const TIP_CLOSE = L"关闭窗口（不保存未保存的改动）。";

// 一行 = 标签 + 输入框 + 行末「?」徽标（全界面共用一个标签列宽与徽标列）
static void row_input(int& y, int label_w, const wchar_t* label, int id,
                      int box_w, DWORD style, const wchar_t* tip, int hx) {
  mk(1, label, 0, ts(24), y + ts(3), label_w + ts(4), ts(20), 0);
  HWND e = mk(2, L"", WS_BORDER | WS_TABSTOP | style, ts(24) + label_w + ts(10),
              y, ts(box_w), ts(22), id);
  tip_add(e, tip);
  mk_help(hx, y + ts(2), tip);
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
    mk_help(HX, y + ts(2), TIP_MODEL);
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
    row_input(y, tw(L"编码匹配:", g_font), L"编码匹配:", IDC_CODE_PAT, 240, 0,
              TIP_CODE_PAT, HX);
    // 模式（2026-11-30 用户定案）：4 个互斥单选按钮（圆圈，选中带点），
    // 取代旧的「整句模式 + N-gram 组句候选」两个复选框。标签较长，排两行：
    //   行1 = 字词 / 整句（基础）；行2 = 两个 ngram 档。
    {
      const wchar_t* mtxt[4] = {
          L"字词", L"整句（基础）",
          L"整句（ngram+LLM重排组句）",
          L"整句（ngram+前缀自动选择）"};
      int mx = PAD + ts(12);
      mk(1, L"模式:", 0, mx, y + ts(3), ts(44), ts(20), 0);
      mx += ts(48);
      const int rx = mx;             // 行2 与行1 首项对齐
      for (int i = 0; i < 2; ++i) {
        int w = tw(mtxt[i], g_font) + ts(26);
        DWORD st = BS_AUTORADIOBUTTON | WS_TABSTOP | (i == 0 ? WS_GROUP : 0);
        HWND rb = mk(0, mtxt[i], st, mx, y + ts(2), w, ts(22), kModeIds[i]);
        tip_add(rb, TIP_MODE);
        mx += w + ts(10);
      }
      int mx2 = rx;
      for (int i = 2; i < 4; ++i) {
        int w = tw(mtxt[i], g_font) + ts(26);
        HWND rb = mk(0, mtxt[i], BS_AUTORADIOBUTTON | WS_TABSTOP, mx2,
                     y + ts(28), w, ts(22), kModeIds[i]);
        tip_add(rb, TIP_MODE);
        mx2 += w + ts(10);
      }
    }
    mk_help(HX, y + ts(4), TIP_MODE);
    y += ts(56);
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
        {L"上文 token 上限:", IDC_MAX_TOK, TIP_MAX_TOK},
        {L"CE 预算:", IDC_MAX_CAND, TIP_MAX_CAND},
        {L"CPU 线程数:", IDC_CORES, TIP_CORES}};
    int lw = 0;
    for (int i = 0; i < 3; ++i) {
      int w = tw(rows[i].label, g_font);
      if (w > lw) lw = w;
    }
    int gy = y; y += ts(26);
    for (int i = 0; i < 3; ++i) {
      int row_y = y;
      row_input(y, lw, rows[i].label, rows[i].id, 64, ES_NUMBER, rows[i].tip, HX);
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
static HWND mk_help(int x, int y, const wchar_t* tip) {
  HWND c = CreateWindowW(L"STATIC", L"?",
                         WS_CHILD | WS_VISIBLE | SS_OWNERDRAW | SS_NOTIFY, x + g_cfg_x, y + g_cfg_y,
                         ts(18), ts(18), g_hwnd, NULL, NULL, NULL);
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
// 万象 N-gram 组句资产（2026-11-24 用户定案：开关里确认后直接下载安装）：
// 官方 release —— LTS 语法模型 + nightly 词库包。env 覆盖镜像/测试：
// RIME_LLM_NGRAM_URL / RIME_LLM_NGRAM_DICTS_URL。
static const wchar_t* const kGramUrl =
    L"https://github.com/amzxyz/RIME-LMDG/releases/download/LTS/wanxiang-lts-zh-hans.gram";
static const wchar_t* const kDictsUrl =
    L"https://github.com/amzxyz/RIME-LMDG/releases/download/dict-nightly/dicts.zip";
static const unsigned long long kGramBytes = 390786092ULL;   // LTS 资产精确体量
static const unsigned long long kDictsMinBytes = 10000000ULL;  // nightly 体量浮动，只设下限
// 万象引擎词典（2026-11-30 用户定案：万象词库与万象 ngram 必须配套使用）：
// 无声调合并词库（19 分卷 → 1.7M 词条），装到用户文件夹根并把方案 patch 到
// translator/dictionary: wanxiang（与本机手工补丁同法）。
static const wchar_t* const kWxDictUrl =
    L"https://github.com/zhanghaozhecn/rime-llm-ime/releases/download/wanxiang-dict-20261130/wanxiang.dict.yaml";
static const unsigned long long kWxDictBytes = 69480838ULL;   // 归档资产精确体量
static unsigned long long wxdict_min_bytes() {
  const wchar_t* v = _wgetenv(L"RIME_LLM_WANXIANG_MIN_BYTES");
  return (v && *v) ? _wcstoui64(v, NULL, 10) : kWxDictBytes;
}
static std::wstring wxdict_path() {
  const wchar_t* p = _wgetenv(L"RIME_LLM_WANXIANG_PATH");
  if (p && *p) return std::wstring(p);
  std::wstring u = rime_user_dir();
  return u.empty() ? std::wstring(L"wanxiang.dict.yaml")
                   : (u + L"\\wanxiang.dict.yaml");
}
// 词库包下限可被测试/镜像覆盖（生产 10MB；沙箱测试用小 zip）
static unsigned long long dicts_min_bytes() {
  const wchar_t* v = _wgetenv(L"RIME_LLM_NGRAM_DICTS_MIN_BYTES");
  return (v && *v) ? _wcstoui64(v, NULL, 10) : kDictsMinBytes;
}
static HANDLE g_dl_proc = NULL;
static std::wstring g_dl_tmp, g_dl_target;
// 下载任务类型（2026-11-24）：模型 = 单步；N-gram = gram → dicts.zip → 解压 →
// 万象引擎词典 → 写方案补丁 → 校验
enum DlJob { DL_JOB_MODEL = 0, DL_JOB_GRAM, DL_JOB_DICTS, DL_JOB_UNZIP, DL_JOB_WXDICT };
static DlJob g_dl_job = DL_JOB_MODEL;
static std::wstring g_ngram_base, g_ngram_gram, g_ngram_ddir, g_ngram_zip;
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

// ---- N-gram 资产路径与校验（2026-11-24：开关里下载安装）----
static std::wstring ngram_env_or(const wchar_t* name, const wchar_t* def) {
  const wchar_t* v = _wgetenv(name);
  return (v && *v) ? std::wstring(v) : std::wstring(def);
}
static std::wstring ngram_base_dir() {
  const wchar_t* p = _wgetenv(L"RIME_LLM_NGRAM_PATH");
  if (p && *p) {
    std::wstring g = p;
    size_t s = g.find_last_of(L"\\/");
    return s == std::wstring::npos ? std::wstring(L".") : g.substr(0, s);
  }
  std::wstring u = rime_user_dir();
  return u.empty() ? std::wstring(L"llm_ngram") : (u + L"\\llm_ngram");
}
static std::wstring ngram_gram_path() {
  const wchar_t* p = _wgetenv(L"RIME_LLM_NGRAM_PATH");
  if (p && *p) return std::wstring(p);
  return ngram_base_dir() + L"\\wanxiang-lts-zh-hans.gram";
}
static std::wstring ngram_dict_dir() {
  const wchar_t* p = _wgetenv(L"RIME_LLM_NGRAM_DICT");
  if (p && *p) return std::wstring(p);
  return ngram_base_dir() + L"\\dicts";
}
static bool ngram_dicts_ok(const std::wstring& ddir) {
  const wchar_t* names[] = {L"zi",    L"jichu",  L"duoyin",
                            L"diming", L"mingren", L"yiren"};
  for (const wchar_t* n : names) {
    unsigned long long sz = 0;
    if (!file_size(ddir + L"\\" + n + L".dict.yaml", &sz) || sz == 0) return false;
  }
  return true;
}
// 词库包若带一层子目录（dicts\zi.dict.yaml），把该子目录的文件平移到根——
// 运行期只认 <dicts>\zi.dict.yaml 这一层。
static void flatten_ngram_dicts(const std::wstring& ddir) {
  if (ngram_dicts_ok(ddir)) return;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((ddir + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
      continue;
    std::wstring sub = ddir + L"\\" + fd.cFileName;
    unsigned long long dummy = 0;
    if (!file_size(sub + L"\\zi.dict.yaml", &dummy)) continue;
    WIN32_FIND_DATAW f2;
    HANDLE h2 = FindFirstFileW((sub + L"\\*").c_str(), &f2);
    if (h2 != INVALID_HANDLE_VALUE) {
      do {
        if (f2.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        MoveFileExW((sub + L"\\" + f2.cFileName).c_str(),
                    (ddir + L"\\" + f2.cFileName).c_str(),
                    MOVEFILE_REPLACE_EXISTING);
      } while (FindNextFileW(h2, &f2));
      FindClose(h2);
    }
    break;
  } while (FindNextFileW(h, &fd));
  FindClose(h);
}
// 2026-11-30：万象词库与万象 ngram 必须配套——下载完成后给 luna_pinyin 打
// `patch: translator/dictionary: wanxiang`（与本机手工补丁同法）。保留文件
// 原有内容/BOM，行尾 CRLF（write_lines 口径）；已指向 wanxiang 则幂等返回。
static bool apply_wanxiang_dict_patch(std::wstring* err) {
  std::wstring dir = rime_user_dir();
  if (dir.empty()) {
    if (err) *err = L"APPDATA 缺失";
    return false;
  }
  std::wstring path = dir + L"\\luna_pinyin.custom.yaml";
  bool bom = false;
  std::vector<std::string> lines;
  if (!read_lines(path, &bom, &lines)) {
    lines.clear();
    bom = false;
  }
  // 已有 translator/dictionary 行：是 wanxiang → 幂等；其它值 → 原位替换
  for (auto& ln : lines) {
    size_t i = ln.find("translator/dictionary:");
    if (i == std::string::npos) continue;
    std::string v = ln.substr(i + 22);
    size_t a = v.find_first_not_of(" \t\"'");
    size_t b = v.find_last_not_of(" \t\"'\r");
    v = (a == std::string::npos) ? "" : v.substr(a, b - a + 1);
    if (v == "wanxiang") return true;
    ln = ln.substr(0, i) + "translator/dictionary: wanxiang";
    return write_lines(path, bom, lines);
  }
  // 找顶层 `patch:`，插到该块末尾（块内最后一行的下一行）
  int patch_idx = -1;
  for (size_t k = 0; k < lines.size(); k++) {
    if (lines[k].compare(0, 6, "patch:") == 0) patch_idx = (int)k;
  }
  if (patch_idx >= 0) {
    size_t end = lines.size();
    for (size_t k = (size_t)patch_idx + 1; k < lines.size(); k++) {
      if (!lines[k].empty() && lines[k][0] != ' ' && lines[k][0] != '\t') {
        end = k;
        break;
      }
    }
    lines.insert(lines.begin() + (ptrdiff_t)end,
                 "  translator/dictionary: wanxiang");
    return write_lines(path, bom, lines);
  }
  if (!lines.empty() && !lines.back().empty()) lines.push_back("");
  lines.push_back("patch:");
  lines.push_back("  translator/dictionary: wanxiang");
  return write_lines(path, bom, lines);
}

// 全部资产（gram + dicts + 万象引擎词典 + 方案补丁）就绪后的统一收尾：
// 只有校验通过才把模式回填为所选档（2026-11-24 用户定案）。
static void finish_ngram_install() {
  g_dl_job = DL_JOB_MODEL;
  EnableWindow(GetDlgItem(g_hwnd, kModeIds[2]), TRUE);
  EnableWindow(GetDlgItem(g_hwnd, kModeIds[3]), TRUE);
  std::wstring why2;
  if (ngram_assets_state_real(&why2)) {
    set_ui_mode(g_dl_mode);
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"N-gram 组句资产 + 万象引擎词典安装完成——模式已回填，"
               L"点『保存并生效』启用（会重新部署编译词库）");
    log_error(L"[N-gram 下载] 完成：%s / %s / %s", g_ngram_gram.c_str(),
              g_ngram_ddir.c_str(), wxdict_path().c_str());
  } else {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"[失败] N-gram 资产安装后校验未通过：%s", why2.c_str());
    log_error(L"[N-gram 下载] 校验未通过：%s", why2.c_str());
  }
}

static void start_ngram_step(DlJob job);   // 定义在下方（launch_child 之后）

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
  if (g_dl_job == DL_JOB_MODEL) {
    model_download_finish(ok, code);
    return;
  }
  // N-gram 资产（多步）：任何一步失败 → 保持开关关、恢复可点、提示原因
  auto fail = [&](const std::wstring& why) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"[失败] %s", why.c_str());
    log_error(L"[N-gram 下载] %s", why.c_str());
    g_dl_job = DL_JOB_MODEL;
    EnableWindow(GetDlgItem(g_hwnd, kModeIds[2]), TRUE);
    EnableWindow(GetDlgItem(g_hwnd, kModeIds[3]), TRUE);
  };
  if (g_dl_job == DL_JOB_UNZIP) {
    if (!ok) {
      fail(L"词库包解压失败（退出码 " + std::to_wstring(code) + L"）——可手动解压到 " +
           g_ngram_ddir);
      return;
    }
    flatten_ngram_dicts(g_ngram_ddir);
    DeleteFileW(g_ngram_zip.c_str());
    // 2026-11-30：词库与万象 ngram 必须配套——继续装万象引擎词典并写方案补丁
    start_ngram_step(DL_JOB_WXDICT);
    return;
  }
  if (g_dl_job == DL_JOB_WXDICT) {
    if (!ok) {
      fail(L"万象引擎词典下载失败（curl 退出码 " + std::to_wstring(code) +
           L"）——分片已保留，重试可续传");
      return;
    }
    unsigned long long wsz = file_size_ull(g_dl_tmp);
    if (wsz < wxdict_min_bytes()) {
      fail(L"万象引擎词典体量异常（" + std::to_wstring(wsz / 1000000ULL) +
           L" MB，应为约 69 MB）——分片已保留，重试可续传");
      return;
    }
    if (!MoveFileExW(g_dl_tmp.c_str(), g_dl_target.c_str(),
                     MOVEFILE_REPLACE_EXISTING)) {
      fail(L"万象引擎词典转正失败（可能被占用），分片保留可重试");
      return;
    }
    log_error(L"[N-gram 下载] 万象引擎词典完成：%s（%llu 字节）",
              g_dl_target.c_str(), wsz);
    std::wstring perr;
    if (!apply_wanxiang_dict_patch(&perr)) {
      fail(L"万象词典已安装，但方案补丁写入失败：" + perr);
      return;
    }
    finish_ngram_install();
    return;
  }
  if (!ok) {
    fail(L"下载失败（curl 退出码 " + std::to_wstring(code) +
         L"）——分片已保留，重试可续传");
    return;
  }
  unsigned long long sz = file_size_ull(g_dl_tmp);
  if (g_dl_job == DL_JOB_GRAM) {
    if (sz != kGramBytes) {
      fail(L"语法模型体量不符（" + std::to_wstring(sz / 1000000ULL) +
           L" MB，应为 391 MB）——分片已保留，重试可续传");
      return;
    }
    if (!MoveFileExW(g_dl_tmp.c_str(), g_dl_target.c_str(),
                     MOVEFILE_REPLACE_EXISTING)) {
      fail(L"语法模型转正失败（可能被占用），分片保留可重试");
      return;
    }
    log_error(L"[N-gram 下载] 语法模型完成：%s（%llu 字节）", g_dl_target.c_str(), sz);
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"语法模型下载完成——继续下载词库包…");
    start_ngram_step(DL_JOB_DICTS);
  } else if (g_dl_job == DL_JOB_DICTS) {
    if (sz < dicts_min_bytes()) {
      fail(L"词库包体量异常（" + std::to_wstring(sz / 1000000ULL) +
           L" MB）——分片已保留，重试可续传");
      return;
    }
    if (!MoveFileExW(g_dl_tmp.c_str(), g_dl_target.c_str(),
                     MOVEFILE_REPLACE_EXISTING)) {
      fail(L"词库包转正失败（可能被占用），分片保留可重试");
      return;
    }
    log_error(L"[N-gram 下载] 词库包完成：%s（%llu 字节）", g_dl_target.c_str(), sz);
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"词库包下载完成——正在解压…");
    start_ngram_step(DL_JOB_UNZIP);
  }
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
  g_dl_job = DL_JOB_MODEL;   // 2026-11-24：N-gram 多步任务后回到模型单步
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
  if (g_dl_job == DL_JOB_UNZIP) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"正在解压词库包…");
    return;
  }
  unsigned long long expected = (g_dl_job == DL_JOB_GRAM)  ? kGramBytes
                                : (g_dl_job == DL_JOB_DICTS) ? 30000000ULL
                                                             : kModelExpectedBytes;
  unsigned long long got = file_size_ull(g_dl_tmp);
  int pct = expected ? (int)((got * 100) / expected) : 0;
  if (pct > 99) pct = 99;
  if (g_dl_job == DL_JOB_MODEL) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"下载中… %llu MB / 145 MB（%d%%）——目标 %s", mb_of(got), pct,
               g_dl_target.c_str());
  } else {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"下载中… %llu MB / %llu MB（%d%%）——目标 %s", mb_of(got),
               mb_of(expected), pct, g_dl_target.c_str());
  }
}

// ---- N-gram 资产下载执行（2026-11-24）：gram → dicts.zip → tar 解压 ----
static bool dl_busy() { return g_dl_proc != NULL; }

static bool launch_child(const std::wstring& cmd, DlJob job) {
  std::vector<wchar_t> cl(cmd.begin(), cmd.end());
  cl.push_back(0);
  STARTUPINFOW si = {sizeof(si)};
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION pi;
  if (!CreateProcessW(NULL, cl.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL,
                      NULL, &si, &pi))
    return false;
  CloseHandle(pi.hThread);
  g_dl_proc = pi.hProcess;
  g_dl_job = job;
  write_dl_pid(pi.dwProcessId);
  SetTimer(g_hwnd, DL_TIMER_ID, 700, NULL);
  return true;
}

static void start_ngram_step(DlJob job) {
  if (job == DL_JOB_WXDICT) {
    // 2026-11-30：万象引擎词典（词库与 ngram 必须配套）。已有完整文件 →
    // 只补方案补丁；否则断点续传下载。
    g_dl_target = wxdict_path();
    if (file_size_ull(g_dl_target) >= wxdict_min_bytes()) {
      std::wstring perr;
      if (!apply_wanxiang_dict_patch(&perr)) {
        g_dl_job = DL_JOB_MODEL;
        EnableWindow(GetDlgItem(g_hwnd, kModeIds[2]), TRUE);
        EnableWindow(GetDlgItem(g_hwnd, kModeIds[3]), TRUE);
        set_status(GetDlgItem(g_hwnd, IDC_STATUS),
                   L"[失败] 万象方案补丁写入失败：%s", perr.c_str());
        return;
      }
      finish_ngram_install();
      return;
    }
    std::wstring url = ngram_env_or(L"RIME_LLM_WANXIANG_URL", kWxDictUrl);
    g_dl_tmp = g_dl_target + L".download";
    kill_stale_curl(g_dl_tmp);
    std::wstring cmd = L"curl.exe -L -C - -s -S --retry 3 --retry-delay 2 -o \"" +
                       g_dl_tmp + L"\" \"" + url + L"\"";
    if (!launch_child(cmd, DL_JOB_WXDICT)) {
      g_dl_job = DL_JOB_MODEL;
      EnableWindow(GetDlgItem(g_hwnd, kModeIds[2]), TRUE);
      EnableWindow(GetDlgItem(g_hwnd, kModeIds[3]), TRUE);
      set_status(GetDlgItem(g_hwnd, IDC_STATUS),
                 L"[失败] 无法启动 curl.exe——可手动下载：%s", kWxDictUrl);
      return;
    }
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"开始下载万象引擎词典（约 69 MB）→ %s", g_dl_target.c_str());
    return;
  }
  if (job == DL_JOB_DICTS) {
    std::wstring durl = ngram_env_or(L"RIME_LLM_NGRAM_DICTS_URL", kDictsUrl);
    g_dl_target = g_ngram_zip;
    g_dl_tmp = g_ngram_zip + L".download";
    kill_stale_curl(g_dl_tmp);
    std::wstring cmd = L"curl.exe -L -C - -s -S --retry 3 --retry-delay 2 -o \"" +
                       g_dl_tmp + L"\" \"" + durl + L"\"";
    if (!launch_child(cmd, DL_JOB_DICTS)) {
      g_dl_job = DL_JOB_MODEL;
      EnableWindow(GetDlgItem(g_hwnd, kModeIds[2]), TRUE);
      EnableWindow(GetDlgItem(g_hwnd, kModeIds[3]), TRUE);
      set_status(GetDlgItem(g_hwnd, IDC_STATUS),
                 L"[失败] 无法启动 curl.exe——可手动下载：%s", kDictsUrl);
      return;
    }
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"开始下载词库包 → %s（断点续传）", g_dl_target.c_str());
    return;
  }
  if (job == DL_JOB_UNZIP) {
    wchar_t sys[MAX_PATH] = L"";
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring tar = std::wstring(sys) + L"\\tar.exe";
    if (file_size_ull(tar) == 0) {
      g_dl_job = DL_JOB_MODEL;
      EnableWindow(GetDlgItem(g_hwnd, kModeIds[2]), TRUE);
      EnableWindow(GetDlgItem(g_hwnd, kModeIds[3]), TRUE);
      set_status(GetDlgItem(g_hwnd, IDC_STATUS),
                 L"[失败] 系统缺少 tar.exe（Win10 1803+ 自带）——请手动把 %s 解压到 %s",
                 g_ngram_zip.c_str(), g_ngram_ddir.c_str());
      return;
    }
    g_dl_tmp.clear();   // 解压无分片
    std::wstring cmd = L"\"" + tar + L"\" -xf \"" + g_ngram_zip + L"\" -C \"" +
                       g_ngram_ddir + L"\"";
    if (!launch_child(cmd, DL_JOB_UNZIP)) {
      g_dl_job = DL_JOB_MODEL;
      EnableWindow(GetDlgItem(g_hwnd, kModeIds[2]), TRUE);
      EnableWindow(GetDlgItem(g_hwnd, kModeIds[3]), TRUE);
      set_status(GetDlgItem(g_hwnd, IDC_STATUS),
                 L"[失败] 无法启动解压（tar.exe）——可手动解压 %s 到 %s",
                 g_ngram_zip.c_str(), g_ngram_ddir.c_str());
      return;
    }
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"正在解压词库包…");
  }
}

static void start_ngram_download() {
  g_ngram_base = ngram_base_dir();
  g_ngram_gram = ngram_gram_path();
  g_ngram_ddir = ngram_dict_dir();
  g_ngram_zip = g_ngram_base + L"\\dicts.zip";
  CreateDirectoryW(g_ngram_base.c_str(), NULL);
  CreateDirectoryW(g_ngram_ddir.c_str(), NULL);
  unsigned long long sz = 0;
  if (file_size(g_ngram_gram, &sz) && sz == kGramBytes) {
    // 语法模型已就绪 → 从词库步开始（zip 已有 ≥ 下限则直接解压）
    unsigned long long zsz = 0;
    if (file_size(g_ngram_zip, &zsz) && zsz >= dicts_min_bytes())
      start_ngram_step(DL_JOB_UNZIP);
    else
      start_ngram_step(DL_JOB_DICTS);
    return;
  }
  std::wstring gurl = ngram_env_or(L"RIME_LLM_NGRAM_URL", kGramUrl);
  g_dl_target = g_ngram_gram;
  g_dl_tmp = g_ngram_gram + L".download";
  kill_stale_curl(g_dl_tmp);
  std::wstring cmd = L"curl.exe -L -C - -s -S --retry 3 --retry-delay 2 -o \"" +
                     g_dl_tmp + L"\" \"" + gurl + L"\"";
  if (!launch_child(cmd, DL_JOB_GRAM)) {
    g_dl_job = DL_JOB_MODEL;
    EnableWindow(GetDlgItem(g_hwnd, kModeIds[2]), TRUE);
    EnableWindow(GetDlgItem(g_hwnd, kModeIds[3]), TRUE);
    set_status(GetDlgItem(g_hwnd, IDC_STATUS),
               L"[失败] 无法启动 curl.exe（Win10 1803+ 自带）——可手动下载：%s",
               kGramUrl);
    return;
  }
  set_status(GetDlgItem(g_hwnd, IDC_STATUS),
             L"开始下载 N-gram 语法模型（约 391 MB）→ %s", g_dl_target.c_str());
}

// ── 线程数实测（2026-10-01 用户定案：起点 4 / 终点 8；2026-11-19 口径改 t_cand）
// 与插件版逐字同源：起 bench_threads.exe（与本程序同目录）子进程，读它逐行
// flush 的结果文件做进度，结束时弹框给表 + 推荐值，选"是"回填 CPU 线程数输入框
// （不落盘——仍要点『保存并生效』）。**t_cand = 当前「参与打分的候选数」
// 个 3-token 候选的候选段延迟**（`--cands`，预填充不计），与生产口径一致。
// 推荐规则本体在 bench_threads.exe 的 `[RESULT]` 行内，两版 GUI 都只做
// 「起进程 → 读结果 → 回填」，规则不会两处漂移。
// 关窗时结束子进程；异常退出留下的进程由 pid 文件接管（同 curl 的 ④ 规则）。
static const int kBenchMinCores = 5;   // 逻辑核 < 5 → 不实测，直接取最大线程数
static const int kBenchTrials = 41;    // 每档计时次数（41 × 5 档 ≈ 30 秒）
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
  return p.substr(0, slash + 1) + L"bench_threads.exe";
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
                 wcsstr(path, L"bench_threads.exe");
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
  std::string best, bestms, recms, phys, cands;
  result_field(text, "best", &best);
  result_field(text, "best_ms", &bestms);
  result_field(text, "rec_ms", &recms);
  result_field(text, "phys_cores", &phys);
  result_field(text, "cands", &cands);
  std::wstring msg = L"本机实测（t_cand = " + utf8_to_wide(cands) +
      L" 个 3-token 候选的候选段毫秒数，越小越快）：\r\n\r\n" + bench_table(text) +
      L"\r\n推荐 CPU 线程数 = " + utf8_to_wide(rec) + L"（t_cand " + utf8_to_wide(recms) +
      L" ms；最优 " + utf8_to_wide(bestms) + L" ms @ " + utf8_to_wide(best) +
      L" 线程，物理核 " + utf8_to_wide(phys) + L"）。\r\n\r\n" +
      L"采用该值吗？（采用后点『保存并生效』应用）";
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
               L"[失败] 未找到 bench_threads.exe（应与本程序同目录）");
    log_error(L"[实测] 缺少 bench_threads.exe：%s", exe.c_str());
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
  // 候选数 = 界面上「参与打分的候选数」当前值（= max_candidates）：
  // 实测的 t_cand 与用户即将保存的推理规模一致（预算→候选数 = ⌊预算/2⌋；
  // 非法/空回退 12 → 6）
  wchar_t cbuf[32] = L"";
  GetDlgItemTextW(g_hwnd, IDC_MAX_CAND, cbuf, 32);
  int nb = _wtoi(cbuf);
  if (nb < 1) nb = 12;
  int ncands = nb / 2;
  if (ncands < 1) ncands = 1;
  if (ncands > 32) ncands = 32;
  std::wstring cmd = L"\"" + exe + L"\" --out \"" + g_bench_out + L"\" --trials " +
                     std::to_wstring(kBenchTrials) + L" --cands " +
                     std::to_wstring(ncands) + L" --no-wait \"" + model + L"\"";
  std::vector<wchar_t> cl(cmd.begin(), cmd.end());
  cl.push_back(0);
  STARTUPINFOW si = {sizeof(si)};
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION pi;
  if (!CreateProcessW(NULL, cl.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL,
                      &si, &pi)) {
    set_status(GetDlgItem(g_hwnd, IDC_STATUS), L"[失败] 无法启动 bench_threads.exe（err=%lu）",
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
             L"实测中…（4~%d 线程 × %d 次，t_cand = %d 个候选，约 30 秒，期间请勿打字）",
             cores < 8 ? cores : 8, kBenchTrials, ncands);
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
               L"实测中…（4~8 线程 × %d 次，约 30 秒，期间请勿打字）", kBenchTrials);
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
#define IDC_SENT   2013  // 句子 CE 表（2026-11-30：独立区域；2026-12-01 两列）
#define IDC_SENTLBL 2014 // 句子 CE 区标题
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
  std::wstring fb, u1;         // 衰减词频分 β·log1p(eff) / 累计词频分 log p1
  std::wstring pf;             // v5: 旧修正分 λ（负分幅度, 0=未命中）
  std::wstring sdelta;         // v6: 有符号 CE 偏置（+200/+100/-5/0）
  std::wstring seg;            // v7: token 边界段显（cm/ak；空=显示原词）
  bool win0 = false;  // 尾窗透传（灰字）
};
// 句子 CE 行（协议 v8 T 行，2026-11-30）：组句段显 / CE（总 CE = 逐 token 求和）
struct SentRow {
  std::wstring seg, sum, csv;
  bool sel = false;   // 当前显示置顶的组句
};
struct Inv {
  std::wstring t, input, cache, src, ctx, tick, ms, ready, prep, ctxused;
  std::vector<Row> rows;
  std::vector<SentRow> sent;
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

// CE 格：加权 CE 与三分量（2026-11-28 用户定案：偏置拆出独立列
// 「CE偏置」后，本格恢复纯 CE——不再折修正值、不再追公式尾项）：
//   -34.7 = -(14.0 + 1.1·10.1 + 0.6·7.6)
// 验算式 = 总分 = CE格 + 衰减词频分 + 累计词频分 + CE偏置。
// 无 CE 分（尾窗/无法表示）→ 格保持 "—"。
// 公式排版（2026-11-21 用户定案）：'=' 与 '+' 两边各留一个空格。
// 生产语义 = ce = -(Σ kCeW·分量)（分量是原始交叉熵、正值；分值取负号
// 进融合），故等号右为带负号的括号和。ce2/ce3 带 kCeW 权重前缀
// （系数 = librime 标定内置常数 1.10/0.60，显示 1.1/0.6——第二位小数
// 不显示，与数据 1 位小数一致；2026-11-14 随默认模型 0.5B 重标定，
// 旧 1.05/0.45 为 0.8B v3 值）；ce1 权重恒 1 → 前缀不显示
// （2026-11-12 用户定案）；分量缺（无分/未参与）的项整项省略。
static std::wstring ce_proc(const Row &r, int wl, int wc) {
  double ce;
  if (!num_of(r.ce, ce)) return L"—";
  std::wstring lead = padl(f1(ce), wl);
  std::wstring t = lead + L" = -(";
  bool any = false;
  const struct {
    const wchar_t *w;  // nullptr = 权重恒 1，不显前缀
    const std::wstring *raw;
  } t3[3] = {{nullptr, &r.ce1}, {L"1.1", &r.ce2}, {L"0.6", &r.ce3}};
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
  if (!any) return lead;  // 旧协议无分量 → 只显分数
  return t + L")";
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

// 总分格：融合分纯分值（= 词频两项 + CE + CE偏置，各过程在自带格内；
// 尾窗透传行无融合分 → —）
static std::wstring fused_proc(const Row &r, int wl) {
  double fu;
  if (!num_of(r.fused, fu)) return L"—";
  return padl(f1(fu), wl);
}

// 词列文本：token 边界段显（v7 seg，如 cm/ak；单 token 词服务端原样发）
// 优先，空（旧发送端/尾窗）回退原词
static const std::wstring &word_txt(const Row &r) {
  return r.seg.empty() ? r.word : r.seg;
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
    std::wstring fu_txt = fused_proc(r, w.fu_l);
    std::wstring ce_txt = ce_proc(r, w.ce_l, w.ce_c);
    std::wstring fb_txt = fb_proc(r, w.fb_l, w.fb_e);
    std::wstring u1_txt = u1_proc(r, w.u1_l, w.uni);
    std::wstring sd_txt = bias_proc(r, w.sd_l);
    struct { int col; const wchar_t *t; } cells[] = {
        {1, word_txt(r).c_str()},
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

// 句子 CE 表（2026-11-30 用户定案：与词 CE 分开；2026-12-01 合并为两列，
// CE 列内容 = 总 CE = 求和式；sel=1 加 ▶）
static void fill_sent(const Inv &inv) {
  ListView_DeleteAllItems(h_sent);
  if (inv.sent.empty()) {
    LVITEMW it = {};
    it.mask = LVIF_TEXT;
    it.iItem = 0;
    it.pszText = (LPWSTR)L"（本窗无句子 CE）";
    int at = ListView_InsertItem(h_sent, &it);
    ListView_SetItemText(h_sent, at, 1, (LPWSTR)L"—");
    return;
  }
  int i = 0;
  for (auto &s : inv.sent) {
    std::wstring seg = s.sel ? (L"▶ " + s.seg) : s.seg;
    std::wstring expr = ce_sum_expr(s);
    LVITEMW it = {};
    it.mask = LVIF_TEXT | LVIF_PARAM;
    it.iItem = i;
    it.pszText = (LPWSTR)seg.c_str();
    it.lParam = (LPARAM)(s.sel ? 1 : 0);
    int at = ListView_InsertItem(h_sent, &it);
    ListView_SetItemText(h_sent, at, 1, (LPWSTR)expr.c_str());
    i++;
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
    g_invs.back().rows.push_back(std::move(r));
    if (!g_paused) {
      if (g_view == (int)g_invs.size() - 1) update_current();
      stream_update_inv(g_invs.back());   // 合并流推理行补前 3 词
    }
    return;
  }
  if (f[0] == "T" && f.size() >= 5 && !g_invs.empty()) {
    // 协议 v8（2026-11-30）：句子 CE 行——挂在当前窗（最后一条 L）
    SentRow s;
    s.seg = u8w(f[3]);
    s.sum = u8w(f[4]);
    if (f.size() > 5) s.csv = u8w(f[5]);
    s.sel = (f.size() > 6 && f[6] == "1");
    g_invs.back().sent.push_back(std::move(s));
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
  // 句子 CE 区（2026-11-30 用户定案）：与词 CE 分开独立显示；2026-12-01
  // 合并为两列——Ngram 组句 / CE（内容 = 总 CE = 逐 token 求和式）。
  // 数据 = 协议 v8 T 行；打字测试框已按用户定案取消。
  mk_ctl(L"STATIC", L"句子 CE（Ngram 组句 · CE：总 CE = 求和式）", SS_LEFT,
         652, 552, 888, 16, IDC_SENTLBL, d_font_hint);
  h_sent = mk_ctl(WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | LVS_REPORT |
                                      LVS_SHOWSELALWAYS | LVS_NOSORTHEADER,
                  652, 570, 888, 180, IDC_SENT, d_font_mono);
  ListView_SetExtendedListViewStyle(
      h_sent, LVS_EX_FULLROWSELECT | LVS_EX_LABELTIP | LVS_EX_DOUBLEBUFFER);
  {
    struct { const wchar_t *t; int w; } scols[] = {
        {L"组句", 446}, {L"CE", 440}};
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
                  L"命中",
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
        case IDC_MODE_NGRAM:
        case IDC_MODE_PREFIX:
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
                           L"LLM 设置与调试 — 小狼毫",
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
