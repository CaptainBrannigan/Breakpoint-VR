-- Ghost Recon Breakpoint: second-eye view test (Cheat Engine Lua, no debugger).
-- Splits the main output into two halves: the main view on the left, a new engine view on the right.
-- Calls engine functions through executeCodeEx (a remote thread in the game), so save the game first.
-- Run:  dofile([[C:\Dev\VR Mod\Breakpoint\Files\tools\ce\second_view_test.lua]])
-- Undo: stopEye()

-- Options -----------------------------------------------------------------------------------------
local FOLLOW_ENGINE = true  -- true: the engine copies the main pose every frame (view +0x28, in sync,
                            --       no eye offset). false: a 10 ms CE timer copies it with an IPD offset
                            --       (not frame-synced, so it jitters and ghosts with TAA)
local IPD = 0.065           -- metres, timer mode only; 0.5 makes the offset easy to see
local PRIMARY = false       -- true: mark the new view as a primary view (+0x90 = 1), like the main view.
                            -- Test for the right-half desaturation and the light flare
----------------------------------------------------------------------------------------------------

local base = getAddress("GRB.exe")
local function call(off, ...) return executeCodeEx(0, 5000, base + off, ...) end

for _, a in ipairs({"GRB.exe+597FB20", "GRB.exe+5A50120"}) do
  local vt = readQword(a) or 0
  print(string.format("%s vptr %X (GRB.exe+%X)  slot+10 -> GRB.exe+%X", a, vt, vt - base,
    (readQword(vt + 0x10) or 0) - base))
end

local main = readQword(readQword("GRB.exe+5A61578") + 0x68)
local out = readQword(main + 0xA30)
local scene = readQword(out + 0x30)
local cap, cnt = (readInteger(out + 0x20) or 0) & 0x3FFF, readSmallInteger(out + 0x22) or 0
print(string.format("main view %X  output %X  scene %X  views %d  capacity %d  primary count +58 %d",
  main, out, scene, cnt, cap, readInteger(out + 0x58) or -1))
print(string.format("main: primary +90 %d  aspect +3C %.3f  vfov %.3f",
  readBytes(main + 0x90, 1) or -1, readFloat(main + 0x3C), readFloat(main + 0x44)))
if cnt ~= 1 or cap < 2 then print("stopping: needs exactly 1 view and room for 2") return end

local m0, sm0 = readInteger(main + 0x10), readInteger(scene + 0x1B4)

-- 1. create the view with the engine's own factory
local ti = call(0x611C10)
local v2 = call(0x214140, 0, 0, ti)
print(string.format("type info %X  new view %X", ti or 0, v2 or 0))
if not v2 or v2 == 0 then print("view creation failed") return end

-- 2. same camera parameters and pose as the main view
writeBytes(v2 + 0x30, readBytes(main + 0x30, 0x18, true))
writeBytes(v2 + 0xE0, readBytes(main + 0xE0, 0xA0, true))
if PRIMARY then writeBytes(v2 + 0x90, 1) end   -- before AddView, so AddView counts it (output +0x58)

-- 3. side-by-side layout (mode 4 = custom rectangle)
writeInteger(scene + 0x1B4, 4); writeInteger(main + 0x10, 4); writeInteger(v2 + 0x10, 4)
writeFloat(main + 0xA4, 0);   writeFloat(main + 0xA8, 0); writeFloat(main + 0xAC, 0.5); writeFloat(main + 0xB0, 1)
writeFloat(v2 + 0xA4, 0.5);   writeFloat(v2 + 0xA8, 0);   writeFloat(v2 + 0xAC, 0.5);   writeFloat(v2 + 0xB0, 1)

-- 4. attach it. The pointer goes into the free slot first, so the render thread never sees an empty entry
writeQword(readQword(out + 0x18) + 8, v2)
call(0x603FD0, out, v2)           -- AddView(output, view)
call(0x61FE80, v2, main + 0x18)   -- SetCamera: same camera entity as the main view
call(0x623F00, v2)                -- UpdateMatrices, clears the one-shot flag so the engine keeps updating it
print(string.format("views now %d  primary count +58 %d  new view px %.0f %.0f %.0fx%.0f  primary %d",
  readSmallInteger(out + 0x22), readInteger(out + 0x58) or -1,
  readFloat(v2 + 0xC4), readFloat(v2 + 0xC8), readFloat(v2 + 0xCC), readFloat(v2 + 0xD0),
  readBytes(v2 + 0x90, 1) or -1))

-- 5. keep it on the main camera
if FOLLOW_ENGINE then
  writeQword(v2 + 0x28, main)
  print("following the main view inside the engine (no eye offset)")
else
  local function offsetPose(at, rx, ry, rz)
    writeDouble(v2 + at,        readDouble(main + at)        + rx * IPD)
    writeDouble(v2 + at + 0x08, readDouble(main + at + 0x08) + ry * IPD)
    writeDouble(v2 + at + 0x10, readDouble(main + at + 0x10) + rz * IPD)
  end
  local function follow()
    writeBytes(v2 + 0xE0, readBytes(main + 0xE0, 0xA0, true))
    local rx, ry, rz = readFloat(main + 0x100), readFloat(main + 0x104), readFloat(main + 0x108)
    offsetPose(0xE0, rx, ry, rz)
    offsetPose(0x130, rx, ry, rz)
    writeFloat(v2 + 0x44, readFloat(main + 0x44))
  end
  eyeTimer = createTimer(nil, false)
  eyeTimer.Interval = 10
  eyeTimer.OnTimer = follow
  eyeTimer.Enabled = true
  print(string.format("following with a CE timer, IPD %.3f m", IPD))
end

function stopEye()
  if eyeTimer then eyeTimer.destroy(); eyeTimer = nil end
  writeSmallInteger(out + 0x22, 1)   -- drop the new view from the list (the object stays allocated)
  if PRIMARY then writeInteger(out + 0x58, (readInteger(out + 0x58) or 1) - 1) end
  writeFloat(main + 0xAC, 1)
  writeInteger(main + 0x10, m0); writeInteger(scene + 0x1B4, sm0)
  print("second view removed, main view restored")
end
print("running; stopEye() to undo")
