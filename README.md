# OBS Music Player

Search and play music directly inside OBS Studio 30-33 with a built-in panel, a dedicated Audio Mixer track, and clean headphone separation without keeping a web browser open.

## Before you install

1. **Unofficial YouTube Music integration.** OBS Music Player streams audio directly from YouTube Music without requiring a login. Because it relies on unofficial endpoints, playback may break if YouTube changes its APIs, and age-restricted tracks or VPN connections that trigger bot checks may not play.
2. **Music copyright and DMCA.** Playing copyrighted music on stream can lead to muted VODs or takedowns depending on your streaming platform. Use copyright-free tracks or exclude the dedicated **Music Player** Audio Mixer track from your VOD track in OBS.

## Download

| Platform | Download |
| --- | --- |
| <img src="assets/windows.svg" width="15" height="15" alt="Windows" /> **Windows (64-bit)** | Installer: [OBSMusicPlayer-0.8.1-OBS30-33-Setup.exe](https://github.com/sergioregar/OBSMusicPlayer/releases/download/v0.8.1/OBSMusicPlayer-0.8.1-OBS30-33-Setup.exe) <br> Portable: [OBSMusicPlayer-0.8.1-OBS30-33-win64.zip](https://github.com/sergioregar/OBSMusicPlayer/releases/download/v0.8.1/OBSMusicPlayer-0.8.1-OBS30-33-win64.zip) |
| Linux | Coming soon |
| macOS | Coming soon |

## How it works

OBS Music Player adds a **Music Player** dock right inside OBS Studio where you can search songs or paste a YouTube URL, manage a drag-and-drop **Queue**, switch between **Loop 1** and **Loop All**, and seek freely without spawning extra browser pages.

Whenever the dock is open, a dedicated **Music Player** track appears automatically in **OBS Audio Mixer** so you can control stream volume and apply any native OBS audio filters such as Sidechain Ducking or Compressor independently. Inside the dock, the **Output** selector and **Listen** slider control only what plays to your own headphones or speakers.

The plugin also registers an **Audio Output Capture (No Music)** source under **Sources > +** that captures games, Discord, and other desktop audio on your selected output device while excluding songs played by OBS Music Player, so you can listen to everything on the same headphones without music bleeding into your game audio track.

## Requirements

Windows 10 (version 2004 or newer) or Windows 11 64-bit, and OBS Studio 30.0 through 33.x.

## Installation

1. Close OBS Studio.
2. Download and run [OBSMusicPlayer-0.8.1-OBS30-33-Setup.exe](https://github.com/sergioregar/OBSMusicPlayer/releases/download/v0.8.1/OBSMusicPlayer-0.8.1-OBS30-33-Setup.exe).
3. Open OBS Studio and use the **Music Player** dock on the right (or open it from **Docks > Music Player**).
4. Optional: add **Audio Output Capture (No Music)** in your scene if you want to capture game and desktop sound on the same headphones without music leaking in.

For **OBS Studio Portable**, download [OBSMusicPlayer-0.8.1-OBS30-33-win64.zip](https://github.com/sergioregar/OBSMusicPlayer/releases/download/v0.8.1/OBSMusicPlayer-0.8.1-OBS30-33-win64.zip) and extract the `obs_music_player` folder into `<OBS Portable>\plugins\` on OBS 33, or into `<OBS Portable>\config\obs-studio\plugins\` on OBS 30 to 32.

## License

Licensed under GNU GPL v3.0. See [LICENSE](LICENSE) for details.
