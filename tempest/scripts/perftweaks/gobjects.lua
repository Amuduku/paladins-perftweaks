-- Raw GObjects enumeration for the sweeps that touch every object of a class
-- (content overrides, config-class instances): tempest.objects() makes a Lua
-- object per entry, far too slow for a few hundred thousand slots per pass.
--
-- GObjects is a TAntiCheatArray (Data@0, Count@0xC) whose entries are XORed
-- with key[index & xor_mask]. The runtime does not expose the key table, but
-- every UObject stores its own slot (ObjectInternalInteger @0x38), so for any
-- live object key[idx & mask] = raw[idx] ^ ptr: the first few thousand objects
-- (the engine's, never freed) give every key. The result is checked against
-- objects it was not derived from before it is used.
local ffi = require("ffi")
local bit = require("bit")

local M = {}

local OBJ_INDEX = 0x38
local OBJ_CLASS = 0x50
local STRUCT_SUPER = 0x78

local keys, mask, gobj
local why = "not initialised"

function M.ready()
	return keys ~= nil
end

function M.why()
	return why
end

local function data_ptr()
	return memory.read_ptr(gobj)
end

function M.count()
	if not gobj then return 0 end
	return memory.read_i32(gobj + 0xC) or 0
end

function M.init()
	if keys then return true end
	local st = tempest.status()
	if not (st.gobjects and st.gobjects_ok and st.xor_mask and st.xor_mask > 0) then
		why = "GObjects not decoded by the runtime yet"
		return false
	end
	gobj, mask = st.gobjects, st.xor_mask
	local data = data_ptr()
	if not data or data == 0 then
		why = "GObjects has no data"
		gobj = nil
		return false
	end
	local k = ffi.new("uint64_t[?]", mask + 1)
	local have, filled = {}, 0
	local objs = tempest.objects(math.max(16384, (mask + 1) * 16))
	local checks = {}
	for _, o in ipairs(objs) do
		local p = o:ptr()
		local idx = memory.read_i32(p + OBJ_INDEX)
		if idx and idx >= 0 then
			local slot = bit.band(idx, mask)
			local raw = memory.read_c(data + idx * 8, "uint64_t")
			if raw then
				if not have[slot] then
					have[slot] = true
					filled = filled + 1
					k[slot] = bit.bxor(raw, ffi.cast("uint64_t", p))
				elseif #checks < 256 then
					checks[#checks + 1] = { idx, p }
				end
			end
		end
	end
	if filled < mask + 1 then
		why = string.format("only %d of %d GObjects keys recovered", filled, mask + 1)
		gobj = nil
		return false
	end
	for _, c in ipairs(checks) do
		local raw = memory.read_c(data + c[1] * 8, "uint64_t")
		if not raw or tonumber(bit.bxor(raw, k[bit.band(c[1], mask)])) ~= c[2] then
			why = "GObjects keys do not check out"
			gobj = nil
			return false
		end
	end
	keys = k
	why = nil
	return true
end

-- Decoded object in slot i (0-based), or nil. Slow path: one entry.
function M.at(i)
	if not keys or i < 0 or i >= M.count() then return nil end
	local raw = memory.read_c(data_ptr() + i * 8, "uint64_t")
	if not raw or raw == 0ULL then return nil end
	local p = tonumber(bit.bxor(raw, keys[bit.band(i, mask)]))
	return p ~= 0 and p or nil
end

-- fn(ptr, index) for every live slot in [from, to); returns the next index.
-- The slots below Count are always readable; Data is read once per call
-- (the array is reallocated when it grows).
function M.each(from, to, fn)
	if not keys then return from end
	local n = M.count()
	if to > n then to = n end
	local data = data_ptr()
	if not data or data == 0 then return from end
	local arr = ffi.cast("uint64_t*", data)
	for i = from, to - 1 do
		local raw = arr[i]
		if raw ~= 0ULL then
			local p = tonumber(bit.bxor(raw, keys[bit.band(i, mask)]))
			if p ~= 0 then fn(p, i) end
		end
	end
	return to
end

-- The object still sits in its own slot (not freed, not a reused address).
function M.is_live(p)
	if not p or p == 0 then return false end
	local idx = memory.read_i32(p + OBJ_INDEX)
	return idx ~= nil and M.at(idx) == p
end

function M.class_of(p)
	return memory.read_ptr(p + OBJ_CLASS)
end

-- p's class is cls or derives from it (raw pointers).
function M.inherits(p, cls)
	local c = memory.read_ptr(p + OBJ_CLASS)
	for _ = 1, 64 do
		if not c or c == 0 then return false end
		if c == cls then return true end
		c = memory.read_ptr(c + STRUCT_SUPER)
	end
	return false
end

function M.is_a(p, cls)
	return cls ~= nil and M.is_live(p) and M.inherits(p, cls)
end

return M
