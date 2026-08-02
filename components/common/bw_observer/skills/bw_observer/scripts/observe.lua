local bw_observer = require("bw_observer")
local audio = require("audio")
local bm = require("board_manager")
local camera = require("camera")
local image = require("image")
local lvgl = require("lvgl")
local storage = require("storage")

local AUDIO_SEGMENT_MS = 10000
local IMAGE_INTERVAL_MS = 15000
local AUDIO_PENDING_LIMIT = 12
local IMAGE_PENDING_LIMIT = 8
local RETENTION_VALUES = {0, 1, 6, 24, 72, 168, 720}
local RETENTION_LABELS = {"立即删", "1小时", "6小时", "24小时", "3天", "7天", "30天"}

local input, recorder
local camera_opened = false
local lvgl_started = false
local audio_sequence = 0
local image_sequence = 0
local pending = {}
local running = false
local start_requested = false
local stop_requested = false
local selected_retention = math.max(0, math.min(720, math.floor(tonumber(type(args) == "table" and args.retention_hours) or 24)))
local status_label, detail_label, start_button, stop_button, retention_matrix

local function log(prefix, message)
  print(string.format("%s %s", prefix, message))
end

local function pending_count(kind)
  local count = 0
  for _, item in ipairs(pending) do
    if item.kind == kind then count = count + 1 end
  end
  return count
end

local function status_text(text, detail)
  if status_label then status_label:set_text(text) end
  if detail_label then detail_label:set_text(detail or "") end
end

local function refresh_status(extra)
  local ok, state = pcall(bw_observer.status)
  if not ok then return end
  local spool_ok, spool = pcall(bw_observer.spool_status)
  if not spool_ok or type(spool) ~= "table" then
    spool = {free_bytes = 0, file_count = 0}
  end
  status_text(
    state.state == "RECORDING" and "● 正在记录" or state.state,
    string.format(
      "音频 %d 段 · 图片 %d 张\n待上传 %d · 文件 %d · 剩余 %d KiB\n保留 %d 小时%s",
      state.audio_segments or 0,
      state.image_frames or 0,
      state.pending_uploads or #pending,
      spool.file_count or 0,
      math.floor((spool.free_bytes or 0) / 1024),
      state.effective_retention_hours or selected_retention,
      extra and ("\n" .. extra) or ""
    )
  )
end

local function safe_next_path(kind, sequence)
  local ok, path_or_error = pcall(bw_observer.next_path, kind, sequence)
  if ok and path_or_error then return path_or_error end
  log("[BW-SPOOL]", string.format(
    "capture stopped kind=%s seq=%d error=%s",
    kind,
    sequence,
    tostring(path_or_error)
  ))
  stop_requested = true
  pcall(bw_observer.stop)
  status_text("存储空间不足", "已停止采集；联网后将继续补传已有文件")
  return nil
end

local function close_camera()
  if camera_opened then
    local ok, err = pcall(camera.close)
    log("[BW-CAMERA]", string.format("close ok=%s err=%s", tostring(ok), tostring(err)))
    camera_opened = false
  end
end

local function close_audio()
  pcall(function() if recorder then recorder:close() end end)
  recorder = nil
  pcall(function() if input then input:close() end end)
  input = nil
end

local function upload_item(item)
  local ok, uploaded, err = pcall(
    bw_observer.upload,
    item.kind,
    item.sequence,
    item.path,
    item.timestamp_ms,
    item.duration_ms or 0
  )
  if ok and uploaded then
    log("[BW-UPLOAD]", string.format("uploaded kind=%s seq=%d", item.kind, item.sequence))
    return true
  end
  log("[BW-UPLOAD]", string.format(
    "deferred kind=%s seq=%d error=%s",
    item.kind,
    item.sequence,
    tostring(ok and err or uploaded)
  ))
  return false
end

local function retry_pending()
  local remaining = {}
  for _, item in ipairs(pending) do
    if not upload_item(item) then table.insert(remaining, item) end
    lvgl.process_events(5)
  end
  pending = remaining
end

local function enqueue_or_upload(item)
  if not upload_item(item) then table.insert(pending, item) end
end

local function wait_for_spool_capacity(kind, limit)
  while pending_count(kind) >= limit and not stop_requested do
    refresh_status("网络中断：等待上传空间")
    retry_pending()
    lvgl.process_events(100)
    bw_observer.sleep_ms(500)
    stop_requested = stop_requested or bw_observer.should_stop()
  end
end

