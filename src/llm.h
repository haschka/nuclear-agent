/* llm.h - OpenAI-compatible chat completions with streaming
 *
 * Works with llama.cpp, vLLM, qe, SGLang, Ollama's /v1 and hosted
 * OpenAI-style APIs. Reasoning arrives as reasoning_content / reasoning
 * deltas or inline <think>...</think>; tool calls as tool_calls deltas or,
 * when the server's parser missed them, as Qwen-style text in the content
 * (<tool_call>{json}</tool_call> or <tool_call><function=name><parameter=
 * p>v</parameter></function></tool_call>) which is recovered here. */
#ifndef NA_LLM_H
#define NA_LLM_H

#include "agent.h"
#include "conf.h"

typedef struct {
    void (*on_reasoning)(void *ud, const char *s, size_t n);
    void (*on_content)(void *ud, const char *s, size_t n);
    /* a tool call starts (name known) or its arguments grow */
    void (*on_tool)(void *ud, int idx, const char *id, const char *name, const char *args_delta);
    /* every stream chunk (for the token counter); hidden: not visible text */
    void (*on_chunk)(void *ud, int hidden);
    /* the server sent something (a keep-alive comment counts) */
    void (*on_alive)(void *ud);
    /* replace what was reported so far (text taken for an answer turned
     * out to be reasoning: a template that opens <think> itself) */
    void (*on_replace)(void *ud, const char *content, const char *reasoning);
    void *ud;
} llm_cb;

typedef struct {
    char *content;
    char *reasoning;
    toolcall_t *calls;
    int ncalls;
    char *finish_reason;
    int prompt_tokens, completion_tokens, cached_tokens;
    long http_status;
    char *error;      /* NULL on success */
    int retryable;    /* 429 / 5xx / connection lost before any output or within a tool call */
    int ctx_overflow; /* the server said the prompt is too long */
    int got_output;   /* any token arrived */
    int retry_after_s;
} llm_result;

/* one completion; tools may be NULL. Blocks until the end of the stream,
 * an error, or *cancel. 0 ok, -1 error (out->error) */
int llm_chat(endpoint_t *ep, json_object *messages, json_object *tools, const llm_cb *cb,
             volatile int *cancel, llm_result *out);
void llm_result_free(llm_result *r);

/* ask the server for its models and context size; fills ep->detected_*;
 * 0 ok */
int llm_probe(endpoint_t *ep);

/* the Qwen text-form tool calls in content: remove them from *content and
 * return them (for tests and the non-native mode); schema types from tools
 * convert parameter values */
int llm_parse_text_calls(char **content, json_object *tools, toolcall_t **calls, int *ncalls);

/* the tool descriptions for a system prompt when the endpoint does not
 * take tools[] (Qwen's own format) */
char *llm_tools_prompt(json_object *tools);

#endif
