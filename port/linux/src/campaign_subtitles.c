#include "campaign_subtitles.h"

#ifdef HALO_CAMPAIGN_SUBTITLES
#include "port_config.h"
#include "ui_overlay.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The platform data root and game log (platform.h). */
const char *platform_data_root(void);
void platform_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

enum
{
	MAX_ENTRIES = 4096,
	MAX_CHANNELS = 256,
	MAX_PATH_KEY = 256,
	MAX_TEXT = 3072,
	MAX_ROWS = 12
};

struct language_file
{
	const char *name;
	const char *code;
	const char *label;
};

static const struct language_file export_names[] =
{
	{ "chinese", "zh-tw", "CHINESE (TRADITIONAL)" },
	{ "chinese_simplified", "zh-cn", "CHINESE (SIMPLIFIED)" },
	{ "english", "en", "ENGLISH" },
	{ "french", "fr", "FRENCH" },
	{ "german", "de", "GERMAN" },
	{ "italian", "it", "ITALIAN" },
	{ "japanese", "ja", "JAPANESE" },
	{ "korean", "ko", "KOREAN" },
	{ "portuguese", "pt", "PORTUGUESE" },
	{ "spanish", "es", "SPANISH" },
	{ "spanish_latam", "es-419", "SPANISH (LATIN AMERICA)" }
};

struct entry
{
	char key[MAX_PATH_KEY];
	char *text;
};

static struct entry entries[MAX_ENTRIES];
static size_t entry_count;
static unsigned long sequence;
static struct caption
{
	const struct entry *entry;
	unsigned long order;
} captions[MAX_CHANNELS];

static int enabled;
static char folder[1024];
static char loaded[32];

static int language_code(const char *file, char code[32])
{
	size_t length = strlen(file);
	if (length <= 12 || length >= 44 || strncmp(file, "strings_", 8) || strcmp(file + length - 4, ".txt"))
		return 0;
	length -= 12;
	memcpy(code, file + 8, length);
	code[length] = 0;
	for (size_t i = 0; i < SDL_arraysize(export_names); ++i)
	{
		if (!strcmp(code, export_names[i].name))
		{
			strcpy(code, export_names[i].code);
			return 1;
		}
	}
	/* Additional languages may use their lowercase language code. */
	return code[0] != '-' && code[length - 1] != '-' &&
		strspn(code, "abcdefghijklmnopqrstuvwxyz0123456789-") == length;
}

struct discovery
{
	char (*codes)[32];
	int count, capacity;
	const char *wanted;
	char *path;
};

static SDL_EnumerationResult SDLCALL discover(void *context, const char *directory, const char *file)
{
	struct discovery *result = context;
	char code[32], path[1200];
	SDL_PathInfo info;

	if (!language_code(file, code))
		return SDL_ENUM_CONTINUE;
	if (snprintf(path, sizeof(path), "%s/%s", directory, file) >= (int)sizeof(path) ||
		!SDL_GetPathInfo(path, &info) || info.type != SDL_PATHTYPE_FILE)
		return SDL_ENUM_CONTINUE;

	if (result->wanted)
	{
		if (strcmp(code, result->wanted))
			return SDL_ENUM_CONTINUE;
		/* Two files claiming the same language have no precedence. */
		if (result->count++ == 0)
			strcpy(result->path, path);
	}
	else
	{
		for (int i = 0; i < result->count; ++i)
			if (!strcmp(result->codes[i], code))
				return SDL_ENUM_CONTINUE;
		if (result->count < result->capacity)
			strcpy(result->codes[result->count++], code);
	}
	return SDL_ENUM_CONTINUE;
}

static void subtitle_folder(void)
{
	snprintf(folder, sizeof(folder), "%s/subtitles", platform_data_root());
}

static int compare_strings(const void *a, const void *b)
{
	return strcmp(a, b);
}

const char *campaign_subtitle_language_name(const char *code)
{
	for (size_t i = 0; i < SDL_arraysize(export_names); ++i)
		if (!strcmp(code, export_names[i].code))
			return export_names[i].label;
	return NULL;
}

int campaign_subtitle_languages(char codes[][32], int capacity)
{
	static char cache[47][32];
	static int count;
	static Uint64 refresh_at;
	Uint64 now = SDL_GetTicks();

	if (!refresh_at || now >= refresh_at)
	{
		struct discovery result = { cache, 0, SDL_arraysize(cache), NULL, NULL };

		subtitle_folder();
		SDL_EnumerateDirectory(folder, discover, &result);
		qsort(cache, result.count, sizeof(*cache), compare_strings);
		count = result.count;
		refresh_at = now + 1000;
	}
	capacity = SDL_min(capacity, count);
	memcpy(codes, cache, (size_t)capacity * sizeof(*codes));
	return capacity;
}

