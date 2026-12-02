#include "art_shrink.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

// Only the JPEG writer is wanted, into memory: no stdio variants.
#define STBI_WRITE_NO_STDIO
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
// Static, so the writers not called here are unused, which is not a fault.
#pragma GCC diagnostic ignored "-Wunused-function"
#include "src/system/image/stb_image_write.h"

typedef struct {
	uint8_t *data;
	size_t len;
	size_t cap;
	bool failed;
} sink_t;

static void sink_write(void *context, void *data, int size) {
	sink_t *s = context;
	if (s->failed || size <= 0) {
		return;
	}
	if (s->len + (size_t)size > s->cap) {
		size_t want = s->cap ? s->cap * 2 : 64 * 1024;
		while (want < s->len + (size_t)size) {
			want *= 2;
		}
		uint8_t *grown = realloc(s->data, want);
		if (!grown) {
			s->failed = true;
			return;
		}
		s->data = grown;
		s->cap = want;
	}
	memcpy(s->data + s->len, data, (size_t)size);
	s->len += (size_t)size;
}

uint8_t *art_encode_jpeg(const uint8_t *rgb, int w, int h, int quality, size_t *out_len) {
	if (!rgb || w <= 0 || h <= 0 || !out_len) {
		return NULL;
	}
	sink_t sink = {0};
	int ok = stbi_write_jpg_to_func(sink_write, &sink, w, h, 3, rgb, quality);
	if (!ok || sink.failed || sink.len == 0) {
		free(sink.data);
		return NULL;
	}
	*out_len = sink.len;
	return sink.data;
}
