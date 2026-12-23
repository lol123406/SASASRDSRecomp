-- Reference run in melonDS (BizHawk core): same job as desmume_run.py. Settings come from
-- build/ref/job.lua: return { input="...", out="dir", dumps={..}, off=0 }
-- Errors go to <SASR_REF_JOB>.err and close the emulator, so no dialog is left open.
local function main()
  local job = dofile(os.getenv("SASR_REF_JOB"))
  local ev, last = {}, 0
  for f, k, d in job.input:gmatch("(%d+):(%u+):?(%d*)") do
    ev[#ev + 1] = { tonumber(f) + job.off, tonumber(d) or 6, k }
  end
  local names = { A="A", B="B", X="X", Y="Y", L="L", R="R", UP="Up", DOWN="Down", LEFT="Left", RIGHT="Right", START="Start", SELECT="Select" }
  local want = {}
  for _, f in ipairs(job.dumps) do want[f + job.off] = f; if f + job.off > last then last = f + job.off end end
  emu.limitframerate(false); client.speedmode(6400)
  for f = 1, last do
    local pad = {}
    for _, e in ipairs(ev) do if f >= e[1] and f < e[1] + e[2] then pad[names[e[3]]] = true end end
    joypad.set(pad)
    emu.frameadvance()
    if want[f] then
      client.screenshot(string.format("%s/ref_%06d.png", job.out, want[f]))
    end
  end
end
local ok, err = pcall(main)
if not ok then local f = io.open(os.getenv("SASR_REF_JOB") .. ".err", "w"); f:write(tostring(err)); f:close() end
client.exit()
