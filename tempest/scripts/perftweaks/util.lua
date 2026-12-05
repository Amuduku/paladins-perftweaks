-- Shared helpers: value encoding (bool / int / float as the game stores them),
-- text <-> value, small string utilities, files (through kernel32 via the FFI:
-- the Lua standard library cannot create or list directories).
local ffi = require("ffi")
local bit = require("bit")

local M = {}

local function cdef(s)
	pcall(ffi.cdef, s) -- a reload declares them again
end
cdef([[int CreateDirectoryA(const char *path, void *sa);]])
cdef([[int DeleteFileA(const char *path);]])
cdef([[typedef struct {
	uint32_t attributes;
	uint32_t times[6];
	uint32_t size_high, size_low, reserved0, reserved1;
	char name[260];
	char alt_name[14];
} perftweaks_find_data;]])
cdef([[void *FindFirstFileA(const char *pattern, perftweaks_find_data *data);]])
cdef([[int FindNextFileA(void *h, perftweaks_find_data *data);]])
cdef([[int FindClose(void *h);]])
cdef([[uint64_t GetTickCount64(void);]])

-- ---------------------------------------------------------------- values

local f32buf = ffi.new("float[1]")
-- A number as the float the game will store (sliders and edits compare equal).
function M.f32(x)
	f32buf[0] = x
	return tonumber(f32buf[0])
end

local function i32(x)
	x = math.floor(x)
	x = x % 4294967296
	if x >= 2147483648 then x = x - 4294967296 end
	return x
end
M.i32 = i32

-- Reads one value of `type` ("bool" | "int" | "float") at addr; `width` 1 for
-- a ByteProperty; `mask` the bit of a BoolProperty (0/nil: a whole UBOOL word).
function M.read(addr, type, width, mask)
	if type == "bool" then
		local v = memory.read_u32(addr)
		if v == nil then return nil end
		if mask and mask ~= 0 then return bit.band(v, mask) ~= 0 end
		return v ~= 0
	elseif type == "int" then
		if width == 1 then return memory.read_u8(addr) end
		return memory.read_i32(addr)
	else
		return memory.read_f32(addr)
	end
end

function M.write(addr, type, value, width, mask)
	if type == "bool" then
		if mask and mask ~= 0 then
			local v = memory.read_u32(addr)
			if v == nil then return false end
			v = value and bit.bor(v, mask) or bit.band(v, bit.bnot(mask))
			return memory.write_u32(addr, v % 4294967296)
		end
		return memory.write_u32(addr, value and 1 or 0)
	elseif type == "int" then
		if width == 1 then
			return memory.write_u8(addr, math.max(0, math.min(255, math.floor(value))))
		end
		return memory.write_i32(addr, i32(value))
	else
		return memory.write_f32(addr, value)
	end
end

function M.format(type, v)
	if type == "bool" then return v and "true" or "false" end
	if type == "int" then return string.format("%d", v) end
	return string.format("%g", v)
end

-- Text to a value of `type`; nil when it does not parse. Accepts the UE3 ini
-- forms ("True", "1.5f", a trailing ";").
function M.parse(type, text)
	local v = tostring(text or ""):gsub("[%s;]", "")
	if v == "" then return nil end
	local lv = v:lower()
	if type == "bool" then
		if lv == "true" or lv == "on" or lv == "yes" or lv == "1" then return true end
		if lv == "false" or lv == "off" or lv == "no" or lv == "0" then return false end
		return nil
	end
	if type == "int" then
		local n = tonumber(v)
		if not n or n ~= math.floor(n) then return nil end
		return i32(n)
	end
	if lv:sub(-1) == "f" then v = v:sub(1, -2) end
	local n = tonumber(v)
	return n and M.f32(n) or nil
end

function M.equal(type, a, b)
	if a == nil or b == nil then return a == b end
	if type == "float" then return M.f32(a) == M.f32(b) end
	return a == b
end

-- ---------------------------------------------------------------- strings

function M.trim(s)
	return (tostring(s):gsub("^%s+", ""):gsub("%s+$", ""))
end

function M.ieq(a, b)
	return a ~= nil and b ~= nil and a:lower() == b:lower()
end

function M.words(s)
	local out = {}
	for w in tostring(s or ""):gmatch("%S+") do out[#out + 1] = w end
	return out
end

function M.join(list, max)
	local out = {}
	for i = 1, math.min(#list, max) do out[i] = list[i] end
	local s = table.concat(out, ", ")
	if #list > max then s = s .. ", +" .. (#list - max) .. " more" end
	return s
end

-- Calls fn(section, key, value) for every key of an ini file (comments and
-- blank lines skipped); fn(section, nil) at each section header.
function M.read_ini(path, fn)
	local f = io.open(path, "rb")
	if not f then return false, "cannot open " .. path end
	local text = f:read("*a")
	f:close()
	local section = ""
	for line in (text .. "\n"):gmatch("([^\n]*)\n") do
		line = M.trim(line:gsub("\r", ""))
		local c = line:sub(1, 1)
		if line ~= "" and c ~= ";" and c ~= "#" then
			local sec = line:match("^%[(.*)%]$")
			if sec then
				section = sec
				fn(section, nil)
			else
				local k, v = line:match("^([^=]+)=(.*)$")
				if k then fn(section, M.trim(k), M.trim(v)) end
			end
		end
	end
	return true
end

-- ---------------------------------------------------------------- files

function M.mkdir(path)
	ffi.C.CreateDirectoryA(path, nil)
end

function M.delete(path)
	return ffi.C.DeleteFileA(path) ~= 0
end

-- File names in dir matching a wildcard pattern ("*.ini"), sorted.
function M.list(dir, pattern)
	local out = {}
	local fd = ffi.new("perftweaks_find_data")
	local h = ffi.C.FindFirstFileA(dir .. "\\" .. pattern, fd)
	if tonumber(ffi.cast("intptr_t", h)) == -1 then return out end
	repeat
		if bit.band(fd.attributes, 0x10) == 0 then out[#out + 1] = ffi.string(fd.name) end
	until ffi.C.FindNextFileA(h, fd) == 0
	ffi.C.FindClose(h)
	table.sort(out)
	return out
end

function M.read_file(path)
	local f = io.open(path, "rb")
	if not f then return nil end
	local s = f:read("*a")
	f:close()
	return s
end

function M.write_file(path, text)
	local f = io.open(path, "wb")
	if not f then return false end
	f:write(text)
	f:close()
	return true
end

-- ---------------------------------------------------------------- engine memory

-- NUL-terminated UTF-16 kept alive for the process (GConfig keys and sections):
-- one allocation per distinct string.
local wstrings = {}
function M.wstr(s)
	local p = wstrings[s]
	if not p then
		p = memory.alloc((#s + 1) * 2)
		memory.write_wstr(p, s)
		wstrings[s] = p
	end
	return p
end

-- Does the code at addr start with these bytes (a game patch moved the RVA)?
function M.code_is(addr, bytes)
	for i, b in ipairs(bytes) do
		if memory.read_u8(addr + i - 1) ~= b then return false end
	end
	return true
end

-- Milliseconds since boot (wall clock; os.clock is CPU time).
function M.now()
	return tonumber(ffi.C.GetTickCount64())
end

return M
