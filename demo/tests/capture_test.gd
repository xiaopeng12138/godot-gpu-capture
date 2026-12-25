extends Node
## Captures a test app and checks the pixels that arrive in Godot. Run by tools/test/run_tests.ps1.
##
## Arguments after `--`:
##   --pid=<n>            process to capture
##   --pattern=<name>     d3d9 (picture of gpu_capture_test_app_d3d9) or d3d11 (gpu_capture_test_app)
##   --seconds=<n>        length of the pixel check (default 6)
##   --tolerance=<n>      allowed difference per colour channel, 0-255 (default 1)
##   --fps-limit=<n>      ProcessCapture.target_fps_limit
##   --restarts=<n>       stop and start the capture n times during the check
##   --spout              also publish over Spout
##   --expect-end         the process ends during the check: the capture must notice it
##   --hook-log=<path>    log of the hook
##   --result=<path>      JSON file for the result

const CELL := 20
const BITS := 24
const TIME_RANGE := 1 << BITS
const BACKGROUND := Color8(0x40, 0x80, 0xC0)
const IDLE_SECONDS := 2.0
const TIMING_SECONDS := 3.0

var capture := ProcessCapture.new()
var view := SubViewport.new()
var picture := TextureRect.new()

var _args := {}
var _tolerance := 1.0 / 255.0
var _samples := 0
var _errors := {}
var _first_errors: Array[String] = []
var _latencies: Array[float] = []
var _last_number := -1
var _first_number := -1
var _sizes := {}


func _ready() -> void:
	DisplayServer.window_set_flag(DisplayServer.WINDOW_FLAG_NO_FOCUS, true)
	for a in OS.get_cmdline_user_args():
		var kv := a.trim_prefix("--").split("=", true, 1)
		_args[kv[0]] = kv[1] if kv.size() > 1 else "true"
	_tolerance = (float(_args.get("tolerance", "1")) + 0.5) / 255.0

	view.transparent_bg = true
	view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	view.size = Vector2i(64, 64)
	add_child(view)
	view.add_child(picture)
	picture.expand_mode = TextureRect.EXPAND_IGNORE_SIZE

	capture.autostart = false
	capture.target_mode = ProcessCapture.TargetMode.PROCESS_ID
	capture.target = _args.get("pid", "0")
	capture.inject_delay = 0.0
	capture.target_fps_limit = int(_args.get("fps-limit", "0"))
	capture.also_publish_spout = _args.has("spout")
	capture.hook_log_path = _args.get("hook-log", "user://capture_test_hook.log")
	capture.apply_to = picture
	capture.frame_size_changed.connect(func(s: Vector2i) -> void:
		view.size = s
		picture.size = s)
	add_child(capture)
	_run()


func _run() -> void:
	var idle_ms := await _frame_time(IDLE_SECONDS)
	capture.start()
	await _check_pixels(float(_args.get("seconds", "6")))
	if _args.has("expect-end") and (capture.is_capturing() or capture.pid != 0):
		_error("capturing an ended process", capture.status)
	var rx := capture.receiver
	var received_before: int = rx.get_frames_received()
	var capture_ms := await _frame_time(TIMING_SECONDS)
	_latencies.sort()
	var n := _latencies.size()
	var result := {
		passed = _samples >= 10 and _errors.is_empty(),
		samples = _samples,
		errors = _errors,
		first_errors = _first_errors,
		sizes = _sizes.keys(),
		path = rx.get_path_name(),
		status = capture.status,
		app_frames = _last_number - _first_number,
		captured_fps = snappedf((rx.get_frames_received() - received_before) / TIMING_SECONDS, 0.1),
		skipped = rx.get_sender_skipped_frames(),
		latency_ms_median = _latencies[n / 2] if n else -1.0,
		latency_ms_p95 = _latencies[n * 95 / 100] if n else -1.0,
		hook_us = snappedf(rx.get_sender_hook_usec(), 0.01),
		receive_us = snappedf(rx.get_avg_switch_usec(), 0.1),
		godot_frame_ms_idle = snappedf(idle_ms, 0.001),
		godot_frame_ms_capturing = snappedf(capture_ms, 0.001),
	}
	print("RESULT ", JSON.stringify(result))
	if _args.has("result"):
		var f := FileAccess.open(_args["result"], FileAccess.WRITE)
		f.store_string(JSON.stringify(result, "\t"))
		f.close()
	capture.stop()
	get_tree().quit(0 if result.passed else 1)


