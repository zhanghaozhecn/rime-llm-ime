/*
 * Copyright RIME Developers
 * Distributed under the BSD License
 *
 * 2011-08-08  GONG Chen <chen.sst@gmail.com>  v0.9
 * 2013-05-02  GONG Chen <chen.sst@gmail.com>  v1.0
 */
#ifndef RIME_API_H_
#define RIME_API_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#if defined(RIME_EXPORTS)
/* DLL export */
#define RIME_DLL __declspec(dllexport)
#define RIME_API extern "C" RIME_DLL
#elif defined(RIME_IMPORTS)
/* DLL import */
#define RIME_DLL __declspec(dllimport)
#define RIME_API extern "C" RIME_DLL
#else
/* static library */
#define RIME_DLL
#define RIME_API
#endif
#else /* _WIN32 */
#define RIME_DLL
#define RIME_API
#endif /* _WIN32 */

#ifndef RIME_DEPRECATED
#define RIME_DEPRECATED RIME_API
#endif

#ifndef RIME_FLAVORED
#define RIME_FLAVORED(name) name
#endif

#ifndef Bool
#define Bool int
#endif

#ifndef False
#define False 0
#endif

#ifndef True
#define True 1
#endif

typedef uintptr_t RimeSessionId;

// Version control
#define RIME_STRUCT_INIT(Type, var) \
  ((var).data_size = sizeof(Type) - sizeof((var).data_size))
#define RIME_STRUCT_HAS_MEMBER(var, member)           \
  ((int)(sizeof((var).data_size) + (var).data_size) > \
   (char*)&member - (char*)&var)
#define RIME_STRUCT_CLEAR(var) \
  memset((char*)&(var) + sizeof((var).data_size), 0, (var).data_size)

//! Define a variable of Type
#define RIME_STRUCT(Type, var) \
  Type var = {0};              \
  RIME_STRUCT_INIT(Type, var);

// tests that member is a non-null pointer in self-versioned struct *p.
#define RIME_PROVIDED(p, member) \
  ((p) && RIME_STRUCT_HAS_MEMBER(*(p), (p)->member) && (p)->member)

//! For passing pointer to capnproto builder as opaque pointer through C API.
#define RIME_PROTO_BUILDER void

//! Rime traits structure
/*!
 *  Should be initialized by calling RIME_STRUCT_INIT(Type, var)
 */
typedef struct rime_traits_t {
  int data_size;
  // v0.9
  const char* shared_data_dir;
  const char* user_data_dir;
  const char* distribution_name;
  const char* distribution_code_name;
  const char* distribution_version;
  // v1.0
  /*!
   * Pass a C-string constant in the format "rime.x"
   * where 'x' is the name of your application.
   * Add prefix "rime." to ensure old log files are automatically cleaned.
   */
  const char* app_name;

  //! A list of modules to load before initializing
  const char** modules;
  // v1.6
  /*! Minimal level of logged messages.
   *  Value is passed to Glog library using FLAGS_minloglevel variable.
   *  0 = INFO (default), 1 = WARNING, 2 = ERROR, 3 = FATAL
   */
  int min_log_level;
  /*! Directory of log files.
   *  Value is passed to Glog library using FLAGS_log_dir variable.
   *  NULL means temporary directory, and "" means only writing to stderr.
   */
  const char* log_dir;
  //! prebuilt data directory. defaults to ${shared_data_dir}/build
  const char* prebuilt_data_dir;
  //! staging directory. defaults to ${user_data_dir}/build
  const char* staging_dir;
} RimeTraits;

typedef struct {
  int length;
  int cursor_pos;
  int sel_start;
  int sel_end;
  char* preedit;
} RimeComposition;

typedef struct rime_candidate_t {
  char* text;
  char* comment;
  void* reserved;
} RimeCandidate;

typedef struct {
  int page_size;
  int page_no;
  Bool is_last_page;
  int highlighted_candidate_index;
  int num_candidates;
  RimeCandidate* candidates;
  char* select_keys;
} RIME_FLAVORED(RimeMenu);

/*!
 *  Should be initialized by calling RIME_STRUCT_INIT(Type, var);
 */
typedef struct rime_commit_t {
  int data_size;
  // v0.9
  char* text;
} RimeCommit;

