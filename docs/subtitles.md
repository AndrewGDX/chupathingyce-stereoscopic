# Campaign subtitles

Put your own extracted `strings_*.txt` subtitle files in `subtitles/` next to
`maps/` in the game's data folder. For the macOS app this is normally
`~/Library/Application Support/ChupathingyCE/subtitles`. If you set
`paths.data`, use its `subtitles/` folder.

Open **Settings → Video Setup → Interface** and scroll to **Subtitle Language**.
The choices are **Off** and the languages whose files were present when the
game loaded the menu assets. Off is the default. You can also set
`subtitle_language = "ja"` in the `[audio]` section of `config.toml`.
Changing the selection applies to subsequent dialogue. If a selected file
is missing, invalid, or duplicated, captions stay off and the log gives the
reason. Switch to Off and back after replacing a file during a session.

The reader accepts the UTF-8 `strings_*.txt` files from the Halo Dialogue
Subtitle Strings Pack as supplied. Keep the exported names. Additional
exports in the same format can use `strings_<lowercase-language-code>.txt`.
The game matches dialogue against Xbox sound tag paths and uses the audio
from the installed maps. Captions appear at the bottom during playback and
clear when the voice stops. Campaign split-screen captions are limited to
shared cinematics.

The overlay uses the built-in Noto Sans for Latin and Cyrillic and tries
installed CJK fonts. If your system lacks a matching face, place a trusted
Noto Sans CJK OpenType font in the subtitle folder using its usual filename
(`NotoSansJP-Regular.otf`, `NotoSansKR-Regular.otf`, `NotoSansSC-Regular.otf`
or `NotoSansTC-Regular.otf`).

The export supplies one text record per tag and has no segment timings or
structured speaker names. The overlay shows the wrapped record for the
voice's duration. Tags with multiple selectable variants, blank text, or
unmatched paths are skipped. Coverage is mainly scripted speech, with gaps
in in-engine dialogue and most randomized combat and ambient speech. The
prerecorded Bink videos have no matching timed records in the export.

## Static coverage and checks

Run the optional read-only tool against your own files. You can pass one map
directory for each audio edition. Its percentages count sound tags,
including incidental unit dialogue and some nonverbal sounds. They measure
identifier coverage, not in-game playback.

```sh
python3 tools/subtitle_coverage.py /path/to/subtitles /path/to/xbox/maps
```

Run the focused parser and lifecycle test with Clang and SDL3 installed.

```sh
testdir=$(mktemp -d)
clang -std=c11 -DHALO_GAME_BROWSER -DHALO_64BIT \
  -iquote port/linux/include -iquote port/linux/src $(pkg-config --cflags sdl3) \
  port/linux/tests/campaign_subtitles_test.c port/linux/src/campaign_subtitles.c \
  $(pkg-config --libs sdl3) -o "$testdir/test"
"$testdir/test" "$testdir"
```
