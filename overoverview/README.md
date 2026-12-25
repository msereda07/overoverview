# OverOverview

A live map of every Umbriel workspace. Double-tap Super to zoom out past the overview, until every open window is on one
screen. Click one to zoom in on it, or drag windows and whole workspaces to rearrange them.

![The map: four workspaces in a column, each one a row of live windows](screenshots/map.webp)

## Plugin

| Field | Value |
| --- | --- |
| ID | `msereda07/overoverview` |
| Entries | Service: `service` |

## Requirements

- The `umbriel` compositor. The plugin was tested with Umbriel 1.1 and Noctalia 5.8.
- To compile the renderer on the first start: `make`, a C compiler as `cc`, `pkg-config` and `wayland-scanner`, and the
  development files of wayland, wayland-protocols, EGL and GLES 2 (libglvnd), pango, librsvg, gdk-pixbuf, cJSON and
  xkbcommon.

On NixOS, `nix-build` provides all of that by itself, from the `nixpkgs` channel of the system.

## Usage

Enable the plugin in **Settings → Plugins**. Then let a tap on Super open the overview, in Umbriel's `config.toml`:

```toml
[keybinds]
"Mod" = { action = "overview-toggle", repeat = false }
```

The map opens when the overview is toggled twice in a row, so any other key for `overview-toggle` works too.

| Do this | And it |
| --- | --- |
| Double-tap Super | opens the map |
| Click a window | zooms in on it |
| Click a workspace's number, or an empty workspace | zooms in on that workspace |
| Drag a window | moves it, within a workspace or to another one |
| Drag a window onto the edge between two workspaces | puts it on a new workspace there |
| Drag the empty space beside a row, or its number | moves the whole workspace |
| Click outside the windows, or press Esc | goes back to the last app |
| Tap Super once | goes back to the overview |

![Dragging a window onto the edge between two workspaces, where a line marks the new one](screenshots/new-workspace.webp)

## Settings

| Setting | Type | Default | Description |
| --- | --- | --- | --- |
| `layout` | `select` | `vertical` | `vertical` is one column, in Umbriel's order. `grid` uses as many columns as fit best. |
| `padding` | `int` | `16` | Space between tiles, in pixels. |
| `show_numbers` | `bool` | `true` | Shows workspace numbers beside the rows. |
| `show_titles` | `bool` | `true` | Shows window titles on the tiles. |
| `show_icons` | `bool` | `true` | Shows app icons on the tiles. |
| `outside_click` | `select` | `last` | What a click outside the windows does. `last` goes back to the last app, `empty` to an empty workspace, and `stay` does nothing. |
| `edge_workspace` | `bool` | `true` | Dropping a window on the edge between two workspaces creates one there. |
| `double_tap_ms` | `int` | `500` | The longest pause between the two taps, in milliseconds. `0` turns the double tap off. |
| `animation_speed` | `double` | `1.0` | How fast the map moves, from `0.25` to `4.0`. `0.5` is half as fast, `2.0` twice as fast. |

![The grid layout, with larger previews](screenshots/grid.webp)

## IPC

This opens and closes the map, for example from a key of its own:

```sh
noctalia msg plugin msereda07/overoverview:service all toggle
```

## Notes

What it runs and writes:

- Noctalia's plugin API has no live window pictures, so a small C program draws the map on a layer surface of its own.
  Its source is in `helper/`. The first start compiles it into the plugin's data folder, and so does the first start
  after an update. The build log is there too, in `build.log`.
- The program talks to Umbriel over its IPC socket, and runs `umbriel config get` to read the overview's zoom and blur.
- The service runs `noctalia msg bar-layer-set` and `noctalia msg dock-reload`, which keep the bar and the dock in front
  of the map.
- It captures windows only while the overview or the map is open, and for the double-tap time after. The pictures stay in
  memory.
- It does not use the network. Only `nix-build` may download the libraries it needs.

Limits:

- Umbriel streams windows without their transparency, so translucent windows look solid on the map.
- The zoom assumes Umbriel's vertical workspace axis.
- A workspace dragged to another monitor lands where Umbriel puts it.
- A new workspace on an edge needs Umbriel's dynamic workspaces, or an empty one to move there.
- The map shows on one monitor at a time.
- Super followed by a click on the window that already has the focus, within the double-tap time, opens the map.