/*!
 *  Should be initialized by calling RIME_STRUCT_INIT(Type, var);
 */
typedef struct RIME_FLAVORED(rime_context_t) {
  int data_size;
  // v0.9
  RimeComposition composition;
  RIME_FLAVORED(RimeMenu) menu;
  // v0.9.2
  char* commit_text_preview;
  char** select_labels;
} RIME_FLAVORED(RimeContext);

/*!
 *  Should be initialized by calling RIME_STRUCT_INIT(Type, var);
 */
typedef struct RIME_FLAVORED(rime_status_t) {
  int data_size;
  // v0.9
  char* schema_id;
  char* schema_name;
  Bool is_disabled;
  Bool is_composing;
  Bool is_ascii_mode;
  Bool is_full_shape;
  Bool is_simplified;
  Bool is_traditional;
  Bool is_ascii_punct;
} RIME_FLAVORED(RimeStatus);

typedef struct rime_candidate_list_iterator_t {
  void* ptr;
  int index;
  RimeCandidate candidate;
} RimeCandidateListIterator;

typedef struct rime_config_t {
  void* ptr;
} RimeConfig;

typedef struct rime_config_iterator_t {
  void* list;
  void* map;
  int index;
  const char* key;
  const char* path;
} RimeConfigIterator;

typedef struct rime_schema_list_item_t {
  char* schema_id;
  char* name;
  void* reserved;
} RimeSchemaListItem;

typedef struct rime_schema_list_t {
  size_t size;
  RimeSchemaListItem* list;
} RimeSchemaList;

typedef struct rime_string_slice_t {
  const char* str;
  size_t length;
} RimeStringSlice;

/*!
 * - on loading schema:
 *   + message_type="schema", message_value="luna_pinyin/Luna Pinyin"
 * - on changing mode:
 *   + message_type="option", message_value="ascii_mode"
 *   + message_type="option", message_value="!ascii_mode"
 * - on deployment:
 *   + session_id = 0, message_type="deploy", message_value="start"
 *   + session_id = 0, message_type="deploy", message_value="success"
 *   + session_id = 0, message_type="deploy", message_value="failure"
 *
 *   handler will be called with context_object as the first parameter
 *   every time an event occurs in librime, until RimeFinalize() is called.
 *   when handler is NULL, notification is disabled.
 */
typedef void (*RimeNotificationHandler)(void* context_object,
                                        RimeSessionId session_id,
                                        const char* message_type,
                                        const char* message_value);

/*!
 *  Extend the structure to publish custom data/functions in your specific
 * module
 */
typedef struct rime_custom_api_t {
  int data_size;
} RimeCustomApi;

typedef struct rime_module_t {
  int data_size;

  const char* module_name;
  void (*initialize)(void);
  void (*finalize)(void);
  RimeCustomApi* (*get_api)(void);
} RimeModule;

RIME_API Bool RimeRegisterModule(RimeModule* module);
RIME_API RimeModule* RimeFindModule(const char* module_name);

/*! The API structure
 *  RimeApi is for rime v1.0+
 */
