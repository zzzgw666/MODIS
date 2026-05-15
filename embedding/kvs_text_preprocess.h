/* =====================================================================
 * kvs_text_preprocess.h —— 文本去噪预处理
 *
 * 对 UTF-8 文本做格式噪声清洗，不改变语义内容，目的：
 *   消除无关字符扰动，让相同语义不同写法的文本产生几乎一致的向量。
 * ===================================================================== */
#ifndef KVS_TEXT_PREPROCESS_H
#define KVS_TEXT_PREPROCESS_H

/*
 * 文本预处理：去除标点、特殊符号、emoji、换行/制表等格式噪声。
 *
 * 规则：
 *   - 中文（CJK）字符间删除所有空格，中英边界不留空格
 *   - 英文/数字单词间保留单个空格，连续空格合并为 1 个
 *   - 删除：标点、特殊符号、emoji、乱码字节
 *   - 归一化：\n \t \r 全角空格 → ASCII 空格（再经上述规则处理）
 *
 * 输入 text 为 const 不修改，返回 kvs_malloc 分配的 '\0' 结尾新串。
 * 输出长度通过 out_len 返回（可传 NULL）。
 * 调用方负责 kvs_free 释放返回的字符串。
 */
char *kvs_text_preprocess(const char *text, int text_len, int *out_len);

#endif
