# rime_llm 资源目录（随安装包发布，方案无关）

本目录是整句模式（LLM beam）的**方案无关**资源，安装后位于
`{安装目录}\data\rime_llm\`（= Rime shared data dir 下的 `rime_llm`）。

| 文件 | 适用方案 | 内容 |
|---|---|---|
| `sentence_bias.tsv` | 全拼类 + 带调全拼类（通用） | 多音字词偏置表：带调键（`场 chang2`）与无调键（`校 jiao`）同表，运行期按实际音节串取对的那条 |
| `sentence_rewrites.tsv` | 所有方案 | 异形词/非规范形 → 规范形（等长替换，11 对） |
| `design_toned.dict.yaml` | 带调全拼类 | 人工校对带调词表（9,252 字 + 422,344 词），作带调方案的 beam 词表源 |

方言类方案不需要这里的词表：beam 词表由程序按方案词典自动推导，落
`%APPDATA%\Rime\llm_rerank\<方案ID>\beam_lex.bin`（缓存，勿手改）。

## 想自己改表？放用户目录，不要改安装目录

查找顺序（先命中先用）：

1. `%APPDATA%\Rime\llm_rerank\<方案ID>\<文件名>` —— 只对该方案生效（最具体）
2. `%APPDATA%\Rime\rime_llm\<文件名>` —— 对你所有方案生效
3. `{安装目录}\data\rime_llm\<文件名>` —— 随包默认（本目录）

所以：把文件复制到 `%APPDATA%\Rime\rime_llm\` 再改，就覆盖了随包默认，
重装/升级不会丢。

## 生效方式

- 改 `sentence_rewrites.tsv`：保存后重启 WeaselServer（或 F4 切方案往返）。
- 改 `sentence_bias.tsv`：先删同方案目录下 `beam_lex.bin`，再重启 WeaselServer
  （缓存键含表签名；不删也能自动失效，删了更稳）。
- 换 `design_toned.dict.yaml`：需重新部署（WeaselDeployer /deploy）。

## 格式

`sentence_bias.tsv`（TAB 分隔，# 注释）

```
C<TAB>字<TAB>读音/拼写<TAB>分值     单字 token 先验，分值 = ln P(读音|字)（负数降权）
W<TAB>词<TAB>空格分隔的码<TAB>分值   多字 token 先验（词级优先，不叠字级）
```

- 带调方案的读音带声调（`chang2`），全拼方案不带（`chang`）；两套键互不干扰。
- `-12` ≈ 近禁；不写 = 不惩罚；`0` = 显式免罚。
- 全拼表由带调表**投影合并**生成：`C(X,S) = ln Σ_{r: tl(r)=S} P(r|X)`
  （同一字的多条读音去掉声调后同拼写的概率相加，各拼写之和仍为 1）。
  例：得 `de` 96.5%；地 `de` 51% / `di` 49%；校 `xiao` 96% / `jiao` 4%。

`sentence_rewrites.tsv`

```
非规范形<TAB>规范形
```

- 两形 UTF-8 字节数必须相同（等长替换，运行期校验，不等长跳过）。
- 改写发生在 beam 出句之后，只改文本、不动搜索分与概率质量。

## 带调方案的得/地/的拼写约定

本表按「轻声 de 拼 `de-`」约定标定（二声 de 与轻声 de 从编码上分开）：

| 输入 | 结果 |
|---|---|
| `de` | 得 / 德（二声） |
| `de-` | 的 / 底（轻声，按一声键打） |
| `de/` | 得 |
| `di\` | 地 |

如果目标方案用别的约定（例如裸 `de` 出「的」），需要相应调整
`sentence_bias.tsv` 里 得/地 的 de5 行。