typedef struct RIME_FLAVORED(rime_api_t) {
  int data_size;

  /*! setup
   *  Call this function before accessing any other API functions.
   */
  void (*setup)(RimeTraits* traits);

  /*! Set up the notification callbacks
   *  Receive notifications
   *  - on loading schema:
   *    + message_type="schema", message_value="luna_pinyin/Luna Pinyin"
   *  - on changing mode:
   *    + message_type="option", message_value="ascii_mode"
   *    + message_type="option", message_value="!ascii_mode"
   *  - on deployment:
   *    + session_id = 0, message_type="deploy", message_value="start"
   *    + session_id = 0, message_type="deploy", message_value="success"
   *    + session_id = 0, message_type="deploy", message_value="failure"
   *
   *  handler will be called with context_object as the first parameter
   *  every time an event occurs in librime, until RimeFinalize() is called.
   *  when handler is NULL, notification is disabled.
   */
  void (*set_notification_handler)(RimeNotificationHandler handler,
                                   void* context_object);

  // entry and exit

  void (*initialize)(RimeTraits* traits);
  void (*finalize)(void);

  Bool (*start_maintenance)(Bool full_check);
  Bool (*is_maintenance_mode)(void);
  void (*join_maintenance_thread)(void);

  // deployment

  void (*deployer_initialize)(RimeTraits* traits);
  Bool (*prebuild)(void);
  Bool (*deploy)(void);
  Bool (*deploy_schema)(const char* schema_file);
  Bool (*deploy_config_file)(const char* file_name, const char* version_key);

  Bool (*sync_user_data)(void);

  // session management

  RimeSessionId (*create_session)(void);
  Bool (*find_session)(RimeSessionId session_id);
  Bool (*destroy_session)(RimeSessionId session_id);
  void (*cleanup_stale_sessions)(void);
  void (*cleanup_all_sessions)(void);

  // input

  Bool (*process_key)(RimeSessionId session_id, int keycode, int mask);
  // return True if there is unread commit text
  Bool (*commit_composition)(RimeSessionId session_id);
  void (*clear_composition)(RimeSessionId session_id);

  // output

  Bool (*get_commit)(RimeSessionId session_id, RimeCommit* commit);
  Bool (*free_commit)(RimeCommit* commit);
  Bool (*get_context)(RimeSessionId session_id,
                      RIME_FLAVORED(RimeContext) * context);
  Bool (*free_context)(RIME_FLAVORED(RimeContext) * ctx);
  Bool (*get_status)(RimeSessionId session_id,
                     RIME_FLAVORED(RimeStatus) * status);
  Bool (*free_status)(RIME_FLAVORED(RimeStatus) * status);

  // runtime options

  void (*set_option)(RimeSessionId session_id, const char* option, Bool value);
  Bool (*get_option)(RimeSessionId session_id, const char* option);

  void (*set_property)(RimeSessionId session_id,
                       const char* prop,
                       const char* value);
  Bool (*get_property)(RimeSessionId session_id,
                       const char* prop,
                       char* value,
                       size_t buffer_size);

  Bool (*get_schema_list)(RimeSchemaList* schema_list);
  void (*free_schema_list)(RimeSchemaList* schema_list);

  Bool (*get_current_schema)(RimeSessionId session_id,
                             char* schema_id,
                             size_t buffer_size);
  Bool (*select_schema)(RimeSessionId session_id, const char* schema_id);

  // configuration

  Bool (*schema_open)(const char* schema_id, RimeConfig* config);
  Bool (*config_open)(const char* config_id, RimeConfig* config);
  Bool (*config_close)(RimeConfig* config);
  Bool (*config_get_bool)(RimeConfig* config, const char* key, Bool* value);
  Bool (*config_get_int)(RimeConfig* config, const char* key, int* value);
  Bool (*config_get_double)(RimeConfig* config, const char* key, double* value);
  Bool (*config_get_string)(RimeConfig* config,
                            const char* key,
                            char* value,
                            size_t buffer_size);
  const char* (*config_get_cstring)(RimeConfig* config, const char* key);
  Bool (*config_update_signature)(RimeConfig* config, const char* signer);
  Bool (*config_begin_map)(RimeConfigIterator* iterator,
                           RimeConfig* config,
                           const char* key);
  Bool (*config_next)(RimeConfigIterator* iterator);
  void (*config_end)(RimeConfigIterator* iterator);

  // testing

  Bool (*simulate_key_sequence)(RimeSessionId session_id,
                                const char* key_sequence);

  // module

  Bool (*register_module)(RimeModule* module);
  RimeModule* (*find_module)(const char* module_name);

  Bool (*run_task)(const char* task_name);

  //! \deprecated use get_shared_data_dir_s instead.
  const char* (*get_shared_data_dir)(void);
  //! \deprecated use get_user_data_dir_s instead.
  const char* (*get_user_data_dir)(void);
  //! \deprecated use get_sync_dir_s instead.
  const char* (*get_sync_dir)(void);

  const char* (*get_user_id)(void);
  void (*get_user_data_sync_dir)(char* dir, size_t buffer_size);

  //! initialize an empty config object
  /*!
   * should call config_close() to free the object
   */
  Bool (*config_init)(RimeConfig* config);
  //! deserialize config from a yaml string
  Bool (*config_load_string)(RimeConfig* config, const char* yaml);

  // configuration: setters
  Bool (*config_set_bool)(RimeConfig* config, const char* key, Bool value);
  Bool (*config_set_int)(RimeConfig* config, const char* key, int value);
  Bool (*config_set_double)(RimeConfig* config, const char* key, double value);
  Bool (*config_set_string)(RimeConfig* config,
                            const char* key,
                            const char* value);

  // configuration: manipulating complex structures
  Bool (*config_get_item)(RimeConfig* config,
                          const char* key,
                          RimeConfig* value);
  Bool (*config_set_item)(RimeConfig* config,
                          const char* key,
                          RimeConfig* value);
  Bool (*config_clear)(RimeConfig* config, const char* key);
  Bool (*config_create_list)(RimeConfig* config, const char* key);
  Bool (*config_create_map)(RimeConfig* config, const char* key);
  size_t (*config_list_size)(RimeConfig* config, const char* key);
  Bool (*config_begin_list)(RimeConfigIterator* iterator,
                            RimeConfig* config,
                            const char* key);

  //! get raw input
  /*!
   *  NULL is returned if session does not exist.
   *  the returned pointer to input string will become invalid upon editing.
   */
  const char* (*get_input)(RimeSessionId session_id);

  //! caret position in terms of raw input
  size_t (*get_caret_pos)(RimeSessionId session_id);

  //! select a candidate at the given index in candidate list.
  Bool (*select_candidate)(RimeSessionId session_id, size_t index);

  //! get the version of librime
  const char* (*get_version)(void);

  //! set caret position in terms of raw input
  void (*set_caret_pos)(RimeSessionId session_id, size_t caret_pos);

  //! select a candidate from current page.
  Bool (*select_candidate_on_current_page)(RimeSessionId session_id,
                                           size_t index);

  //! access candidate list.
  Bool (*candidate_list_begin)(RimeSessionId session_id,
                               RimeCandidateListIterator* iterator);
  Bool (*candidate_list_next)(RimeCandidateListIterator* iterator);
  void (*candidate_list_end)(RimeCandidateListIterator* iterator);

  //! access config files in user data directory, eg. user.yaml and
  //! installation.yaml
  Bool (*user_config_open)(const char* config_id, RimeConfig* config);

  Bool (*candidate_list_from_index)(RimeSessionId session_id,
                                    RimeCandidateListIterator* iterator,
                                    int index);

  //! prebuilt data directory.
  //! \deprecated use get_prebuilt_data_dir_s instead.
  const char* (*get_prebuilt_data_dir)(void);
  //! staging directory, stores data files deployed to a Rime client.
  //! \deprecated use get_staging_dir_s instead.
  const char* (*get_staging_dir)(void);

  //! \deprecated for capnproto API, use "proto" module from librime-proto
  //! plugin.
  void (*commit_proto)(RimeSessionId session_id,
                       RIME_PROTO_BUILDER* commit_builder);
  void (*context_proto)(RimeSessionId session_id,
                        RIME_PROTO_BUILDER* context_builder);
  void (*status_proto)(RimeSessionId session_id,
                       RIME_PROTO_BUILDER* status_builder);

  const char* (*get_state_label)(RimeSessionId session_id,
                                 const char* option_name,
                                 Bool state);

  //! delete a candidate at the given index in candidate list.
  Bool (*delete_candidate)(RimeSessionId session_id, size_t index);
  //! delete a candidate from current page.
  Bool (*delete_candidate_on_current_page)(RimeSessionId session_id,
                                           size_t index);

  RimeStringSlice (*get_state_label_abbreviated)(RimeSessionId session_id,
                                                 const char* option_name,
                                                 Bool state,
                                                 Bool abbreviated);

  Bool (*set_input)(RimeSessionId session_id, const char* input);

  void (*get_shared_data_dir_s)(char* dir, size_t buffer_size);
  void (*get_user_data_dir_s)(char* dir, size_t buffer_size);
  void (*get_prebuilt_data_dir_s)(char* dir, size_t buffer_size);
  void (*get_staging_dir_s)(char* dir, size_t buffer_size);
  void (*get_sync_dir_s)(char* dir, size_t buffer_size);

  //! highlight a selection without committing
  Bool (*highlight_candidate)(RimeSessionId session_id, size_t index);
  //! highlight a selection without committing
  Bool (*highlight_candidate_on_current_page)(RimeSessionId session_id,
                                              size_t index);

  Bool (*change_page)(RimeSessionId session_id, Bool backward);

  //! 设置光标前上文文本 (weasel TSF 前端在按键时获取, server 调用)
  void (*set_context_text)(const char* text);
  //! 获取光标前上文文本 (lua 通过 rime_api 调用; 未设置时返回空串)
  const char* (*get_context_text)(void);
  //! 光标前上文是否已由 TSF 前端成功采集过 (True 时 get_context_text
  //! 的空串是"合法空上文"而非"采集不可用"; False 表示 TSF 采集从未成功,
  //! 调用方应回退到上屏历史 commit_history)
  Bool (*context_text_valid)(void);
  //! 编辑键 (退格/删除/导航/回车) 或窗口切换后调用: 清空光标前文本缓存,
  //! 并递增 reset 代次——llm_filter 的 commit-history 兜底由此从头积累。
  //! reason 为触发场景字符串 (editkey:backspace / editkey:navigation /
  //! window:focus 等, 客户端 TSF 传入), 仅用于日志诊断
  void (*reset_context_text)(const char* reason);
  //! 当前 reset 代次 (llm_filter 消费: 代次变化 = 旧上屏历史作废)
  int (*context_reset_generation)(void);
  //! 光标前文本最后送达距今的毫秒数 (~0ULL = 从未送达)。
  //! llm_filter 新鲜度判定: 5s 内送达的 TSF 文本直接可信, 跳过
  //! "fallback 尾部须在 TSF 文本中"的重合检测 (该判据在光标移动后
  //! 打词时必然误判——新词不在打词前采集的文本中)
  unsigned long long (*context_text_age_ms)(void);
  //! 注册光标前文本更新回调 (set_context_text 每次送达时触发,
  //! 用于 llm_filter 在无 commit 的场景 (切窗后/模型加载完成) 预解码上文)
  void (*set_context_changed_callback)(void (*callback)(const char* text));
} RIME_FLAVORED(RimeApi);


