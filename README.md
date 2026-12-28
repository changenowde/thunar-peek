# thunar-peek

**Press Space in Thunar to preview a file, like Quick Look on macOS.** Plus one-letter jumps to your favorite folders, a path bar above each pane of the split view, and F5 / F6 / F7 to copy, move and create folders.

![Preview of a photo on top of Thunar](docs/preview.png)

![Split view with a path bar above each pane](docs/split-view.png)

![List of favorite folders, each with a letter](docs/jump.png)

## Features

**Preview**
- Space opens and closes it. The arrow keys keep working in Thunar and the preview follows.
- Images, animated GIFs, video, audio, PDF, text and source code with syntax colors, archive contents, folders
- Office documents, if LibreOffice is installed
- Fast: a small process waits in the background, so most files show up at once
- Runs outside of Thunar. If a broken file crashes the preview, Thunar keeps running.

**Jump to folders (Ctrl+G)**
- Shows your side pane bookmarks, each with a letter. Press the letter and you are there. Inspired by [yamb.yazi](https://github.com/h-hg/yamb.yazi).
- Press + and a letter to add the current folder

**Split view (F3)**
- Each pane has its own clickable path bar, made from Thunar's own path buttons
- Tab switches panes, F5 copies and F6 moves the selection to the other pane

## Keys

| Key | Action |
|---|---|
| Space | open / close the preview |
| Arrow keys | next file, the preview follows |
| Enter | open the file as usual |
| Esc | close the preview |
| Ctrl+G | list of favorite folders |
| F3 | split view on / off (built into Thunar) |
| Tab | switch panes, only in split view |
| F5 | copy the selection to the other pane, only in split view |
| F6 | move the selection to the other pane, only in split view |
| F7 | create a folder |

Space and Tab are left alone while you rename, type a path, search or use the side pane.

### In the folder list

| Key | Action |
|---|---|
| Letter or digit | go to that folder |
| Shift + letter | open it in the other pane, splits the view if needed |
| + then a letter | save the current folder under that letter |
| Del then a letter | remove a folder from the list (the bookmark in the side pane stays) |
| Arrow keys, Enter, mouse | pick from the list |
| Esc | close |

To give a bookmark another letter, go to its folder and save it with + and the new letter. Everything is stored in `~/.config/thunar-peek/folders.conf`, which you can also edit by hand:

```ini
[folders]
d=~/Documents
m=/mnt/data/music
```

## Install

```sh
git clone https://github.com/changenowde/thunar-peek
cd thunar-peek
./install.sh
```

The script installs the dependencies with your package manager, builds the plugin and installs it to `/usr`. Then open Thunar again.

| Distribution | Status |
|---|---|
| Void Linux | in daily use (niri, Thunar 4.20) |
| Debian 13, Devuan 6 | tested with the same Thunar version (4.20.2) on X11, not on the distributions themselves yet |
| Ubuntu 24.04 and 26.04 | builds and runs (Thunar 4.18 and 4.20) |
| Arch, Fedora | package names are in the script but untested, reports are welcome |

To build it yourself you need a C compiler, make, pkg-config and the development files of thunarx-3, GTK 3, libepoxy, gtk-layer-shell, GtkSourceView 4, poppler-glib and libarchive. Video and audio need libmpv 2 at run time.

```sh
make
sudo make install
thunar -q
```

Remove it with `sudo make uninstall`, then `thunar -q`.

## Good to know

- **F5 no longer reloads in split view.** Use Ctrl+R there.
- **F5 and F6 cannot be undone with Ctrl+Z.** They use Thunar's D-Bus interface, which does not record undo steps. Thunar asks before it overwrites anything.
- **Rebuild after a major Thunar update** if the plugin stops working.
- **Wayland** needs a compositor with layer-shell (niri, Sway, Hyprland, KDE Plasma ...). GNOME on Wayland does not have it. X11 works too, with or without a compositor. systemd is not needed.
- **Thunar 4.18** prints a few harmless `has no handler with id` warnings in split view. After splitting, thumbnails there may not refresh by themselves. 4.20 is not affected.

Always start in split view:

```sh
xfconf-query -c thunar -p /misc-always-enable-split-view -n -t bool -s true
```

Preview a file without Thunar:

```sh
thunar-peek photo.jpg
```

## Troubleshooting

- **Space still opens the file:** run `thunar -q`, start `thunar` in a terminal and look for messages with `thunar-peek`.
- **Black video:** start Thunar with `THUNAR_PEEK_SOFTWARE=1 thunar`.
- **More details:** `G_MESSAGES_DEBUG=all thunar-peek photo.jpg`

## How it works

| File | What it does |
|---|---|
| `src/plugin.c` | runs inside Thunar, catches the keys, tells the preview what is selected |
| `src/split.c` | path bars above the panes, changing folders |
| `src/jump.c` | the list of favorite folders |
| `src/peek.c` | the preview window, a separate process |
| `src/pdf.c`, `src/media.c` | PDF view, video and audio through libmpv |

Thunar does not let custom actions use a bare Space key, so this has to be a plugin. The preview is a layer-shell overlay that never takes the keyboard focus. That is why the arrow keys keep selecting files in Thunar.

The interface is in English and German.

## Credits

Made by André Loibl ([changenowde](https://github.com/changenowde)) together with Claude, Anthropic's AI model, which wrote the code. This is not an official Xfce project.

## License

[GPL-2.0-or-later](LICENSE), like Thunar.
