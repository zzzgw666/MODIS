#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <assert.h>

#include "onnxruntime_c_api.h"
#include "tokenizers_c.h"

static const OrtApi *g_ort;
static OrtEnv *env;
static OrtSession *session;
static OrtMemoryInfo *memory_info;
static TokenizerHandle *tok;

static void init(const char *model_path, const char *tokenizer_path) {
    g_ort = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    assert(g_ort != NULL);

    OrtStatus *st;
    st = g_ort->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "sim_demo", &env);
    assert(st == NULL);

    OrtSessionOptions *so = NULL;
    g_ort->CreateSessionOptions(&so);
    g_ort->SetIntraOpNumThreads(so, 1);
    g_ort->SetSessionGraphOptimizationLevel(so, ORT_ENABLE_ALL);
    st = g_ort->CreateSession(env, model_path, so, &session);
    assert(st == NULL);
    g_ort->ReleaseSessionOptions(so);

    st = g_ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &memory_info);
    assert(st == NULL);

    tok = tokenizer_load(tokenizer_path);
    assert(tok != NULL);
}

static float *text_to_embedding(const char *text) {
    size_t seq_len;
    int64_t *input_ids = tokenizer_encode(tok, text, &seq_len);
    if (seq_len == 0) {
        float *emb = calloc(512, sizeof(float));
        tokenizer_free_ids(input_ids, seq_len);
        return emb;
    }

    int64_t *attn_mask = malloc(sizeof(int64_t) * seq_len);
    for (size_t i = 0; i < seq_len; i++) attn_mask[i] = 1;

    int64_t shape[] = {1, (int64_t)seq_len};
    OrtValue *inputs[2] = {NULL};
    const char *in_names[]  = {"input_ids", "attention_mask"};
    const char *out_names[] = {"last_hidden_state"};
    OrtValue *output = NULL;

    g_ort->CreateTensorWithDataAsOrtValue(
        memory_info, input_ids, sizeof(int64_t) * seq_len,
        shape, 2, ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, &inputs[0]);
    g_ort->CreateTensorWithDataAsOrtValue(
        memory_info, attn_mask, sizeof(int64_t) * seq_len,
        shape, 2, ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, &inputs[1]);

    OrtStatus *st = g_ort->Run(session, NULL, in_names,
        (const OrtValue *const *)inputs, 2, out_names, 1, &output);
    assert(st == NULL);

    float *hidden = NULL;
    g_ort->GetTensorMutableData(output, (void **)&hidden);

    float *emb = calloc(512, sizeof(float));
    for (int t = 0; t < (int)seq_len; t++) {
        for (int d = 0; d < 512; d++)
            emb[d] += hidden[t * 512 + d];
    }
    for (int d = 0; d < 512; d++)
        emb[d] /= (float)seq_len;

    float norm = 0.0f;
    for (int d = 0; d < 512; d++) norm += emb[d] * emb[d];
    norm = sqrtf(norm);
    if (norm > 1e-8f)
        for (int d = 0; d < 512; d++) emb[d] /= norm;

    g_ort->ReleaseValue(inputs[0]);
    g_ort->ReleaseValue(inputs[1]);
    g_ort->ReleaseValue(output);
    tokenizer_free_ids(input_ids, seq_len);
    free(attn_mask);
    return emb;
}

static float cosine_similarity(const float *a, const float *b, int dim) {
    float dot = 0.0f;
    for (int i = 0; i < dim; i++) dot += a[i] * b[i];
    return dot;
}

typedef struct { const char *a; const char *b; } Pair;

int main(void) {
    Pair pairs[] = {
        /* 中文 — 语义相似 */
        {"哈希是啥",         "讲讲哈希"},
        {"哈希是啥",         "啥是哈希"},
        {"我想实现文本抄袭检测", "文本抄袭检测系统实现"},
        {"今天天气真好",     "今日天气不错"},
        {"如何学习编程",     "编程入门方法"},
        /* 中文 — 语义不相似 */
        {"今天天气真好",     "比特币暴跌"},
        {"如何学习编程",     "红烧肉的做法"},
        /* 英文 — 语义相似 */
        {"What is hashing",       "Explain hashing to me"},
        {"How to learn programming", "Programming for beginners"},
        {"The weather is nice today", "It is a beautiful day"},
        /* 英文 — 语义不相似 */
        {"How to learn programming", "How to cook pasta"},
        {"The weather is nice today", "Bitcoin price crash"},
    };
    int n = sizeof(pairs) / sizeof(pairs[0]);

    printf("Loading model...\n");
    init("../../models/bge-small-zh-v1.5.onnx", "../../models/tokenizer.json");
    printf("=== C (ONNX Runtime) ===\n");

    for (int i = 0; i < n; i++) {
        float *emb_a = text_to_embedding(pairs[i].a);
        float *emb_b = text_to_embedding(pairs[i].b);
        float sim = cosine_similarity(emb_a, emb_b, 512);
        printf("[%2d] %.6f  | A: %s\n", i, sim, pairs[i].a);
        printf("     %-*s  | B: %s\n", 8, "", pairs[i].b);
        free(emb_a);
        free(emb_b);
    }

    tokenizer_free(tok);
    g_ort->ReleaseMemoryInfo(memory_info);
    g_ort->ReleaseSession(session);
    g_ort->ReleaseEnv(env);
    return 0;
}
