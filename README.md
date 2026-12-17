<p align="center"><img src="banner.png" alt="Stremio VI: Stremio on the phone and on the TV, inside the game" width="100%"></p>

# Stremio VI

Stremio running **inside the game**: on the screen of the phone your character holds, and on the TV, through the game console. With your own account, with sound, and all with the controller.

**[⬇ Download the mod](../../releases/latest)**

> Fan project, **unofficial**. It is not affiliated with the Stremio team or with the makers of the game.

## What it does

- **On the phone:** the Stremio icon shows up on the screen of apps, next to the others, and the app opens on the phone itself. You can turn it sideways.
- **On the TV:** Stremio joins the console's list of games. Watch it on the TV or in full screen.
- **Watch while you walk:** the video keeps playing on the TV while you walk around.
- **All with the controller:** a cursor works as the mouse, and a keyboard shows up when you need to type.
- **Your account:** sign-in, library, addons and subtitles, straight from Stremio.
- **It does not change the game's files:** the mod lives in the `mods` folder. Delete it and everything goes back to normal.

## What you need

- Windows 10 or 11 (64-bit)
- [Stremio for PC](https://www.stremio.com/downloads) installed. The mod uses its player, and you do not have to keep Stremio open
- A controller with A, B, X and Y buttons (XInput)
- Your game already set up for mods, with a `mods` folder

## Install

1. Download the `Stremio-VI` zip from [Releases](../../releases/latest) (not "Source code") and extract it.
2. With the game closed, copy the file `StremioVI.dll` and the whole `StremioVI` folder to the game's `mods` folder.
3. Open the game. Done!

The mod's own menus are in English, or in Portuguese if your Windows is in Portuguese.

## Open it on the phone

1. Raise the phone.
2. With the D-pad, go to the last app and press <kbd>→</kbd>. The Stremio icon is now selected.
3. Press <kbd>A</kbd>.

Shortcut: <kbd>L3</kbd> + <kbd>R3</kbd> together, with the phone in hand. <kbd>Y</kbd> turns the phone sideways and <kbd>View</kbd> closes Stremio.

## Open it on the TV

1. On the TV, turn on the **console** (not the channels) and stay on the Games tab.
2. With the D-pad, go to the last game and press <kbd>→</kbd>. The Stremio tile is now selected.
3. Press <kbd>A</kbd>.

To go back to the console's games, press <kbd>View</kbd>. The player's full screen button covers the whole screen of the game, and <kbd>B</kbd> goes back to the TV.

### Watch while you walk

With Stremio open on the TV, hold <kbd>RB</kbd> and press <kbd>B</kbd>. You leave the console and the video keeps playing on the TV. The TV goes dark for about 1 second and then turns on again by itself.

- **To control it again:** use the TV's console.
- **To stop it:** put the TV on the channels, turn the TV off, or press <kbd>RB</kbd> + <kbd>B</kbd> away from it.

## Sign in to your account

You only need to do this once.

1. Click the profile picture at the top right, then **Log in / Sign up**.
2. The keyboard opens by itself. If you already have an account, press <kbd>B</kbd> to close the keyboard and click the **Log in** button.
3. Click each field and type the e-mail and the password of your Stremio account.

Signing in through other sites is usually blocked inside the game, so use your e-mail and password. To change Stremio's language, click the profile picture, then **Settings**.

## Controls

While Stremio is open:

| Button | What it does |
|---|---|
| Left stick | Moves the cursor (hold <kbd>L3</kbd> to go slowly) |
| <kbd>A</kbd> | Clicks |
| <kbd>B</kbd> | Goes back |
| D-pad | Jumps between buttons and posters |
| Right stick | Scrolls the page |
| <kbd>X</kbd> | Play / pause |
| <kbd>LB</kbd> <kbd>RB</kbd> | Seeks back / forward |
| <kbd>LT</kbd> <kbd>RT</kbd> | Volume down / up |
| <kbd>Y</kbd> | Turns the phone sideways (phone only) |
| <kbd>R3</kbd> | Changes the layout (phone only) |
| <kbd>RB</kbd> + <kbd>B</kbd> | Watch while you walk (TV only) |
| <kbd>Start</kbd> | Options menu |
| <kbd>View</kbd> | Closes Stremio |

The cursor hides after 3 seconds without moving. Just move it and it comes back.

**On-screen keyboard:** the D-pad picks a key, <kbd>A</kbd> types, <kbd>X</kbd> deletes, <kbd>Y</kbd> is upper case (twice locks it), <kbd>LB</kbd> and <kbd>RB</kbd> move the text cursor, <kbd>Start</kbd> confirms and <kbd>B</kbd> closes it.

## If something goes wrong

- **The icon or the tile does not show up:** the mod was made for one specific version of the game. On any other version it notices that and stays off, so that nothing breaks.
- **The video does not open, or there is no sound:** check that Stremio for PC is installed. If it is in a different folder, write the path in `StremioVI\StremioVI.ini`, on the line `StremioFolder=`.
- **The picture is upside down with the phone sideways:** in `StremioVI.ini`, change it to `FlipLandscape=1`.
- **The game got heavy:** in `StremioVI.ini`, lower it to `FPS=24` and `MaxResolution=960`.
- **The antivirus complained:** the mod is not digitally signed, so Windows may not trust it. Only download it from this page and do not turn off your protection. If in doubt, delete the mod, or build it yourself from the source code.

The other settings (cursor speed, volume of the game, shortcuts) are in `StremioVI\StremioVI.ini`, with notes.

## Remove

With the game closed, delete the file `StremioVI.dll` and the folder `StremioVI` from the `mods` folder. To just turn it off, change it to `Enabled=0` under `[General]` in `StremioVI.ini`.

## Open source

All the code of the mod is on this page. It has two parts:

- **`StremioVI.dll`** is loaded by the game together with your other mods. It notices when the phone or the TV's console is in use, hands the controller over to Stremio and draws Stremio's picture on their screens. It works in memory, only while the game is running.
- **`StremioVIHost.exe`** is the app itself. It opens [Stremio Web](https://web.stremio.com/), plays the videos with the player of the Stremio installed on your PC, and passes each frame to the DLL. The mod has no server of its own and collects nothing.

| Folder | What is in it |
|---|---|
| `src/dll` | The part loaded by the game (C) |
| `src/host` | The app (C#) |
| `src/web` | The script that runs inside Stremio Web: cursor, menu and D-pad navigation |
| `package` | The settings file and the READ ME that go in the zip |

### Build it yourself

1. Download the code of this page, extract it and make a folder named `tools` inside it.
2. Download [Zig 0.17.1](https://ziglang.org/download/) for Windows (x86_64) and extract it inside `tools`.
3. Download the [WebView2 SDK 1.0.4370.26](https://www.nuget.org/packages/Microsoft.Web.WebView2/1.0.4370.26) (the **Download package** link), change the end of its name from `.nupkg` to `.zip` and extract it inside `tools` too.
4. Open PowerShell in the folder of the project and run:

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```

The finished zip comes out in the `build` folder. The C# compiler already comes with Windows.

## License and credits

Stremio VI is free software, under the [GNU GPL v3.0 or later](LICENSE). You can use it, study it, change it and share it. If you share a changed version, share its code under the same license.

- The phone part (finding the home screen, the place of the icon and turning the phone) is based on **Pocket-iOS**, by FaZeBuns, which uses the same license.
- The zip includes Microsoft's WebView2, with its own license in `StremioVI\licenses`.

## Good to know

- "Stremio" is a trademark of its owners. This project only uses the name to say which app it works with.
- The mod does not include game files, movies, series or addons: it only opens Stremio with your account. Use it at your own risk.
- Sharing the mod with someone? Send them the original zip, never your `StremioVI` folder: after you sign in, it keeps your session.