static int normalize_key(char key[MAX_PATH_KEY], const char *source, size_t length)
{
	if (!length || length >= MAX_PATH_KEY)
		return 0;
	for (size_t i = 0; i < length; ++i)
	{
		unsigned char ch = (unsigned char)source[i];
		if (ch < ' ' || ch > '~' || ch == '"')
			return 0;
		key[i] = ch == '/' ? '\\' : (char)SDL_tolower(ch);
	}
	key[length] = 0;
	return 1;
}

static int decode_entry(char *line, struct entry *entry)
{
	char *key = line, *split = strstr(line, " - \""), *input, *output;
	size_t length = strlen(line);

	while (length && (line[length - 1] == '\n' || line[length - 1] == '\r'))
		line[--length] = 0;
	if (!length || !split || line[length - 1] != '"' || split + 4 > line + length - 1)
		return 0;
	if (*key == '"' && split > key + 1 && split[-1] == '"')
	{
		++key;
		if (!normalize_key(entry->key, key, (size_t)(split - key - 1)))
			return 0;
	}
	else if (!normalize_key(entry->key, key, (size_t)(split - key)))
		return 0;

	line[length - 1] = 0;
	input = output = split + 4;
	if (strlen(input) >= MAX_TEXT)
		return 0;
	for (const char *cursor = input; *cursor;)
	{
		const char *start = cursor;
		Uint32 cp = SDL_StepUTF8(&cursor, NULL);
		if (cp < 32 || (cp >= 127 && cp <= 159) ||
			(cp == SDL_INVALID_UNICODE_CODEPOINT && cursor - start != 3))
			return 0;
	}
	while (*input)
	{
		if (*input == '\\' && (input[1] == 'n' || input[1] == '"'))
		{
			*output++ = input[1] == 'n' ? '\n' : '"';
			input += 2;
		}
		else
			*output++ = *input++;
	}
	*output = 0;
	entry->text = SDL_strdup(split + 4);
	return entry->text != NULL;
}

static void unload(void)
{
	campaign_subtitles_clear();
	for (size_t i = 0; i < entry_count; ++i)
		SDL_free(entries[i].text);
	entry_count = 0;
}

static int compare_entries(const void *a, const void *b)
{
	const struct entry *left = a, *right = b;
	return strcmp(left->key, right->key);
}

static int load_language(const char *code)
{
	char path[1200], line[4096];
	struct discovery found = { NULL, 0, 0, code, path };
	SDL_IOStream *file;
	Sint64 size;
	char *data, *end;
	int valid;

	subtitle_folder();
	SDL_EnumerateDirectory(folder, discover, &found);
	if (found.count != 1 || !(file = SDL_IOFromFile(path, "rb")))
		return 0;
	size = SDL_GetIOSize(file);
	if (size <= 0 || size > MAX_ENTRIES * (Sint64)sizeof(line) || !(data = SDL_malloc((size_t)size)))
	{
		SDL_CloseIO(file);
		return 0;
	}
	valid = SDL_ReadIO(file, data, (size_t)size) == (size_t)size && !memchr(data, 0, (size_t)size);
	SDL_CloseIO(file);
	end = data + size;
	for (const char *cursor = data; valid && cursor < end;)
	{
		const char *newline = memchr(cursor, '\n', (size_t)(end - cursor));
		size_t length = (size_t)((newline ? newline : end) - cursor);
		if (length >= sizeof(line) || entry_count == MAX_ENTRIES)
		{
			valid = 0;
			break;
		}
		memcpy(line, cursor, length);
		line[length] = 0;
		valid = decode_entry(line, &entries[entry_count]);
		if (valid)
			++entry_count;
		cursor = newline ? newline + 1 : end;
	}
	SDL_free(data);
	qsort(entries, entry_count, sizeof(*entries), compare_entries);
	for (size_t i = 1; i < entry_count && valid; ++i)
		valid = strcmp(entries[i - 1].key, entries[i].key) != 0;
	if (!valid)
		unload();
	return valid;
}

int campaign_subtitles_enabled(void)
{
	return enabled;
}

void campaign_subtitles_update(int campaign)
{
	const char *code;

	if (!campaign)
	{
		if (enabled)
			campaign_subtitles_clear();
		enabled = 0;
		return;
	}
	code = config_string("audio.subtitle_language");
	if (strlen(code) >= sizeof(loaded))
		code = "off";
	if (strcmp(loaded, code))
	{
		unload();
		strcpy(loaded, code);
		if (*code && strcmp(code, "off"))
		{
			if (load_language(code))
			{
				ui_overlay_subtitle_font(folder, code);
				platform_log("Subtitles: loaded %zu entries for %s", entry_count, code);
			}
			else
				platform_log("Subtitles: language %s is missing, duplicated or invalid in %s", code, folder);
		}
	}
	enabled = entry_count != 0;
}

