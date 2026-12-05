-- Content overrides: values baked into the game's content (component, light, particle,
-- asset and movie properties) forced on every live object of a class, including ones
-- spawned later.
--
-- The sweep walks GObjects a slice at a time from tempest.queue (class -> override
-- list cached, so an object costs one class read and a table lookup), writes the
-- wanted value into every object of an enabled override's class (subclasses and class
-- defaults included, so later spawns start from it), remembers each object's own
-- value, and re-attaches components whose flag is only read when the render proxy is
-- built (ActorComponent.ForceUpdate). Disabling an override puts every remembered
-- value back. Objects that die are dropped at the end of each full pass.
local util = require("perftweaks.util")
local gobjects = require("perftweaks.gobjects")

local M = {}

local OBJ_CLASS = 0x50
local STRUCT_SUPER = 0x78
local SLICE = 3000 -- objects per step
local STEP_MS = 8 -- at most one step per this many ms (queued jobs run every event)
local REATTACH_PER_STEP = 24

local B, I, F = "bool", "int", "float"

local DEFS = {
	-- characters and skeletal meshes
	{ "Engine.SkeletalMeshComponent", "bUpdateSkelWhenNotRendered", "Skeletal meshes", B, false, 0, 0,
		"Update the skeleton of meshes that are not on screen. Off saves animation CPU." },
	{ "Engine.SkeletalMeshComponent", "bTickAnimNodesWhenNotRendered", "Skeletal meshes", B, false, 0, 0,
		"Tick animation trees of meshes that are not on screen." },
	{ "Engine.SkeletalMeshComponent", "bIgnoreControllersWhenNotRendered", "Skeletal meshes", B, false, 0, 0,
		"Skip skeletal controllers (IK, look-at) on meshes that are not on screen." },
	{ "Engine.SkeletalMeshComponent", "bSkipAllUpdateWhenPhysicsAsleep", "Skeletal meshes", B, false, 0, 0,
		"Skip every update of ragdolls whose physics sleeps." },
	{ "Engine.SkeletalMeshComponent", "bUseTickOptimization", "Skeletal meshes", B, false, 0, 0,
		"Engine tick optimisation for skeletal meshes." },
	{ "Engine.SkeletalMeshComponent", "ForcedLodModel", "Skeletal meshes", I, false, 0, 6,
		"Force a mesh LOD: 0 = automatic, N = LOD N-1 (higher = fewer polygons)." },
	{ "Engine.SkeletalMeshComponent", "MinLodModel", "Skeletal meshes", I, false, 0, 5,
		"Never use a LOD better than this (0 = full detail)." },
	{ "Engine.SkeletalMeshComponent", "AnimationLODFrameRate", "Skeletal meshes", I, false, 0, 60,
		"Animation update rate for distant meshes (AnimationLODDistanceFactor)." },
	{ "Engine.SkeletalMeshComponent", "AnimationLODDistanceFactor", "Skeletal meshes", F, false, 0, 1,
		"Screen-size factor below which animation updates at AnimationLODFrameRate." },
	{ "Engine.SkeletalMeshComponent", "bPerBoneMotionBlur", "Skeletal meshes", B, true, 0, 0,
		"Per-bone motion blur velocities (needs the previous frame's bones)." },
	{ "Engine.SkeletalMeshComponent", "bUpdateMorphWhenParentAnimComponentExists", "Skeletal meshes", B, false, 0, 0,
		"Update morph targets of attached meshes." },
	{ "Engine.SkeletalMeshComponent", "bEnableClothSimulation", "Skeletal meshes", B, false, 0, 0,
		"Cloth simulation (capes, banners)." },
	{ "Engine.SkeletalMeshComponent", "bAutoFreezeClothWhenNotRendered", "Skeletal meshes", B, false, 0, 0,
		"Freeze cloth while off screen." },
	{ "Engine.SkeletalMeshComponent", "bAutoFreezeApexClothingWhenNotRendered", "Skeletal meshes", B, false, 0, 0,
		"Freeze APEX clothing while off screen." },
	{ "TgGame.TgPawn", "c_bUpdateSkelMeshWhenNotRendered", "Skeletal meshes", B, false, 0, 0,
		"Paladins' own switch: update champion skeletons while off screen." },
	{ "TgGame.TgPawn", "c_bApplyDropShadow", "Skeletal meshes", B, false, 0, 0, "Champion drop shadow (blob under feet)." },
	{ "TgGame.TgPawn", "m_bApplyDistanceFade", "Skeletal meshes", B, false, 0, 0, "Distance fade of champions." },
	-- every primitive (meshes, particles, decals ...)
	{ "Engine.PrimitiveComponent", "bCastDynamicShadow", "All primitives", B, true, 0, 0,
		"Cast dynamic shadows. Off removes every dynamic shadow caster (characters included)." },
	{ "Engine.PrimitiveComponent", "CastShadow", "All primitives", B, true, 0, 0, "Cast any shadow." },
	{ "Engine.PrimitiveComponent", "bAcceptsDynamicLights", "All primitives", B, true, 0, 0,
		"Lit by dynamic lights (ability lights, muzzle flashes)." },
	{ "Engine.PrimitiveComponent", "bAllowAmbientOcclusion", "All primitives", B, true, 0, 0, "Receive ambient occlusion." },
	{ "Engine.PrimitiveComponent", "bAcceptsDynamicDecals", "All primitives", B, true, 0, 0,
		"Receive dynamic decals (impacts, scorch marks)." },
	{ "Engine.PrimitiveComponent", "bUseAsOccluder", "All primitives", B, true, 0, 0,
		"Used as an occluder in occlusion culling." },
	{ "Engine.PrimitiveComponent", "bAllowApproximateOcclusion", "All primitives", B, true, 0, 0,
		"Allow approximate (cheaper, one-frame-late) occlusion." },
	{ "Engine.PrimitiveComponent", "bUseOnePassLightingOnTranslucency", "All primitives", B, true, 0, 0,
		"Single-pass lighting for translucency." },
	{ "Engine.StaticMeshComponent", "ForcedLodModel", "Static meshes", I, true, 0, 6,
		"Force a static mesh LOD: 0 = automatic, N = LOD N-1." },
	-- particles
	{ "Engine.ParticleSystemComponent", "bSkipUpdateDynamicDataDuringTick", "Particles", B, false, 0, 0,
		"Do not send render data every tick." },
	{ "Engine.ParticleSystemComponent", "bSkipBoundsUpdate", "Particles", B, false, 0, 0, "Skip per-tick bounds updates." },
	{ "Engine.ParticleSystemComponent", "MaxTimeBeforeForceUpdateTransform", "Particles", F, false, 0, 5,
		"Seconds between forced transform updates." },
	{ "Engine.ParticleSystemComponent", "SecondsBeforeInactive", "Particles", F, false, 0, 10,
		"Seconds off screen before an emitter stops ticking (0 = never)." },
	{ "Engine.ParticleSystem", "SystemUpdateMode", "Particle assets", I, false, 0, 1,
		"0 = real time, 1 = fixed time step (UpdateTime_FPS)." },
	{ "Engine.ParticleSystem", "UpdateTime_FPS", "Particle assets", F, false, 10, 120,
		"Simulation rate when SystemUpdateMode is fixed." },
	{ "Engine.ParticleSystem", "LODDistanceCheckTime", "Particle assets", F, false, 0, 5,
		"Seconds between particle LOD distance checks." },
	{ "Engine.ParticleSystem", "LODMethod", "Particle assets", I, false, 0, 2,
		"0 = automatic by distance, 1 = direct set, 2 = activate automatic." },
	{ "Engine.WorldInfo", "m_fPerfParticleScale", "Particles", F, false, 0, 1,
		"Paladins' particle spawn scale for performance." },
	-- lighting
	{ "Engine.DynamicLightEnvironmentComponent", "InvisibleUpdateTime", "Light environments", F, false, 0, 30,
		"Seconds between lighting updates of objects that are not visible." },
	{ "Engine.DynamicLightEnvironmentComponent", "MinTimeBetweenFullUpdates", "Light environments", F, false, 0, 5,
		"Minimum seconds between full lighting updates." },
	{ "Engine.DynamicLightEnvironmentComponent", "NumVolumeVisibilitySamples", "Light environments", I, false, 1, 16,
		"Visibility rays per update." },
	{ "Engine.DynamicLightEnvironmentComponent", "bCastShadows", "Light environments", B, true, 0, 0,
		"Character light environments cast shadows." },
	{ "Engine.DynamicLightEnvironmentComponent", "bAffectedBySmallDynamicLights", "Light environments", B, false, 0, 0,
		"Small dynamic lights affect characters." },
	{ "Engine.DynamicLightEnvironmentComponent", "bSynthesizeSHLight", "Light environments", B, false, 0, 0,
		"Spherical-harmonic secondary light." },
	{ "Engine.DynamicLightEnvironmentComponent", "bUseBooleanEnvironmentShadowing", "Light environments", B, false, 0, 0,
		"Cheap boolean environment shadowing." },
	{ "Engine.DynamicLightEnvironmentComponent", "bCompositeShadowsFromDynamicLights", "Light environments", B, false, 0, 0,
		"Composite dynamic light shadows." },
	{ "Engine.DynamicLightEnvironmentComponent", "ShadowDistance", "Light environments", F, false, 0, 20000,
		"Distance up to which the environment casts shadows." },
	{ "Engine.DynamicLightEnvironmentComponent", "LightDistance", "Light environments", F, false, 0, 20000,
		"Distance of the synthesised light." },
	{ "Engine.LightComponent", "CastDynamicShadows", "Lights", B, true, 0, 0, "Lights cast dynamic shadows." },
	{ "Engine.LightComponent", "CastShadows", "Lights", B, true, 0, 0, "Lights cast any shadow." },
	{ "Engine.LightComponent", "bRenderLightShafts", "Lights", B, true, 0, 0, "Light shafts (god rays)." },
	{ "Engine.LightComponent", "bAllowPreShadow", "Lights", B, true, 0, 0, "Pre-shadows (shadows onto moving objects)." },
	{ "Engine.LightComponent", "MaxShadowResolution", "Lights", I, true, 32, 4096, "Per-light shadow map size cap." },
	{ "Engine.LightComponent", "ShadowFilterQuality", "Lights", I, true, 0, 2, "0 low, 1 medium, 2 high." },
	{ "Engine.DirectionalLightComponent", "NumWholeSceneDynamicShadowCascades", "Lights", I, true, 0, 4,
		"Sun shadow cascades." },
	{ "Engine.DirectionalLightComponent", "WholeSceneDynamicShadowRadius", "Lights", F, true, 0, 50000,
		"Sun shadow distance." },
	-- world, foliage, captures
	{ "Engine.SpeedTreeComponent", "LodLevelOverride", "Foliage", F, true, -1, 1,
		"SpeedTree LOD: -1 automatic, 0..1 forced." },
	{ "Engine.SceneCaptureComponent", "bSkipUpdateIfOwnerOccluded", "Scene captures", B, false, 0, 0,
		"Skip render-to-texture captures whose owner is hidden." },
	{ "Engine.SceneCaptureComponent", "bSkipUpdateIfTextureUsersOccluded", "Scene captures", B, false, 0, 0,
		"Skip captures nobody on screen uses." },
	{ "Engine.SceneCaptureComponent", "MaxUpdateDist", "Scene captures", F, false, 0, 20000,
		"Captures farther than this do not update." },
	{ "Engine.SceneCaptureComponent", "SceneLOD", "Scene captures", I, false, 0, 4, "Detail level of captures." },
	{ "Engine.WorldInfo", "MaxNumFacturedChunksToSpawnInAFrame", "World", I, false, 0, 64,
		"Fracture chunks spawned per frame." },
	-- Scaleform UI
	{ "GFxUI.GFxMoviePlayer", "bEnableGammaCorrection", "Scaleform UI movies", B, false, 0, 0,
		"Gamma-correct UI rendering pass." },
	{ "GFxUI.GFxMoviePlayer", "bBlurLesserMovies", "Scaleform UI movies", B, false, 0, 0,
		"Blur UI movies behind the top one." },
	{ "GFxUI.GFxMoviePlayer", "bIgnoreBlurEffect", "Scaleform UI movies", B, false, 0, 0, "Ignore the blur effect." },
	{ "GFxUI.GFxMoviePlayer", "TimingMode", "Scaleform UI movies", I, false, 0, 1,
		"0 = game time, 1 = real time advance." },
}