local function open_audio()
  local codec, default_rate, default_channels, default_bits = bm.get_audio_codec_input_params("audio_adc")
  assert(codec, "audio_adc unavailable: " .. tostring(default_rate))

  local ok, result = pcall(audio.new_input, {codec, 16000, 1, 16, volume = 70})
  if ok and result then
    input = result
    log("[BW-AUDIO]", "opened preferred format=16000Hz/1ch/16bit")
  else
    log("[BW-AUDIO]", "preferred format unavailable, fallback=" .. tostring(result))
    input = assert(audio.new_input({codec, default_rate, default_channels, default_bits, volume = 70}))
  end
  recorder = assert(audio.recorder({input = input}))
  local actual = input:info()
  log("[BW-AUDIO]", string.format(
    "input opened=%dHz/%dch/%dbit", actual.sample_rate, actual.channels, actual.bits
  ))
end

local function capture_audio()
  wait_for_spool_capacity("audio", AUDIO_PENDING_LIMIT)
  if stop_requested then return end
  audio_sequence = audio_sequence + 1
  local path = safe_next_path("audio", audio_sequence)
  if not path then return end
  local timestamp_ms = bw_observer.now_ms()
  local result = recorder:record(path, {duration_ms = AUDIO_SEGMENT_MS, bitrate = 48000})
  local stat = assert(storage.stat(path))
  assert(stat.size > 128, "audio segment is unexpectedly small")
  log("[BW-AUDIO]", string.format(
    "segment=%d duration_ms=%d bytes=%d path=%s",
    audio_sequence,
    result.duration_ms or AUDIO_SEGMENT_MS,
    stat.size,
    path
  ))
  enqueue_or_upload({
    kind = "audio",
    sequence = audio_sequence,
    path = path,
    timestamp_ms = timestamp_ms,
    duration_ms = result.duration_ms or AUDIO_SEGMENT_MS,
  })
end

local function capture_image(reason)
  wait_for_spool_capacity("image", IMAGE_PENDING_LIMIT)
  if stop_requested and reason ~= "final" then return end
  image_sequence = image_sequence + 1
  local path = safe_next_path("image", image_sequence)
  if not path then return end
  local paths, path_err = bm.get_camera_paths()
  assert(paths, "camera paths unavailable: " .. tostring(path_err))

  camera.open(paths.dev_path, {
    width = 320,
    height = 240,
    format = {"RGBR", "RGBP", "YUYV", "UYVY"},
    nearest = true,
  })
  camera_opened = true
  local frame <close> = camera.get_frame(5000)
  local info = frame:info()
  image.save_file(path, frame)
  local stat = assert(storage.stat(path))
  assert(stat.size > 512, "JPEG frame is unexpectedly small")
  -- camera.close() rejects while a V4L2 buffer is still borrowed. Explicit
  -- release is idempotent with the Lua 5.4 <close> hook.
  frame:release()
  close_camera()
  log("[BW-CAMERA]", string.format(
    "frame=%d reason=%s bytes=%d timestamp_us=%d path=%s",
    image_sequence,
    reason,
    stat.size,
    info.timestamp_us,
    path
  ))
  enqueue_or_upload({
    kind = "image",
    sequence = image_sequence,
    path = path,
    timestamp_ms = bw_observer.now_ms(),
    duration_ms = 0,
  })
end

local function selected_retention_hours()
  return selected_retention
end

