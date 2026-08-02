local bm = require("board_manager")
local camera = require("camera")
local image = require("image")
local storage = require("storage")

local timeout_ms = (type(args) == "table" and tonumber(args.timeout_ms)) or 3000
local skip_frames = (type(args) == "table" and tonumber(args.skip_frames)) or 3
local root = storage.get_root_dir()
local dir = storage.join_path(root, "bw_debug")
local path = storage.join_path(dir, "camera_selftest.jpg")
local opened = false

print(string.format("[BW-CAMERA] START timeout_ms=%d skip_frames=%d root=%s", timeout_ms, skip_frames, root))
if not storage.exists(dir) then
  assert(storage.mkdir(dir))
end

local ok, err = xpcall(function()
  local paths, path_err = bm.get_camera_paths()
  assert(paths, "camera paths unavailable: " .. tostring(path_err))
  print(string.format("[BW-CAMERA] device dev_path=%s meta_path=%s", tostring(paths.dev_path), tostring(paths.meta_path)))

  camera.open(paths.dev_path, {
    width = 320,
    height = 240,
    format = { "RGBR", "RGBP", "YUYV", "UYVY" },
    nearest = true,
  })
  opened = true

  local stream = camera.info()
  print(string.format("[BW-CAMERA] stream=%dx%d format=%s", stream.width, stream.height, tostring(stream.pixel_format)))

  local formats = camera.list_formats()
  print(string.format("[BW-CAMERA] formats=%d", #formats))
  for _, f in ipairs(formats) do
    print(string.format("[BW-CAMERA] format=%s description=%s sizes=%d", tostring(f.format), tostring(f.description), #(f.sizes or {})))
  end

  camera.flush()
  for i = 1, skip_frames do
    local warmup <close> = camera.get_frame(timeout_ms)
    local wi = warmup:info()
    print(string.format("[BW-CAMERA] warmup=%d/%d bytes=%d timestamp_us=%d", i, skip_frames, wi.bytes, wi.timestamp_us))
  end

  local frame <close> = camera.get_frame(timeout_ms)
  local fi = frame:info()
  print(string.format("[BW-CAMERA] captured=%dx%d format=%s bytes=%d timestamp_us=%d", fi.width, fi.height, tostring(fi.pixel_format), fi.bytes, fi.timestamp_us))
  image.save_file(path, frame)
  local stat = assert(storage.stat(path))
  print(string.format("[BW-CAMERA] saved path=%s bytes=%d", path, stat.size))
  assert(stat.size > 512, "JPEG output is unexpectedly small")
end, debug.traceback)

if opened then
  local close_ok, close_err = pcall(camera.close)
  print(string.format("[BW-CAMERA] close ok=%s err=%s", tostring(close_ok), tostring(close_err)))
end
if not ok then
  print("[BW-CAMERA] FAIL " .. tostring(err))
  error(err)
end
print("[BW-CAMERA] PASS")
