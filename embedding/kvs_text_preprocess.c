/* =====================================================================
 * kvs_text_preprocess.c —— 文本去噪预处理实现
 *
 * UTF-8 码点级遍历，逐字符分类处理：
 *   - CJK 汉字：直接保留，前后不留空格
 *   - ASCII 字母/数字：保留，单词间保留单个空格
 *   - 其余字符：标点、符号、emoji 等全部丢弃
 * ===================================================================== */

#include "kvs_text_preprocess.h"
#include "kvs_alloc.h"

#include <stdint.h>

/* =====================================================================
 * UTF-8 编解码辅助 —— 逐码点遍历
 * ===================================================================== */

static int utf8_decode(const char *s, int len, int *pos, uint32_t *cp) {
    int i = *pos;
    if (i >= len) return -1;

    unsigned char c = (unsigned char)s[i];
    int n;
    uint32_t codepoint;

    if ((c & 0x80) == 0) {
        n = 1;
        codepoint = c;
    } else if ((c & 0xE0) == 0xC0) {
        n = 2;
        codepoint = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        n = 3;
        codepoint = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        n = 4;
        codepoint = c & 0x07;
    } else {
        *pos = i + 1;
        return -1;
    }

    if (i + n > len) {
        *pos = len;
        return -1;
    }
    for (int j = 1; j < n; j++) {
        unsigned char byte = (unsigned char)s[i + j];
        if ((byte & 0xC0) != 0x80) {
            *pos = i + 1;
            return -1;
        }
        codepoint = (codepoint << 6) | (byte & 0x3F);
    }

    *pos = i + n;
    *cp = codepoint;
    return 0;
}

static int utf8_encode(uint32_t cp, char *out) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    } else if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    } else if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    } else if (cp < 0x110000) {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    return 0;
}

/* =====================================================================
 * 码点分类
 * ===================================================================== */

static int is_cjk(uint32_t cp) {
    return (cp >= 0x4E00 && cp <= 0x9FFF)   /* CJK 统一汉字 */
        || (cp >= 0x3400 && cp <= 0x4DBF)   /* CJK 扩展 A */
        || (cp >= 0x20000 && cp <= 0x2A6DF) /* CJK 扩展 B */
        || (cp >= 0x2A700 && cp <= 0x2B73F) /* CJK 扩展 C */
        || (cp >= 0x2B740 && cp <= 0x2B81F) /* CJK 扩展 D */
        || (cp >= 0x2B820 && cp <= 0x2CEAF) /* CJK 扩展 E */
        || (cp >= 0x2CEB0 && cp <= 0x2EBEF) /* CJK 扩展 F */
        || (cp >= 0x30000 && cp <= 0x3134F) /* CJK 扩展 G */
        || (cp >= 0x31350 && cp <= 0x323AF) /* CJK 扩展 H */
        || (cp >= 0xF900 && cp <= 0xFAFF)   /* CJK 兼容汉字 */
        || (cp >= 0x2F800 && cp <= 0x2FA1F);/* CJK 兼容汉字补充 */
}

static int is_ascii_letter(uint32_t cp) {
    return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z');
}

static int is_ascii_digit(uint32_t cp) {
    return (cp >= '0' && cp <= '9');
}

/* =====================================================================
 * kvs_text_preprocess —— 文本去噪预处理
 * ===================================================================== */

char *kvs_text_preprocess(const char *text, int text_len, int *out_len) {
    if (text == NULL || text_len <= 0) {
        if (out_len) *out_len = 0;
        return NULL;
    }

    /* 输出不会长于输入 + '\0' */
    char *out = (char *)kvs_malloc((size_t)text_len + 1);
    if (out == NULL) return NULL;

    int out_pos = 0;
    int pending_space = 0;
    enum { LAST_NONE, LAST_CJK, LAST_ASCII } last_type = LAST_NONE;
    int pos = 0;

    while (pos < text_len) {
        uint32_t cp;
        if (utf8_decode(text, text_len, &pos, &cp) != 0)
            continue;

        /* 归一化所有空白字符为 ASCII 空格 */
        if (cp == '\n' || cp == '\t' || cp == '\r' || cp == '\v' || cp == '\f'
            || cp == 0x3000) { /* 全角空格 U+3000 */
            cp = ' ';
        }

        if (cp == ' ') {
            if (out_pos > 0)
                pending_space = 1;
            continue;
        }

        if (is_cjk(cp)) {
            pending_space = 0; /* CJK 前后不留空格 */
            int n = utf8_encode(cp, out + out_pos);
            out_pos += n;
            last_type = LAST_CJK;
        } else if (is_ascii_letter(cp) || is_ascii_digit(cp)) {
            if (pending_space) {
                if (last_type == LAST_ASCII) {
                    out[out_pos++] = ' '; /* 英文单词间保留空格 */
                }
                pending_space = 0;
            }
            out[out_pos++] = (char)cp;
            last_type = LAST_ASCII;
        }
        /* 其余字符：标点、符号、emoji 等，直接丢弃 */
    }

    out[out_pos] = '\0';
    if (out_len)
        *out_len = out_pos;

    // // ====================== 调试打印（你要的） ======================
    // printf("[文本清洗调试]\n");
    // printf("  原始: %.*s\n", text_len, text);
    // printf("  清洗后: [%s]\n", out);
    // printf("===========================================================\n");

    return out;
}
