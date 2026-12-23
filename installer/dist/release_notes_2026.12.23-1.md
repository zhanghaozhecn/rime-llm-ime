# weasel-llm-setup-2026.12.23-1

发布日期：2026-12-23 · 包大小 16,031,878 B · sha1 `f5aba010`

## 载荷变化

| 载荷 | sha1(前8) | 内容 |
|------|-----------|------|
| WeaselLLMSetup.exe | **`f8d62a8c`** | 控制台设置页提示文本对齐现行行为（379,904 B） |
| WeaselLLMStudio.exe | **`e84a8182`** | 同上（「LLM 控制台」二合一窗口；448,000 B） |

其余 12 件载荷同 v2026.12.22-1（rime.dll `f8ed332a` / WeaselServer
`d3a9f863` / weaselx64 `92895a91` / weasel32 `70b3f58d` / WeaselDeployer
`54baf2de` / WeaselSetup `3584b837` / WeaselLLMDebug `6e4e3841` /
WinSparkle `00b17c87` / opencc `b1a77c08` / vcomp140 `91fd74d0` /
bench_threads `50fa13a3` / beam_bench `e601e810`）。

## 变更内容

**控制台提示文本核对（用户令「检查控制台的提示文本和最新情况是否对应」）**——
逐条对照后发现 5 处滞后，全部修齐：

1. **线程实测范围**（3 处）：「CPU 线程数」「实测线程数」悬停提示与实测中
   状态行原文只写「4~8 线程」——两段扫描口径（4~8 步进 1 + 10 起步进 2 到
   逻辑核数）2026-11-28 起就是如此，本机推荐值 14 正出自第二段。现在悬停
   提示写明两段，实测状态行如实显示「4~8 + 10~<逻辑核>」（<10 核机器仍显示
   4~N）。
2. **诊断日志**：悬停提示原文「整句模式逐候选信息在实时窗口，不写 D 行」是
   2026-11-22 之前的旧行为——现在 P/D 行字词/整句模式都写（debug_fusion 门），
   文案改同。
3. **隐藏按钮引用**（3 处）：模型可疑/不存在状态行与保存校验取消消息仍让
   用户点「浏览…」——该按钮与模型路径输入框 2026-12-02 起从 GUI 隐藏。改为
   指引「下载模型」与「方案 yaml 配 model_path」。

其余文案（总开关/下载模型/方案接入/编码匹配/模式/精算选重键/第二句阈值/
异步计算条/保存剥离/底部注/调试列头脚注/托盘菜单名）逐条核对与现行一致；
12.19-1（deadline 1000ms）与 12.22-1（光标上文三项）无控制台文案涉及。

## 验证

- 构建：`build_llm_setup.bat` / `build_llm_studio.bat` 通过（Studio 由
  gen_studio.py 从 Setup+Debug 反漂移重生成）；载荷新鲜度 = exe 构建时间晚于
  源码改动；仅两 exe 变化、其余 12 件与 12.22-1 逐 sha 一致。
- GUI 实证（新构建 Studio，200% DPI 截图）：三条新状态行（模型可疑/不存在/
  实测中 4~8 + 10~N）渲染完整无截断；三个悬停提示（TIP_CORES/TIP_BENCH/
  TIP_DEBUG）气泡逐字正确；布局无重叠。
- 发版验证：`test_ngram_syll` 裸 luna 目录（user-20261215-hint）PRE 分隔
  preedit + TAB cursor 3→8→11→16 + CMT 今天的天气 全对；`rime_cand_probe`
  nihao→你好 / shijie→世界 / jintian→今天 全 pos=0（真实模型加载 + context
  创建 + 评分）。rime.dll 与 12.22-1 发布件字节相同（`f8ed332a`），无引擎面
  变化。
- `dumpbin /DEPENDENTS` 两个变更载荷：导入仅系统库（USER32/GDI32/COMDLG32/
  ole32/COMCTL32/gdiplus/ADVAPI32/KERNEL32）。
- 安装包：14 件载荷同步 `installer\source\` 与 `bin\` sha 一致；包
  16,031,878 B sha1 `f5aba010`；dist 留 12.19-1 / 12.22-1 / 12.23-1；
  04工具只留 12.23-1。

## 附带（插件版同批文案修正，无发版）

插件版安装器（`install_plugin.ps1`，插件仓 `0d31d17` 已推）同族 4 处：
实测提示/状态行的「4~8 线程」与「约 30 秒」改为两段扫描 + 「约 1~2 分钟」
（插件台面仍走 bench_threads CE 口径，工具本身两段扫描一致）；tipDebug 里
源码版托盘菜单旧名「LLM 设置+调试」改现名「LLM 控制台」；顶层 AGENTS §二
线程实测条改为两版各写自家工具（源码 = beam_bench beam4 整句冷跑、插件 =
bench_threads CE 候选段，扫描口径共用）。

## 已知事项

- 本机 WeaselServer 未重启、TSF 指向未改写；控制台两 exe 属手动启动工具，
  安装新包后即用新版。
- 插件控制台线程实测尚未同步 beam_bench（整句冷跑口径）——待择机批量同步；
  现文案已如实描述插件自家工具。
