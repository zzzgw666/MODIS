/* =====================================================================
 * kvs_embedding.c —— 基于 ONNX Runtime 的文本转向量实现
 *
 * 模型：bge-small-zh-v1.5（512 维），通过 mean-pooling + L2 归一化
 * 将中文文本映射到语义向量空间，用于余弦相似度比较。
 *
 * 路径约定：
 *   模型与 tokenizer 相对于进程工作目录定位，见下方宏定义。
 * ===================================================================== */

#include "kvs_embedding.h"
#include "kvs_text_preprocess.h"

#include "kvs_alloc.h"
#include "kvs_log.h"

#include "onnxruntime_c_api.h"
#include "tokenizers_c.h"

#include <math.h>
#include <string.h>

/* 模型文件路径（相对于进程工作目录） */
#define EMBEDDING_MODEL_PATH     "embedding/models/bge-small-zh-v1.5.onnx"
#define EMBEDDING_TOKENIZER_PATH "embedding/models/tokenizer.json"

/* ONNX Runtime 全局句柄 */
static const OrtApi  *g_ort_api = NULL;
static OrtEnv        *g_ort_env = NULL;
static OrtSession    *g_ort_session = NULL;
static OrtMemoryInfo *g_ort_mem_info = NULL;
static TokenizerHandle *g_tokenizer = NULL;

static int g_embedding_ready = 0;

/* ---- 初始化（进程启动时调一次）---- */
int kvs_embedding_init(void) {
    if (g_embedding_ready)
        return 0;

    g_ort_api = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    if (g_ort_api == NULL) {
        KVS_LOGW("Embedding", "OrtGetApiBase 失败");
        return -1;
    }

    OrtStatus *st = g_ort_api->CreateEnv(ORT_LOGGING_LEVEL_WARNING,
        "kvs_embedding", &g_ort_env);
    if (st != NULL) {
        KVS_LOGW("Embedding", "CreateEnv 失败");
        g_ort_env = NULL;
        return -1;
    }

    OrtSessionOptions *so = NULL;
    st = g_ort_api->CreateSessionOptions(&so);
    if (st != NULL) {
        KVS_LOGW("Embedding", "CreateSessionOptions 失败");
        g_ort_api->ReleaseStatus(st);
        g_ort_api->ReleaseEnv(g_ort_env);
        g_ort_env = NULL;
        return -1;
    }
    st = g_ort_api->SetIntraOpNumThreads(so, 1);
    if (st != NULL)
        g_ort_api->ReleaseStatus(st);
    st = g_ort_api->CreateSession(g_ort_env,
        EMBEDDING_MODEL_PATH, so, &g_ort_session);
    g_ort_api->ReleaseSessionOptions(so);
    if (st != NULL) {
        KVS_LOGW("Embedding", "CreateSession 失败: %s", EMBEDDING_MODEL_PATH);
        g_ort_session = NULL;
        return -1;
    }

    st = g_ort_api->CreateCpuMemoryInfo(OrtArenaAllocator,
        OrtMemTypeDefault, &g_ort_mem_info);
    if (st != NULL) {
        KVS_LOGW("Embedding", "CreateCpuMemoryInfo 失败");
        g_ort_mem_info = NULL;
        return -1;
    }

    g_tokenizer = tokenizer_load(EMBEDDING_TOKENIZER_PATH);
    if (g_tokenizer == NULL) {
        KVS_LOGW("Embedding", "tokenizer_load 失败: %s",
            EMBEDDING_TOKENIZER_PATH);
        return -1;
    }

    g_embedding_ready = 1;
    KVS_LOGN("Embedding", "模型与 tokenizer 初始化完成 (dim=%d)", KVS_EMBEDDING_DIM);
    return 0;
}

/* ---- 销毁 ---- */
void kvs_embedding_destroy(void) {
    if (!g_embedding_ready)
        return;

    if (g_tokenizer != NULL) {
        tokenizer_free(g_tokenizer);
        g_tokenizer = NULL;
    }
    if (g_ort_mem_info != NULL) {
        g_ort_api->ReleaseMemoryInfo(g_ort_mem_info);
        g_ort_mem_info = NULL;
    }
    if (g_ort_session != NULL) {
        g_ort_api->ReleaseSession(g_ort_session);
        g_ort_session = NULL;
    }
    if (g_ort_env != NULL) {
        g_ort_api->ReleaseEnv(g_ort_env);
        g_ort_env = NULL;
    }

    g_embedding_ready = 0;
    KVS_LOGN("Embedding", "资源已释放");
}


