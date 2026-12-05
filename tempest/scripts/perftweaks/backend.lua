-- The performance catalog: every knob found in Paladins.exe (build 0x679BFE80), by source.
--
-- sys     the 131 FSystemSettings fields (scale.lua: the game's own settings table,
--         applied through ApplyNewSettings) - rendering, shadows, LOD, frame pacing.
-- global  engine globals the shipping build still toggles through hidden exec commands
--         or reads per frame: GUseFullyMultithreadedCulling (THREADEDCULLING), sprite
--         particle rendering (TOGGLESPRITEPARTICLES), GUseGradientAdjust, DestColorFix,
--         the velocity mask thresholds (SETVELOCITYMASKTHRESHOLD), GNearClippingPlane,
--         ForceSeparateTranslucencyInForeground and the static [TextureStreaming] globals.
-- stream  FStreamingManagerTexture members loaded from [TextureStreaming]: GStreamingManager
--         (0x39A2558) is the collection (LoadMapTimeLimit +0x28, managers TArray +0x10);
--         the texture manager is the entry whose vtable is 0x25F8290. Offsets from its
--         constructor (0x4B9310).
-- prop    every config UProperty (CPF_Config / CPF_GlobalConfig) of the engine classes
--         that hold performance settings, walked live from the class (UStruct::Children,
--         UField::Next) so nothing is missed.
-- ini     ChaosEngine.ini keys the C++ only reads at startup (GConfig 0x3855048,
--         GetBool/Int/Float 0x1298E0/0x12A710/0x12A350, SetBool/Int/Float
--         0x13AF70/0x13B120/0x13B1D0, Flush 0x128BB0, GEngineIni 0x385D970).
-- Hardcoded RVAs are used only when the image's PE timestamp and size match the build
-- they were taken from; otherwise only the reflection-based sources stay on.
local bit = require("bit")
local util = require("perftweaks.util")
local scale = require("perftweaks.scale")
local gobjects = require("perftweaks.gobjects")

local M = {}

local BUILD_STAMP = 0x679BFE80
local BUILD_IMAGE_SIZE = 0x4C0F000

local G_CONFIG = 0x3855048
local G_ENGINE_INI = 0x385D970
local GET = { bool = 0x1298E0, int = 0x12A710, float = 0x12A350 }
local SET = { bool = 0x13AF70, int = 0x13B120, float = 0x13B1D0 }
local FLUSH = 0x128BB0
local APP_FREE = 0x154640
local G_STREAMING_MANAGER = 0x39A2558
local TEX_STREAMER_VTBL = 0x25F8290

local GET_BOOL_PRO = { 0x4c, 0x8b, 0xdc, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x50 }
local GET_INT_PRO = { 0x40, 0x56, 0x48, 0x83, 0xec, 0x50, 0x48, 0xc7, 0x44, 0x24, 0x30, 0xfe }
local SET_BOOL_PRO = { 0x41, 0x8b, 0xc1, 0x4c, 0x8d, 0x15 }
local SET_INT_PRO = { 0x40, 0x53, 0x55, 0x56, 0x57, 0x48, 0x81, 0xec, 0x58, 0x08, 0x00, 0x00 }
local SET_FLOAT_PRO = { 0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x56, 0x48, 0x81, 0xec, 0x40, 0x08 }
local FLUSH_PRO = { 0x48, 0x8b, 0xc4, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xec, 0x80 }
local FREE_PRO = { 0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9 }

-- UObject layout (x64).
local OBJ_CLASS = 0x50
local FIELD_NEXT = 0x60
local STRUCT_SUPER = 0x78
local STRUCT_CHILDREN = 0x80
local PROP_FLAGS = 0x70
local PROP_OFFSET = 0x7C
local PROP_EXT = 0x98
local CPF_CONFIG = 0x4000
local CPF_GLOBAL_CONFIG = 0x40000

M.TABS = { "Rendering", "Shadows", "Detail & LOD", "Textures", "Frame & Display", "Engine", "Effects & Audio",
	"Startup (ini)", "Other" }
local REN, SHA, DET, TEX, FRM, ENG, EFF, STA, OTH = unpack(M.TABS)

-- ------------------------------------------------------------------ state

