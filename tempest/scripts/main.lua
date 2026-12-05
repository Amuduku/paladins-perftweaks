-- Performance Tweaks: the Performance panel (F7 / `perf`) and the `scale` console
-- command - every engine system setting, texture group, config property, startup
-- ini key and content override Paladins 8.1 still has, live.
--
-- Config (ChaosGame/Config/mods/perftweaks.toml once installed):
--   key      the panel toggle (default F7)
--   autoload a profile applied when the mod loads ("" for none)
-- Profiles are .ini files in a "perftweaks" folder next to that config file.
local util = require("perftweaks.util")
local scale = require("perftweaks.scale")
local panel = require("perftweaks.panel")

local cfg = tempest.config({ key = "F7", autoload = "" })

local function profile_dir()
	local p = tempest.config_path()
	local dir = p and p:match("^(.*)[\\/][^\\/]*$")
	if not dir then dir = (tempest.game_dir() or ".") .. "\\ChaosGame\\Config\\mods" end
	return dir .. "\\perftweaks"
end

panel.profile_dir = profile_dir
panel.get_autoload = function() return cfg.autoload or "" end
panel.set_autoload = function(name)
	cfg.autoload = name
	tempest.save_config(cfg)
end

local open = false
local failed = false

local function set_open(on)
	open = on
	ui.capture(on)
end

local function reply(pc, text)
	tempest.log("[perftweaks] " .. text)
	if pc then
		pcall(pc.ClientMessage, pc, text)
	end
end

tempest.on_key(cfg.key, function()
	set_open(not open)
	return true
end)

tempest.command("perf", function(pc, rest)
	if util.trim(rest or "") ~= "" then
		reply(pc, "perf: no arguments; " .. cfg.key .. " toggles the panel. Use 'scale' for scripted changes.")
		return
	end
	set_open(not open)
	reply(pc, open and ("Performance panel open (" .. cfg.key .. ")") or "Performance panel closed")
end, "toggle the Performance panel (" .. cfg.key .. ")")

tempest.command("scale", function(pc, rest)
	local resolve = function(path)
		if path:match("^%a:") or path:match("^[\\/]") then return path end
		return profile_dir() .. "\\" .. path
	end
	local ok, out = pcall(scale.command, rest, resolve)
	reply(pc, ok and out or ("scale: internal error: " .. tostring(out)))
end, "live engine system settings: scale get|list|set|ini|tex|save")

ui.on_draw(function()
	if not open then return end
	ui.set_next_window_pos(480, 20, ui.Cond.FirstUseEver)
	ui.set_next_window_size(720, 640, ui.Cond.FirstUseEver)
	local still_open = ui.window("Performance###perftweaks", { open = true, flags = ui.WindowFlags.NoCollapse }, function()
		if failed then
			ui.text_colored(1, 0.4, 0.4, 1, "The panel stopped after an error (see the log). Reload the mod to retry.")
			return
		end
		local ok, err = pcall(panel.content)
		if not ok then
			failed = true
			tempest.log("[perftweaks] panel error: " .. tostring(err))
		end
	end)
	if still_open == false then set_open(false) end
end)

-- Autoload: once the engine and a player controller exist (retried from the queue).
if cfg.autoload and cfg.autoload ~= "" then
	local tries = 0
	local last = 0
	local function job()
		local now = util.now()
		if now - last < 250 then
			tempest.queue(job)
			return
		end
		last = now
		tries = tries + 1
		if not (tempest.engine() and tempest.local_player()) then
			if tries < 2400 then tempest.queue(job) end -- ten minutes
			return
		end
		local ok, err = pcall(panel.autoload, cfg.autoload)
		if not ok then tempest.log("[perftweaks] autoload failed: " .. tostring(err)) end
	end
	tempest.queue(job)
end

tempest.log("[perftweaks] loaded: " .. cfg.key .. " or 'perf' opens the Performance panel")
