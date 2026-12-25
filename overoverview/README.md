# OverOverview

A live map of every Umbriel workspace. Double-tap Super to zoom out past the overview.

Each workspace is a row of live window tiles, on the same background as the overview and below the bar. The active window
has an outline.

| Do this | And it |
| --- | --- |
| Double-tap Super | opens the map; again closes it |
| Click a window | zooms in on it |
| Click a workspace's number, or an empty workspace | zooms in on that workspace |
| Drag a window | moves it, within a workspace or to another one |
| Drag a window onto the edge between two workspaces | puts it on a new workspace there |
| Drag the empty space beside a row, or its number | moves the whole workspace |
| Click outside the windows, or press Esc | goes back to the last app |
| Tap Super once | goes back to the overview |

## Install

```bash
ln -s "$PWD/overoverview" ~/.local/share/noctalia/plugins/overoverview
noctalia msg plugins enable msereda07/overoverview
```

The first start compiles the renderer, which takes a moment. It uses `nix-build` if there is one. Otherwise it needs
`make`, a C compiler, `pkg-config`, `wayland-scanner`, `wayland-protocols`, EGL/GLES, pango, librsvg, gdk-pixbuf,
cJSON and xkbcommon.

The double tap is two `overview-toggle` presses in a row, so it needs that bind in Umbriel's config:

```toml
"Mod" = { action = "overview-toggle", repeat = false }
```

To open the map from a key of its own, bind `spawn noctalia msg plugin msereda07/overoverview:service all toggle`.

## Settings

| Key | Default | Values |
| --- | --- | --- |
| `layout` | `vertical` | `vertical`: one column, in Umbriel's order. `grid`: as many columns as fit best |
| `padding` | `16` | space between tiles, in pixels |
| `show_numbers` | `true` | workspace numbers beside the rows |
| `show_titles` | `true` | window titles on the tiles |
| `show_icons` | `true` | app icons on the tiles |
| `outside_click` | `last` | `last`: back to the last app. `empty`: to an empty workspace. `stay`: nothing |
| `edge_workspace` | `true` | dropping a window on the edge between two workspaces creates one there |
| `double_tap_ms` | `500` | the longest pause between the two taps; `0` turns the double tap off |
| `animation_speed` | `1.0` | how fast the map moves, from `0.25` to `4.0`: `0.5` is half as fast, `2.0` twice as fast |

## Limits

- Umbriel streams windows without their transparency, so translucent windows look solid on the map.
- The zoom assumes Umbriel's vertical workspace axis.
- A workspace dragged to another monitor lands where Umbriel puts it.
- A new workspace on an edge needs Umbriel's dynamic workspaces, or an empty one to move there.
- The map shows on one monitor at a time.

`make -C helper test` checks the layout maths. The renderer's build log is in the plugin's data folder, `build.log`.
