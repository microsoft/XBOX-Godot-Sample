extends Node


func _ready() -> void:
	var requested: PackedStringArray = OS.get_cmdline_user_args()
	if requested.is_empty():
		push_error("[package-load] No extension paths supplied.")
		get_tree().quit(2)
		return

	var failed: bool = false
	for extension_path in requested:
		if GDExtensionManager.is_extension_loaded(extension_path):
			print("[package-load] OK loaded: ", extension_path)
		else:
			push_error("[package-load] Extension not loaded: " + extension_path)
			failed = true
	get_tree().quit(1 if failed else 0)
