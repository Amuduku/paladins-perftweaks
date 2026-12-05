-- The Performance panel body: every knob backend.lua found, live.
--
-- It runs inside the UI frame and never touches the engine's settings there:
-- edits are collected (a slider applies on release, a checkbox at once) and the
-- apply runs from tempest.queue, outside any frame - ApplyNewSettings flushes
-- the render thread.
local util = require("perftweaks.util")
local scale = require("perftweaks.scale")
local backend = require("perftweaks.backend")
local overrides = require("perftweaks.overrides")

local M = {}

local RED = { 1.0, 0.4, 0.4 }
local GREEN = { 0.45, 0.9, 0.45 }
local GREY = { 0.6, 0.6, 0.6 }
local CHANGED = { 1.0, 0.8, 0.3 }
local FILL = -1.17549435e-38 -- -FLT_MIN: fill the column

local function colored(c, s, ...)
	ui.text_colored(c[1], c[2], c[3], 1, s, ...)
end

-- ------------------------------------------------------------------ model

local TEXN = scale.TEX_COUNT

local g = {
	ready = false, why = "", rows = {}, tex = {}, tex_ok = false, limits_ok = false, max_mips = {}, min_bias = {},
	live_apply = true, apply_requested = false, job_queued = false, status = "", status_bad = false,
	search = "", profile_name = "", import_path = "", profile_sel = 0, profiles = {}, profiles_at = -1e9,
	preset = 1, cap_size = 6, cap_hud = false, confirm_save = -1e9, confirm_delete = -1e9, heavy_at = -1e9,
	tex_launched = false,
}
for i = 1, TEXN do g.tex[i] = { v = { 0, 0, 0, 0 }, launch = { 0, 0, 0, 0 }, dirty = { false, false, false, false } } end

-- Hooks main.lua provides: the profile folder and the autoload name.
M.profile_dir = function() return "." end
M.get_autoload = function() return "" end
M.set_autoload = function(_) end

local function set_status(s, bad)
	g.status, g.status_bad = s, bad == true
end

-- Values that are not being edited follow the game (another tool, the video menu).
local function sync_from_game()
	local items = backend.items()
	-- Object properties and ini keys cost lookups: 4 times a second is plenty.
	local now = util.now()
	local heavy = now - g.heavy_at >= 250
	if heavy then g.heavy_at = now end
	for i, it in ipairs(items) do
		local r = g.rows[i]
		if not r then
			r = { have_launch = false, dirty = false, avail = false }
			g.rows[i] = r
		end
		if heavy or not r.have_launch or not (it.src == "prop" or it.src == "ini") then
			local v = backend.read(it)
			r.avail = v ~= nil
			if r.avail then
				if not r.have_launch then
					r.launch, r.have_launch = v, true
				end
				if not r.dirty then r.edit = v end
			end
		end
	end
	g.tex_ok = scale.init() and scale.tex_read(1, 1) ~= nil
	if g.tex_ok then
		for i = 1, TEXN do
			local t = g.tex[i]
			for k = 1, 4 do
				local v = scale.tex_read(i, k) or 0
				if not g.tex_launched then t.launch[k] = v end
				if not t.dirty[k] then t.v[k] = v end
			end
		end
		g.tex_launched = true
		if not g.limits_ok then
			local mm, mb = scale.tex_limits()
			if mm then g.max_mips, g.min_bias, g.limits_ok = mm, mb, true end
		end
	end
end
M.sync_from_game = sync_from_game

local function pending_count()
	local n = 0
	for _, r in ipairs(g.rows) do
		if r.dirty then n = n + 1 end
	end
	for _, t in ipairs(g.tex) do
		for k = 1, 4 do
			if t.dirty[k] then n = n + 1 end
		end
	end
	return n
end

local function tex_cap_mips(i)
	return g.limits_ok and g.max_mips[i] or g.tex[i].launch[2]
end

local function tex_min_bias(i)
	return g.limits_ok and g.min_bias[i] or g.tex[i].launch[4]
end

local function clear_dirty()
	for _, r in ipairs(g.rows) do r.dirty = false end
	for _, t in ipairs(g.tex) do
		for k = 1, 4 do t.dirty[k] = false end
	end
end

-- ------------------------------------------------------------------ jobs (outside the frame)

