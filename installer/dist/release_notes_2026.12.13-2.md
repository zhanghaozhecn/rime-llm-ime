# v2026.12.13-2

## 本版内容（2026-12-13：闲时 beam8 转正 + 67890 标尺蓝字）

### 1. 闲时 beam8 转正（显示后空闲宽 decode，默认开）

- 12-12 原型（env 默认关）转正：**显示后**（本键 beam/纠错/CE/LTR 全部
  结束、候选即将显示）起后台 worker 以 beam8 推进本键码，写独立宽缓存
  `cache_wide`；下一键入口 cancel+join（abort 回调立即生效，实测
  0–2ms），宽缓存盖住安全冻结窗口时下一键以宽冻结前缀起跑（少 decode）。
  「显示前额外计算」（W1）按用户令取消，无遗留代码。
- 配置：schema `llm_rerank/idle_beam`（默认 8，0=关，钳 [0,8]）；env
  `RIME_LLM_BEAM_IDLEW` 覆盖（0=关）、`RIME_LLM_BEAM_IDLEW_MS` 每键后台
  预算（默认 150ms）。宽度须 > `sent_beam` 才实际起 worker。
- 实测（沙箱探针）：停顿 ≥150ms 后宽缓存填满（13 键 ~140ms），续打三键
  全部命中宽冻结前缀（`wide=1 filled=13`）；连打时无效起跑白跑仅毫秒级。
- 已知语义：整段无复用的键（Esc/提交/回撤后首键）会整体清池并作废
  `cache_wide`——生产连续追加不受影响。

### 2. 67890 标尺改蓝字（竖线方案弃用）

- 竖线（候选 1 文本插 │）会导致前两句不对齐，按用户令整体撤销。
- 改为**首句第 6–10 字着蓝色**，与第二句差异红字完全同构的通道：
  - 引擎新导出 `RimeGetCandidatePkeys`（session 实读菜单 + 67890 快照
    代次/开关比对）输出码点跨度 `"5,min(5,n-5)"`；句长 <6 或候选 1 非
    首句 → 不标。
  - UI：候选 1 的 HIGHLIGHTED 区间用 `style/pkeys_text_color`
    （**默认 #0066FF，可配置**；内部 0xAABBGGRR），候选 2 差异字仍
    `sent_diff_text_color` 红。仅显示层，提交路径不经过着色串。
- 顺带修 `scripts/gen_rime_lib_from_dll.bat`：改用 name-only def 生成
  rime.lib（原脚本产带序号 def——2026-12-01 WeaselServer 按序号导入
  崩溃的根因脚本）。

## 验证

- 门 A：新 dll（`IDLEW=0`+`PKEYS=0`）vs 上一版发布 dll（`8f0f7372`）
  ——10 码 Q 行剔耗时逐位一致（diffs=0/10 PASS；`IDLEW=0` = 本版行为
  可整体回退到 12.13-1）。
- `test_ngram_syll` 两轮（bin\rime.dll 绝对路径 + bin\data + 沙箱）：
  PRE `jin tian de tian qi`、TAB 3→8→11→16、CMT 今天的天气，两轮一致。
- `rime_cand_probe`：fq 菜单正常（全新沙箱 user-20261213b）。
- 闲时宽冒烟：分段打码（探针新 `码|码` 语法，段间 800ms）→ 后段三键
  `wide=1` 复用；`IDLEW=0` 时无起跑、无复用。
- 标尺跨度：18 字句 `5,5` 精确；IDLEW 开关不影响标尺。
- 部署件 = 包内件：installer\source\ 14 载荷与 bin\ 逐一 sha 相等；
  dumpbin 复核非系统导入（opencc/vcomp140/WinSparkle）全在载荷内。

## 载荷变化

| 载荷 | sha1 前 8 | 变化 |
|------|-----------|------|
| rime.dll | **`5d2d245e`** | 闲时 beam8 转正（idle_beam/SetIdleWide）+ `RimeGetCandidatePkeys` + 删竖线方案 |
| WeaselServer.exe | **`2657bdfa`** | RimeWithWeasel 标尺跨度通道 + WeaselPanel 候选1/2 分色 + UIStyle.pkeys_text_color |
| beam_bench.exe | **`c45ad101`** | 随 llm_beam/llm_filter 源重编 |
| 其余 11 载荷 | 同 12.13-1 | 未变（Setup `0eb6cb74` / Studio `f50b4fd7` / Debug `1b7a59be` / weaselx64 `7f328f41` 等） |

- 安装包：`weasel-llm-setup-2026.12.13-2.exe`
- 插件版：本批无改动（闲时宽/标尺均为源码版 librime/weasel 路径）。

## 已知事项

- **首句蓝字视觉效果待真机确认**（颜色 `style/pkeys_text_color` 可调）。
- 闲时 beam8 默认开：引擎无时钟，触发粒度 = 每键收尾，连打时 worker
  被下一键掐断（白跑毫秒级）；要彻底关 = 方案写 `idle_beam: 0` 或
  env `RIME_LLM_BEAM_IDLEW=0`。
- 本版无控制台新增项（Setup/Studio 未动）；12.13-1 的「控制台保存一次
  补 llm_pkeys」要求对已装 12.13-1 的机器仍适用（装本包同样要保存一次）。
- 本机 server 未动（用户自行装包验收）。