//! Register a hook fired the instant the reset generation increments
//! (2026-09-14, align signal timing with the plugin edition): invalidate the
//! COM snapshot + kick a delayed re-read the moment the edit-key IPC arrives,
//! instead of at the next full-code scoring pass (one keystroke late: first
//! word after an edit got an empty context). Hook runs on the server IPC
//! thread outside locks and must be non-blocking. Pass nullptr to unregister.
RIME_API void RimeSetContextResetHook(void (*hook)(void* user_data,
                                                  const char* reason),
                                      void* user_data);

//! 无按键刷新（2026-11-23 第②段）：丢弃未确认的组合段并重译当前输入。
//! LLM 整句评分的异步结果落地后由前端（weasel server，经 IPC
//! WEASEL_IPC_REFRESH）调用——新首选无需再按一个键即可上屏。
//! 走 Context::RefreshNonConfirmedComposition：命中已确认段之前的部分不动，
//! 未确认段被 pop 后 Forward + 重译。代价 = 候选高亮回第 1 页（引擎语义）。
//! 返回 True = 确实发生了重译（存在未确认段）。
RIME_API Bool RimeRefreshComposition(RimeSessionId session_id);

//! LLM 异步整句结果代次（2026-11-23 第②段）：llm_filter 每落地一份新的
//! 整句评分结果自增。前端刷新轮询据此门控——代次未变直接返回，避免
//! 每 120ms 触发一次无意义的组合区重译（会把候选高亮反复打回第 1 页）。
//! 0 = 从未有结果（方案未启用 llm_filter / 未开启组句候选）。
RIME_API int RimeLlmAsyncRevision(void);

