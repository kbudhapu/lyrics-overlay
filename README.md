# Lyrics Overlay

An always-on-top, click-through box for Windows that shows the lyric line the
Spotify desktop app is currently playing, with the next line beneath it.

- No Spotify login or developer account. The track and playback position come
  from the Windows media session, the same source as the volume flyout.
- Time-synced lyrics come from [LRCLIB](https://lrclib.net) and are cached on
  disk, so each song is fetched once.
- A single small native exe that depends only on libraries shipped with Windows.

## Requirements

- Windows 10 version 1809 or later, or Windows 11, 64-bit
- The Spotify desktop app (the web player is not detected)
- An internet connection the first time each song plays

## Using it

Download [`build/lyrics_overlay.exe`](build/lyrics_overlay.exe) and run it;
nothing else needs installing. Windows SmartScreen warns the first time
because the exe is not code-signed: choose "More info", then "Run anyway".

It sits in the system tray and shows the box while
Spotify is playing a song that has timed lyrics; otherwise the box is hidden.

Hover over the box to reveal its controls:

- **Padlock (top-right):** press and drag to move the box. A plain click
  unlocks it so the whole box can be dragged; click again to lock.
- **Grip (bottom-right):** drag to resize. The text is fitted to the box.

| Keys | Action |
|---|---|
| Ctrl+Alt+L | show / hide |
| Ctrl+Alt+M | unlock / lock |
| Ctrl+Alt+] | lyrics 50 ms later |
| Ctrl+Alt+[ | lyrics 50 ms earlier |

The tray icon's menu has the same commands plus Quit. If lyrics appear early
over Bluetooth headphones, press Ctrl+Alt+] a few times.

Settings, a log and the lyrics cache are written next to the exe, so keep it
in a normal folder such as Documents, not Program Files.

To start it at login, run `install_startup.ps1` (`-Remove` undoes it).

## Building from source (optional)

You do not need this section to use the overlay: the exe above runs on its
own, with no Visual Studio or other runtime installed. Build only if you want
to change the code.

Install the free Visual Studio Build Tools with the "Desktop development with
C++" workload, then run `build.cmd`. It produces three programs in `build\`:

- `lyrics_overlay.exe`: the overlay
- `lyrics_console.exe`: prints the current line in a console, for testing
- `track_watcher.exe`: logs every report Spotify publishes, for diagnosing sync

## Limitations

- Lyrics coverage and timing depend on LRCLIB, a community-run service.
- Exclusive-fullscreen games hide the overlay; borderless windowed works.
- The exe is not code-signed, so Windows SmartScreen warns on first run.

## License

MIT. See [LICENSE](LICENSE).