/* ---- 核心：文本 → 512 维归一化向量 ---- */
float *kvs_embedding_text_to_vec(const char *text, int text_len) {
    if (!g_embedding_ready || text == NULL || text_len <= 0)
        return NULL;

    /* 预处理：去除标点、多余空格、换行等格式噪声，保留核心语义字符 */
    int clean_len = 0;
    char *clean_text = kvs_text_preprocess(text, text_len, &clean_len);
    if (clean_text == NULL || clean_len == 0) {
        kvs_free(clean_text);
        return NULL;
    }

    /* 1. 分词 */
    size_t seq_len = 0;
    int64_t *input_ids = tokenizer_encode(g_tokenizer, clean_text, &seq_len);
    kvs_free(clean_text);
    if (input_ids == NULL || seq_len == 0)
        return NULL;

    /* 2. attention_mask（全 1） */
    int64_t *attn_mask = (int64_t *)kvs_malloc(sizeof(int64_t) * seq_len);
    if (attn_mask == NULL) {
        tokenizer_free_ids(input_ids, seq_len);
        return NULL;
    }
    for (size_t i = 0; i < seq_len; i++)
        attn_mask[i] = 1;

    /* 3. ONNX 推理 */
    int64_t shape[] = {1, (int64_t)seq_len};
    OrtValue *inputs[2] = {NULL};
    const char *in_names[]  = {"input_ids", "attention_mask"};
    const char *out_names[] = {"last_hidden_state"};
    OrtValue *output = NULL;

    OrtStatus *st = g_ort_api->CreateTensorWithDataAsOrtValue(
        g_ort_mem_info, input_ids, sizeof(int64_t) * seq_len,
        shape, 2, ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, &inputs[0]);
    if (st != NULL) {
        g_ort_api->ReleaseStatus(st);
        tokenizer_free_ids(input_ids, seq_len);
        kvs_free(attn_mask);
        return NULL;
    }
    st = g_ort_api->CreateTensorWithDataAsOrtValue(
        g_ort_mem_info, attn_mask, sizeof(int64_t) * seq_len,
        shape, 2, ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64, &inputs[1]);
    if (st != NULL) {
        g_ort_api->ReleaseStatus(st);
        g_ort_api->ReleaseValue(inputs[0]);
        tokenizer_free_ids(input_ids, seq_len);
        kvs_free(attn_mask);
        return NULL;
    }

    st = g_ort_api->Run(g_ort_session, NULL,
        in_names, (const OrtValue *const *)inputs, 2,
        out_names, 1, &output);

    float *hidden = NULL;
    if (st == NULL) {
        st = g_ort_api->GetTensorMutableData(output, (void **)&hidden);
        if (st != NULL) {
            g_ort_api->ReleaseStatus(st);
            hidden = NULL;
        }
    } else {
        g_ort_api->ReleaseStatus(st);
    }

    /* 4. mean pooling + L2 归一化 */
    float *emb = NULL;
    if (hidden != NULL) {
        emb = (float *)kvs_malloc(KVS_EMBEDDING_DIM * sizeof(float));
        if (emb != NULL) {
            memset(emb, 0, KVS_EMBEDDING_DIM * sizeof(float));
            float mask_sum = 0;
            for (int t = 0; t < (int)seq_len; t++) {
                if (attn_mask[t] == 0)
                    continue;
                mask_sum += 1;
                for (int d = 0; d < KVS_EMBEDDING_DIM; d++)
                    emb[d] += hidden[t * KVS_EMBEDDING_DIM + d];
            }
            if (mask_sum > 0) {
                for (int d = 0; d < KVS_EMBEDDING_DIM; d++)
                    emb[d] /= mask_sum;
            }

            float norm = 0;
            for (int d = 0; d < KVS_EMBEDDING_DIM; d++)
                norm += emb[d] * emb[d];
            norm = sqrtf(norm);
            if (norm > 1e-8f) {
                for (int d = 0; d < KVS_EMBEDDING_DIM; d++)
                    emb[d] /= norm;
            }
        }
    }

    /* 清理 */
    if (output != NULL)
        g_ort_api->ReleaseValue(output);
    if (inputs[0] != NULL)
        g_ort_api->ReleaseValue(inputs[0]);
    if (inputs[1] != NULL)
        g_ort_api->ReleaseValue(inputs[1]);
    tokenizer_free_ids(input_ids, seq_len);
    kvs_free(attn_mask);

    return emb;
}
