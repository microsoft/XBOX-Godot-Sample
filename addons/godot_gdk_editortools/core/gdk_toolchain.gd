@tool
extends RefCounted
## Discovers GDK tool paths and executes external processes.
##
## Resolution order for the GDK bin directory:
##   1. GDK_BIN environment variable
##   2. Default install path: C:\Program Files (x86)\Microsoft GDK\bin

const _DEFAULT_GDK_BIN := "C:/Program Files (x86)/Microsoft GDK/bin"
const _GDK_ROOT := "C:/Program Files (x86)/Microsoft GDK"
const _GDK_FAMILY := "2510"

var _bin_dir: String = ""
var _makepkg_path: String = ""
var _game_config_editor_path: String = ""
var _sandbox_path: String = ""
var _dev_account_path: String = ""
var _gdk_version: String = ""
var _is_available: bool = false

func _init() -> void:
	_detect_gdk()


# ── Public API ──────────────────────────────────────────────────────────────

func is_gdk_available() -> bool:
	return _is_available

func get_makepkg_path() -> String:
	return _makepkg_path

func get_game_config_editor_path() -> String:
	return _game_config_editor_path

func get_sandbox_path() -> String:
	return _sandbox_path

func get_dev_account_path() -> String:
	return _dev_account_path

func get_gdk_version() -> String:
	return _gdk_version

func get_bin_dir() -> String:
	return _bin_dir


## Runs an executable synchronously and returns a dictionary:
##   { "exit_code": int, "stdout": String, "stderr": String }
func execute_tool(exe_path: String, args: PackedStringArray) -> Dictionary:
	if not FileAccess.file_exists(exe_path):
		return { "exit_code": -1, "stdout": "", "stderr": "Tool not found: " + exe_path }

	var pipes: Dictionary = OS.execute_with_pipe(exe_path, args, false)
	if pipes.is_empty():
		return { "exit_code": -1, "stdout": "", "stderr": "Failed to execute tool: " + exe_path }

	var pid: int = int(pipes.get("pid", -1))
	var stdout_pipe: FileAccess = pipes.get("stdio", null) as FileAccess
	var stderr_pipe: FileAccess = pipes.get("stderr", null) as FileAccess
	var stdout_text: String = ""
	var stderr_text: String = ""

	while pid >= 0 and OS.is_process_running(pid):
		stdout_text += _drain_pipe_text(stdout_pipe)
		stderr_text += _drain_pipe_text(stderr_pipe)
		OS.delay_msec(10)
	stdout_text += _drain_pipe_text(stdout_pipe)
	stderr_text += _drain_pipe_text(stderr_pipe)

	var exit_code: int = OS.get_process_exit_code(pid) if pid >= 0 else -1
	if stdout_pipe != null:
		stdout_pipe.close()
	if stderr_pipe != null:
		stderr_pipe.close()

	return {
		"exit_code": exit_code,
		"stdout": stdout_text,
		"stderr": stderr_text
	}


static func _drain_pipe_text(pipe: FileAccess) -> String:
	if pipe == null or not pipe.is_open():
		return ""
	var bytes: PackedByteArray = PackedByteArray()
	while true:
		var chunk: PackedByteArray = pipe.get_buffer(4096)
		if chunk.is_empty():
			break
		bytes.append_array(chunk)
	return bytes.get_string_from_utf8()


## Launches an executable as a detached process (fire-and-forget).
## Returns the PID, or -1 on failure.
func launch_detached(exe_path: String, args: PackedStringArray) -> int:
	if not FileAccess.file_exists(exe_path):
		push_error("[GDK Editor Tools] Tool not found: " + exe_path)
		return -1
	return OS.create_process(exe_path, args)


# ── Private ─────────────────────────────────────────────────────────────────

## Detects the newest installed edition in this branch's GDK family, then
## resolves the tool bin directory from GDK_BIN or the default path.
func _detect_gdk() -> void:
	_gdk_version = ""
	if DirAccess.dir_exists_absolute(_GDK_ROOT):
		var installed_editions := DirAccess.get_directories_at(_GDK_ROOT)
		_gdk_version = _select_latest_family_edition(PackedStringArray(installed_editions), _GDK_FAMILY)

	# 1. Check GDK_BIN env var (user override)
	var env_bin: String = OS.get_environment("GDK_BIN")
	if env_bin != "" and DirAccess.dir_exists_absolute(env_bin):
		_try_bin_dir(env_bin)
		if _is_available:
			return

	# 2. Default install path
	_try_bin_dir(_DEFAULT_GDK_BIN)


static func _select_latest_family_edition(editions: PackedStringArray, family: String) -> String:
	var latest := ""
	for edition in editions:
		if edition.length() != 6 or not edition.is_valid_int() or not edition.begins_with(family):
			continue
		if edition > latest:
			latest = edition
	return latest

## Validates a bin directory by checking for required tools (makepkg, GameConfigEditor)
## and optional tools (XblPCSandbox, XblDevAccount). Sets paths and _is_available.
func _try_bin_dir(dir: String) -> void:
	var makepkg: String = dir.path_join("makepkg.exe")
	var config_editor: String = dir.path_join("GameConfigEditor.exe")
	var sandbox: String = dir.path_join("XblPCSandbox.exe")

	if FileAccess.file_exists(makepkg) and FileAccess.file_exists(config_editor):
		_bin_dir = dir
		_makepkg_path = makepkg
		_game_config_editor_path = config_editor
		if FileAccess.file_exists(sandbox):
			_sandbox_path = sandbox
		var dev_account: String = dir.path_join("XblDevAccount.exe")
		if FileAccess.file_exists(dev_account):
			_dev_account_path = dev_account
		_is_available = true
		print("[GDK Editor Tools] GDK tools found at: ", dir)
	else:
		if not FileAccess.file_exists(makepkg):
			push_warning("[GDK Editor Tools] makepkg.exe not found in: " + dir)
		if not FileAccess.file_exists(config_editor):
			push_warning("[GDK Editor Tools] GameConfigEditor.exe not found in: " + dir)
