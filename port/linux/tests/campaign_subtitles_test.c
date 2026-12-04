/* Compile and run as described in docs/subtitles.md. Fixtures are fictional. */
#include "campaign_subtitles.h"
#include "ui_overlay.h"

#include <SDL3/SDL.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static const char *data_root;
static const char *language = "off";
static int drawing, reports;
static char displayed[256];

const char *platform_data_root(void)
{
	return data_root;
}

const char *config_string(const char *key)
{
	assert(!strcmp(key, "audio.subtitle_language"));
	return language;
}

void platform_log(const char *format, ...)
{
	if (strstr(format, "invalid"))
		++reports;
}

void ui_overlay_subtitle_font(const char *folder, const char *code)
{
	(void)folder;
	assert(!strcmp(code, language));
}

float ui_overlay_text_width(int font, float size, const char *text)
{
	assert(font == UI_FONT_SUBTITLE);
	return (float)strlen(text) * size / 4;
}

void ui_overlay_rect(float x, float y, float w, float h, float radius, unsigned color)
{
	(void)x; (void)y; (void)w; (void)h; (void)radius; (void)color;
}

float ui_overlay_text_glow(int font, float size, float x, float y, int align, unsigned color,
	unsigned glow, const char *text)
{
	(void)x; (void)y; (void)align; (void)color; (void)glow;
	++drawing;
	snprintf(displayed, sizeof(displayed), "%s", text);
	return ui_overlay_text_width(font, size, text);
}

static void fixture(const char *name, const char *contents)
{
	char path[1024];
	snprintf(path, sizeof(path), "%s/subtitles/%s", data_root, name);
	assert(SDL_SaveFile(path, contents, strlen(contents)));
}

static void expect_draws(int count)
{
	drawing = 0;
	campaign_subtitles_draw();
	assert(drawing == count);
}

int main(int argc, char **argv)
{
	char folder[1024], codes[8][32];
	assert(argc == 2);
	data_root = argv[1];
	snprintf(folder, sizeof(folder), "%s/subtitles", data_root);
	assert(SDL_CreateDirectory(folder));
	fixture("strings_english.txt", "\"sound\\dialog\\lunar relay\" - \"Stand by.\\nSignal ready.\"\r\n"
		"sound\\dialog\\backup - \"\"\n");
	fixture("strings_japanese.txt", "sound\\dialog\\lunar relay - \"準備完了。\"");
	fixture("strings_off.txt", "demo - \"Ignored.\"");
	fixture("strings_bad.txt", "sound\\dialog\\lunar relay - \"\xff\"");
	fixture("strings_dup.txt", "demo - \"First.\"\nDEMO - \"Second.\"\n");

	assert(campaign_subtitle_languages(codes, 8) == 4);
	assert(!strcmp(codes[1], "dup") && !strcmp(codes[2], "en") && !strcmp(codes[3], "ja"));
	campaign_subtitles_update(1);
	assert(!campaign_subtitles_enabled());
	language = "en";
	campaign_subtitles_update(1);
	assert(campaign_subtitles_enabled());
	campaign_subtitles_start(3, "Sound/Dialog/Lunar Relay", 0);
	campaign_subtitles_start(5, "sound\\dialog\\backup", 1);
	expect_draws(0);
	campaign_subtitles_start(3, "Sound/Dialog/Lunar Relay", 1);
	expect_draws(2);
	assert(!strcmp(displayed, "Signal ready."));
	campaign_subtitles_stop(3);
	expect_draws(0);

	campaign_subtitles_start(3, "Sound/Dialog/Lunar Relay", 1);
	language = "ja";
	campaign_subtitles_update(1);
	expect_draws(0);
	campaign_subtitles_start(3, "Sound/Dialog/Lunar Relay", 1);
	campaign_subtitles_start(4, "Sound/Dialog/Lunar Relay", 1);
	expect_draws(2);
	assert(!strcmp(displayed, "準備完了。"));
	campaign_subtitles_clear();
	expect_draws(0);
	campaign_subtitles_update(0);
	assert(!campaign_subtitles_enabled());

	const char *bad[] = { "missing", "bad", "dup" };
	for (unsigned i = 0; i < SDL_arraysize(bad); ++i)
	{
		language = bad[i];
		campaign_subtitles_update(1);
		campaign_subtitles_update(1);
		assert(!campaign_subtitles_enabled());
	}
	assert(reports == 3);
	return 0;
}
