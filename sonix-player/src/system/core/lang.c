#include "lang.h"



#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// A language is a table: one arena holding all the text, one array of entries
// pointing into it, and a hash index over the keys. Two of these exist for a
// moment during a switch, which is why it is a struct rather than a set of
// globals -- what is on screen is in the language being left and can only be
// read with its table, while the new text has to come from the other.
#define ARENA_STEP (32 * 1024)
#define MAX_ENTRIES 2048
#define BUCKETS 1024

typedef struct {
	uint32_t key_at; // offsets into the arena, not pointers: it moves as it grows
	uint32_t value_at;
	int next;		// index of the next entry in this bucket, -1 at the end
} entry_t;

typedef struct {
	char *arena;
	size_t used, size;
	entry_t entries[MAX_ENTRIES];
	int count;
	int buckets[BUCKETS];
} table_t;

static table_t live;
static char dir_path[256] = LANG_DIR;

// ---------------------------------------------------------------------------
// the table
// ---------------------------------------------------------------------------

static unsigned hash_of(const char *s) {
	unsigned h = 2166136261u; // FNV-1a
	while (*s) {
		h ^= (unsigned char)*s++;
		h *= 16777619u;
	}
	return h;
}

static void table_reset(table_t *t) {
	free(t->arena);
	t->arena = NULL;
	t->used = t->size = 0;
	t->count = 0;
	for (int i = 0; i < BUCKETS; i++) {
		t->buckets[i] = -1;
	}
}

static const char *at(const table_t *t, uint32_t off) { return t->arena + off; }
static const char *entry_key(const table_t *t, int i) { return at(t, t->entries[i].key_at); }
static const char *entry_value(const table_t *t, int i) { return at(t, t->entries[i].value_at); }

// Offsets rather than pointers: realloc moves the arena, and an entry holding
// a pointer into the old block would be left dangling with nothing to say so.
static bool arena_put(table_t *t, const char *s, uint32_t *out) {
	size_t len = strlen(s);
	if (t->used + len + 1 > t->size) {
		size_t want = t->size;
		while (want < t->used + len + 1) {
			want += ARENA_STEP;
		}
		char *grown = realloc(t->arena, want);
		if (!grown) {
			return false;
		}
		t->arena = grown;
		t->size = want;
	}
	*out = (uint32_t)t->used;
	memcpy(t->arena + t->used, s, len + 1);
	t->used += len + 1;
	return true;
}

static void table_add(table_t *t, const char *key, const char *value) {
	// An empty translation means "not done yet", not "show nothing".
	if (t->count >= MAX_ENTRIES) {
		fprintf(stderr, "lang: Number of translation entries above limit (%d), skipping...\n", MAX_ENTRIES);
		return;
	}

	if (!key[0] || !value[0]) {
		fprintf(stderr, "lang: failed to add translation entry because either key or value was empty\n");
		fprintf(stderr, "lang: skipping (\"%s\": \"%s\"), empty %s\n", key, value, key[0] ? "value" : "key");
		return;
	}

	uint32_t k, v;
	if (!arena_put(t, key, &k) || !arena_put(t, value, &v)) {
		fprintf(stderr, "lang: failed to add translation entry (\"%s\": \"%s\")\n", key, value);
		return;
	}

	unsigned b = hash_of(at(t, k)) % BUCKETS;
	t->entries[t->count].key_at = k;
	t->entries[t->count].value_at = v;
	t->entries[t->count].next = t->buckets[b];
	t->buckets[b] = t->count;
	t->count++;
}

static const char *table_find(const table_t *t, const char *key) {
	if (t->count == 0) {
		return NULL;
	}
	for (int i = t->buckets[hash_of(key) % BUCKETS]; i >= 0; i = t->entries[i].next) {
		if (strcmp(entry_key(t, i), key) == 0) {
			return entry_value(t, i);
		}
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// files
// ---------------------------------------------------------------------------

static char *trim(char *s) {
	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
		s++;
	}
	char *end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
		end--;
	}
	*end = '\0';
	return s;
}

// The escapes a one-line INI needs: a translation may want a line break, and
// it has to be able to write a backslash.
static void unescape(char *s) {
	char *w = s;
	for (const char *r = s; *r; r++) {
		if (*r != '\\' || !r[1]) {
			*w++ = *r;
			continue;
		}
		r++;
		switch (*r) {
		case 'n':
			*w++ = '\n';
			break;
		case 't':
			*w++ = '\t';
			break;
		default:
			*w++ = *r; // including a doubled backslash
			break;
		}
	}
	*w = '\0';
}

static bool load_file(table_t *t, const char *path) {
	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}
	table_reset(t);

	char line[1024]; // twice the longest sentence in the interface
	while (fgets(line, sizeof(line), f)) {
		char *s = trim(line);
		if (!s[0] || s[0] == '#' || s[0] == ';' || s[0] == '[') {
			continue;
		}
		// The FIRST '=' only: a translation is allowed to contain one, and no
		// key does -- every key here is a C string literal from the source.
		char *eq = strchr(s, '=');
		if (!eq) {
			continue;
		}
		*eq = '\0';
		char *key = trim(s);
		char *value = trim(eq + 1);
		unescape(key);
		unescape(value);
		table_add(t, key, value);
	}

	fclose(f);
	return true;
}

// ---------------------------------------------------------------------------
// public
// ---------------------------------------------------------------------------

void lang_init(const char *dir) {
	if (dir && dir[0]) {
		snprintf(dir_path, sizeof(dir_path), "%s", dir);
	}
	table_reset(&live);

	// The interface is English only (Sonix Plorp dropped the other languages).
	char path[512];
	snprintf(path, sizeof(path), "%s/" LANG_FILE, dir_path);
	if (load_file(&live, path)) {
		printf("lang: %d texts from %s\n", live.count, path);
	} else {
		// Without the language file, the interface shows bare tags --
		// deliberately ugly, because that is the unmistakable sign the .ini
		// file was not installed
		fprintf(stderr, "lang: no %s: THE TAGS WILL SHOW. Install the language file.\n", path);
	}
}

const char *tr(const char *text) {
	if (!text) {
		return "";
	}
	const char *found = table_find(&live, text);
	return found ? found : text;
}

