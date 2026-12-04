-- Performance Tweaks: the native module (perftweaks.dll) draws the Performance
-- window (F7 / `perf`) and owns the `scale` command. This script only holds
-- ui.capture while the window is open.

-- ui.capture is a global runtime flag; a previous load may have left it on.
pcall(function() ui.capture(false) end)

local native = tempest.native_mod('perftweaks')
if not native then
    tempest.log('perftweaks: native module is not loaded')
    return
end

-- Another mod's menu (the skin changer) may hold capture too: never release it
-- under that menu, and re-assert it every frame while ours is open.
local function other_menu_open()
    local skc = tempest.native_mod('skinchanger')
    if not skc or not skc.menu_open then return false end
    local ok, open = pcall(skc.menu_open)
    return ok and open == true
end

local captured = false

ui.on_draw(function()
    local ok, open = pcall(native.menu_open)
    local want = ok and open == true
    if want then
        ui.capture(true)
        captured = true
    elseif captured then
        if not other_menu_open() then ui.capture(false) end
        captured = false
    end
end)
