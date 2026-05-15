#include "onnxruntime_c_api.h"
#include "tokenizers_c.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define MODEL_PATH      "../../models/bge-small-zh-v1.5.onnx"
#define TOKENIZER_PATH  "../../models/tokenizer.json"
#define HIDDEN_DIM      512

static const OrtApi  *g_ort = NULL;
static OrtEnv        *env   = NULL;
static OrtSession    *session = NULL;
static OrtMemoryInfo *memory_info = NULL;
static TokenizerHandle *tok = NULL;

/* ---- 初始化（程序启动时调一次）---- */
static int init(void) {
    g_ort = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    g_ort->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "demo", &env);

    OrtSessionOptions *so = NULL;
    g_ort->CreateSessionOptions(&so);
    g_ort->SetIntraOpNumThreads(so, 1);
    g_ort->CreateSession(env, MODEL_PATH, so, &session);
    g_ort->ReleaseSessionOptions(so);
    g_ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &memory_info);

    tok = tokenizer_load(TOKENIZER_PATH);
    return (session && tok) ? 0 : -1;
}

/* ---- 销毁 ---- */
static void destroy(void) {
    if (tok)         tokenizer_free(tok);
    if (memory_info) g_ort->ReleaseMemoryInfo(memory_info);
    if (session)     g_ort->ReleaseSession(session);
    if (env)         g_ort->ReleaseEnv(env);
}

/* ---- 核心函数：文本 → 512 维归一化向量 ---- */
float *text_to_embedding(const char *text) {
    /* 1. 分词 */
    size_t seq_len = 0;
    int64_t *input_ids = tokenizer_encode(tok, text, &seq_len);
    if (!input_ids || seq_len == 0) return NULL;

    /* 2. attention_mask（全 1） */
    int64_t *attn_mask = malloc(sizeof(int64_t) * seq_len);
    for (size_t i = 0; i < seq_len; i++) attn_mask[i] = 1;

    /* 3. ONNX 推理 */
    int64_t shape[] = {1, (int64_t)seq_len};
    OrtValue *inputs[2] = {NULL};
    const char *in_names[]  = {"input_ids", "attention_mask"};
    const char *out_names[] = {"last_hidden_state"};
    OrtValue *output = NULL;

    g_ort->CreateTensorWithDataAsOrtValue(
        memory_info, input_ids, sizeof(int64_t)*seq_len,
        shape, 2, ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, &inputs[0]);
    g_ort->CreateTensorWithDataAsOrtValue(
        memory_info, attn_mask, sizeof(int64_t)*seq_len,
        shape, 2, ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, &inputs[1]);

    g_ort->Run(session, NULL, in_names, (const OrtValue *const *)inputs, 2,
               out_names, 1, &output);

    float *hidden = NULL;
    g_ort->GetTensorMutableData(output, (void **)&hidden);

    /* 4. mean pooling + L2 归一化 */
    float *emb = malloc(HIDDEN_DIM * sizeof(float));
    memset(emb, 0, HIDDEN_DIM * sizeof(float));
    float mask_sum = 0;
    for (int t = 0; t < (int)seq_len; t++) {
        if (attn_mask[t] == 0) continue;
        mask_sum += 1;
        for (int d = 0; d < HIDDEN_DIM; d++)
            emb[d] += hidden[t * HIDDEN_DIM + d];
    }
    if (mask_sum > 0)
        for (int d = 0; d < HIDDEN_DIM; d++) emb[d] /= mask_sum;

    float norm = 0;
    for (int d = 0; d < HIDDEN_DIM; d++) norm += emb[d] * emb[d];
    norm = sqrtf(norm);
    if (norm > 1e-8f)
        for (int d = 0; d < HIDDEN_DIM; d++) emb[d] /= norm;

    /* 清理 */
    g_ort->ReleaseValue(inputs[0]);
    g_ort->ReleaseValue(inputs[1]);
    g_ort->ReleaseValue(output);
    tokenizer_free_ids(input_ids, seq_len);
    free(attn_mask);
    return emb;
}

/* ---- 主函数 ---- */
int main(void) {
    if (init() != 0) {
        fprintf(stderr, "init failed\n");
        return 1;
    }

    const char *text = "我想实现一个文本抄袭检测系统";
    float *vec = text_to_embedding(text);

    if (!vec) {
        fprintf(stderr, "embedding failed\n");
        destroy();
        return 1;
    }

    printf("text: %s\n", text);
    printf("dim:  %d\n", HIDDEN_DIM);
    printf("vec[:10]: ");
    for (int i = 0; i < 10; i++) printf("%.6f ", vec[i]);
    printf("\n");

    /* 验证 L2 范数 */
    float norm = 0;
    for (int i = 0; i < HIDDEN_DIM; i++) norm += vec[i] * vec[i];
    printf("L2 norm: %.6f\n", sqrtf(norm));

    free(vec);
    destroy();
    return 0;
}