//! 是否有待执行的前缀确认（2026-11-23 晚修）：llm_filter 判定通过后挂起
//! 一个前缀确认，由刷新路径执行（PushInput 的 notifier 里执行会让该键
//! 异常无响应）。前端刷新轮询在代次未变时也据此放行一次重译，否则挂起
//! 的确认要等下一个 LLM 结果落地才生效。
RIME_API Bool RimeLlmPendingConfirm(void);

//! Auto cloud-rebeam hint state (2026-12-15; source UI, independent hint bar).
//! state: 1 = computing, 2 = ready (sentence differs from candidate 0).
//! text_buf = recomputed sentence (UTF-8), key_buf = selection key display.
//! Returns False when hidden / not composing / stale / feature off.
//! NOTE: ASCII only -- rime_api.h is compiled by plugin projects without
//! /utf-8; keep Chinese out of this block.
RIME_API Bool RimeLlmCloudHint(RimeSessionId session_id, int* state,
                               char* text_buf, size_t text_buf_size,
                               char* key_buf, size_t key_buf_size);

//! Length-key ruler (2026-12-13; source UI). When candidate 0 is the LLM
//! first sentence and the 67890 length-key snapshot is fresh, write the
//! codepoint span of chars 6-10 as "start,count" (0-based, i.e. "5,count").
//! The frontend draws that range in a dedicated color, same channel as the
//! sentence-diff HIGHLIGHTED attributes. False when not applicable (word
//! mode / pkeys off / stale snapshot / sentence shorter than 6 chars /
//! candidate 0 text mismatch). Buffers untouched on False.
//! NOTE: ASCII only -- rime_api.h is compiled by plugin projects without
//! /utf-8; keep Chinese out of this block.
RIME_API Bool RimeGetCandidatePkeys(RimeSessionId session_id, int index,
                                    char* span_buf, size_t span_buf_size);