local function setup_ui()
  local panel_handle, io_handle, width, height, panel_if = bm.get_display_lcd_params("display_lcd")
  assert(panel_handle, "display_lcd unavailable: " .. tostring(io_handle))
  lvgl.init(panel_handle, io_handle, width, height, panel_if, {
    buffer_lines = 40,
    tick_ms = 5,
    task_period_ms = 10,
    font_size = 20,
  })
  lvgl_started = true
  local touch_handle = bm.get_lcd_touch_handle("lcd_touch")
  if touch_handle then lvgl.indev_register("touch", touch_handle) end

  local screen = lvgl.create_screen()
  screen:set_style({bg_color = "#101820", pad = 10})
  lvgl.label(screen, {
    text = "事件观察模式",
    align = "top_mid",
    y = 6,
    text_color = "#ffffff",
  })
  lvgl.label(screen, {
    text = "原始媒体保留时长",
    align = "top_mid",
    y = 30,
    text_color = "#b9c7d5",
  })
  retention_matrix = lvgl.buttonmatrix(screen, {
    map = {"立即删", "1小时", "6小时", "\n", "24小时", "3天", "7天", "\n", "30天"},
    one_checked = true,
    align = "top_mid",
    y = 52,
    w = width - 24,
    h = 68,
  })
  retention_matrix:set_selected(4)
  local requested = tonumber(type(args) == "table" and args.retention_hours)
  if requested then
    for i, value in ipairs(RETENTION_VALUES) do
      if value == requested then retention_matrix:set_selected(i); break end
    end
  end

  status_label = lvgl.label(screen, {
    text = "准备就绪",
    align = "top_mid",
    y = 126,
    text_color = "#ffffff",
  })
  detail_label = lvgl.label(screen, {
    text = "长按开始，记录时点击停止",
    align = "top_mid",
    y = 151,
    text_color = "#b9c7d5",
  })
  start_button = lvgl.button(screen, {
    text = "长按开始观察",
    align = "bottom_left",
    x = 10,
    y = -8,
    w = 145,
    h = 42,
    bg_color = "#d64545",
    text_color = "#ffffff",
  })
  stop_button = lvgl.button(screen, {
    text = "停止并生成记忆",
    align = "bottom_right",
    x = -10,
    y = -8,
    w = 145,
    h = 42,
    bg_color = "#6d3fc0",
    text_color = "#ffffff",
  })
  retention_matrix:on("value_changed", function()
    local index = retention_matrix:get_selected()
    if index and RETENTION_VALUES[index] ~= nil then
      selected_retention = RETENTION_VALUES[index]
      status_text("准备就绪", "已选择保留 " .. tostring(selected_retention) .. " 小时")
    end
  end)
  start_button:on("clicked", function()
    status_text("需要长按确认", "持续按住“开始观察”以防误触")
  end)
  start_button:on("long_pressed", function()
    selected_retention = selected_retention_hours()
    start_requested = true
  end)
  stop_button:on("clicked", function()
    if not running then return end
    stop_requested = true
    pcall(bw_observer.stop)
    status_text("正在停止", "完成当前音频分段后生成事件记忆")
  end)
  screen:load()
end

local function run_capture()
  local state = bw_observer.start({
    retention_hours = selected_retention,
    explicit_local_confirmation = true,
  })
  running = true
  start_button:set_text("正在观察")
  retention_matrix:set_style({opa = 90})
  status_text("● 正在记录", string.format("原始媒体保留 %d 小时", state.effective_retention_hours))
  log("[BW-OBS]", string.format(
    "started capture_id=%s requested_h=%d effective_h=%d",
    state.capture_id,
    selected_retention,
    state.effective_retention_hours
  ))

  open_audio()
  capture_image("initial")
  local next_image_at = bw_observer.now_ms() + IMAGE_INTERVAL_MS

  while not stop_requested and not bw_observer.should_stop() do
    capture_audio()
    lvgl.process_events(10)
    stop_requested = stop_requested or bw_observer.should_stop()
    if not stop_requested and bw_observer.now_ms() >= next_image_at then
      capture_image("interval")
      next_image_at = bw_observer.now_ms() + IMAGE_INTERVAL_MS
    end
    retry_pending()
    refresh_status()
  end

  stop_requested = true
  pcall(bw_observer.stop)
  pcall(capture_image, "final")
  close_audio()
  local retry_deadline = bw_observer.now_ms() + 120000
  while #pending > 0 and bw_observer.now_ms() < retry_deadline do
    refresh_status("正在重传停止前的媒体")
    retry_pending()
    lvgl.process_events(50)
    if #pending > 0 then bw_observer.sleep_ms(1000) end
  end
  refresh_status(#pending > 0 and "媒体已安全留在设备，稍后自动重传" or "媒体上传完成")
  bw_observer.finish()
  running = false
  status_text("记录已结束", "分析与事件记忆写入已提交")
  log("[BW-OBS]", string.format("finished pending_files=%d", #pending))
end

local ok, err = xpcall(function()
  setup_ui()
  status_text("检查待重传媒体", "不会自动恢复录制")
  local recovery_ok, recovery = pcall(bw_observer.recover)
  if recovery_ok then
    log("[BW-UPLOAD]", string.format("startup recovery recovered=%d remaining=%d", recovery.recovered or 0, recovery.remaining or 0))
    status_text("准备就绪", (recovery.remaining or 0) > 0 and "仍有媒体待网络恢复后重传" or "长按开始，记录时点击停止")
  else
    log("[BW-UPLOAD]", "startup recovery failed=" .. tostring(recovery))
    status_text("准备就绪", "待重传检查失败；本次仍可启动")
  end
  while not start_requested do lvgl.process_events(100) end
  run_capture()
  local until_ms = bw_observer.now_ms() + 500
  while bw_observer.now_ms() < until_ms do lvgl.process_events(50) end
end, debug.traceback)

close_camera()
close_audio()
if running then pcall(bw_observer.finish) end
if lvgl_started then
  pcall(lvgl.indev_unregister, "touch")
  pcall(lvgl.deinit)
end
if not ok then
  log("[BW-OBS]", "FAIL " .. tostring(err))
  error(err)
end
log("[BW-OBS]", "PASS")
