/* =====================================================================
 * kvs_embedding.h —— 文本转向量（embedding）封装
 *
 * 基于 bge-small-zh-v1.5 + ONNX Runtime，将任意 UTF-8 文本映射为
 * 512 维归一化浮点向量，供 SETV/GETV 做余弦相似度比较。
 *
 * 用法：
 *   init_kvengine() 中调用 kvs_embedding_init()   —— 进程启动一次
 *   dest_kvengine() 中调用 kvs_embedding_destroy() —— 进程退出一次
 *   kvs_embedding_text_to_vec(text, len)           —— 每请求调用，
 *     返回 kvs_malloc 分配的 float[512]，调用方负责 kvs_free。
 * ===================================================================== */
#ifndef KVS_EMBEDDING_H
#define KVS_EMBEDDING_H

#define KVS_EMBEDDING_DIM 512

/* 初始化 ONNX 模型与 tokenizer；返回 0 成功，-1 失败 */
int kvs_embedding_init(void);

/* 释放 ONNX 模型与 tokenizer 占用的资源 */
void kvs_embedding_destroy(void);

/*
 * 将长度为 text_len 的文本 text 转换为 512 维 L2 归一化向量。
 * 返回 kvs_malloc 分配的 float*（调用方负责 kvs_free），失败返回 NULL。
 *
 * 注意：text 不需要 '\\0' 结尾，内部会先做预处理再分词。
 */
float *kvs_embedding_text_to_vec(const char *text, int text_len);

#endif
