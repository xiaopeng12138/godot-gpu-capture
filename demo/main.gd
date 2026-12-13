extends Node3D
## GPU Capture demo: shows another running application on a screen in front of you.
##
## Runs in OpenXR when a headset is available, otherwise as a desktop 3D view.
## Pick the application in the inspector (ProcessCapture.target) or on the command line,
## after `--`:
##   --target=<exe>          executable to capture (default: the bundled test app)
##   --window=<text>         capture the app whose window title contains this text instead
##   --fps-limit=<n>         cap the captured app at n fps while captured (default 0 = off)
##   --continuous            desktop: redraw every frame instead of only on new captured frames
##   --screenshot=<path>     save a screenshot after --screenshot-delay seconds (default 8)
##   --quit-after=<s>        quit after this many seconds (automated runs)
##   --log=<path>            append the once-a-second stats lines to this file

const MAX_SCREEN_WIDTH_M := 2.4
const MAX_SCREEN_HEIGHT_M := 1.8
const EYE_HEIGHT_M := 1.6

@onready var capture: ProcessCapture = $ProcessCapture
@onready var screen: MeshInstance3D = $Screen
@onready var hud: Label3D = $HUD

var _args := {}
var _elapsed := 0.0
var _stat_timer := 0.0
var _draws := 0
var _last_frames := 0
var _log_file: FileAccess
var _screenshot_done := false


func _ready() -> void:
	for a in OS.get_cmdline_user_args():
		if a.begins_with("--"):
			var kv := a.substr(2).split("=", true, 1)
			_args[kv[0]] = kv[1] if kv.size() > 1 else "true"
	if _args.has("log"):
		var p: String = _args["log"]
		_log_file = FileAccess.open(p, FileAccess.READ_WRITE if FileAccess.file_exists(p) else FileAccess.WRITE)
		if _log_file:
			_log_file.seek_end()

	var xr := XRServer.find_interface("OpenXR")
	if xr and xr.is_initialized():
		get_viewport().use_xr = true
		$XROrigin3D/XRCamera3D.current = true
		capture.draw_only_on_new_frames = false # the XR runtime paces rendering
	else:
		$XROrigin3D.queue_free()
		$Camera3D.look_at(screen.global_position, Vector3.UP)
		capture.draw_only_on_new_frames = not _args.has("continuous")

	if _args.has("window"):
		capture.target_mode = ProcessCapture.TargetMode.WINDOW_TITLE
		capture.target = _args["window"]
	elif _args.has("target"):
		capture.target = _args["target"]
	capture.target_fps_limit = int(_args.get("fps-limit", "0"))
	capture.frame_size_changed.connect(_fit_screen)
	capture.capture_started.connect(func(pid): _log("capturing pid %d" % pid))
	capture.capture_stopped.connect(func(pid): _log("stopped capturing pid %d" % pid))
	capture.frame_received.connect(func(): _draws += 1)
	_log("demo started: renderer=%s/%s xr=%s target=%s" % [
		ProjectSettings.get_setting("rendering/renderer/rendering_method"),
		RenderingServer.get_current_rendering_driver_name(), get_viewport().use_xr, capture.target])


func _fit_screen(size: Vector2i) -> void:
	if size.x <= 0 or size.y <= 0:
		return
	var aspect := float(size.y) / float(size.x)
	var s := Vector2(MAX_SCREEN_WIDTH_M, MAX_SCREEN_WIDTH_M * aspect)
	if s.y > MAX_SCREEN_HEIGHT_M:
		s = Vector2(MAX_SCREEN_HEIGHT_M / aspect, MAX_SCREEN_HEIGHT_M)
	(screen.mesh as QuadMesh).size = s
	screen.position.y = max(EYE_HEIGHT_M, s.y / 2.0 + 0.3)
	_log("frame size %dx%d -> screen %.2f m x %.2f m" % [size.x, size.y, s.x, s.y])


func _process(delta: float) -> void:
	_elapsed += delta
	_stat_timer += delta
	if _stat_timer >= 1.0:
		var rx := capture.receiver
		var frames: int = rx.get_frames_received()
		var fps := (frames - _last_frames) / _stat_timer
		_last_frames = frames
		_stat_timer = 0.0
		var sz := capture.get_frame_size()
		var line := "%s | %s | %dx%d | captured frames shown/s %.0f | receive CPU %.1f us/frame | hook CPU %.1f us/frame" % [
			capture.status, rx.get_path_name() if capture.is_capturing() else "-", sz.x, sz.y, fps,
			rx.get_avg_switch_usec(), rx.get_sender_hook_usec()]
		hud.text = line.replace(" | ", "\n")
		_log(line)

	if _args.has("screenshot") and not _screenshot_done and _elapsed >= float(_args.get("screenshot-delay", "8")):
		_screenshot_done = true
		var err := get_viewport().get_texture().get_image().save_png(_args["screenshot"])
		_log("screenshot saved to %s (err=%d)" % [_args["screenshot"], err])
	if _args.has("quit-after") and _elapsed >= float(_args["quit-after"]):
		capture.stop()
		_log("quit: " + capture.status)
		get_tree().quit()


func _log(msg: String) -> void:
	var line := "%s  %s" % [Time.get_datetime_string_from_system(false, true), msg]
	print(line)
	if _log_file:
		_log_file.store_line(line)
		_log_file.flush()