//! 候选类标（2026-11-27，无头探针 --cls 用）：取当前组合候选列表第 index 条
//! 的原生 type、span 与联想类。联想类判定与 llm_filter 的 cand_is_completion
//! 同构：type=="completion" 成立；uniquified/shadow 经 GetGenuineCandidates
//! 展开，有 genuine 且全部 completion 才成立。type 写入 type_buf（NUL 终止），
//! start/end = 候选覆盖的输入字符区间，comp = 联想类 1/0。成功返回 True。
RIME_API Bool RimeGetCandidateCls(RimeSessionId session_id, int index,
                                  char* type_buf, size_t type_buf_size,
                                  int* start, int* end, int* comp);

//! 调试（Phase 2 数据构建）：把 text 写成会话 commit_history 最新一条，
//! 供原生组句 GetPrecedingText 使用（headless 组句生成器按窗注入上文）。
RIME_API void RimeSetPrecedingText(RimeSessionId session_id, const char* text);

//! 原生组句调试（Phase 2）：第 index 条候选若为 sentence，返回首词文本
//! （lead_buf，NUL 终止）、句权重（weight，log 域）、词数（words）与首词在
//! 输入码中的结束位置（lead_end；失败 -1）。实现见 llm_filter.cc。
RIME_API Bool RimeGetCandidateSentenceInfo(RimeSessionId session_id, int index,
                                           char* lead_buf, size_t lead_buf_size,
                                           double* weight, int* words,
                                           int* lead_end);

//! Sentence diff highlight (2026-12-10; source-version UI). If candidate
//! `index` and candidate 0 are both sentence slots (type sentence/ngram_group),
//! write the codepoint spans of `index` text that differ from candidate 0 as
//! "start,count;start,count" (0-based). Returns False when not applicable,
//! when text is identical/a strict prefix, or when >8 chars differ.
//! NOTE: ASCII only -- rime_api.h is compiled by plugin projects without
//! /utf-8; keep Chinese out of this block.
RIME_API Bool RimeGetCandidateDiff(RimeSessionId session_id, int index,
                                   char* span_buf, size_t span_buf_size);
//! Beam dict-lex validate/generate (2026-12-07; Setup GUI calls this on
//! save with sentence mode): cache-key match = fresh; else derive + write
//! beam_lex.bin (runtime first-key path unchanged, feeds via LoadCache).
//! Returns 0=generated(apply-judge) 1=keep-judge 2=cache-fresh neg=failed;
//! status_buf always filled with UTF-8 text (may be NULL).
//! NOTE: keep this block pure ASCII -- rime_api.h is consumed by plugin
//! projects compiled WITHOUT /utf-8 (GBK codepage misreads UTF-8 Chinese
//! comment tail bytes and swallows the newline).
RIME_API int RimeLlmLexEnsure(const char* dict_name, const char* schema_id,
                              const char* user_dir, const char* shared_dir,
                              const char* model_path, int xingma,
                              char* status_buf, size_t buf_len);