local CLASSES = {
	{ path = "Engine.GameEngine", loc = "engine", tab = ENG },
	{ path = "WinDrv.WindowsClient", loc = "client", tab = ENG },
	{ path = "PlatformCommon.PComGameViewportClient", loc = "viewport", tab = FRM },
	{ path = "Engine.WorldInfo", loc = "world", tab = ENG },
	{ path = "Engine.LocalPlayer", loc = "localplayer", tab = ENG },
	{ path = "Core.System", loc = "scan", tab = ENG },
	{ path = "Engine.AudioDevice", loc = "scan", tab = EFF },
	{ path = "AkAudio.AkAudioDevice", loc = "scan", tab = EFF },
	{ path = "TgGame.TgSpecialFxLightManager", loc = "scan", tab = EFF },
	{ path = "TgGame.TgChampionTickManager", loc = "scan", tab = EFF },
	{ path = "Engine.DecalManager", loc = "scan", tab = EFF },
	{ path = "TgGame.TgPlayerController", loc = "pc", tab = EFF,
		allow = { c_bAllowSpecialMaterialEffects = true, MaxConcurrentHearSounds = true,
			m_bEnableUltimateAkEventUnocclusion = true } },
}

local b = { sys = false, build_ok = false, ini_ok = false, props = false, static_done = false,
	why = "", items = {}, by_key = {}, scanned_at = 0 }
local base = memory.base()

