//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-08-09 GONG Chen <chen.sst@gmail.com>
//

#include "rime_api_impl.h"

#include <cstring>
#include <sstream>
#include <rime/common.h>
#include <rime/module.h>
#include <rime/setup.h>

using namespace rime;

RIME_DEPRECATED void RimeSetupLogging(const char* app_name) {
  SetupLogging(app_name);
}

#if RIME_BUILD_SHARED_LIBS
void rime_declare_module_dependencies() {}
#else
#include <boost/preprocessor/cat.hpp>
#include <boost/preprocessor/control/iif.hpp>
#include <boost/preprocessor/seq/for_each.hpp>
#include <boost/preprocessor/tuple/eat.hpp>
#include <boost/vmd/is_empty.hpp>

#define _RIME_SEQ_FOR_EACH(macro, data, seq)                   \
  BOOST_PP_IIF(BOOST_VMD_IS_EMPTY(seq), BOOST_PP_TUPLE_EAT(3), \
               BOOST_PP_SEQ_FOR_EACH)                          \
  (macro, data, seq)

extern void rime_require_module_core();
extern void rime_require_module_dict();
extern void rime_require_module_gears();
extern void rime_require_module_levers();

#define _RIME_PLUGIN_DECL(r, data, elem) \
  extern void BOOST_PP_CAT(rime_require_module_, elem)();
#define _RIME_PLUGIN_CALL(r, data, elem) \
  BOOST_PP_CAT(rime_require_module_, elem)();

_RIME_SEQ_FOR_EACH(_RIME_PLUGIN_DECL, ~, RIME_EXTRA_MODULES)

// link to default modules explicitly when building static library.
void rime_declare_module_dependencies() {
  rime_require_module_core();
  rime_require_module_dict();
  rime_require_module_gears();
  rime_require_module_levers();
  _RIME_SEQ_FOR_EACH(_RIME_PLUGIN_CALL, ~, RIME_EXTRA_MODULES)
}

#undef _RIME_PLUGIN_DECL
#undef _RIME_PLUGIN_CALL
#undef _RIME_SEQ_FOR_EACH
#undef RIME_EXTRA_MODULES
#endif

RIME_API Bool RimeRegisterModule(RimeModule* module) {
  if (!module || !module->module_name)
    return False;
  ModuleManager::instance().Register(module->module_name, module);
  return True;
}

RIME_API RimeModule* RimeFindModule(const char* module_name) {
  return ModuleManager::instance().Find(module_name);
}

void RimeGetSharedDataDirSecure(char* dir, size_t buffer_size) {
  string string_path = Service::instance().deployer().shared_data_dir.string();
  strncpy(dir, string_path.c_str(), buffer_size);
}

void RimeGetUserDataDirSecure(char* dir, size_t buffer_size) {
  string string_path = Service::instance().deployer().user_data_dir.string();
  strncpy(dir, string_path.c_str(), buffer_size);
}

void RimeGetPrebuiltDataDirSecure(char* dir, size_t buffer_size) {
  string string_path =
      Service::instance().deployer().prebuilt_data_dir.string();
  strncpy(dir, string_path.c_str(), buffer_size);
}

void RimeGetStagingDirSecure(char* dir, size_t buffer_size) {
  string string_path = Service::instance().deployer().staging_dir.string();
  strncpy(dir, string_path.c_str(), buffer_size);
}

void RimeGetSyncDirSecure(char* dir, size_t buffer_size) {
  string string_path = Service::instance().deployer().sync_dir.string();
  strncpy(dir, string_path.c_str(), buffer_size);
}

const char* RimeGetVersion() {
  return RIME_VERSION;
}

void RimeSetContextResetHook(void (*hook)(void* user_data, const char* reason),
                             void* user_data) {
  RimeSetContextResetHookImpl(hook, user_data);
}

// 无按键刷新 + LLM 异步结果代次（2026-11-23 第②段）：实现见 rime_api_impl.h
Bool RimeRefreshComposition(RimeSessionId session_id) {
  return RimeRefreshCompositionImpl(session_id);
}

int RimeLlmAsyncRevision(void) {
  return RimeLlmAsyncRevisionImpl();
}

// 待执行的前缀确认（2026-11-23 晚修）：实现见 rime_api_impl.h
Bool RimeLlmPendingConfirm(void) { return RimeLlmPendingConfirmImpl(); }

// 候选类标（2026-11-27，无头探针 --cls 用）：实现见 rime_api_impl.h
Bool RimeGetCandidateCls(RimeSessionId session_id, int index,
                         char* type_buf, size_t type_buf_size,
                         int* start, int* end, int* comp) {
  return RimeGetCandidateClsImpl(session_id, index, type_buf, type_buf_size,
                                 start, end, comp);
}

// 调试：设置会话 preceding text（Phase 2 headless gen）。实现见 rime_api_impl.h
void RimeSetPrecedingText(RimeSessionId session_id, const char* text) {
  RimeSetPrecedingTextImpl(session_id, text);
}

// beam 词典读音表校验/生成（2026-12-07，Setup GUI 保存整句模式时调用）。
// 实现链：rime_api_impl.h → rime::g_llm_lex_ensure → gear/llm_lex_build.cc。
int RimeLlmLexEnsure(const char* dict_name, const char* schema_id,
                     const char* user_dir, const char* shared_dir,
                     const char* model_path, int xingma, char* status_buf,
                     size_t buf_len) {
  return RimeLlmLexEnsureImpl(dict_name, schema_id, user_dir, shared_dir,
                              model_path, xingma, status_buf, buf_len);
}

// 原生组句调试（2026-12-01 Phase 2）：实现见 llm_filter.cc（避免在
// 多 flavor 的 rime_api_impl.h 里 include translator_commons）
Bool RimeGetCandidateSentenceInfo(RimeSessionId session_id, int index,
                                  char* lead_buf, size_t lead_buf_size,
                                  double* weight, int* words, int* lead_end);

// 前缀确认 exec（2026-11-27 方案 a）：实现见 rime_api_impl.h
Bool RimeExecPendingConfirm(RimeSessionId session_id) {
  return RimeExecPendingConfirmImpl(session_id);
}