-- The value an override starts with when it is first switched on: the performance side.
local DEFAULTS = {
	bIgnoreControllersWhenNotRendered = 1, bSkipAllUpdateWhenPhysicsAsleep = 1, bUseTickOptimization = 1,
	bAutoFreezeClothWhenNotRendered = 1, bAutoFreezeApexClothingWhenNotRendered = 1,
	bSkipUpdateDynamicDataDuringTick = 1, bSkipBoundsUpdate = 1, bAllowApproximateOcclusion = 1,
	bUseAsOccluder = 1, bUseBooleanEnvironmentShadowing = 1, bSkipUpdateIfOwnerOccluded = 1,
	bSkipUpdateIfTextureUsersOccluded = 1, bIgnoreBlurEffect = 1, AnimationLODFrameRate = 15,
	AnimationLODDistanceFactor = 0.5, MaxTimeBeforeForceUpdateTransform = 1, SecondsBeforeInactive = 1,
	SystemUpdateMode = 1, UpdateTime_FPS = 30, LODDistanceCheckTime = 0.5, m_fPerfParticleScale = 0.5,
	InvisibleUpdateTime = 5, MinTimeBetweenFullUpdates = 1, NumVolumeVisibilitySamples = 1,
	ShadowDistance = 2000, LightDistance = 2000, MaxShadowResolution = 256,
	NumWholeSceneDynamicShadowCascades = 1, WholeSceneDynamicShadowRadius = 4000, LodLevelOverride = -1,
	MaxUpdateDist = 2000, SceneLOD = 2, MaxNumFacturedChunksToSpawnInAFrame = 4,
}

