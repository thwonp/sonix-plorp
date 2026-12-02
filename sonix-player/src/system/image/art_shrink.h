#ifndef ART_SHRINK_H
#define ART_SHRINK_H

#include <stddef.h>
#include <stdint.h>

// An RGB888 picture of `w` x `h` encoded as a JPEG of `quality` (1..100; above
// 90 the colour is kept at full resolution). Returns a malloc'd JPEG and its
// length, or NULL when the encoder fails or runs out of memory.
uint8_t *art_encode_jpeg(const uint8_t *rgb, int w, int h, int quality, size_t *out_len);

#endif /* ART_SHRINK_H */
