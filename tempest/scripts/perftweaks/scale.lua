-- Live engine system settings: the "scale" console command and the API under the
-- Performance panel.
--
-- The shipping build strips UE3's own SCALE exec, but everything it used is still
-- in the image (Paladins.exe RVAs, checked against their prologues before use):
--   GSystemSettings          0x3993BE0  FSystemSettings, its FSystemSettingsData at +0
--   settings table           0x371A210  0x83 entries of 0x2C bytes:
--                                       +0x00 u32 type (2 int, 4 float, 5 UBOOL)
--                                       +0x08 const wchar_t* name
--                                       +0x10 void* value (a field of GSystemSettings)
--                                       +0x20 const wchar_t* description
--   texture limits           0x3995F04  what ApplyNewSettings checks texture groups
--                                       against on cooked content (+0xE4 groups)
--   FSystemSettingsData copy 0x3C5100   (this = dst, src)
--   ApplyNewSettings         0x3CBC10   (this = &GSystemSettings, const Data&, UBOOL bWriteToIni)
--   SaveToIni                0x3E3F30   (this = &GSystemSettings)
--   appFree                  0x154640
-- This is the game's own options path (TgClient video menu): copy the live data,
-- edit the copy, ApplyNewSettings(copy), free the copy's one TArray (+0x668).
-- ApplyNewSettings flushes rendering: game thread only, never inside a UI frame
-- (callers run it from tempest.queue).
local ffi = require("ffi")
local bit = require("bit")
local util = require("perftweaks.util")

local M = {}

local G_SYSTEM_SETTINGS = 0x3993BE0
local TEX_LIMITS = 0x3995F04
local TABLE = 0x371A210
local TABLE_COUNT = 0x83
local ENTRY_SIZE = 0x2C
local COPY_RVA, APPLY_RVA, SAVE_RVA, FREE_RVA = 0x3C5100, 0x3CBC10, 0x3E3F30, 0x154640
local ARRAY_OFF = 0x668 -- the copy's TArray, freed after the apply
local BUF_SIZE = 0x800

M.DATA_BYTES = ARRAY_OFF
M.TEX_COUNT = 34
M.TEX_BASE = 0xE4
M.TEX_STRIDE = 0x20
-- Per group: +0 MinLODMipCount, +4 MaxLODMipCount, +8 MaxLODMipCount (texture
-- pack), +0xC LODBias. Mip counts are log2(size).
M.TEX_FIELD = { 0x0, 0x4, 0x8, 0xC }

local COPY_PRO = { 0x48, 0x89, 0x4c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30 }
local APPLY_PRO = { 0x40, 0x55, 0x56, 0x57, 0x48, 0x81, 0xec, 0xc0, 0x06, 0x00, 0x00 }
local SAVE_PRO = { 0x40, 0x53, 0x48, 0x83, 0xec, 0x40, 0x48, 0xc7, 0x44, 0x24, 0x20, 0xfe }
local FREE_PRO = { 0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9 }

-- Display mode and version keys: a live change would recreate the swapchain under
-- the overlay or confuse the settings migration. Use the video menu.
local BLOCKED = {
	resx = true, resy = true, fullscreen = true, fullscreenwindowed = true, borderless = true,
	usedx11 = true, allowopengl = true, settingsversion = true, gamesettingsversion = true,
}

M.TEX_GROUPS = {
	"World", "WorldNormalMap", "WorldSpecular", "Character", "CharacterNormalMap",
	"CharacterSpecular", "Weapon", "WeaponNormalMap", "WeaponSpecular", "Vehicle",
	"VehicleNormalMap", "VehicleSpecular", "Cinematic", "Effects", "EffectsNotFiltered",
	"Skybox", "UI", "Lightmap", "RenderTarget", "MobileFlattened",
	"ProcBuilding_Face", "ProcBuilding_LightMap", "Shadowmap", "ColorLookupTable", "Terrain_Heightmap",
	"Terrain_Weightmap", "ImageBasedReflection", "Bokeh", "NPC", "NPCNormalMap",
	"NPCSpecular", "WorldDetail", "TitleScreenPreview", "UIStreamable",
}

