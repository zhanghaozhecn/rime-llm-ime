// rime_cand_probe.cpp — 无头 rime 候选枚举探针（2026-11-23）
// 用途：给定共享数据目录（含 luna_quanpin/luna_pinyin 方案与词典）与临时用户
// 目录，部署后用真实引擎枚举某个全拼编码的全部候选（引擎原序），输出每码的
// 首次候选构造耗时与总枚举耗时 —— 用于①wiki 全拼候选位置分析；②引擎深枚举
// 定位（滑窗改造前后对比）。
//
// 用法：rime_cand_probe.exe [--cls] <rime.dll> <shared_data_dir>
//       <user_data_dir> [schema_id]（--cls = Q/P 行附 type/start-end/comp 类标）
//       从 stdin 逐行读编码（小写字母），每行输出：
//       Q\t<code>\t<begin_ms>\t<total_ms>\t<count>\t<text\x1ftext...>
//       空行 = 仅清空 composition。
// 源码纯 ASCII；候选文本按 UTF-8 字节原样输出。
#include <cstdio>
#include <cstring>
#include <chrono>
#include <string>
#include <vector>
#include <windows.h>
#include "rime_api.h"

static RimeApi* g_api = nullptr;

static double now_ms() {
  using namespace std::chrono;
  return duration<double, std::milli>(
             steady_clock::now().time_since_epoch()).count();
}

