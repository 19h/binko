#pragma once

/* C interface of the encoder (library bink2clip). See bink2/c_api.h for the decoder. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Bink2EncodedClip Bink2EncodedClip;

/* Encodes a video, picture, series, list or sound file. The options are those of
 * the bink2_encode tool, for example {"--bink1", "--data-rate", "250000"}.
 * Returns NULL on failure, see bink2_encode_get_error(). */
Bink2EncodedClip* bink2_encode(const char* input, const char* const* options, uint32_t num_options);
void bink2_encoded_free(Bink2EncodedClip* clip);

/* The reason of the last failure in this thread. */
const char* bink2_encode_get_error(void);
/* The list of options. */
const char* bink2_encode_help(void);

/* The complete .bik or .bk2 file. It belongs to the clip. */
const void* bink2_encoded_data(const Bink2EncodedClip* clip);
size_t bink2_encoded_size(const Bink2EncodedClip* clip);

uint32_t bink2_encoded_width(const Bink2EncodedClip* clip);
uint32_t bink2_encoded_height(const Bink2EncodedClip* clip);
uint32_t bink2_encoded_total_frames(const Bink2EncodedClip* clip);

/* Problems of the input that did not stop the encoder. NULL behind the last one. */
const char* bink2_encoded_warning(const Bink2EncodedClip* clip, uint32_t index);

#ifdef __cplusplus
} /* extern "C" */
#endif
