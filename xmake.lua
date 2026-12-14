--[[
 * @file xmake.lua
 * @author Xein
 * @date 12 Dec 2026
]]

set_project("toast-crash")
set_xmakever("3.0.0")
add_rules("mode.debug", "mode.releasedbg", "mode.release")

includes(path.join(os.getenv("TOAST_SDK"), "xmake"))

if is_plat("windows") then
	target("crash_reporter", function()
		set_kind("phony")
		on_build(function(target)
			local output = path.join(target:targetdir(), "crash_reporter")
			os.mkdir(output)
			cprint("${dim}[dotnet] publishing crash_reporter (single file, always Release)")
			os.tryrm(output)
			os.mkdir(output)
			os.vrunv("dotnet", {
				"publish", "reporter/crash_reporter.csproj",
				"-c", "Release",
				"-o", output,
				"--nologo", "-v", "q", "-consoleloggerparameters:NoSummary",
			})
			for _, pdb in ipairs(os.files(path.join(output, "*.pdb"))) do
				os.rm(pdb)
			end
		end)
	end)
end

target("crash", function()
	add_rules("toast.extension")
	add_files("src/**.cpp")

	if is_plat("windows") then
		add_deps("crash_reporter")
		add_syslinks("user32")

		after_install(function(target)
			import("core.project.config")
			local reporter = path.join(target:targetdir(), "crash_reporter")
			if not os.isdir(reporter) then
				os.raise("crash_reporter was not built: %s", reporter)
			end
			local destinations = { path.join(target:installdir(), "build") }
			local project_bin = config.get("toast_bin")
			if project_bin and #project_bin > 0 then
				table.insert(destinations, path.join(project_bin, "crash_reporter"))
			end
			-- waiting reporter runs from the install folder so files are busy
			for _, destination in ipairs(destinations) do
				for _, file in ipairs(os.files(path.join(reporter, "**"))) do
					local target_file = path.join(destination, path.relative(file, reporter))
					if not os.isfile(target_file) or hash.sha256(file) ~= hash.sha256(target_file) then
						os.mkdir(path.directory(target_file))
						try {
							function() os.cp(file, target_file) end,
							catch {
								function() wprint("crash_reporter: %s is in use, close the running reporter and build again", target_file) end
							}
						}
					end
				end
			end
		end)
	end
end)
