# SimpleNotchMusic

A small black pill that drops from the top of your Windows screen, plays the song you ask for and goes away again.

<img src="docs/pill.gif" width="640" alt="The pill drops in, someone types clair de lune, and it turns into the song's cover and title.">

Press **Alt+M** in any program, type a song and press **Enter**. The music comes from YouTube Music. No browser opens, and you don't need an account.

## Install

1. Download `SimpleNotchMusic.exe` from the [latest release](https://github.com/Endokelp/simplenotchmusic/releases/latest). You need 64-bit Windows 10 or 11.
2. Open it. The file isn't signed, so Windows may warn you about it. Choose **More info**, then **Run anyway**. Smart App Control, if you have it on, may block it completely.
3. Wait for the pill to say "Ready". The first start downloads [yt-dlp](https://github.com/yt-dlp/yt-dlp), the program that finds and fetches the songs.

It installs for your user account only and starts with Windows. Uninstall it like any other app, under **Settings → Apps**.

## Use

| Key in the pill | What it does |
|---|---|
| Enter | Play what you typed |
| Space | Pause or play |
| ← | Back 10 seconds |
| → | Next song |
| ↓ | Open the panel |
| Esc | Send the pill away; the music keeps playing |

Space, ← and → control the music only while the field is empty. Once a song has played, the play/pause and next keys on your keyboard work from anywhere.

For several songs, type "play X, then Y, then Z" or paste a list with one song per line. After a single song, similar ones follow.

You can also say the song, but this is experimental and has not been tested with real speech yet. It needs **Settings → Privacy & security → Speech → Online speech recognition**. Once that is on, the pill listens each time it opens, until you type or stop talking, and Windows sends what it hears to Microsoft to turn it into text.

### The panel

<img src="docs/panel.gif" width="400" alt="The panel shows the current song, its controls and the songs up next. Someone searches for a song, adds it to the list and removes it.">

Press **↓** or click the pill to see what is playing and what comes next. You can add, remove and jump to songs here, with the mouse or the keyboard. The [guide](docs/guide.md) has the details.

## What it uses

It uses no CPU when nothing is playing. Playing takes about 35 MB of memory and 2% of one CPU core, or 7% with the panel open. It needs about 32 MB on disk, most of it yt-dlp, and about 60 MB for the few seconds a song is being fetched. Song files are temporary: it keeps the current one and the next, and deletes the older ones. These numbers come from one Windows 11 laptop.

## Before you use it

- **YouTube's terms don't allow this.** The app fetches songs outside YouTube's own player, and the [terms of service](https://www.youtube.com/t/terms) forbid that without permission. Whether to use it is your decision. The project has no connection to YouTube or Google.
- YouTube sometimes changes and songs stop loading. The app then updates yt-dlp and tries again, which only helps once yt-dlp has a fix.
- A song usually starts 5 to 10 seconds after you ask for it; the animation at the top shortens that wait. Anything of 20 minutes or more is skipped.
- It can't open your own playlists or library.
- It has only been tried on Windows 11 so far.

## Build it yourself

Install the [Visual Studio Build Tools](https://visualstudio.microsoft.com/downloads/) with "Desktop development with C++", then run:

```bat
.\build.bat
```

This writes `build\SimpleNotchMusic.exe`. There are no other dependencies. `.\build.bat test` runs the tests and saves a picture of every state of the pill to `build\shots`. Set `NOTCH_DEV=1` to run the program in place: muted, not installed, with its files in `build\data`.
