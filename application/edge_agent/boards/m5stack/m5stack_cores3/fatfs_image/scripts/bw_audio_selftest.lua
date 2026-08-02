local audio = require("audio")
local bm = require("board_manager")
local storage = require("storage")

local duration_ms = (type(args) == "table" and tonumber(args.duration_ms)) or 3000
local playback = not (type(args) == "table" and args.playback == false)
local root = storage.get_root_dir()
local dir = storage.join_path(root, "bw_debug")
local path = storage.join_path(dir, "audio_selftest.aac")

print(string.format("[BW-AUDIO] START duration_ms=%d playback=%s root=%s", duration_ms, tostring(playback), root))
if not storage.exists(dir) then
  assert(storage.mkdir(dir))
end

local input, recorder, output, player
local ok, err = xpcall(function()
  local codec, rate, channels, bits = bm.get_audio_codec_input_params("audio_adc")
  assert(codec, "audio_adc unavailable: " .. tostring(rate))
  print(string.format("[BW-AUDIO] board input default=%dHz/%dch/%dbit codec=%s", rate, channels, bits, tostring(codec)))

  input = assert(audio.new_input({ codec, rate, channels, bits, volume = 70 }))
  local actual = input:info()
  print(string.format("[BW-AUDIO] input opened=%dHz/%dch/%dbit bytes_per_frame=%d", actual.sample_rate, actual.channels, actual.bits, actual.bytes_per_frame))

  recorder = assert(audio.recorder({ input = input }))
  local rec = recorder:record(path, { duration_ms = duration_ms, bitrate = 64000 })
  local stat = assert(storage.stat(path))
  print(string.format("[BW-AUDIO] recorded path=%s bytes=%d duration_ms=%d encoding=%s format=%s stat_bytes=%d", rec.path, rec.bytes, rec.duration_ms, tostring(rec.encoding), tostring(rec.format), stat.size))
  assert(stat.size > 128, "recorded file is unexpectedly small")

  recorder:close(); recorder = nil
  input:close(); input = nil

  if playback then
    local out_codec, out_rate, out_channels, out_bits = bm.get_audio_codec_output_params("audio_dac")
    assert(out_codec, "audio_dac unavailable: " .. tostring(out_rate))
    output = assert(audio.new_output({ out_codec, out_rate, out_channels, out_bits, volume = 65 }))
    local out_actual = output:info()
    print(string.format("[BW-AUDIO] output opened=%dHz/%dch/%dbit", out_actual.sample_rate, out_actual.channels, out_actual.bits))
    player = assert(audio.player({ output = output }))
    player:play(path, { wait = true })
    local state = player:poll()
    print("[BW-AUDIO] playback state=" .. tostring(state.state))
  end
end, debug.traceback)

pcall(function() if player then player:close() end end)
pcall(function() if output then output:close() end end)
pcall(function() if recorder then recorder:close() end end)
pcall(function() if input then input:close() end end)

if not ok then
  print("[BW-AUDIO] FAIL " .. tostring(err))
  error(err)
end
print("[BW-AUDIO] PASS")