local function apply_job()
	g.job_queued = false
	local ok, err = pcall(function()
		local edits = {}
		for i, r in ipairs(g.rows) do
			if r.dirty then edits[#edits + 1] = { item = i, value = r.edit } end
		end
		local tex = {}
		for i = 1, TEXN do
			local t = g.tex[i]
			-- keep min <= max <= limit and bias >= the game's floor: anything else
			-- makes ApplyNewSettings reset every group
			t.v[2] = math.min(t.v[2], tex_cap_mips(i))
			t.v[3] = math.min(t.v[3], tex_cap_mips(i))
			t.v[1] = math.min(t.v[1], t.v[2])
			t.v[4] = math.max(t.v[4], tex_min_bias(i))
			for k = 1, 4 do
				if t.dirty[k] then tex[#tex + 1] = { off = scale.tex_off(i, k), value = t.v[k], i = i, k = k } end
			end
		end
		if #edits == 0 and #tex == 0 then return end
		local werr = backend.write(edits, tex)
		clear_dirty()
		sync_from_game() -- what the game kept
		local rejected = 0
		for _, c in ipairs(tex) do
			if g.tex[c.i].v[c.k] ~= c.value then rejected = rejected + 1 end
		end
		local s = string.format("applied %d setting(s), %d texture value(s)%s", #edits, #tex,
			rejected > 0 and " - the game reset texture groups" or "")
		set_status(werr == "" and s or (s .. " | " .. werr), werr ~= "" or rejected > 0)
		tempest.log("[perftweaks] perf: " .. g.status)
	end)
	if not ok then set_status("apply failed: " .. tostring(err), true) end
end
M.apply_job = apply_job

local function request_apply()
	g.apply_requested = true
end

local function save_job()
	local ok, err = pcall(backend.save_all)
	if not ok then
		set_status("save failed: " .. tostring(err), true)
	elseif err == "" then
		set_status("saved to ChaosSystemSettings.ini / ChaosEngine.ini / class configs", false)
	else
		set_status("save: " .. err, true)
	end
end

local function exec(cmd)
	tempest.queue(function()
		local ok, reply = pcall(backend.exec, cmd)
		set_status(cmd .. ": " .. tostring(reply), not ok)
	end)
end

-- ------------------------------------------------------------------ presets & profiles

-- The competitive config the panel was built from, without the display-mode keys.
local COMPETITIVE =
	"MaxActiveDecals=10 StaticDecals=true DynamicDecals=true UnbatchedDecals=true DecalCullDistanceScale=0.4 " ..
	"DynamicLights=true DynamicShadows=true LightEnvironmentShadows=false CompositeDynamicLights=false " ..
	"SHSecondaryLighting=false DirectionalLightmaps=true MotionBlur=false MotionBlurPause=true MotionBlurSkinning=1 " ..
	"DepthOfField=false AmbientOcclusion=false Bloom=false bAllowLightShafts=false Distortion=false " ..
	"FilteredDistortion=false DropParticleDistortion=true bAllowDownsampledTranslucency=true SpeedTreeLeaves=false " ..
	"SpeedTreeFronds=false OnlyStreamInTextures=false LensFlares=false FogVolumes=false FloatingPointRenderTargets=true " ..
	"OneFrameThreadLag=true UseVsync=false AllowDoubleRenderFrames=false ModulatedShadowStartFadeDistance=0 " ..
	"ModulatedShadowFullyFadeDistance=0 VsyncPresentInterval=1 UseCinematicMipCalculations=true bUseTripleBuffering=false " ..
	"UpscaleScreenPercentage=true MeshScreenPixelAreaThreshold=256 OctreeScreenPixelAreaThreshold=512 " ..
	"AllowRadialBlur=false bAllowTexturePack=true AllowSubsurfaceScattering=false AllowImageReflections=false " ..
	"AllowImageReflectionShadowing=true bAllowSeparateTranslucency=false bAllowPostprocessMLAA=false " ..
	"bAllowHighQualityMaterials=false MaxFilterBlurSampleCount=16 SkeletalMeshLODBias=10 ParticleLODBias=10 DetailMode=0 " ..
	"MaxDrawDistanceScale=0.8 ShadowFilterQualityBias=-1 MaxAnisotropy=0 MaxMultisamples=1 bAllowD3D9MSAA=false " ..
	"bAllowTemporalAA=false MinShadowResolution=32 MinPreShadowResolution=8 MaxShadowResolution=256 " ..
	"MaxWholeSceneDominantShadowResolution=256 ShadowFadeResolution=128 PreShadowFadeResolution=16 ScreenPercentage=100 " ..
	"bEnableBranchingPCFShadows=false bAllowHardwareShadowFiltering=false bEnableForegroundShadowsOnWorld=false " ..
	"bEnableForegroundSelfShadowing=false bAllowWholeSceneDominantShadows=false bUseConservativeShadowBounds=true " ..
	"HighPrecisionGBuffers=false AllowPerFrameSleep=true AllowPerFrameYield=true bAllowRagdolling=true " ..
	"bAllowParticleSystemPerfBias=true bAllowPerfThrottling=false StaticMeshLODBias=10 bAllowDropShadows=false " ..
	"SpeedTreeLODBias=2 bUseLowQualMaterials=true FXAAQuality=0 AllowScreenDoorFade=false AllowScreenDoorLODFading=false " ..
	"bAllowFog=false MaterialQualityLevel=1 SpeedTreeWind=false"

local MAX_FPS = "DynamicShadows=false LightEnvironmentShadows=false bAllowDropShadows=false " ..
	"AllowImageReflectionShadowing=false"

local function set_item(idx, v)
	local it = backend.items()[idx]
	local r = g.rows[idx]
	if not it or not r or it.blocked then return end
	r.edit, r.dirty = v, true
end

local function apply_pairs(pairs_text, prefix)
	local n = 0
	for kv in pairs_text:gmatch("%S+") do
		local k, v = kv:match("^([^=]+)=(.*)$")
		local idx = k and backend.find(prefix .. k)
		local val = idx and util.parse(backend.items()[idx].type, v)
		if val ~= nil then
			set_item(idx, val)
			n = n + 1
		end
	end
	return n
end

local function tex_cap_all(mips, hud)
	for i = 1, TEXN do
		if hud or not scale.tex_spared(i) then
			local t = g.tex[i]
			for k = 1, 3 do
				if t.v[k] > mips then t.v[k], t.dirty[k] = mips, true end
			end
		end
	end
end

local function tex_reset_launch()
	for _, t in ipairs(g.tex) do
		for k = 1, 4 do
			if t.v[k] ~= t.launch[k] then t.v[k], t.dirty[k] = t.launch[k], true end
		end
	end
end

local function reset_all_launch()
	local items = backend.items()
	for i, r in ipairs(g.rows) do
		local it = items[i]
		if r.have_launch and not util.equal(it.type, r.edit, r.launch) and not it.blocked and not it.startup then
			set_item(i, r.launch)
		end
	end
	tex_reset_launch()
end

local PRESETS = { "Launch values", "Competitive", "Max FPS", "Max FPS + 32px textures" }

local function apply_preset(p)
	if p == 1 then
		reset_all_launch()
	else
		apply_pairs(COMPETITIVE, "sys:")
		if p >= 3 then
			apply_pairs(MAX_FPS, "sys:")
			-- off-screen work that never shows: skeletons, anim trees, cloth, per-bone blur
			local off = { bUpdateSkelWhenNotRendered = true, bTickAnimNodesWhenNotRendered = true,
				bPerBoneMotionBlur = true, bEnableClothSimulation = true, c_bUpdateSkelMeshWhenNotRendered = true }
			local on = { bIgnoreControllersWhenNotRendered = true, bAutoFreezeClothWhenNotRendered = true,
				bAutoFreezeApexClothingWhenNotRendered = true, bSkipAllUpdateWhenPhysicsAsleep = true }
			overrides.init()
			for i, o in ipairs(overrides.list()) do
				if off[o.prop] then overrides.set(i, true, false) end
				if on[o.prop] then overrides.set(i, true, true) end
			end
		end
		if p == 4 then tex_cap_all(5, false) end
	end
	request_apply()
end

local function sz(m)
	return math.floor(2 ^ math.max(0, math.min(13, m)))
end

local function tex_text(i)
	local t = g.tex[i]
	return string.format("%d,%d,%d,%d", sz(t.v[1]), sz(t.v[2]), sz(t.v[3]), t.v[4])
end

local function mips_of(size)
	local m = 0
	while m < 14 and 2 ^ m < size do m = m + 1 end
	return m
end

local function valid_name(n)
	return #n > 0 and #n <= 64 and not n:find("[^%w_%- ]")
end

function M.save_profile(name)
	if not valid_name(name) then
		set_status("profile names: letters, digits, space, _ and - (max 64)", true)
		return
	end
	local lines = { "; Paladins performance profile (perftweaks Performance panel, F7)", "[Profile]" }
	local items = backend.items()
	for i, it in ipairs(items) do
		local r = g.rows[i]
		if r and r.avail and not it.blocked then lines[#lines + 1] = it.key .. "=" .. util.format(it.type, r.edit) end
	end
	for i = 1, TEXN do lines[#lines + 1] = "tex:" .. scale.TEX_GROUPS[i] .. "=" .. tex_text(i) end
	for _, o in ipairs(overrides.list()) do
		if o.resolved then
			lines[#lines + 1] = "ovr:" .. o.cls .. "." .. o.prop .. "=" .. (o.enabled and util.format(o.type, o.value) or "off")
		end
	end
	local dir = M.profile_dir()
	util.mkdir(dir)
	local path = dir .. "\\" .. name .. ".ini"
	if not util.write_file(path, table.concat(lines, "\r\n") .. "\r\n") then
		set_status("cannot write " .. path, true)
		return
	end
	tempest.log(string.format("[perftweaks] perf: profile saved %s (%d values)", path, #lines - 2))
	set_status("saved profile " .. name, false)
	g.profiles_at = -1e9
end

-- "(MinLODSize=2,MaxLODSize=2,MaxLODSizeTexturePack=2,LODBias=3,...)" -> "min,max,pack,bias" sizes.
local function ue3_texgroup(v)
	local f = {}
	for k, n in v:gsub("[()]", ""):gmatch("([^=,]+)=([^,]*)") do f[util.trim(k):lower()] = tonumber(util.trim(n)) end
	local mx = f.maxlodsize
	if not mx or mx < 1 then return nil end
	local pk = (f.maxlodsizetexturepack and f.maxlodsizetexturepack >= 1) and f.maxlodsizetexturepack or mx
	local mn = (f.minlodsize and f.minlodsize >= 1) and f.minlodsize or 1
	return string.format("%d,%d,%d,%s", mn, mx, pk, f.lodbias and string.format("%d", f.lodbias) or "keep")
end

-- A profile, or any UE3 ini: [SystemSettings] keys (TEXTUREGROUP_*=(...) too) and
-- every section a setting here is saved under. -> { {key, value}, ... } or nil, err
local function read_profile(path_or_name)
	local path = path_or_name
	if not path:find("[\\/]") then
		path = M.profile_dir() .. "\\" .. path .. (path:lower():sub(-4) == ".ini" and "" or ".ini")
	end
	local out = {}
	local items = backend.items()
	local ok, err = util.read_ini(path, function(section, k, v)
		if not k then return end
		if util.ieq(section, "Profile") then
			out[#out + 1] = { k, v }
		elseif util.ieq(section, "SystemSettings") and k:upper():find("^TEXTUREGROUP_") then
			local t = ue3_texgroup(v)
			if t then out[#out + 1] = { "tex:" .. k:sub(14), t } end
		elseif util.ieq(section, "SystemSettings") then
			out[#out + 1] = { "sys:" .. k, v }
		else
			for _, it in ipairs(items) do
				if it.ini_section and util.ieq(it.ini_section, section) and util.ieq(it.ini_key, k) then
					out[#out + 1] = { it.key, v }
					break
				end
			end
		end
	end)
	if not ok then return nil, err end
	return out
end

function M.load_profile(path_or_name)
	local values, err = read_profile(path_or_name)
	if not values then
		set_status(err, true)
		return false
	end
	overrides.init()
	local n, unknown = 0, 0
	for _, kv in ipairs(values) do
		local key, val = kv[1], kv[2]
		local lk = key:lower()
		if lk:sub(1, 4) == "tex:" then
			local group = lk:sub(5)
			for i = 1, TEXN do
				if scale.TEX_GROUPS[i]:lower() == group then
					local parts = {}
					for p in val:gmatch("[^,]+") do parts[#parts + 1] = util.trim(p) end
					local nums = {}
					for k = 1, 3 do nums[k] = tonumber(parts[k]) end
					if nums[1] and nums[2] and nums[3] then
						local t = g.tex[i]
						local bias = tonumber(parts[4])
						local want = { mips_of(nums[1]), mips_of(nums[2]), mips_of(nums[3]), bias and math.floor(bias) or t.v[4] }
						for k = 1, 4 do
							if t.v[k] ~= want[k] then t.v[k], t.dirty[k] = want[k], true end
						end
						n = n + 1
					end
				end
			end
		elseif lk:sub(1, 4) == "ovr:" then
			local found = false
			for i, o in ipairs(overrides.list()) do
				if ("ovr:" .. o.cls .. "." .. o.prop):lower() == lk then
					found = true
					if val:lower() == "off" then
						overrides.set(i, false, o.value)
					else
						local v = util.parse(o.type, val)
						if v ~= nil then overrides.set(i, true, v) end
					end
					n = n + 1
				end
			end
			if not found then unknown = unknown + 1 end
		else
			local idx = backend.find(key)
			local v = idx and util.parse(backend.items()[idx].type, val)
			if v ~= nil then
				set_item(idx, v)
				n = n + 1
			else
				unknown = unknown + 1
			end
		end
	end
	request_apply()
	set_status(string.format("loaded %d value(s)%s", n, unknown > 0 and " (some keys unknown on this build)" or ""), false)
	return true
end

local function list_profiles()
	local out = {}
	for _, f in ipairs(util.list(M.profile_dir(), "*.ini")) do out[#out + 1] = f:sub(1, -5) end
	return out
end

-- ------------------------------------------------------------------ widgets

local function help(text)
	if text and text ~= "" and ui.is_item_hovered() then
		ui.tooltip(function()
			ui.push_text_wrap_pos(420)
			ui.text(text)
			ui.pop_text_wrap_pos()
		end)
	end
end

local function matches(label, group, desc, filter)
	if filter == "" then return true end
	filter = filter:lower()
	return label:lower():find(filter, 1, true) or group:lower():find(filter, 1, true)
		or (desc or ""):lower():find(filter, 1, true)
end

local function item_row(i)
	local it = backend.items()[i]
	local r = g.rows[i]
	ui.push_id(i)
	ui.table_next_row()
	ui.table_set_column_index(0)
	local changed = r.have_launch and not util.equal(it.type, r.edit, r.launch)
	if changed then colored(CHANGED, it.label) else ui.text(it.label) end
	local tip = it.desc or ""
	if r.have_launch then tip = tip .. (tip == "" and "" or "\n\n") .. "At launch: " .. util.format(it.type, r.launch) end
	if it.startup then tip = tip .. "\nRead only at startup: written to ChaosEngine.ini, takes effect next launch." end
	if it.blocked then tip = tip .. "\nDisplay mode: change it in the game's video options." end
	help(tip)

	ui.table_set_column_index(1)
	ui.set_next_item_width(FILL)
	if not r.avail and not it.startup then
		ui.text_disabled(it.src == "prop" and "no object (join a match / range)" or "unavailable")
	else
		-- a startup key the ini does not have yet: edit from the type's zero
		if r.edit == nil then r.edit = it.type == "bool" and false or 0 end
		if it.blocked then ui.begin_disabled() end
		local edited, commit = false, false
		if it.type == "bool" then
			local v, ch = ui.checkbox("##v", r.edit)
			if ch then r.edit, edited, commit = v, true, true end
		elseif it.type == "int" then
			local v, ch
			if it.lo then v, ch = ui.slider_int("##v", r.edit, it.lo, it.hi) else v, ch = ui.input_int("##v", r.edit) end
			if ch then r.edit, edited = v, true end
			commit = ui.is_item_deactivated_after_edit() or (not it.lo and ch and not ui.is_item_active())
		else
			local v, ch
			if it.lo then v, ch = ui.slider_float("##v", r.edit, it.lo, it.hi, "%.3g")
			else v, ch = ui.input_float("##v", r.edit, 0, 0, "%.4g") end
			if ch then r.edit, edited = util.f32(v), true end
			commit = ui.is_item_deactivated_after_edit()
		end
		if edited then r.dirty = true end
		if commit and g.live_apply then request_apply() end
		if it.blocked then ui.end_disabled() end
	end

	ui.table_set_column_index(2)
	if changed and not it.blocked and not it.startup then
		if ui.small_button("reset") then
			r.edit, r.dirty = r.launch, true
			if g.live_apply then request_apply() end
		end
	elseif it.startup then
		ui.text_disabled("next launch")
	end
	ui.pop_id()
end

local function item_table(idx)
	if #idx == 0 then return end
	ui.table("##items", 3, { flags = ui.TableFlags.RowBg + ui.TableFlags.SizingStretchProp }, function()
		ui.table_setup_column("name", ui.TableColumnFlags.WidthStretch, 0.55)
		ui.table_setup_column("value", ui.TableColumnFlags.WidthStretch, 0.35)
		ui.table_setup_column("act", ui.TableColumnFlags.WidthFixed, 80)
		for _, i in ipairs(idx) do item_row(i) end
	end)
end

-- Rows of one tab (nil: every tab), grouped under their source headings.
local function item_groups(tab, filter)
	local items = backend.items()
	local groups, by_group = {}, {}
	for i, it in ipairs(items) do
		if (not tab or it.tab == tab) and matches(it.label, it.group, it.desc, filter) then
			if not by_group[it.group] then
				by_group[it.group] = {}
				groups[#groups + 1] = it.group
			end
			table.insert(by_group[it.group], i)
		end
	end
	for _, grp in ipairs(groups) do
		local idx = by_group[grp]
		ui.spacing()
		colored(GREY, "%s  (%d)", grp, #idx)
		ui.separator()
		ui.push_id(grp)
		item_table(idx)
		ui.pop_id()
	end
end

local SIZES = { "1", "2", "4", "8", "16", "32", "64", "128", "256", "512", "1024", "2048", "4096", "8192" }

-- A size combo over mip counts 0..max_mips; returns the new mips or nil.
local function size_combo(id, mips, max_mips)
	local cur = math.max(0, math.min(13, mips))
	local top = math.max(cur, math.min(13, max_mips))
	local list = {}
	for m = 0, top do list[#list + 1] = SIZES[m + 1] end
	ui.set_next_item_width(FILL)
	local idx, ch = ui.combo(id, cur + 1, list)
	if ch and idx - 1 ~= cur then return idx - 1 end
	return nil
end

local function texture_groups()
	ui.spacing()
	colored(GREY, "Texture LOD groups (%s)", g.limits_ok and "upper limits from the game's own table" or "upper limits: values at launch")
	ui.separator()
	if not g.tex_ok then
		ui.text_disabled("texture groups unavailable")
		return
	end
	ui.text("Cap all at")
	ui.same_line()
	ui.set_next_item_width(90)
	g.cap_size = ui.combo("##capsize", g.cap_size, SIZES)
	ui.same_line()
	g.cap_hud = ui.checkbox("include HUD / UI / LUT groups", g.cap_hud)
	ui.same_line()
	if ui.button("Cap") then
		tex_cap_all(g.cap_size - 1, g.cap_hud)
		if g.live_apply then request_apply() end
	end
	ui.same_line()
	if ui.button("Launch values##tex") then
		tex_reset_launch()
		if g.live_apply then request_apply() end
	end
	ui.table("##tex", 6, { flags = ui.TableFlags.RowBg + ui.TableFlags.SizingStretchProp }, function()
		ui.table_setup_column("Group")
		ui.table_setup_column("Min")
		ui.table_setup_column("Max")
		ui.table_setup_column("Pack max")
		ui.table_setup_column("LOD bias")
		ui.table_setup_column("Limit")
		ui.table_headers_row()
		for i = 1, TEXN do
			local t = g.tex[i]
			ui.push_id(i)
			ui.table_next_row()
			ui.table_set_column_index(0)
			local changed = false
			for k = 1, 4 do changed = changed or t.v[k] ~= t.launch[k] end
			if changed then colored(CHANGED, scale.TEX_GROUPS[i]) else ui.text(scale.TEX_GROUPS[i]) end
			if scale.tex_spared(i) then help("HUD, menus, crosshair, render targets or color grading: lowering this shows on screen.") end
			local cap = tex_cap_mips(i)
			local commit = false
			ui.table_set_column_index(1)
			local m = size_combo("##min", t.v[1], t.v[2])
			if m then t.v[1], t.dirty[1], commit = m, true, true end
			ui.table_set_column_index(2)
			m = size_combo("##max", t.v[2], cap)
			if m then
				t.v[2], t.dirty[2], commit = m, true, true
				if t.v[1] > t.v[2] then t.v[1], t.dirty[1] = t.v[2], true end
			end
			ui.table_set_column_index(3)
			m = size_combo("##pack", t.v[3], cap)
			if m then t.v[3], t.dirty[3], commit = m, true, true end
			ui.table_set_column_index(4)
			ui.set_next_item_width(FILL)
			local bias, ch = ui.slider_int("##bias", t.v[4], tex_min_bias(i), tex_min_bias(i) + 12)
			if ch then t.v[4], t.dirty[4] = bias, true end
			if ui.is_item_deactivated_after_edit() then commit = true end
			help("Higher bias = lower resolution. The game resets every group if one goes below its floor.")
			ui.table_set_column_index(5)
			ui.text_disabled("%s / bias >= %d", SIZES[math.max(0, math.min(13, cap)) + 1], tex_min_bias(i))
			if commit and g.live_apply then request_apply() end
			ui.pop_id()
		end
	end)
end

local function exec_button(label, cmd, tip)
	if ui.button(label) then exec(cmd) end
	help(tip)
end

local function frame_extras()
	ui.spacing()
	colored(GREY, "Engine commands still in the shipping build")
	ui.separator()
	exec_button("Toggle dynamic resolution", "TOGGLEDYNAMICRES", "PComDynamicResolutionScaler: scales ScreenPercentage with frame time.")
	ui.same_line()
	exec_button("Disable dynamic resolution", "DISABLEDYNAMICRES", "Turns the dynamic resolution scaler off.")
	exec_button("Toggle double render", "TOGGLEDOUBLERENDER", "AllowDoubleRenderFrames + VsyncPresentInterval.")
	ui.same_line()
	exec_button("Scaleform GC", "GFXFORCEGC", "Forces a Scaleform (UI) garbage collection.")
	ui.same_line()
	exec_button("Toggle Scaleform deferred context", "GFXTOGGLEDEFERREDCONTEXT", "Scaleform UI rendering on a deferred D3D11 context.")
end

local function engine_extras()
	ui.spacing()
	if ui.button("Re-scan objects") then
		tempest.queue(function()
			backend.refresh_objects()
			set_status("objects re-scanned", false)
		end)
	end
	help("Config objects are found again (after a map change they are new objects).")
	ui.same_line()
	ui.text_disabled("(hover for the objects found)")
	help(backend.objects_summary())
end

local function override_row(i)
	local o = overrides.list()[i]
	ui.push_id(1000 + i)
	ui.table_next_row()
	ui.table_set_column_index(0)
	local en, ch = ui.checkbox("##en", o.enabled)
	if ch then overrides.set(i, en, o.value) end
	ui.same_line()
	if o.enabled then colored(CHANGED, o.prop) else ui.text(o.prop) end
	help(o.desc .. "\n\n" .. o.cls .. "." .. o.prop ..
		(o.reattach and "\nRe-attaches each object so the change reaches its render proxy." or "") ..
		"\nUnticking puts every object's own value back.")
	ui.table_set_column_index(1)
	ui.set_next_item_width(FILL)
	if o.type == "bool" then
		local v, c = ui.checkbox("##v", o.value)
		if c then overrides.set(i, o.enabled, v) end
	elseif o.type == "int" then
		local v
		if o.has_range then v = ui.slider_int("##v", o.value, o.lo, o.hi) else v = ui.input_int("##v", o.value) end
		o.value = v -- the control shows the edit; the sweep picks it up on commit
		if ui.is_item_deactivated_after_edit() then overrides.set(i, o.enabled, v) end
	else
		local v
		if o.has_range then v = ui.slider_float("##v", o.value, o.lo, o.hi, "%.3g") else v = ui.input_float("##v", o.value) end
		o.value = util.f32(v)
		if ui.is_item_deactivated_after_edit() then overrides.set(i, o.enabled, o.value) end
	end
	ui.table_set_column_index(2)
	if o.enabled then ui.text_disabled("%d obj", o.applied) end
	ui.pop_id()
end

local function content_overrides()
	overrides.init()
	local list = overrides.list()
	ui.text_wrapped("Values baked into the game's content, forced on every live object of the class (and the class " ..
		"defaults, so new spawns follow). Untick to restore.")
	colored(GREY, "%s", overrides.status())
	local groups, seen = {}, {}
	for _, o in ipairs(list) do
		if o.resolved and matches(o.prop, o.cls .. " " .. o.group, o.desc, g.search) and not seen[o.group] then
			seen[o.group] = true
			groups[#groups + 1] = o.group
		end
	end
	for _, grp in ipairs(groups) do
		ui.spacing()
		colored(GREY, "%s", grp)
		ui.separator()
		ui.push_id(grp)
		ui.table("##ovr", 3, { flags = ui.TableFlags.RowBg + ui.TableFlags.SizingStretchProp }, function()
			ui.table_setup_column("name", ui.TableColumnFlags.WidthStretch, 0.55)
			ui.table_setup_column("value", ui.TableColumnFlags.WidthStretch, 0.35)
			ui.table_setup_column("n", ui.TableColumnFlags.WidthFixed, 80)
			for i, o in ipairs(list) do
				if o.resolved and o.group == grp and matches(o.prop, o.cls .. " " .. o.group, o.desc, g.search) then
					override_row(i)
				end
			end
		end)
		ui.pop_id()
	end
	local unresolved = 0
	for _, o in ipairs(list) do
		if not o.resolved then unresolved = unresolved + 1 end
	end
	if unresolved > 0 then ui.text_disabled("%d override(s) not on this build / not loaded yet", unresolved) end
end

local function header()
	local pending = pending_count()
	if g.status ~= "" then
		colored(g.status_bad and RED or GREEN, "%s", g.status)
	else
		colored(GREY, "%d settings found. Hover a name for what it does.", #backend.items() + TEXN * 4)
	end
	g.live_apply = ui.checkbox("Apply live", g.live_apply)
	help("On: a change applies when you release the control. Off: collect changes, then Apply.")
	ui.same_line()
	if pending == 0 then ui.begin_disabled() end
	if ui.button(string.format("Apply (%d)###apply", pending)) then request_apply() end
	ui.same_line()
	if ui.button("Revert") then
		clear_dirty()
		set_status("pending changes dropped", false)
	end
	if pending == 0 then ui.end_disabled() end
	ui.same_line()
	if ui.button("Reset all to launch") then
		reset_all_launch()
		request_apply()
	end
	ui.same_line()
	local now = util.now()
	local armed = now - g.confirm_save < 3000
	if ui.button(armed and "Click again to save###save" or "Save to game ini###save") then
		if armed then
			g.confirm_save = -1e9
			tempest.queue(save_job)
		else
			g.confirm_save = now
		end
	end
	help("Writes the live values where the game reads them at startup: SystemSettings + texture groups " ..
		"(ChaosSystemSettings.ini), every config class (SaveConfig) and the ChaosEngine.ini keys.")

	ui.set_next_item_width(220)
	g.preset = ui.combo("##preset", g.preset, PRESETS)
	ui.same_line()
	if ui.button("Apply preset") then apply_preset(g.preset) end

	-- profiles
	if now - g.profiles_at > 2000 then
		g.profiles = list_profiles()
		g.profiles_at = now
		if g.profile_sel > #g.profiles then g.profile_sel = 0 end
	end
	local autoload = M.get_autoload()
	local labels = { "(profile)" }
	for _, n in ipairs(g.profiles) do labels[#labels + 1] = n .. (n == autoload and "  [autoload]" or "") end
	ui.set_next_item_width(160)
	local sel, ch = ui.combo("##prof", g.profile_sel + 1, labels)
	if ch then
		g.profile_sel = sel - 1
		if g.profile_sel > 0 then g.profile_name = g.profiles[g.profile_sel] end
	end
	ui.same_line()
	local have_sel = g.profile_sel > 0 and g.profile_sel <= #g.profiles
	local sel_name = have_sel and g.profiles[g.profile_sel] or nil
	if not have_sel then ui.begin_disabled() end
	if ui.button("Load") and sel_name then M.load_profile(sel_name) end
	ui.same_line()
	local del_armed = now - g.confirm_delete < 3000
	if ui.button(del_armed and "Confirm delete###del" or "Delete###del") and sel_name then
		if del_armed then
			if M.get_autoload() == sel_name then M.set_autoload("") end
			util.delete(M.profile_dir() .. "\\" .. sel_name .. ".ini")
			g.profile_sel = 0
			g.profiles_at = -1e9
			g.confirm_delete = -1e9
		else
			g.confirm_delete = now
		end
	end
	ui.same_line()
	local auto_on, ach = ui.checkbox("Autoload", have_sel and autoload == sel_name)
	if ach and sel_name then M.set_autoload(auto_on and sel_name or "") end
	help("Applied when the mod loads (game start, mod reload).")
	if not have_sel then ui.end_disabled() end
	ui.set_next_item_width(160)
	g.profile_name = ui.input_text_with_hint("##pname", "profile name", g.profile_name, 63)
	ui.same_line()
	if ui.button("Save profile") then M.save_profile(util.trim(g.profile_name)) end
	ui.same_line()
	ui.set_next_item_width(220)
	g.import_path = ui.input_text_with_hint("##import", "import any .ini (full path)", g.import_path, 259)
	ui.same_line()
	if ui.button("Import") then M.load_profile(util.trim(g.import_path)) end
	help("Reads a profile or a UE3 ini: [SystemSettings] (TEXTUREGROUP_* too), [TextureStreaming], " ..
		"[Engine.Engine] and every other section a setting here is saved under.")

	ui.set_next_item_width(FILL)
	g.search = ui.input_text_with_hint("##search", "search every setting (name, section, description)", g.search, 63)
end

-- The window body (main.lua owns the window).
function M.content()
	local ok, why = backend.init() -- picks up the config classes once the engine is there
	if not g.ready then
		g.ready, g.why = ok, why or ""
		if not ok then
			colored(RED, "Performance panel unavailable:\n%s", g.why)
			return
		end
	end
	sync_from_game()
	header()
	if g.why ~= "" then colored(RED, "%s", g.why) end
	ui.separator()

	if g.search ~= "" then
		ui.child("##results", 0, 0, function()
			item_groups(nil, g.search)
			content_overrides()
		end)
	else
		ui.tab_bar("##perftabs", function()
			for _, tab in ipairs(backend.TABS) do
				ui.tab_item(tab, function()
					ui.child("##tab", 0, 0, function()
						if tab == "Textures" then texture_groups() end
						if tab == "Frame & Display" then frame_extras() end
						if tab == "Engine" then engine_extras() end
						item_groups(tab, "")
					end)
				end)
			end
			ui.tab_item("Content overrides", function()
				ui.child("##tab", 0, 0, content_overrides)
			end)
		end, ui.TabBarFlags.FittingPolicyScroll)
	end

	if g.apply_requested and not g.job_queued then
		g.apply_requested = false
		g.job_queued = true
		tempest.queue(apply_job)
	end
end

-- Autoload: apply a profile once the engine and the local player are there.
function M.autoload(name)
	local ok = backend.init()
	if not ok then return false end
	sync_from_game()
	overrides.init()
	if not M.load_profile(name) then return true end
	g.apply_requested = false
	apply_job()
	tempest.log("[perftweaks] perf: autoload " .. name .. ": " .. g.status)
	return true
end

return M