func _frame_time(seconds: float) -> float:
	var start := Time.get_ticks_usec()
	var frames := 0
	while Time.get_ticks_usec() - start < seconds * 1e6:
		await get_tree().process_frame
		frames += 1
	return (Time.get_ticks_usec() - start) / 1000.0 / frames


func _check_pixels(seconds: float) -> void:
	var start := Time.get_ticks_msec()
	var restarts := int(_args.get("restarts", "0"))
	var next_restart := seconds / (restarts + 1)
	var last_received := 0
	while Time.get_ticks_msec() - start < seconds * 1000.0:
		var elapsed := (Time.get_ticks_msec() - start) / 1000.0
		if restarts > 0 and elapsed > next_restart:
			next_restart += seconds / (int(_args["restarts"]) + 1)
			restarts -= 1
			capture.stop()
			if capture.is_capturing():
				_error("still capturing after stop()")
			await get_tree().create_timer(0.3).timeout
			capture.start()
		await RenderingServer.frame_post_draw
		var drawn_at := Time.get_unix_time_from_system() * 1000.0
		var received: int = capture.receiver.get_frames_received()
		if received == last_received or not capture.is_capturing() or view.size != capture.receiver.get_sender_size():
			continue
		last_received = received
		var image := view.get_texture().get_image()
		if image.get_size() != capture.receiver.get_sender_size():
			continue
		_samples += 1
		_sizes["%dx%d" % [image.get_width(), image.get_height()]] = true
		if _args.get("pattern", "d3d9") == "d3d11":
			_check_d3d11(image)
		else:
			_check_d3d9(image, drawn_at)


func _error(what: String, detail := "") -> void:
	_errors[what] = _errors.get(what, 0) + 1
	if _first_errors.size() < 8:
		_first_errors.append("sample %d: %s %s" % [_samples, what, detail])


func _expect(image: Image, x: int, y: int, want: Color, what: String) -> void:
	var c := image.get_pixel(x, y)
	if absf(c.r - want.r) > _tolerance or absf(c.g - want.g) > _tolerance or absf(c.b - want.b) > _tolerance:
		_error(what, "at %d,%d: %s, expected %s" % [x, y, c.to_html(), want.to_html()])
	if c.a < 1.0:
		_error("alpha", "at %d,%d: %s" % [x, y, c.to_html()])


func _number(image: Image, y: int) -> int:
	var value := 0
	for i in BITS:
		if image.get_pixel(i * CELL + CELL / 2, y + CELL / 2).g > 0.5:
			value |= 1 << i
	return value


func _check_d3d9(image: Image, drawn_at: float) -> void:
	var w := image.get_width()
	var h := image.get_height()
	var frame := _number(image, 0)
	var time := _number(image, CELL)
	if frame != _number(image, h - 2 * CELL) or time != _number(image, h - CELL):
		_error("torn", "top %d, bottom %d" % [frame, _number(image, h - 2 * CELL)])
		return
	_expect(image, CELL, 3 * CELL, Color.RED, "top left corner")
	_expect(image, w - CELL, 3 * CELL, Color.GREEN, "top right corner")
	_expect(image, CELL, h - 3 * CELL, Color.BLUE, "bottom left corner")
	_expect(image, w - CELL, h - 3 * CELL, Color.WHITE, "bottom right corner")
	var bar := frame * 8 % w
	if bar + 16 <= w:
		_expect(image, bar + 8, h / 2, Color.YELLOW, "bar")
	for k in [1, 3, 5, 7]:
		var x: int = w * k / 8
		if x < bar - 1 or x > bar + 17:
			_expect(image, x, h / 2 + k, BACKGROUND, "background")
	if frame < _last_number:
		_error("older frame", "%d after %d" % [frame, _last_number])
	if _first_number < 0:
		_first_number = frame
	_last_number = frame
	var age := fposmod(drawn_at - time, TIME_RANGE)
	_latencies.append(snappedf(age, 0.01))


func _check_d3d11(image: Image) -> void:
	var white := 0
	var background := 0
	var y := image.get_height() / 2
	for x in image.get_width():
		for dy in range(-400, 401, 80):
			var c := image.get_pixel(x, y + dy)
			if c.r > 0.99 and c.g > 0.99 and c.b > 0.99:
				white += 1
			elif absf(c.r - 0.05) < 0.01 and absf(c.g - 0.05) < 0.01 and absf(c.b - 0.1) < 0.01:
				background += 1
	if white == 0 or background == 0:
		_error("picture", "white %d, background %d" % [white, background])
