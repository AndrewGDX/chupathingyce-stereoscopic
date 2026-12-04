#ifndef CAMPAIGN_SUBTITLES_H
#define CAMPAIGN_SUBTITLES_H

#if defined(HALO_GAME_BROWSER) && (defined(HALO_64BIT) || defined(__LP64__) || defined(_WIN64)) && !defined(HALO_SERVER) && !defined(HALO_CONSOLE) && !defined(HALO_ANDROID)
#define HALO_CAMPAIGN_SUBTITLES

/* The sound manager and overlay both run on the game thread. */
int campaign_subtitles_enabled(void);
void campaign_subtitles_update(int campaign);
void campaign_subtitles_start(int channel, const char *path, int single_variant);
void campaign_subtitles_stop(int channel);
void campaign_subtitles_clear(void);
void campaign_subtitles_draw(void);
const char *campaign_subtitle_language_name(const char *code);
int campaign_subtitle_languages(char codes[][32], int capacity);
#endif

#endif
