/**
 * @file Program.cs
 * @author Xein
 * @date 28 Nov 2026
 */

using Avalonia;

namespace crash_reporter;

internal static class Program {
	[STAThread]
	public static int Main(string[] args) {
		var crash = CrashArgs.Parse(args);
		if (crash is null) {
			Console.Error.WriteLine(
				"usage: crash_reporter --pid <pid> --tid <tid> --pointers <address> --message <address> --kind <kind> [--dump-dir <dir>]\n" +
				"       crash_reporter --pid <pid> --handoff <address>\n" +
				"Launched by the crash handler of the Toast Crash extension (src/crash/crash_handler_win32.cpp), not by hand"
			);
			return 2;
		}

		// resume the crashed process on any exit so it does not stay frozen
		using var target = CrashTarget.Open(crash);
		AppDomain.CurrentDomain.UnhandledException += (_, _) => target.Dispose();

		App.Target = target;
		return BuildAvaloniaApp().StartWithClassicDesktopLifetime(args);
	}

	public static AppBuilder BuildAvaloniaApp() {
		return AppBuilder.Configure<App>()
			.UsePlatformDetect()
			.WithInterFont()
			.LogToTrace();
	}
}