local TYPES = { [2] = "int", [4] = "float", [5] = "bool" }

local e = { ready = false }
local init_error = ""

function M.tex_spared(i)
	local n = M.TEX_GROUPS[i]
	return n == "UI" or n == "UIStreamable" or n == "RenderTarget" or n == "ColorLookupTable"
end

function M.init()
	if e.ready then return true end
	local base = memory.base()
	local checks = {
		{ COPY_RVA, COPY_PRO, "FSystemSettingsData copy" }, { APPLY_RVA, APPLY_PRO, "ApplyNewSettings" },
		{ SAVE_RVA, SAVE_PRO, "SaveToIni" }, { FREE_RVA, FREE_PRO, "appFree" },
	}
	for _, c in ipairs(checks) do
		if not util.code_is(base + c[1], c[2]) then
			init_error = c[3] .. " prologue mismatch (game patched?)"
			return false
		end
	end
	local g = base + G_SYSTEM_SETTINGS
	local list, by_name = {}, {}
	for i = 0, TABLE_COUNT - 1 do
		local at = base + TABLE + i * ENTRY_SIZE
		local code = memory.read_u32(at)
		local wname = memory.read_ptr(at + 8)
		local value = memory.read_ptr(at + 0x10)
		local wdesc = memory.read_ptr(at + 0x20)
		local type = code and TYPES[code]
		if not (type and wname and value and value >= g and value + 4 <= g + ARRAY_OFF) then
			init_error = "settings table entry " .. i .. " does not fit (game patched?)"
			return false
		end
		local name = memory.read_wstr(wname, 63)
		if not name or name == "" then
			init_error = "settings name unreadable"
			return false
		end
		local s = {
			name = name,
			desc = (wdesc and wdesc ~= 0 and memory.read_wstr(wdesc, 300)) or "",
			type = type,
			off = value - g,
			blocked = BLOCKED[name:lower()] == true,
		}
		list[#list + 1] = s
		by_name[name:lower()] = s
	end
	if list[1].name ~= "StaticDecals" then
		init_error = "settings table does not start with StaticDecals (game patched?)"
		return false
	end
	local buf = memory.alloc(BUF_SIZE)
	if not buf or buf == 0 then
		init_error = "no scratch buffer"
		return false
	end
	e.g = g
	e.limits = base + TEX_LIMITS
	e.copy, e.apply, e.save, e.free = base + COPY_RVA, base + APPLY_RVA, base + SAVE_RVA, base + FREE_RVA
	e.buf = buf
	e.settings, e.by_name = list, by_name
	e.ready = true
	tempest.log(string.format("[perftweaks] scale: %d system settings", #list))
	return true
end

function M.ready()
	if M.init() then return true end
	return false, init_error
end

function M.settings()
	return e.settings or {}
end

function M.find(name)
	return e.by_name and e.by_name[tostring(name):lower()]
end

function M.read(s)
	return util.read(e.g + s.off, s.type)
end

-- One tex word (group i 1-based, field k 1..4) of the live data.
function M.tex_read(i, k)
	return memory.read_i32(e.g + M.TEX_BASE + (i - 1) * M.TEX_STRIDE + M.TEX_FIELD[k])
end

function M.tex_off(i, k)
	return M.TEX_BASE + (i - 1) * M.TEX_STRIDE + M.TEX_FIELD[k]
end

-- The game's per-group texture limits (cooked content): ApplyNewSettings resets every
-- group to the defaults when one's MaxLODMipCount rises above max_mips[i] or its
-- LODBias drops below min_bias[i]. nil when the table does not look sane.
function M.tex_limits()
	if not e.ready then return nil end
	local max_mips, min_bias = {}, {}
	for i = 1, M.TEX_COUNT do
		local at = e.limits + M.TEX_BASE + (i - 1) * M.TEX_STRIDE
		local lmin, lmax, lbias = memory.read_i32(at), memory.read_i32(at + 4), memory.read_i32(at + 0xC)
		local cmax, cbias = M.tex_read(i, 2), M.tex_read(i, 4)
		if not (lmin and lmax and lbias and cmax and cbias) then return nil end
		if lmax < 0 or lmax > 14 or lmin < 0 or lmin > 14 or lbias < -16 or lbias > 16 or cmax > lmax or cbias < lbias then
			return nil
		end
		max_mips[i], min_bias[i] = lmax, lbias
	end
	return max_mips, min_bias
end

-- One ApplyNewSettings with these words changed: changes = { {off, type, value}, ... }.
-- Returns nil on success, else the error.
function M.apply(changes, write_ini)
	if not M.init() then return "scale unavailable: " .. init_error end
	for _, c in ipairs(changes) do
		if c.off % 4 ~= 0 or c.off + 4 > ARRAY_OFF then return "bad setting offset" end
	end
	ffi.fill(ffi.cast("void*", e.buf), BUF_SIZE)
	local ok, err = pcall(function()
		memory.call(e.copy, e.buf, e.g)
		for _, c in ipairs(changes) do
			util.write(e.buf + c.off, c.type, c.value)
		end
		memory.call(e.apply, e.g, e.buf, write_ini and 1 or 0)
		local arr = memory.read_ptr(e.buf + ARRAY_OFF)
		if arr and arr ~= 0 then memory.call(e.free, arr) end
	end)
	if not ok then
		tempest.log("[perftweaks] scale: ApplyNewSettings failed: " .. tostring(err))
		return "ApplyNewSettings failed: " .. tostring(err)
	end
	return nil
end

-- SaveToIni: the live settings into ChaosSystemSettings.ini. nil on success.
function M.save()
	if not M.init() then return "scale unavailable: " .. init_error end
	local ok, err = pcall(memory.call, e.save, e.g)
	if not ok then return "SaveToIni failed: " .. tostring(err) end
	tempest.log("[perftweaks] scale: saved to ini")
	return nil
end

-- ------------------------------------------------------------------ the command

local function new_batch()
	return { changes = {}, unknown = {}, bad = {}, skipped = {} }
end

local function put(b, off, type, value)
	for _, c in ipairs(b.changes) do
		if c.off == off then
			c.type, c.value = type, value
			return
		end
	end
	b.changes[#b.changes + 1] = { off = off, type = type, value = value }
end

local function add(b, key, value)
	key = util.trim(key)
	local s = M.find(key)
	if not s then
		b.unknown[#b.unknown + 1] = key
		return
	end
	if s.blocked then
		b.skipped[#b.skipped + 1] = s.name
		return
	end
	local v = util.parse(s.type, value)
	if v == nil then
		b.bad[#b.bad + 1] = s.name .. "=" .. util.trim(value)
		return
	end
	put(b, s.off, s.type, v)
end

local function run(b, write_ini)
	local out
	if #b.changes > 0 then
		local err = M.apply(b.changes, write_ini)
		if err then return err end
		out = "applied " .. #b.changes .. (write_ini and " (saved to ini)" or " (live only)")
	else
		out = "nothing to apply"
	end
	if #b.skipped > 0 then out = out .. " | skipped (video menu only): " .. util.join(b.skipped, 12) end
	if #b.bad > 0 then out = out .. " | bad value: " .. util.join(b.bad, 12) end
	if #b.unknown > 0 then out = out .. " | unknown: " .. util.join(b.unknown, 12) end
	tempest.log("[perftweaks] scale: " .. out)
	return out
end

-- "a=1 b=2" or "a 1 b 2" (or mixed).
local function parse_pairs(b, w, from)
	local i = from
	while i <= #w do
		local k, v = w[i]:match("^([^=]+)=(.*)$")
		if k then
			add(b, k, v)
		elseif i + 1 <= #w then
			add(b, w[i], w[i + 1])
			i = i + 1
		else
			b.bad[#b.bad + 1] = w[i] .. " (no value)"
		end
		i = i + 1
	end
end

-- The [SystemSettings] section of a UE3 ini (other sections are ignored).
local function parse_ini(b, path)
	local seen = false
	local ok, err = util.read_ini(path, function(section, key, value)
		if not util.ieq(section, "SystemSettings") then return end
		seen = true
		if key and not key:upper():find("^TEXTUREGROUP_") then add(b, key, value) end
	end)
	if not ok then return err end
	if not seen then return "no [SystemSettings] section in " .. path end
	return nil
end

local function render(s)
	local v = M.read(s)
	if v == nil then return "?" end
	return util.format(s.type, v)
end

local function size_of(mips)
	return (mips and mips >= 0 and mips < 31) and 2 ^ mips or -1
end

local function tex_dump()
	local out = {}
	for i = 1, M.TEX_COUNT do
		local v = {}
		for k = 1, 4 do v[k] = M.tex_read(i, k) end
		if not v[4] then return "texture groups unreadable" end
		out[#out + 1] = string.format("%s=%d..%d(pack %d) bias %d", M.TEX_GROUPS[i], size_of(v[1]), size_of(v[2]), size_of(v[3]), v[4])
	end
	local s = table.concat(out, " | ")
	tempest.log("[perftweaks] scale tex: " .. s)
	return s
end

-- Only ever lowers the caps: a group above its game limit would reset them all.
local function tex_cap(size_s, all)
	local size = tonumber(size_s)
	if not size or size < 1 or size > 8192 or size ~= math.floor(size) or bit.band(size, size - 1) ~= 0 then
		return "scale tex <size>: a power of two from 1 to 8192"
	end
	local mips = 0
	while 2 ^ mips < size do mips = mips + 1 end
	local b = new_batch()
	local capped = 0
	for i = 1, M.TEX_COUNT do
		if all or not M.tex_spared(i) then
			local any = false
			for k = 1, 3 do
				local v = M.tex_read(i, k)
				if not v then return "texture groups unreadable" end
				if v > mips then
					put(b, M.tex_off(i, k), "int", mips)
					any = true
				end
			end
			if any then capped = capped + 1 end
		end
	end
	return run(b, false) .. " | " .. capped .. " texture groups capped at " .. size .. "x" .. size ..
		(all and "" or " (UI, UIStreamable, RenderTarget, ColorLookupTable spared; add 'all')")
end

local USAGE = "scale get <name> | scale list [filter] | scale set <name> <value> [...] (or name=value) | " ..
	"scale ini <file> (its [SystemSettings]; a relative path is under the profile folder) | scale save " ..
	"(write the live settings to ChaosSystemSettings.ini) | scale tex [<size> [all]] (show / cap " ..
	"texture groups) | the Performance panel: F7 or 'perf'"

-- resolve(path) turns a relative ini path into an absolute one.
function M.command(rest, resolve)
	local w = util.words(rest)
	if #w == 0 or util.ieq(w[1], "help") then return USAGE end
	if not M.init() then return "scale unavailable: " .. init_error end
	local sub = w[1]:lower()
	if sub == "get" then
		if #w < 2 then return "scale get <name>" end
		local out = {}
		for i = 2, #w do
			local s = M.find(w[i])
			out[#out + 1] = s and (s.name .. "=" .. render(s)) or (w[i] .. ": unknown")
		end
		return table.concat(out, " | ")
	elseif sub == "list" then
		local filter = w[2] and w[2]:lower() or ""
		local out = {}
		for _, s in ipairs(e.settings) do
			if filter == "" or s.name:lower():find(filter, 1, true) then out[#out + 1] = s.name .. "=" .. render(s) end
		end
		local line = table.concat(out, " ")
		tempest.log("[perftweaks] scale list: " .. line)
		return line == "" and "no match" or line
	elseif sub == "set" then
		local b = new_batch()
		parse_pairs(b, w, 2)
		return run(b, false)
	elseif sub == "ini" then
		if #w < 2 then return "scale ini <file>" end
		local path = util.trim(table.concat(w, " ", 2)):gsub('^"(.*)"$', "%1")
		path = resolve(path)
		local b = new_batch()
		local err = parse_ini(b, path)
		if err then return "scale ini: " .. err end
		return run(b, false)
	elseif sub == "tex" then
		if #w < 2 then return tex_dump() end
		return tex_cap(w[2], w[3] ~= nil and util.ieq(w[3], "all"))
	elseif sub == "save" then
		local err = M.save()
		return err or "saved the live settings to ChaosSystemSettings.ini"
	end
	-- "scale <name> <value>" shorthand.
	local b = new_batch()
	parse_pairs(b, w, 1)
	return run(b, false)
end

return M