void campaign_subtitles_start(int channel, const char *path, int single_variant)
{
	struct entry key;
	const struct entry *entry;

	if (channel < 0 || channel >= MAX_CHANNELS)
		return;
	campaign_subtitles_stop(channel);
	if (!enabled || !single_variant || !path || !normalize_key(key.key, path, strlen(path)))
		return;
	entry = bsearch(&key, entries, entry_count, sizeof(*entries), compare_entries);
	if (entry && *entry->text)
		captions[channel] = (struct caption){ entry, ++sequence };
}

void campaign_subtitles_stop(int channel)
{
	if (channel >= 0 && channel < MAX_CHANNELS)
		captions[channel].entry = NULL;
}

void campaign_subtitles_clear(void)
{
	memset(captions, 0, sizeof(captions));
}

static int cjk(Uint32 cp)
{
	return (cp >= 0x2e80 && cp <= 0x9fff) || (cp >= 0xac00 && cp <= 0xd7af) ||
		(cp >= 0xf900 && cp <= 0xfaff) || (cp >= 0xff00 && cp <= 0xffef) ||
		(cp >= 0x20000 && cp <= 0x323af);
}

/* Break CJK between characters, keeping common closing punctuation with
   its preceding character and opening punctuation with the next one. */
static int break_before(Uint32 previous, Uint32 next)
{
	if (previous == ' ')
		return 1;
	if (!cjk(previous) && !cjk(next))
		return 0;
	switch (previous)
	{
		case '(': case 0x3008: case 0x300a: case 0x300c: case 0x300e: case 0x3010: case 0xff08:
			return 0;
	}
	switch (next)
	{
		case ')': case ',': case '.': case '!': case '?': case 0x3001: case 0x3002:
		case 0x3009: case 0x300b: case 0x300d: case 0x300f: case 0x3011:
		case 0xff01: case 0xff09: case 0xff0c: case 0xff1a: case 0xff1b: case 0xff1f:
			return 0;
	}
	return 1;
}

static const char *wrap_line(const char *text, char row[MAX_TEXT])
{
	const char *end = text, *wrap = NULL, *cursor = text;
	Uint32 previous = 0;
	float width = 0;

	while (*cursor && *cursor != '\n')
	{
		const char *start = cursor;
		Uint32 next = SDL_StepUTF8(&cursor, NULL);
		char glyph[5] = { 0 };

		if (start != text && break_before(previous, next))
			wrap = start;
		memcpy(glyph, start, (size_t)(cursor - start));
		width += ui_overlay_text_width(UI_FONT_SUBTITLE, 19, glyph);
		if (end != text && width > 505)
		{
			end = wrap ? wrap : end;
			break;
		}
		end = cursor;
		previous = next;
	}
	while (end > text && end[-1] == ' ')
		--end;
	memcpy(row, text, (size_t)(end - text));
	row[end - text] = 0;
	while (*end == ' ')
		++end;
	return *end == '\n' ? end + 1 : end;
}

void campaign_subtitles_draw(void)
{
	float bottom = 432;
	unsigned long before = 0;
	int remaining = MAX_ROWS;

	if (!enabled)
		return;
	for (int speaker = 0; speaker < 2 && remaining; ++speaker)
	{
		const struct caption *caption = NULL;
		char rows[MAX_ROWS][MAX_TEXT];
		int lines = 0;
		float width = 0;

		for (int i = 0; i < MAX_CHANNELS; ++i)
			if (captions[i].entry && (!before || captions[i].order < before) &&
				(!caption || captions[i].order > caption->order))
				caption = &captions[i];
		if (!caption)
			break;
		before = caption->order;
		for (const char *text = caption->entry->text; *text && lines < remaining; ++lines)
		{
			float measured;
			text = wrap_line(text, rows[lines]);
			measured = ui_overlay_text_width(UI_FONT_SUBTITLE, 19, rows[lines]);
			if (measured > width)
				width = measured;
		}
		bottom -= lines * 21 + 8;
		ui_overlay_rect(310 - width / 2, bottom, width + 20, lines * 21 + 8, 3, 0x000000AA);
		for (int i = 0; i < lines; ++i)
			ui_overlay_text_glow(UI_FONT_SUBTITLE, 19, 320, bottom + 4 + i * 21,
				UI_ALIGN_CENTER, 0xFFFFFFFF, 0, rows[i]);
		bottom -= 5;
		remaining -= lines;
	}
}
#endif
