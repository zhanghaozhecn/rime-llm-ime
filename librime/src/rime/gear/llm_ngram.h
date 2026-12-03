// llm_ngram.h — 已退役（2026-12-03）：N-gram 组句器（万象 .gram + 词库）的
// 实现 llm_ngram.cc 已删除，整句模式只保留 LLM beam。
//
// 本头文件仅保留 Sentence/Word 类型：音节化辅助（ngram_syll_vertices /
// NgramGroupPhrase）与整句词频归因仍用词边界（word + code_end）。
#ifndef RIME_LLM_NGRAM_GEAR_H_
#define RIME_LLM_NGRAM_GEAR_H_

#include <string>
#include <vector>

namespace rime_llm_ngram {

// 一个句子候选：text = 整句文本；words = 分词（word + 该词结束的 code 偏移）
struct Sentence {
  std::string text;
  struct Word {
    std::string word;
    int code_end = 0;   // 该词覆盖到 code[0..code_end) 结束
  };
  std::vector<Word> words;
  double score = 0.0;
};

}  // namespace rime_llm_ngram

#endif  // RIME_LLM_NGRAM_GEAR_H_
