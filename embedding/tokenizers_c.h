#ifndef TOKENIZERS_C_H
#define TOKENIZERS_C_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TokenizerHandle TokenizerHandle;

/** Load a tokenizer from a JSON file path. Returns NULL on failure. */
TokenizerHandle* tokenizer_load(const char* path);

/** Encode a UTF-8 string into token IDs. Sets *len to the token count.
 *  Returns a malloc'd int64_t array that must be freed with tokenizer_free_ids. */
int64_t* tokenizer_encode(TokenizerHandle* handle, const char* text, size_t* len);

/** Free a tokenizer handle. */
void tokenizer_free(TokenizerHandle* handle);

/** Free the token ID array returned by tokenizer_encode. */
void tokenizer_free_ids(int64_t* ptr, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* TOKENIZERS_C_H */
