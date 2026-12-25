![Two workspaces of app windows that spell the name: large windows for Over, smaller ones for Overview](assets/header.webp)

# OverOverview

A live map of every workspace, for [Noctalia](https://noctalia.dev) on the
[Umbriel](https://github.com/noctalia-dev/umbriel) compositor. Double-tap Super and the desktop zooms out, past
Umbriel's own overview, until every window you have open is on one screen.

![The map: four workspaces in a column, each one a row of live windows](overoverview/screenshots/map.webp)

## Features

- **Live windows.** Every tile shows what the window is doing right now, with its title and app icon.
- **One smooth zoom.** The map picks up where Umbriel's overview is and keeps zooming out. Click a window and it zooms
  back in on it.
- **Drag windows** to another place in their row, or to another workspace.
- **Drag whole workspaces** to change their order.
- **New workspaces.** Drop a window on the edge between two workspaces to put it on a new one there.
- **Several monitors.** The map shows the workspaces of all of them.
- **Fits in.** It has the same background as the overview, uses your theme's colors, and stays below the bar.
- **Your way.** One column or a grid, animation speed, padding, and optional numbers, titles and icons.

![Dragging a window onto the edge between two workspaces, where a line marks the new one](overoverview/screenshots/new-workspace.webp)

![The grid layout, with larger previews](overoverview/screenshots/grid.webp)

## Installation

You need Noctalia 5 and Umbriel. The first start compiles a small renderer, which takes a moment. On NixOS that needs
nothing else. On other systems, install what the
[requirements](overoverview/README.md#requirements) list first.

1. Add this repository as a plugin source, and enable the plugin:

   ```sh
   noctalia msg plugins source add overoverview git https://github.com/msereda07/overoverview
   noctalia msg plugins enable msereda07/overoverview
   ```

2. Let a tap on Super open the overview, in Umbriel's `config.toml`. The map opens on the second tap:

   ```toml
   [keybinds]
   "Mod" = { action = "overview-toggle", repeat = false }
   ```

The [plugin's page](overoverview/README.md) has the controls, all settings, and how to open the map with a key of its
own.

## Development

```sh
ln -s "$PWD/overoverview" ~/.local/share/noctalia/plugins/overoverview
noctalia msg plugins enable msereda07/overoverview
```

This copy takes precedence over an installed one. After a change to the renderer, disable and enable the plugin to build
it again. `make -C overoverview/helper test` checks the layout maths, and `noctalia plugins lint overoverview` the
manifest. `catalog.toml` repeats the head of `overoverview/plugin.toml`, so change the version in both.

## License

[MIT](LICENSE). Created in [T3 Code](https://t3.codes).
