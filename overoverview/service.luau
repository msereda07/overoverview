--!nonstrict
-- Runs the renderer (helper/overoverview.c) for as long as the plugin is enabled, and tells it which wallpaper each
-- monitor shows and which icon each app has. The double tap, the map and every window action live in the renderer.
-- Changing a setting restarts this service, and with it the renderer.

local dir = noctalia.pluginDir()
local data = noctalia.pluginDataDir()
local binary = data .. "/helper/bin/overoverview"
local ready = false
local sent: { [string]: string } = {}

local function quote(s: string): string
  return "'" .. string.gsub(s, "'", "'\\''") .. "'"
end

noctalia.setUpdateInterval(2000)

function update()
  if not ready then
    return
  end
  for _, output in noctalia.outputs() do
    local path = noctalia.wallpaperPath(output.name)
    if path and path ~= sent[output.name] then
      sent[output.name] = path
      noctalia.runAsync({ binary, "send", "wallpaper", output.name, path })
    end
  end
end

function onIpc(event: string)
  if event == "toggle" then
    noctalia.runAsync({ binary, "send", "toggle" })
  end
end

-- The map's surface shares the top layer with the bar and the dock, where the newest one is in front. Moving the bar to
-- another layer and back, and making the dock again, puts both in front of the map. Over a fullscreen window the map is
-- on the overlay layer, and the bar only has to follow it there.
local function restack(raise: boolean)
  local commands = raise and {} or { "noctalia msg dock-reload" }
  for _, name in noctalia.getSetting("bar.order") or { "default" } do
    local layer = noctalia.getSetting("bar." .. name .. ".layer") or "top"
    if layer ~= "overlay" then
      for _, to in raise and { "overlay" } or { "overlay", layer } do
        table.insert(commands, "noctalia msg bar-layer-set " .. to .. " " .. quote(name))
      end
    end
  end
  noctalia.runAsync(table.concat(commands, "; "))
end

local labels = {}
for _, name in { "numbers", "titles", "icons" } do
  if noctalia.getConfig("show_" .. name) then
    table.insert(labels, name)
  end
end
local corner = noctalia.getSetting("shell.screen_corners.enabled") and noctalia.getSetting("shell.screen_corners.size") or 0

local command = string.format(
  "exec sh %s %s --layout %s --outside %s --double-tap %d --speed %d --padding %d --edges %s --labels %s --corner %d --font %s 2>&1",
  quote(dir .. "/scripts/run"),
  quote(data),
  quote(noctalia.getConfig("layout")),
  quote(noctalia.getConfig("outside_click")),
  noctalia.getConfig("double_tap_ms"),
  math.floor(noctalia.getConfig("animation_speed") * 100 + 0.5),
  noctalia.getConfig("padding"),
  noctalia.getConfig("edge_workspace") and "new" or "off",
  quote(table.concat(labels, ",")),
  corner,
  quote(noctalia.getSetting("shell.font_family") or "sans-serif")
)
noctalia.runStream(command, function(line: string)
  local app, id = string.match(line, "^icon (%d+) (.+)")
  if line == "ready" then
    ready = true
    table.clear(sent) -- it may have started over
    update()
  elseif line == "restack" or line == "raise" then
    restack(line == "raise")
  elseif app then
    local path = noctalia.appIconPath(id, 64)
    if path then
      noctalia.runAsync({ binary, "send", "icon", app, path })
    end
  elseif line == "building" then
    noctalia.notify("OverOverview", noctalia.tr("notify.building"))
  else
    noctalia.log(line)
    local reason = string.match(line, "^fatal: (.+)")
    if reason then
      noctalia.notifyError("OverOverview", noctalia.tr("notify.failed") .. ": " .. reason)
    end
  end
end)