local ovr = {} -- public rows (one per DEFS entry)
local inited = false
local class_hits = {} -- class ptr -> list of override indices that apply to it
local cursor = 0
local reattach, reattach_set = {}, {}
local force_update = {} -- class ptr -> true when ForceUpdate exists
local queued = false
local last_step = 0
local passes = 0
local actor_component

local function build_rows()
	for i, d in ipairs(DEFS) do
		local cls, prop, group, type, re, lo, hi, desc = unpack(d, 1, 8)
		local v = DEFAULTS[prop]
		if v == nil then v = type == B and 0 or lo end
		local value
		if type == B then value = v ~= 0
		elseif type == I then value = math.floor(v)
		else value = util.f32(v) end
		ovr[i] = { cls = cls, prop = prop, group = group, desc = desc, type = type, reattach = re,
			has_range = lo ~= hi, lo = lo, hi = hi, resolved = false, enabled = false, value = value, applied = 0,
			-- runtime
			cls_ptr = nil, off = 0, mask = 0, width = 4, originals = {}, restore = false }
	end
end
build_rows()

local function hits_of(cls)
	local h = class_hits[cls]
	if h then return h end
	h = {}
	local c = cls
	for _ = 1, 64 do
		if not c or c == 0 then break end
		for i, o in ipairs(ovr) do
			if o.cls_ptr == c then h[#h + 1] = i end
		end
		c = memory.read_ptr(c + STRUCT_SUPER)
	end
	class_hits[cls] = h
	return h
end

local function want_reattach(p)
	if not reattach_set[p] then
		reattach_set[p] = true
		reattach[#reattach + 1] = p
	end
end

local function do_reattach()
	local n = 0
	while n < REATTACH_PER_STEP and #reattach > 0 do
		local p = table.remove(reattach, 1)
		reattach_set[p] = nil
		n = n + 1
		if actor_component and gobjects.is_a(p, actor_component) then
			local cls = gobjects.class_of(p)
			local o = tempest.object(p)
			if o and force_update[cls] ~= false then
				local ok = pcall(o.ForceUpdate, o, false)
				if not ok and force_update[cls] == nil then force_update[cls] = false end
				if ok then force_update[cls] = true end
			end
		end
	end
end

local function enabled_any()
	for _, o in ipairs(ovr) do
		if o.enabled and o.cls_ptr then return true end
	end
	return false
end

local function restore_pending()
	for _, o in ipairs(ovr) do
		if o.restore then
			for p, v in pairs(o.originals) do
				if gobjects.is_a(p, o.cls_ptr) then
					util.write(p + o.off, o.type, v, o.width, o.mask)
					if o.reattach then want_reattach(p) end
				end
			end
			o.originals = {}
			o.restore = false
			o.applied = 0
		end
	end
end

-- End of a full pass: forget objects that died, recount.
local function prune()
	for _, o in ipairs(ovr) do
		local n = 0
		for p in pairs(o.originals) do
			if gobjects.is_a(p, o.cls_ptr) then
				n = n + 1
			else
				o.originals[p] = nil
			end
		end
		o.applied = n
	end
	local n = 0
	for _ in pairs(class_hits) do n = n + 1 end
	if n > 20000 then class_hits = {} end
end

local function visit(p)
	local cls = memory.read_ptr(p + OBJ_CLASS)
	if not cls or cls == 0 then return end
	local h = hits_of(cls)
	for k = 1, #h do
		local o = ovr[h[k]]
		if o.enabled then
			local cur = util.read(p + o.off, o.type, o.width, o.mask)
			if cur ~= nil and not util.equal(o.type, cur, o.value) then
				if o.originals[p] == nil then o.originals[p] = cur end
				if util.write(p + o.off, o.type, o.value, o.width, o.mask) and o.reattach then want_reattach(p) end
			end
		end
	end
end

local function sweep_slice()
	local n = gobjects.count()
	if n == 0 then return end
	if cursor >= n then
		cursor = 0
		prune()
		passes = passes + 1
	end
	cursor = gobjects.each(cursor, cursor + SLICE, visit)
end

local function job()
	queued = false
	local now = util.now()
	if now - last_step >= STEP_MS then
		last_step = now
		local ok, err = pcall(function()
			restore_pending()
			if enabled_any() then sweep_slice() end
			do_reattach()
		end)
		if not ok then tempest.log("[perftweaks] overrides: " .. tostring(err)) end
	end
	local pending = enabled_any() or #reattach > 0
	for _, o in ipairs(ovr) do pending = pending or o.restore end
	if pending then M.kick() end
end

-- ================================================================== public

-- Resolves the class/property table once the engine is there. false until then.
function M.init()
	if inited then return true end
	if not tempest.engine() then return false end
	if not gobjects.init() then
		tempest.log("[perftweaks] overrides off: " .. tostring(gobjects.why()))
	end
	local ac = tempest.find_class("Engine.ActorComponent")
	actor_component = ac and ac:ptr()
	local ok = 0
	for _, o in ipairs(ovr) do
		local cls = tempest.find_class(o.cls)
		local cdo = cls and tempest.default_object(cls)
		local p = cdo and cdo:prop(o.prop)
		local kind = p and p.kind
		local good = p and p.offset and (kind == "Bool") == (o.type == B)
			and (kind ~= "Bool" or (p.bitmask or 0) ~= 0)
			and (kind == "Bool" or kind == "Int" or kind == "Byte" or kind == "Float")
		if good and gobjects.ready() then
			o.cls_ptr = cls:ptr()
			o.off = p.offset
			o.mask = kind == "Bool" and p.bitmask or 0
			o.width = kind == "Byte" and 1 or 4
			o.resolved = true
			ok = ok + 1
		end
	end
	class_hits = {}
	inited = true
	tempest.log(string.format("[perftweaks] perf: %d/%d content overrides resolved", ok, #ovr))
	return true
end

function M.list()
	return ovr
end

-- Enables / changes / disables one override; disabling restores every object it changed.
function M.set(i, enabled, value)
	local o = ovr[i]
	if not o or not o.resolved then return end
	if o.enabled and not enabled then o.restore = true end
	o.enabled = enabled
	o.value = value
	M.kick()
end

function M.kick()
	if queued then return end
	queued = true
	tempest.queue(job)
end

function M.status()
	local on = 0
	for _, o in ipairs(ovr) do
		if o.enabled then on = on + 1 end
	end
	local s = string.format("%d active, %d full sweeps, %d re-attaches queued", on, passes, #reattach)
	if not gobjects.ready() then s = s .. " | unavailable: " .. tostring(gobjects.why()) end
	return s
end

return M