int main(int argc, char** argv) {
  // --cls = 附带每候选的 type/start-end/comp 类标（需 2026-11-27 后的
  // rime.dll，导出 RimeGetCandidateCls；旧 dll 直接报错退出）。
  bool cls_mode = false;
  bool genjobs = false;
  const char* args[4] = {0, 0, 0, 0};
  int nargs = 0;
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--cls") == 0) {
      cls_mode = true;
      continue;
    }
    if (strcmp(argv[i], "--genjobs") == 0) {
      genjobs = true;
      continue;
    }
    if (nargs < 4)
      args[nargs++] = argv[i];
  }
  if (nargs < 3) {
    fprintf(stderr,
            "usage: rime_cand_probe [--cls] <rime.dll> <shared_data_dir> "
            "<user_data_dir> [schema_id]\n");
    return 2;
  }
  const char* dll = args[0];
  const char* shared = args[1];
  const char* user = args[2];
  const char* schema = (nargs > 3) ? args[3] : "luna_quanpin";

  HMODULE h = LoadLibraryA(dll);
  if (!h) {
    fprintf(stderr, "LoadLibrary failed err=%lu (dll=%s)\n", GetLastError(), dll);
    return 1;
  }
  fprintf(stderr, "[probe] dll loaded\n");
  RimeApi* (*get_api)() = (RimeApi * (*)())GetProcAddress(h, "rime_get_api");
  if (!get_api) {
    fprintf(stderr, "GetProcAddress(rime_get_api) failed\n");
    return 1;
  }
  RimeApi* api = get_api();
  g_api = api;

  typedef Bool (*GetClsFn)(RimeSessionId, int, char*, size_t, int*, int*,
                           int*);
  GetClsFn get_cls = nullptr;
  typedef Bool (*GetSentFn)(RimeSessionId, int, char*, size_t, double*, int*,
                            int*);
  GetSentFn get_sent = nullptr;
  typedef void (*SetCtxFn)(RimeSessionId, const char*);
  SetCtxFn set_ctx = nullptr;
  typedef Bool (*CloudHintFn)(RimeSessionId, int*, char*, size_t, char*, size_t);
  CloudHintFn cloud_hint_fn =
      (CloudHintFn)GetProcAddress(h, "RimeLlmCloudHint");
  // 一次性全量翻译（2026-12-14，束宽扫描全量口径）：整码 set_input 单次
  // 重翻译 = `` ` 全量重算语义；dll 未导出时 I 行回落逐键 simulate。
  typedef Bool (*SetInputFn)(RimeSessionId, const char*);
  SetInputFn set_input_fn = (SetInputFn)GetProcAddress(h, "RimeSetSessionInput");
  // RimeSetPrecedingText 无条件加载（2026-12-07 修：此前只在 --cls 分支赋值，
  // 不带 --cls 时 T 行静默无效——ctx 扫描整轮白跑的直接根因）
  set_ctx = (SetCtxFn)GetProcAddress(h, "RimeSetPrecedingText");
  if (genjobs)
    cls_mode = true;
  if (cls_mode) {
    get_cls = (GetClsFn)GetProcAddress(h, "RimeGetCandidateCls");
    if (!get_cls) {
      fprintf(stderr, "[probe] --cls: RimeGetCandidateCls not exported "
                      "(dll predates 2026-11-27 build)\n");
      return 1;
    }
    get_sent = (GetSentFn)GetProcAddress(h, "RimeGetCandidateSentenceInfo");
    fprintf(stderr, "[probe] --cls on (sentence info=%s)\n",
            get_sent ? "yes" : "no");
    if (genjobs && (!get_sent || !set_ctx)) {
      fprintf(stderr, "[probe] --genjobs: missing sentence/ctx export\n");
      return 1;
    }
  }

  RimeTraits traits = {};
  RIME_STRUCT_INIT(RimeTraits, traits);
  traits.shared_data_dir = shared;
  traits.user_data_dir = user;
  traits.distribution_name = "Rime";
  traits.distribution_code_name = "weasel";
  traits.distribution_version = "0.17.4";
  traits.app_name = "rime.cand_probe";
  traits.min_log_level = 2;  // ERROR：部署/引擎噪音不进 stderr
  bool null_init = (strcmp(shared, "-") == 0);
  if (null_init) {
    // 默认路径模式（%APPDATA%\\Rime 已部署好目标方案时使用）——
    // 与 test_rime.exe 同路径，绕过自定义 traits 初始化
    fprintf(stderr, "[probe] initialize(default)\n");
    api->initialize(nullptr);
  } else {
    fprintf(stderr, "[probe] initializing shared=%s user=%s\n", shared, user);
    api->initialize(&traits);
  }
  fprintf(stderr, "[probe] initialized\n");
  if (api->get_shared_data_dir)
    fprintf(stderr, "[probe] shared=%s\n", api->get_shared_data_dir());
  if (api->get_user_data_dir)
    fprintf(stderr, "[probe] user=%s\n", api->get_user_data_dir());

  if (!null_init && api->start_maintenance) {
    fprintf(stderr, "[probe] maintenance start\n");
    api->start_maintenance(True);
    api->join_maintenance_thread();
    fprintf(stderr, "[probe] maintenance done\n");
  }

  RimeSessionId sid = api->create_session();
  if (!sid) {
    fprintf(stderr, "create_session failed\n");
    return 1;
  }
  Bool sel = api->select_schema(sid, schema);
  fprintf(stderr, "select_schema(%s)=%d\n", schema, (int)sel);
  char cur[256] = {0};
  api->get_current_schema(sid, cur, sizeof(cur));
  fprintf(stderr, "schema=%s\n", cur);
  {
    RimeStatus st;
    RIME_STRUCT_INIT(RimeStatus, st);
    if (api->get_status(sid, &st)) {
      fprintf(stderr, "[probe] status disabled=%d ascii=%d composing=%d "
              "id='%s' name='%s'\n",
              (int)st.is_disabled, (int)st.is_ascii_mode,
              (int)st.is_composing, st.schema_id ? st.schema_id : "",
              st.schema_name ? st.schema_name : "");
      if (api->free_status) api->free_status(&st);
    }
  }

  // --genjobs：stdin 行 wid\tctx\tcode → gen.tsv 行
  // wid \t rank \t score \t lead \t lead_end \t (words空) \t text
  if (genjobs) {
    char jl[4096];
    while (fgets(jl, sizeof(jl), stdin)) {
      size_t n = strlen(jl);
      while (n && (jl[n - 1] == '\n' || jl[n - 1] == '\r')) jl[--n] = 0;
      if (n == 0)
        continue;
      char* t1 = strchr(jl, '\t');
      if (!t1)
        continue;
      *t1 = 0;
      char* t2 = strchr(t1 + 1, '\t');
      if (!t2)
        continue;
      *t2 = 0;
      const char* wid = jl;
      const char* ctxs = t1 + 1;
      const char* code = t2 + 1;
      api->process_key(sid, 0xFF1B, 0);
      set_ctx(sid, ctxs);
      if (api->simulate_key_sequence)
        api->simulate_key_sequence(sid, code);
      else
        for (const char* p = code; *p; ++p)
          api->process_key(sid, (int)(unsigned char)*p, 0);
      int rank = 0;
      bool seen_sent = false;
      RimeCandidateListIterator it;
      memset(&it, 0, sizeof(it));
      if (api->candidate_list_begin(sid, &it)) {
        int ci = 0;
        while (api->candidate_list_next(&it)) {
          char lb[256];
          double w = 0.0;
          int nw = 0, le = -1;
          const bool ok = it.candidate.text &&
                          get_sent(sid, ci, lb, sizeof(lb), &w, &nw, &le);
          if (!ok) {
            // 原生句在译文最前（kSentence 源先出）；首条非句即结束，
            // 避免为每个窗扫到 500 条短语。
            if (seen_sent)
              break;
            ci++;
            continue;
          }
          seen_sent = true;
          std::string tx = it.candidate.text;
          for (char& ch : tx)
            if (ch == '\t' || ch == '\n' || ch == '\r') ch = ' ';
          printf("%s\t%d\t%.6f\t%s\t%d\t\t%s\n", wid, rank + 1, w, lb, le,
                 tx.c_str());
          rank++;
          ci++;
          if (ci >= 500)
            break;
        }
        api->candidate_list_end(&it);
      }
      fflush(stdout);
    }
    api->destroy_session(sid);
    api->finalize();
    return 0;
  }

  char line[512];
  while (fgets(line, sizeof(line), stdin)) {
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    // 清 composition（上一码可能残留）
    api->process_key(sid, 0xFF1B /*Escape*/, 0);
    if (n == 0) {
      printf("Q\t\t0\t0\t0\t0\t\n");
      fflush(stdout);
      continue;
    }
    // 'I词码>目标词' = 一次性全量翻译（2026-12-14 束宽扫描全量口径）：
    // RimeSetSessionInput 整码 set_input 单次 Collect（`` 全量重算语义），
    // 不逐键；dll 未导出（旧件）→ 回落逐键 simulate（口径降级记 L 侧）。
    if (line[0] == 'I' && n > 2 && strchr(line, '>')) {
      char icode[512];
      strncpy(icode, line + 1, sizeof(icode) - 1);
      icode[sizeof(icode) - 1] = 0;
      char* itab = strchr(icode, '>');
      *itab = 0;
      const char* tcode = icode;
      const char* itarget = itab + 1;
      double q0 = now_ms();
      bool iok = false;
      if (set_input_fn)
        iok = set_input_fn(sid, tcode) ? true : false;
      if (!iok) {
        if (api->simulate_key_sequence)
          api->simulate_key_sequence(sid, tcode);
        else {
          for (const char* p = tcode; *p; ++p)
            api->process_key(sid, (int)(unsigned char)*p, 0);
        }
      }
      double q1 = now_ms();
      int pos = -1, cnt = 0;
      char top1[256] = {0};
      RimeCandidateListIterator it2;
      memset(&it2, 0, sizeof(it2));
      if (api->candidate_list_begin(sid, &it2)) {
        while (api->candidate_list_next(&it2)) {
          if (it2.candidate.text) {
            if (cnt == 0)
              strncpy(top1, it2.candidate.text, sizeof(top1) - 1);
            if (strcmp(it2.candidate.text, itarget) == 0) {
              pos = cnt;
              cnt++;
              break;
            }
            cnt++;
          }
          if (cnt >= 400) break;
        }
        api->candidate_list_end(&it2);
      }
      double q2 = now_ms();
      if (get_cls && pos >= 0) {
        char tb[64];
        int cs = -1, ce = -1, cp = -1;
        if (get_cls(sid, pos, tb, sizeof(tb), &cs, &ce, &cp)) {
          printf("P\t%s\t%d\t%d\t%.2f\t%.2f\t%s\t%s/%d-%d/%d\n", tcode, pos,
                 cnt, q1 - q0, q2 - q0, top1, tb, cs, ce, cp);
          fflush(stdout);
          continue;
        }
      }
      printf("P\t%s\t%d\t%d\t%.2f\t%.2f\t%s\n", tcode, pos, cnt, q1 - q0,
             q2 - q0, top1);
      fflush(stdout);
      continue;
    }
    // '词码>目标词' = 只查目标在候选序中的位置（找到即停，快）
    {
      char* tab = strchr(line, '>');
      if (tab) {
        *tab = 0;
        const char* code = line;
        const char* target = tab + 1;
        double q0 = now_ms();
        if (api->simulate_key_sequence) api->simulate_key_sequence(sid, code);
        else {
          for (const char* p = code; *p; ++p)
            api->process_key(sid, (int)(unsigned char)*p, 0);
        }
        double q1 = now_ms();
        int pos = -1, cnt = 0;
        char top1[256] = {0};  // 候选第 1 位文本（ta 不区分口径用，2026-12-08）
        RimeCandidateListIterator it2;
        memset(&it2, 0, sizeof(it2));
        if (api->candidate_list_begin(sid, &it2)) {
          while (api->candidate_list_next(&it2)) {
            if (it2.candidate.text) {
              if (cnt == 0)
                strncpy(top1, it2.candidate.text, sizeof(top1) - 1);
              if (strcmp(it2.candidate.text, target) == 0) {
                pos = cnt;
                cnt++;
                break;
              }
              cnt++;
            }
            if (cnt >= 400) break;
          }
          api->candidate_list_end(&it2);
        }
        double q2 = now_ms();
        if (get_cls && pos >= 0) {
          char tb[64];
          int cs = -1, ce = -1, cp = -1;
          if (get_cls(sid, pos, tb, sizeof(tb), &cs, &ce, &cp)) {
            printf("P\t%s\t%d\t%d\t%.2f\t%.2f\t%s\t%s/%d-%d/%d\n", code, pos,
                   cnt, q1 - q0, q2 - q0, top1, tb, cs, ce, cp);
            fflush(stdout);
            continue;
          }
        }
        printf("P\t%s\t%d\t%d\t%.2f\t%.2f\t%s\n", code, pos, cnt, q1 - q0,
               q2 - q0, top1);
        fflush(stdout);
        continue;
      }
    }
    // 'T<tab>文本' = 直接设置 TSF 上文（真机上文态复现，2026-12-05）
    if (line[0] == 'T' && line[1] == '\t') {
      if (set_ctx) set_ctx(sid, line + 2);
      printf("CTX\t%s\n", line + 2);
      fflush(stdout);
      continue;
    }
    // 'D<码>' = 打码后输出 67890 标尺跨度（2026-12-13 无头验证）：
    // D\t<候选1文本>\t<start,count>；不活跃输出 D\t<候选1文本>\t
    if (line[0] == 'D' && n > 1) {
      const char* dcode = line + 1;
      if (api->simulate_key_sequence) api->simulate_key_sequence(sid, dcode);
      else {
        for (const char* p = dcode; *p; ++p)
          api->process_key(sid, (int)(unsigned char)*p, 0);
      }
      typedef Bool (*PkeysSpanFn)(RimeSessionId, int, char*, size_t);
      PkeysSpanFn pkeys_span =
          (PkeysSpanFn)GetProcAddress(h, "RimeGetCandidatePkeys");
      // 先枚举前几条候选触发菜单 Prepare/Collect（beam 落地刷新 67890
      // 快照；快照是懒刷新，不枚举直接查会拿不到）
      char dtop[512] = {0};
      {
        RimeCandidateListIterator itd;
        memset(&itd, 0, sizeof(itd));
        if (api->candidate_list_begin(sid, &itd)) {
          int dn = 0;
          while (api->candidate_list_next(&itd) && dn < 5) {
            if (dn == 0 && itd.candidate.text)
              strncpy(dtop, itd.candidate.text, sizeof(dtop) - 1);
            dn++;
          }
          api->candidate_list_end(&itd);
        }
      }
      char sp[64] = {0};
      if (pkeys_span && pkeys_span(sid, 0, sp, sizeof(sp)))
        printf("D\t%s\t%s\n", dtop, sp);
      else
        printf("D\t%s\t\n", dtop);
      fflush(stdout);
      continue;
    }
    // '!词码' = 打码后空格上屏（建立上下文，供后续 Q 触发 LLM Collect）
    if (line[0] == '!') {
      const char* code = line + 1;
      if (api->simulate_key_sequence) api->simulate_key_sequence(sid, code);
      else {
        for (const char* p = code; *p; ++p)
          api->process_key(sid, (int)(unsigned char)*p, 0);
      }
      api->process_key(sid, 0x20 /*space*/, 0);
      api->process_key(sid, 0xFF1B, 0);
      printf("C\t%s\n", code);
      fflush(stdout);
      continue;
    }
    // 用 simulate_key_sequence（如有）——按 key_sequence 常规解析，等价
    // 于真实逐键；缺失则回退逐键 process_key。
    // ⚠ 2026-11-23 修：原实现二者都跑（输入被打两遍 → "wo" 的候选变成
    // "窝窝/我我"，Q 行耗时/候选数全部对翻倍码串），改为二选一。
    // '码1|码2' = 分段打码（段间停 800ms、不 Esc，2026-12-13）：测空闲宽
    // worker 的「停顿后续打」复用——前段 worker 在停顿内跑完，后段首键
    // 命中宽冻结前缀（beam: cache ... wide=1）。
    double t0 = now_ms();
    int keys_ok = 0;
    // 每键延时配置（优先于 simulate 批量路径——延时必须逐键 process_key）
    static int delay_tab[512] = {0};
    static int delay_n = 0;
    static int gap_lo = 0, gap_hi = 0;
    static bool delay_inited = false;
    if (!delay_inited) {
      delay_inited = true;
      const char* e = getenv("RIME_PROBE_DELAYS");
      if (e && *e) {
        int v = 0, idx = 0;
        for (const char* q = e; *q && idx < 512; ++q) {
          if (*q == ',') {
            delay_tab[idx++] = v;
            v = 0;
          } else if (*q >= '0' && *q <= '9') {
            v = v * 10 + (*q - '0');
          }
        }
        delay_tab[idx++] = v;
        delay_n = idx;
      } else {
        const char* g = getenv("RIME_PROBE_KEY_GAP");
        if (g && *g) sscanf(g, "%d-%d", &gap_lo, &gap_hi);
      }
    }
    {
      char buf[512];
      strncpy(buf, line, sizeof(buf) - 1);
      buf[sizeof(buf) - 1] = 0;
      char* bar = strchr(buf, '|');
      if (bar) {
        *bar = 0;
        const char* p2 = bar + 1;
        // 停顿必须在两段之间：前段 worker 在停顿内跑满 budget，后段首键
        // Collect 命中宽冻结前缀（beam: cache ... wide=1）。
        if (api->simulate_key_sequence) {
          api->simulate_key_sequence(sid, buf);
          Sleep(800);
          api->simulate_key_sequence(sid, p2);
        } else {
          for (const char* p = buf; *p; ++p)
            api->process_key(sid, (int)(unsigned char)*p, 0);
          Sleep(800);
          for (const char* p = p2; *p; ++p)
            api->process_key(sid, (int)(unsigned char)*p, 0);
        }
        keys_ok = (int)n;
      } else if (api->simulate_key_sequence && !delay_n && !gap_hi) {
        // 延时模式优先走下方逐键分支（2026-12-13）：批量 simulate 无法插停顿
        api->simulate_key_sequence(sid, line);
        keys_ok = (int)n;
      } else if (delay_n || gap_hi) {
        // 每键延时（2026-12-13 拆音节归因）：组合区连续增长、不 Esc——闲时
        // 宽缓存跨键存活（行协议的 Esc 会作废 cache_wide）；延时键抓菜单
        // top1 到 stderr（[kbd N] 文本）。
        for (size_t i = 0; i < n; i++) {
          if (api->process_key(sid, (int)(unsigned char)line[i], 0)) keys_ok++;
          int ms = 0;
          if (delay_n && (int)i < delay_n) ms = delay_tab[i];
          else if (gap_hi > 0) ms = gap_lo + rand() % (gap_hi - gap_lo + 1);
          if (ms > 0) {
            Sleep(ms);
            RimeCandidateListIterator kit;
            memset(&kit, 0, sizeof(kit));
            const char* top1 = "";
            if (api->candidate_list_begin(sid, &kit) &&
                api->candidate_list_next(&kit) && kit.candidate.text)
              top1 = kit.candidate.text;
            fprintf(stderr, "[kbd %zu] %s\n", i + 1, top1);
            api->candidate_list_end(&kit);
          }
        }
      } else {
        for (size_t i = 0; i < n; i++) {
          if (api->process_key(sid, (int)(unsigned char)line[i], 0)) keys_ok++;
        }
      }
    }
    double t1 = now_ms();
    {
      RimeContext rctx;
      RIME_STRUCT_INIT(RimeContext, rctx);
      if (api->get_context(sid, &rctx)) {
        fprintf(stderr, "[probe] preedit='%s' composing=%d keys_ok=%d/%d\n",
                rctx.composition.preedit ? rctx.composition.preedit : "",
                (int)rctx.composition.length, keys_ok, (int)n);
        if (api->free_context) api->free_context(&rctx);
      }
    }

    std::string out;
    std::string cmt_out;   // 候选 comment（RIME_PROBE_CMT=1 时附 Q 尾字段）
    int count = 0;
    double t10 = 0.0;
    static const bool want_cmt = [] {
      const char* e = getenv("RIME_PROBE_CMT");
      return e && e[0] == '1';
    }();
    RimeCandidateListIterator it;
    memset(&it, 0, sizeof(it));
    if (api->candidate_list_begin(sid, &it)) {
      while (api->candidate_list_next(&it)) {
        if (count == 10) t10 = now_ms();
        if (it.candidate.text) {
          if (!out.empty()) out.push_back('\x1f');
          // 协议字段内的 TAB/换行替换为空格（候选词不含这些，防御性）
          for (const char* p = it.candidate.text; *p; ++p) {
            if (*p == '\t' || *p == '\n' || *p == '\r') out.push_back(' ');
            else out.push_back(*p);
          }
          if (want_cmt) {
            if (!cmt_out.empty()) cmt_out.push_back('\x1f');
            if (it.candidate.comment) {
              for (const char* p = it.candidate.comment; *p; ++p) {
                if (*p == '\t' || *p == '\n' || *p == '\r')
                  cmt_out.push_back(' ');
                else cmt_out.push_back(*p);
              }
            }
          }
          count++;
        }
        if (count >= 2000) break;   // 安全上限
      }
      api->candidate_list_end(&it);
    }
    double t2 = now_ms();
    if (t10 == 0.0) t10 = t2;
    if (get_cls) {
      // 类标字段：type/start-end/comp，条目间同 \x1f，与候选一一对应
      std::string cls_out;
      for (int i = 0; i < count; ++i) {
        char tb[64];
        int cs = -1, ce = -1, cp = -1;
        if (!cls_out.empty())
          cls_out.push_back('\x1f');
        if (get_cls(sid, i, tb, sizeof(tb), &cs, &ce, &cp)) {
          cls_out += tb;
          char span[64];
          snprintf(span, sizeof(span), "/%d-%d/%d", cs, ce, cp);
          cls_out += span;
        } else {
          cls_out.push_back('?');
        }
      }
      std::string sent_out;
      for (int i = 0; i < count; ++i) {
        if (!sent_out.empty())
          sent_out.push_back('\x1f');
        if (get_sent) {
          char lb[256];
          double w = 0.0;
          int nw = 0;
          int le = -1;
          if (get_sent(sid, i, lb, sizeof(lb), &w, &nw, &le)) {
            char buf[400];
            snprintf(buf, sizeof(buf), "%s/%.6f/%d/%d", lb, w, nw, le);
            sent_out += buf;
          } else {
            sent_out.push_back('-');
          }
        }
      }
      printf("Q\t%s\t%.2f\t%.2f\t%.2f\t%d\t%s\t%s\t%s\n", line, t1 - t0,
             t10 - t0, t2 - t0, count, out.c_str(), cls_out.c_str(),
             sent_out.c_str());
      if (want_cmt)
        printf("CMT\t%d\t%s\n", count, cmt_out.c_str());
    } else {
      printf("Q\t%s\t%.2f\t%.2f\t%.2f\t%d\t%s\n", line, t1 - t0, t10 - t0,
             t2 - t0, count, out.c_str());
      if (want_cmt)
        printf("CMT\t%d\t%s\n", count, cmt_out.c_str());
    }
    // 自动精算提示条探针（2026-12-15）：RIME_PROBE_CLOUD_WAIT_MS 等待后台
    // 精算后查询 RimeLlmCloudHint；RIME_PROBE_CLOUD_SELECT=1 再按反引号并
    // 输出提交文本（K 行）。
    {
      const char* cw = getenv("RIME_PROBE_CLOUD_WAIT_MS");
      if (cw && *cw) {
        int ms = atoi(cw);
        if (ms > 0) Sleep((DWORD)ms);
        int st = 0;
        char tb[512] = {0};
        char kb[128] = {0};
        if (cloud_hint_fn &&
            cloud_hint_fn(sid, &st, tb, sizeof(tb), kb, sizeof(kb)))
          printf("H\t%d\t%s\t%s\n", st, tb, kb);
        else
          printf("H\t0\t\t\n");
        const char* cs = getenv("RIME_PROBE_CLOUD_SELECT");
        if (cs && strcmp(cs, "1") == 0) {
          api->process_key(sid, 0x60, 0);
          RimeCommit commit;
          RIME_STRUCT_INIT(RimeCommit, commit);
          if (api->get_commit && api->get_commit(sid, &commit)) {
            printf("K\t%s\n", commit.text ? commit.text : "");
            if (api->free_commit) api->free_commit(&commit);
          } else {
            printf("K\t\n");
          }
        }
        fflush(stdout);
      }
    }
    fflush(stdout);
  }

  api->destroy_session(sid);
  api->finalize();
  return 0;
}