//! 执行挂起的前缀确认（2026-11-27 方案 a，用户定案）：server 收到"续打键"
//! （小写字母）但尚未交给 rime 时调用——此刻 input 仍是上一键的原样，满足
//! 挂起确认的"input 未变"前提。打字期间 server 被逐键评分占满，TSF 的
//! REFRESH 插不进两键之间的空档，pending 会悬到提交边界被清；本入口让
//! 确认在续打键前落地（语义 = 确认前缀、剩余键继续）。组合已变（换窗回写）
//! 时引擎侧 input 校验自行拒绝。返回 True = 确实执行了确认。
RIME_API Bool RimeExecPendingConfirm(RimeSessionId session_id);

//! API entry
/*!
 *  Acquire the version controlled RimeApi structure.
 */
RIME_API RIME_FLAVORED(RimeApi) * RIME_FLAVORED(rime_get_api)(void);

//! Clients should test if an api function is available in the current version
//! before calling it.
#define RIME_API_AVAILABLE(api, func) \
  (RIME_STRUCT_HAS_MEMBER(*(api), (api)->func) && (api)->func)

// Initializer for MSVC and GCC.
// 2010 Joe Lowe. Released into the public domain.
#if defined(__GNUC__)
#define RIME_MODULE_INITIALIZER(f)                  \
  static void f(void) __attribute__((constructor)); \
  static void f(void)
#elif defined(_MSC_VER)
#pragma section(".CRT$XCU", read)
#define RIME_MODULE_INITIALIZER(f)                                 \
  static void __cdecl f(void);                                     \
  __declspec(allocate(".CRT$XCU")) void(__cdecl * f##_)(void) = f; \
  static void __cdecl f(void)
#endif

/*!
 *  Automatically register a rime module when the library is loaded.
 *  Clients should define functions called rime_<module_name>_initialize(),
 *  and rime_<module_name>_finalize().
 *  \sa core_module.cc for an example.
 */
#define RIME_REGISTER_MODULE(name)                       \
  void rime_require_module_##name() {}                   \
  RIME_MODULE_INITIALIZER(rime_register_module_##name) { \
    static RimeModule module = {0};                      \
    if (!module.data_size) {                             \
      RIME_STRUCT_INIT(RimeModule, module);              \
      module.module_name = #name;                        \
      module.initialize = rime_##name##_initialize;      \
      module.finalize = rime_##name##_finalize;          \
    }                                                    \
    RimeRegisterModule(&module);                         \
  }

/*!
 *  Customize the module by assigning additional functions, eg. module->get_api.
 */
#define RIME_REGISTER_CUSTOM_MODULE(name)                       \
  void rime_require_module_##name() {}                          \
  static void rime_customize_module_##name(RimeModule* module); \
  RIME_MODULE_INITIALIZER(rime_register_module_##name) {        \
    static RimeModule module = {0};                             \
    if (!module.data_size) {                                    \
      RIME_STRUCT_INIT(RimeModule, module);                     \
      module.module_name = #name;                               \
      module.initialize = rime_##name##_initialize;             \
      module.finalize = rime_##name##_finalize;                 \
      rime_customize_module_##name(&module);                    \
    }                                                           \
    RimeRegisterModule(&module);                                \
  }                                                             \
  static void rime_customize_module_##name(RimeModule* module)

/*!
 *  Defines a constant for a list of module names.
 */
#define RIME_MODULE_LIST(var, ...) const char* var[] = {__VA_ARGS__, NULL}

/*!
 *  Register a phony module which, when loaded, will load a list of modules.
 *  \sa setup.cc for an example.
 */
#define RIME_REGISTER_MODULE_GROUP(name, ...)                       \
  static RIME_MODULE_LIST(rime_##name##_module_group, __VA_ARGS__); \
  static void rime_##name##_initialize() {                          \
    rime::LoadModules(rime_##name##_module_group);                  \
  }                                                                 \
  static void rime_##name##_finalize() {}                           \
  RIME_REGISTER_MODULE(name)

#ifdef __cplusplus
}
#endif

#endif  // RIME_API_H_