local function add_item(it)
	b.items[#b.items + 1] = it
	b.by_key[it.key:lower()] = #b.items
end

-- ------------------------------------------------------------------ catalog: sys

local SYS_TABS = {}
for _, n in ipairs({ "DynamicLights", "CompositeDynamicLights", "SHSecondaryLighting", "DirectionalLightmaps",
	"MotionBlur", "MotionBlurPause", "MotionBlurSkinning", "DepthOfField", "AmbientOcclusion", "Bloom",
	"bAllowLightShafts", "Distortion", "FilteredDistortion", "DropParticleDistortion", "bAllowDownsampledTranslucency",
	"LensFlares", "FogVolumes", "bAllowFog", "FloatingPointRenderTargets", "AllowRadialBlur",
	"AllowSubsurfaceScattering", "AllowImageReflections", "AllowImageReflectionShadowing",
	"bAllowSeparateTranslucency", "bAllowPostprocessMLAA", "FXAAQuality", "bAllowTemporalAA", "TemporalAA_MinDepth",
	"TemporalAA_StartDepthVelocityScale", "MaxFilterBlurSampleCount", "HighPrecisionGBuffers",
	"bAllowHighQualityMaterials", "bUseLowQualMaterials", "MaterialQualityLevel", "MaxMultiSamples",
	"bAllowD3D9MSAA" }) do SYS_TABS[n:lower()] = REN end
for _, n in ipairs({ "DetailMode", "SkeletalMeshLODBias", "ParticleLODBias", "StaticMeshLODBias", "SpeedTreeLODBias",
	"MaxDrawDistanceScale", "MeshScreenPixelAreaThreshold", "OctreeScreenPixelAreaThreshold", "StaticDecals",
	"DynamicDecals", "UnbatchedDecals", "DecalCullDistanceScale", "MaxActiveDecals", "SpeedTreeLeaves",
	"SpeedTreeFronds", "SpeedTreeWind", "bAllowFracturedDamage", "NumFracturedPartsScale",
	"FractureDirectSpawnChanceScale", "FractureRadialSpawnChanceScale", "FractureCullDistanceScale",
	"bAllowRagdolling", "TessellationAdaptivePixelsPerTriangle", "AllowScreenDoorFade", "AllowScreenDoorLODFading",
	"bAllowParticleSystemPerfBias", "bForceCPUAccessToGPUSkinVerts", "bDisableSkeletalInstanceWeights" }) do
	SYS_TABS[n:lower()] = DET
end
for _, n in ipairs({ "MaxAnisotropy", "TexturePoolSize", "OnlyStreamInTextures", "bAllowTexturePack",
	"UseCinematicMipCalculations", "bUseSpectatorTextureSettings", "SceneCaptureStreamingMultiplier" }) do
	SYS_TABS[n:lower()] = TEX
end
for _, n in ipairs({ "UseVsync", "VsyncPresentInterval", "bUseTripleBuffering", "OneFrameThreadLag",
	"AllowDoubleRenderFrames", "AllowPerFrameSleep", "AllowPerFrameYield", "ScreenPercentage",
	"UpscaleScreenPercentage", "bAllowPerfThrottling", "PerfScalingFramerateStart", "PerfScalingFramerateRange",
	"PerfScalingMaxReduction", "PerfScalingBias", "ResX", "ResY", "Fullscreen", "FullscreenWindowed", "Borderless",
	"UseDX11", "AllowOpenGL" }) do SYS_TABS[n:lower()] = FRM end

local RANGES = {
	DetailMode = { 0, 2 }, MaxAnisotropy = { 0, 16 }, MaxMultiSamples = { 1, 8 }, SkeletalMeshLODBias = { -1, 10 },
	StaticMeshLODBias = { -1, 10 }, ParticleLODBias = { -1, 10 }, SpeedTreeLODBias = { -1, 10 },
	ShadowFilterQualityBias = { -1, 2 }, MaterialQualityLevel = { 0, 2 }, FXAAQuality = { 0, 5 },
	MaxShadowResolution = { 32, 4096 }, MinShadowResolution = { 8, 512 }, MinPreShadowResolution = { 4, 512 },
	MaxWholeSceneDominantShadowResolution = { 32, 4096 }, ShadowFadeResolution = { 8, 512 },
	PreShadowFadeResolution = { 4, 256 }, ScreenPercentage = { 25, 200 }, MaxDrawDistanceScale = { 0.1, 3 },
	DecalCullDistanceScale = { 0, 3 }, MaxActiveDecals = { 0, 200 }, VsyncPresentInterval = { 0, 4 },
	MotionBlurSkinning = { 0, 2 }, MaxFilterBlurSampleCount = { 2, 32 }, TexturePoolSize = { 64, 4096 },
	ShadowTexelsPerPixel = { 0.25, 8 }, PreShadowResolutionFactor = { 0.1, 2 },
	MeshScreenPixelAreaThreshold = { 0, 1024 }, OctreeScreenPixelAreaThreshold = { 0, 2048 },
	FractureCullDistanceScale = { 0, 4 }, NumFracturedPartsScale = { 0, 2 }, ShadowFadeExponent = { 0, 2 },
	PerfScalingMaxReduction = { 0, 1 }, PerfScalingBias = { 0, 1 }, MaxSmoothedFrameRate = { 20, 1000 },
	MinSmoothedFrameRate = { 0, 240 }, MinDesiredFrameRate = { 0, 240 }, c_FxLightsMaxActive = { 0, 64 },
	c_FxLightsMaxDying = { 0, 64 }, MaxChannels = { 4, 128 }, NearClipPlane = { 1, 50 },
	OverallTextureStreamingBias = { -4, 8 }, MaxPhysicsSubsteps = { 1, 10 }, DisplayGamma = { 1, 3 },
	m_nTickGroupCount = { 1, 16 },
}
local RANGES_LC = {}
for k, v in pairs(RANGES) do RANGES_LC[k:lower()] = v end

local function apply_range(it, name)
	local r = RANGES_LC[name:lower()]
	if r then it.lo, it.hi = r[1], r[2] end
end

local function build_sys()
	local ok, why = scale.ready()
	if not ok then
		b.why = b.why .. "system settings: " .. why .. "\n"
		return
	end
	for _, s in ipairs(scale.settings()) do
		local tab = SYS_TABS[s.name:lower()] or OTH
		if tab == OTH and (s.name:find("Shadow") or s.name:sub(1, 3) == "CSM") then tab = SHA end
		local it = { src = "sys", tab = tab, key = "sys:" .. s.name, label = s.name, group = "SystemSettings",
			desc = s.desc, type = s.type, off = s.off, blocked = s.blocked, ini_section = "SystemSettings",
			ini_key = s.name }
		apply_range(it, s.name)
		add_item(it)
	end
	b.sys = true
end

-- ------------------------------------------------------------------ catalog: global / stream / ini

local GLOBALS = {
	{ "g:ThreadedCulling", "GUseFullyMultithreadedCulling", FRM, "bool", 0x3742F78, nil,
		"Fully multithreaded scene culling (the hidden THREADEDCULLING command)." },
	{ "g:SpriteParticles", "SpriteParticleRendering", EFF, "bool", 0x3746358, nil,
		"Sprite particle rendering (TOGGLESPRITEPARTICLES). Off hides sprite particles - including ability effects." },
	{ "g:GradientAdjust", "GUseGradientAdjust", REN, "bool", 0x39A9EC4, nil, "Gradient adjust pass (TOGGLEGRADIENTADJUST)." },
	{ "g:DestColorFix", "bUseDestColorFix", REN, "bool", 0x3743A20, "Engine.Engine", "Destination color fix (TOGGLEDESTCOLORFIX)." },
	{ "g:TranslucentVelMask", "GTranslucentVelocityMaskThreshold", REN, "float", 0x372FA70, nil,
		"Opacity above which translucency writes velocity for motion blur (SETVELOCITYMASKTHRESHOLD)." },
	{ "g:AdditiveVelMask", "GAdditiveVelocityMaskThreshold", REN, "float", 0x372FA74, nil,
		"Additive brightness above which velocity is written (SETVELOCITYMASKTHRESHOLD)." },
	{ "g:NearClip", "NearClipPlane", OTH, "float", 0x370C3BC, "Engine.Engine", "Camera near clipping plane distance (GNearClippingPlane)." },
	{ "g:SepTransFg", "ForceSeparateTranslucencyInForeground", REN, "bool", 0x39A2854, "Engine.Engine",
		"Render foreground translucency in the separate translucency pass." },
	{ "g:LightmapStreamingFactor", "LightmapStreamingFactor", TEX, "float", 0x3720B4C, "TextureStreaming",
		"Texel density factor for lightmap streaming." },
	{ "g:ShadowmapStreamingFactor", "ShadowmapStreamingFactor", TEX, "float", 0x3720B50, "TextureStreaming",
		"Texel density factor for shadowmap streaming." },
	{ "g:OverallTextureStreamingBias", "OverallTextureStreamingBias", TEX, "float", 0x3720B54, "TextureStreaming",
		"Global mip bias for streamed textures (higher = lower resolution)." },
	{ "g:NeverStreamOutTextures", "NeverStreamOutTextures", TEX, "bool", 0x39A257C, "TextureStreaming",
		"Never evict streamed mips (uses more VRAM, avoids re-streaming hitches)." },
	{ "g:MinStreamDist", "MinimumStreamingCameraToMeshDistance", TEX, "float", 0x39A2580, "TextureStreaming",
		"Distance below which meshes are treated as touching the camera for streaming." },
	{ "g:MinResidentMips", "MinTextureResidentMipCount", TEX, "int", 0x37191E4, "TextureStreaming",
		"Mips always kept resident per texture." },
	{ "g:MenuLevelPoolBoost", "MenuLevelPoolBoost", TEX, "int", 0x3D58540, "TextureStreaming", "Extra streaming pool on menu levels." },
	{ "g:GfxNoInvisibleAdvance", "NoInvisibleAdvance", EFF, "bool", 0x3D56838, "Engine.Scaleform",
		"Scaleform: do not advance (run ActionScript / timelines of) UI movies that are not visible." },
}

local STREAM = {
	{ "MemoryMargin", "int", 0x1F8, 0, "MB the streamer keeps free in the pool." },
	{ "HysteresisLimit", "int", 0x1FC, 0, "MB of headroom before streaming more in again." },
	{ "DropMipLevelsLimit", "int", 0x200, 0, "MB free below which mips start dropping." },
	{ "StopIncreasingLimit", "int", 0x204, 0, "MB free below which no more mips stream in." },
	{ "StopStreamingLimit", "int", 0x208, 0, "MB free below which streaming stops." },
	{ "MinFudgeFactor", "float", 0x20C, 0, "Lowest fudge factor (scales wanted mips down under pressure)." },
	{ "FudgeFactorIncreaseRateOfChange", "float", 0x210, 0, "How fast the fudge factor rises." },
	{ "FudgeFactorDecreaseRateOfChange", "float", 0x214, 0, "How fast the fudge factor falls." },
	{ "MinRequestedMipsToConsider", "int", 0x218, 0, "Requests below this many mips are ignored." },
	{ "MinTimeToGuaranteeMinMipCount", "float", 0x21C, 0, "Seconds before min mips are guaranteed." },
	{ "MaxTimeToGuaranteeMinMipCount", "float", 0x220, 0, "Seconds after which min mips are forced." },
	{ "MinEvictSize", "int", 0x224, 0, "Smallest eviction in KB." },
	{ "UsePriorityStreaming", "bool", 0x1B8, 0, "Prioritised streaming requests." },
	{ "bAllowSwitchingStreamingSystem", "bool", 0x1BC, 0, "Allow switching between streaming systems." },
	{ "UseDynamicStreaming", "bool", 0x1C0, 0, "Stream textures of dynamic (moving) primitives." },
	{ "BoostPlayerTextures", "float", 0x1C4, 0, "Wanted-mip boost for the player's own textures." },
	{ "LoadMapTimeLimit", "float", 0x28, 1, "Seconds spent finishing streaming during map load." },
}

local INI = {
	{ "TextureStreaming", "PoolSize", "int", "Texture streaming pool in MB." },
	{ "TextureStreaming", "MinimumPoolSize", "int", "Smallest pool the auto size may pick." },
	{ "TextureStreaming", "MaximumPoolSize", "int", "Largest pool the auto size may pick." },
	{ "TextureStreaming", "TemporalAAMemoryReserve", "float", "MB reserved for temporal AA." },
	{ "Engine.Engine", "bUseTextureStreaming", "bool", "Texture streaming at all." },
	{ "Engine.Engine", "bKeepAllMaterialQualityLevelsLoaded", "bool",
		"Keep shaders of every material quality loaded (more memory, instant quality switches)." },
	{ "Engine.Engine", "bDisablePhysXHardwareSupport", "bool", "Never use GPU PhysX." },
	{ "Engine.Engine", "PhysXGpuHeapSize", "int", "GPU PhysX heap in MB." },
	{ "Engine.Engine", "PhysXMeshCacheSize", "int", "GPU PhysX mesh cache in MB." },
	{ "Engine.ISVHacks", "bInitializeShadersOnDemand", "bool",
		"Compile/initialise shaders when first used instead of at load (faster load, first-use hitches)." },
	{ "Engine.ISVHacks", "DisableATITextureFilterOptimizationChecks", "bool", "AMD texture filter optimisation checks." },
	{ "Engine.ISVHacks", "UseMinimalNVIDIADriverShaderOptimization", "bool",
		"Ask the NVIDIA driver for minimal shader optimisation (faster compiles, slower shaders)." },
	{ "Rendering.General", "ScratchVertexBufferMb", "float", "Dynamic vertex scratch buffer MB." },
	{ "Rendering.General", "ScratchIndexBufferMb", "float", "Dynamic index scratch buffer MB." },
	{ "MemoryPools", "FLightPrimitiveInteractionInitialBlockSize", "int", "Initial light/primitive interaction pool block." },
	{ "Core.System", "MaxObjectsNotConsideredByGC", "int", "Objects at the start of GObjects the garbage collector skips." },
	{ "PComDynamicResolutionScaler", "bRequireCameraMotion", "bool", "Dynamic resolution only scales while the camera moves." },
}

local function build_matches()
	local lfanew = memory.read_u32(base + 0x3C)
	if not lfanew then return false end
	local nt = base + lfanew
	return memory.read_u32(nt + 8) == BUILD_STAMP and memory.read_u32(nt + 0x18 + 0x38) == BUILD_IMAGE_SIZE
end

local function build_static()
	b.static_done = true
	b.build_ok = build_matches()
	if not b.build_ok then
		b.why = b.why .. "engine globals / streaming / startup ini: Paladins.exe is not build 0x679BFE80 (patched?)\n"
		return
	end
	for _, d in ipairs(GLOBALS) do
		local key, label, tab, type, rva, section, desc = unpack(d, 1, 7)
		local group = (section == "TextureStreaming" and "TextureStreaming (live)")
			or (section == "Engine.Scaleform" and "Scaleform UI") or "Engine globals"
		local it = { src = "global", tab = tab, key = key, label = label, group = group, desc = desc, type = type,
			rva = rva, ini_section = section, ini_key = section and label or nil }
		apply_range(it, label)
		add_item(it)
	end
	for _, d in ipairs(STREAM) do
		add_item({ src = "stream", tab = TEX, key = "stream:" .. d[1], label = d[1], group = "TextureStreaming (live)",
			desc = d[5], type = d[2], off = d[3], stream_obj = d[4], ini_section = "TextureStreaming", ini_key = d[1] })
	end
	b.ini_ok = util.code_is(base + GET.bool, GET_BOOL_PRO) and util.code_is(base + GET.int, GET_INT_PRO)
		and util.code_is(base + GET.float, GET_INT_PRO) and util.code_is(base + SET.bool, SET_BOOL_PRO)
		and util.code_is(base + SET.int, SET_INT_PRO) and util.code_is(base + SET.float, SET_FLOAT_PRO)
		and util.code_is(base + FLUSH, FLUSH_PRO) and util.code_is(base + APP_FREE, FREE_PRO)
	if not b.ini_ok then
		b.why = b.why .. "startup ini: config functions do not match\n"
		return
	end
	for _, d in ipairs(INI) do
		add_item({ src = "ini", tab = STA, key = "ini:" .. d[1] .. "." .. d[2], label = d[2],
			group = "ChaosEngine.ini [" .. d[1] .. "]", desc = d[4], type = d[3], ini_section = d[1], ini_key = d[2],
			startup = true })
	end
end

-- ------------------------------------------------------------------ GConfig

local out_buf
local function gconfig()
	local gc = memory.read_ptr(base + G_CONFIG)
	return gc ~= 0 and gc or nil
end

local function ini_get(type, section, key)
	local gc = gconfig()
	if not gc then return nil end
	out_buf = out_buf or memory.alloc(16)
	memory.write_u64(out_buf, 0)
	local ok, r = pcall(memory.call, base + GET[type], gc, util.wstr(section), util.wstr(key), out_buf, base + G_ENGINE_INI)
	-- UBOOL in eax: only the low 32 bits are the result
	if not ok or type(r) ~= "number" or r % 4294967296 == 0 then return nil end
	return util.read(out_buf, type)
end

local function ini_set(type, section, key, value)
	local gc = gconfig()
	if not gc then return false end
	local v
	if type == "bool" then v = value and 1 or 0
	elseif type == "int" then v = util.i32(value)
	else v = memory.f32(value) end
	return (pcall(memory.call, base + SET[type], gc, util.wstr(section), util.wstr(key), v, base + G_ENGINE_INI))
end

local function ini_flush()
	local gc = gconfig()
	if not gc then return false end
	return (pcall(memory.call, base + FLUSH, gc, 0, base + G_ENGINE_INI))
end

-- ------------------------------------------------------------------ catalog: prop

local function leaf(p)
	if not p or p == 0 then return "" end
	local o = tempest.object(p)
	return o and o:name() or ""
end

local FRAME_PROPS = { bsmoothframerate = true, maxsmoothedframerate = true, minsmoothedframerate = true,
	mindesiredframerate = true, maxdeltatime = true, busedynamicresolutionscaler = true, bpauseonlossoffocus = true }

local PROP_TYPES = { BoolProperty = "bool", IntProperty = "int", ByteProperty = "int", FloatProperty = "float" }

local function build_props()
	if not tempest.engine() then return end -- asked again later
	local added = 0
	for ci, c in ipairs(CLASSES) do
		local cls = tempest.find_class(c.path)
		c.cls = cls and cls:ptr() or nil
		if c.cls then
			local seen = {}
			local cls_name = leaf(c.cls)
			local s = c.cls
			for _ = 1, 64 do
				if not s or s == 0 then break end
				local sname = leaf(s)
				if sname == "Object" then break end
				local p = memory.read_ptr(s + STRUCT_CHILDREN)
				for _ = 1, 4096 do
					if not p or p == 0 then break end
					local kind = leaf(memory.read_ptr(p + OBJ_CLASS))
					local type = PROP_TYPES[kind]
					local flags = type and memory.read_u32(p + PROP_FLAGS)
					if flags and bit.band(flags, CPF_CONFIG + CPF_GLOBAL_CONFIG) ~= 0 then
						local name = leaf(p)
						if name ~= "" and not seen[name] and (not c.allow or c.allow[name]) then
							local mask = type == "bool" and memory.read_u32(p + PROP_EXT) or 0
							local off = memory.read_u32(p + PROP_OFFSET)
							if off and not (type == "bool" and (not mask or mask == 0)) then
								seen[name] = true
								local it = { src = "prop", tab = FRAME_PROPS[name:lower()] and FRM or c.tab,
									key = "prop:" .. c.path .. "." .. name, label = name,
									group = c.path .. (sname ~= cls_name and ("  (" .. sname .. ")") or ""),
									desc = c.path .. " config property (" .. sname .. "), applied to every live instance and the class defaults.",
									type = type, off = off, mask = mask, width = kind == "ByteProperty" and 1 or 4,
									prop_class = ci, ini_section = sname, ini_key = name }
								apply_range(it, name)
								add_item(it)
								added = added + 1
							end
						end
					end
					p = memory.read_ptr(p + FIELD_NEXT)
				end
				s = memory.read_ptr(s + STRUCT_SUPER)
			end
		end
	end
	b.props = true
	tempest.log(string.format("[perftweaks] perf: %d config properties from %d classes", added, #CLASSES))
end

-- ------------------------------------------------------------------ objects

local function obj_field(obj, name)
	if not obj then return nil end
	local ok, v = pcall(function() return obj[name] end)
	if ok and type(v) == "userdata" then return v end
	return nil
end

local function ptr_of(o)
	return o and o:ptr() or nil
end

local function locate(loc)
	local engine = tempest.engine()
	if loc == "engine" then return ptr_of(engine) end
	if loc == "client" then return ptr_of(obj_field(engine, "Client")) end
	if loc == "viewport" then return ptr_of(obj_field(engine, "GameViewport")) end
	local pc = tempest.local_player()
	if loc == "pc" then return ptr_of(pc) end
	if loc == "world" then return ptr_of(obj_field(pc, "WorldInfo")) end
	if loc == "localplayer" then return ptr_of(obj_field(pc, "Player")) end
	return nil
end

local function located(c)
	local o = locate(c.loc)
	if o and c.cls and gobjects.inherits(o, c.cls) then return o end
	return nil
end

-- class pointer -> list of CLASSES indices it is (or derives from)
local class_hits = {}
local function hits_of(cls)
	local h = class_hits[cls]
	if h then return h end
	h = {}
	for ci, c in ipairs(CLASSES) do
		if c.cls then
			local s = cls
			for _ = 1, 64 do
				if not s or s == 0 then break end
				if s == c.cls then
					h[#h + 1] = ci
					break
				end
				s = memory.read_ptr(s + STRUCT_SUPER)
			end
		end
	end
	class_hits[cls] = h
	return h
end

local function scan_objects()
	for _, c in ipairs(CLASSES) do
		c.objs, c.live = {}, 0
	end
	local defaults = {}
	if gobjects.init() then
		gobjects.each(0, gobjects.count(), function(p)
			local cls = memory.read_ptr(p + OBJ_CLASS)
			if not cls or cls == 0 then return end
			local h = hits_of(cls)
			if #h == 0 then return end
			local is_default = leaf(p):sub(1, 9) == "Default__"
			for _, ci in ipairs(h) do
				if is_default then
					defaults[ci] = defaults[ci] or {}
					table.insert(defaults[ci], p)
				elseif CLASSES[ci].loc == "scan" then
					table.insert(CLASSES[ci].objs, p)
				end
			end
		end)
	else
		-- no raw enumeration: only the located instances and the class defaults
		for ci, c in ipairs(CLASSES) do
			local cdo = c.cls and tempest.default_object(tempest.object(c.cls))
			if cdo then defaults[ci] = { cdo:ptr() } end
		end
	end
	-- classes come and go with maps; the cache is cheap to rebuild
	local n = 0
	for _ in pairs(class_hits) do n = n + 1 end
	if n > 20000 then class_hits = {} end
	for ci, c in ipairs(CLASSES) do
		if c.loc ~= "scan" then
			local o = located(c)
			if o then c.objs[#c.objs + 1] = o end
		end
		c.live = #c.objs
		for _, p in ipairs(defaults[ci] or {}) do c.objs[#c.objs + 1] = p end
	end
	b.scanned_at = util.now()
end

local world = false

-- A new map means new WorldInfo / managers / audio objects: scan once per world.
local function rescan_on_map_change()
	local w = locate("world")
	if w ~= world then
		world = w
		scan_objects()
	end
end

local function still_valid(p, c)
	if gobjects.ready() then return gobjects.is_a(p, c.cls) end
	return gobjects.inherits(p, c.cls)
end

-- First live instance, else a class default. A full scan only when asked to
-- (writes), never from the per-frame reads.
local function first_obj(c, allow_scan)
	rescan_on_map_change()
	for pass = 1, 2 do
		if c.loc ~= "scan" then
			local o = located(c)
			if o then return o end
		end
		for _, o in ipairs(c.objs or {}) do
			if still_valid(o, c) then return o end
		end
		if pass == 1 and allow_scan and util.now() - b.scanned_at > 3000 then
			scan_objects()
		else
			break
		end
	end
	return nil
end

local function stream_obj(which)
	local coll = memory.read_ptr(base + G_STREAMING_MANAGER)
	if not coll or coll == 0 then return nil end
	if which == 1 then return coll end
	local data = memory.read_ptr(coll + 0x10)
	local count = memory.read_i32(coll + 0x18)
	if not data or data == 0 or not count or count < 0 or count > 16 then return nil end
	for i = 0, count - 1 do
		local m = memory.read_ptr(data + 8 * i)
		if m and m ~= 0 and memory.read_ptr(m) == base + TEX_STREAMER_VTBL then return m end
	end
	return nil
end

-- ================================================================== public

function M.init()
	if not b.static_done then
		build_sys()
		build_static()
	end
	if not b.props and tempest.engine() then
		build_props()
		scan_objects()
	end
	return #b.items > 0, b.why
end

function M.items()
	return b.items
end

function M.find(key)
	return b.by_key[tostring(key):lower()]
end

function M.read(it)
	local src = it.src
	if src == "sys" then
		local s = scale.find(it.label)
		return s and scale.read(s)
	elseif src == "global" then
		return util.read(base + it.rva, it.type)
	elseif src == "stream" then
		local o = stream_obj(it.stream_obj)
		return o and util.read(o + it.off, it.type)
	elseif src == "prop" then
		local o = first_obj(CLASSES[it.prop_class])
		return o and util.read(o + it.off, it.type, it.width, it.mask)
	elseif src == "ini" then
		return ini_get(it.type, it.ini_section, it.ini_key)
	end
end

-- edits = { {item = index, value = v}, ... }; tex = { {off, value}, ... } (int words).
-- sys words go in one ApplyNewSettings, the rest written directly. "" or what failed.
function M.write(edits, tex)
	local err = {}
	local sys = {}
	for _, t in ipairs(tex or {}) do sys[#sys + 1] = { off = t.off, type = "int", value = t.value } end
	local ini_dirty = false
	for _, e in ipairs(edits) do
		local it = b.items[e.item]
		if it and not it.blocked then
			if it.src == "sys" then
				sys[#sys + 1] = { off = it.off, type = it.type, value = e.value }
			elseif it.src == "global" then
				if not util.write(base + it.rva, it.type, e.value) then err[#err + 1] = it.label .. " write failed" end
			elseif it.src == "stream" then
				local o = stream_obj(it.stream_obj)
				if not o or not util.write(o + it.off, it.type, e.value) then err[#err + 1] = it.label .. ": no texture streamer" end
			elseif it.src == "prop" then
				local c = CLASSES[it.prop_class]
				first_obj(c, true) -- re-scan if stale
				local n = 0
				for _, o in ipairs(c.objs or {}) do
					if still_valid(o, c) and util.write(o + it.off, it.type, e.value, it.width, it.mask) then n = n + 1 end
				end
				if n == 0 then err[#err + 1] = it.label .. ": no " .. c.path .. " object" end
			elseif it.src == "ini" then
				if not ini_set(it.type, it.ini_section, it.ini_key, e.value) then err[#err + 1] = it.label .. " ini write failed" end
				ini_dirty = true
			end
		end
	end
	if #sys > 0 then
		local e2 = scale.apply(sys, false)
		if e2 then err[#err + 1] = e2 end
	end
	if ini_dirty and not ini_flush() then err[#err + 1] = "ini flush failed" end
	return table.concat(err, "; ")
end

-- Everything persisted for the next launch: SystemSettings + texture groups
-- (SaveToIni), SaveConfig on every config class, ChaosEngine.ini keys + flush.
function M.save_all()
	local err = {}
	local e1 = scale.save()
	if e1 then err[#err + 1] = e1 end
	for _, c in ipairs(CLASSES) do
		if c.cls then
			local p = first_obj(c, true)
			local o = p and tempest.object(p)
			if o and not pcall(o.SaveConfig, o) then err[#err + 1] = c.path .. ".SaveConfig failed" end
		end
	end
	if b.ini_ok then
		for _, it in ipairs(b.items) do
			if (it.src == "global" or it.src == "stream") and it.ini_key then
				local v = M.read(it)
				if v ~= nil and not ini_set(it.type, it.ini_section, it.ini_key, v) then
					err[#err + 1] = it.label .. " ini write failed"
				end
			end
		end
		if not ini_flush() then err[#err + 1] = "ini flush failed" end
	end
	local s = table.concat(err, "; ")
	tempest.log("[perftweaks] perf: saved to the game's ini files" .. (s ~= "" and (": " .. s) or ""))
	return s
end

-- An exec command through the local PlayerController (ConsoleCommand). Its reply.
function M.exec(cmd)
	local pc = tempest.local_player()
	if not pc then return "no player controller" end
	local ok, reply = pcall(pc.ConsoleCommand, pc, cmd)
	if not ok then return "ConsoleCommand failed: " .. tostring(reply) end
	reply = type(reply) == "string" and reply or ""
	tempest.log("[perftweaks] perf: exec " .. cmd .. " -> " .. reply)
	return reply == "" and "ok" or reply
end

function M.refresh_objects()
	if b.props then scan_objects() end
end

function M.objects_summary()
	local out = {}
	for _, c in ipairs(CLASSES) do
		if c.cls then
			out[#out + 1] = string.format("%s: %d live, %d defaults", c.path, c.live or 0, #(c.objs or {}) - (c.live or 0))
		end
	end
	if not gobjects.ready() then out[#out + 1] = "(no raw object scan: " .. tostring(gobjects.why()) .. ")" end
	return table.concat(out, "\n")
end

return M
