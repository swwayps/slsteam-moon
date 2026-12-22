// Unit tests for bounded, synchronous on-demand pattern-refresh fallback.
//   make test-pattern-ondemand
#include "pattern_refresh_ondemand.hpp"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace
{
int g_failures = 0;

void check(bool condition, const char* label)
{
	std::printf("%s: %s\n", condition ? "ok" : "FAIL", label);
	if (!condition)
		++g_failures;
}

std::string slurp(const std::filesystem::path& path)
{
	std::ifstream in(path, std::ios::binary);
	std::ostringstream ss;
	ss << in.rdbuf();
	return ss.str();
}

void writeScript(const std::filesystem::path& path, const std::string& body, mode_t mode)
{
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	out << body;
	out.close();
	chmod(path.c_str(), mode);
}

int countLines(const std::string& text)
{
	int count = 0;
	for (char c : text)
	{
		if (c == '\n')
			++count;
	}
	return count;
}
} // namespace

int main()
{
	namespace fs = std::filesystem;
	namespace OnDemand = PatternRefreshOnDemand;

	char tmpTemplate[] = "/tmp/test_pattern_ondemand_XXXXXX";
	char* tmpRootCStr = mkdtemp(tmpTemplate);
	if (!tmpRootCStr)
	{
		std::perror("mkdtemp");
		return 2;
	}
	const fs::path tmpRoot(tmpRootCStr);
	chmod(tmpRoot.c_str(), 0700);

	// --- 1. Path derivation & HostExec command construction ---
	check(OnDemand::deriveSteamRoot("/opt/Steam/steamrt64/steamclient.so") == fs::path("/opt/Steam"),
	      "deriveSteamRoot strips /steamrt64/steamclient.so");
	check(OnDemand::deriveSteamRoot("/opt/Steam/ubuntu12_32/steamclient.so") == fs::path("/opt/Steam"),
	      "deriveSteamRoot strips /ubuntu12_32/steamclient.so");
	check(OnDemand::deriveSteamRoot("/opt/Steam/steamrt64/steamui.so") == fs::path("/opt/Steam"),
	      "deriveSteamRoot strips /steamrt64/steamui.so");
	check(!OnDemand::deriveSteamRoot("/tmp/test_local_catalog").has_value(),
	      "deriveSteamRoot rejects non-Steam module path");
	check(!OnDemand::deriveSteamRoot("steamrt64/steamclient.so").has_value(),
	      "deriveSteamRoot rejects relative path");

	const auto pvCmd = OnDemand::buildCommand(
		"com.steampowered.PressureVessel.LaunchAlongsideSteam.Instance42",
		"/opt/SLSsteam/pattern-refresh",
		"/opt/Steam",
		"/opt/cfg"
	);
	const std::vector<std::string> expectedPvCmd = {
		HostExec::kLaunchClient,
		"--bus-name=com.steampowered.PressureVessel.LaunchAlongsideSteam.Instance42",
		"--unset-env=LD_AUDIT",
		"--unset-env=LD_PRELOAD",
		"--unset-env=LD_LIBRARY_PATH",
		"--unset-env=LD_ORIGIN_PATH",
		"--",
		"/opt/SLSsteam/pattern-refresh",
		"--steam-root", "/opt/Steam",
		"--config-root", "/opt/cfg",
	};
	check(pvCmd == expectedPvCmd,
	      "pressure-vessel command routes through steam-runtime-launch-client and unsets LD_*");

	// --- 2. Cache hit skips helper completely ---
	const fs::path binDir = tmpRoot / "bin";
	const fs::path steamRoot = tmpRoot / "Steam";
	const fs::path cfgRoot = tmpRoot / "cfg";
	fs::create_directories(binDir);
	fs::create_directories(steamRoot / "steamrt64");
	fs::create_directories(cfgRoot);
	chmod(binDir.c_str(), 0700);

	const fs::path countFile = tmpRoot / "runs.txt";
	const fs::path argsFile = tmpRoot / "args.txt";
	const fs::path envFile = tmpRoot / "env.txt";
	const fs::path goodHelper = binDir / "pattern-refresh";

	writeScript(
		goodHelper,
		"#!/bin/sh\n"
		"printf 'run\\n' >> '" + countFile.string() + "'\n"
		"printf '%s\\n' \"$@\" > '" + argsFile.string() + "'\n"
		"{\n"
		"  printf 'LD_AUDIT=%s\\n' \"${LD_AUDIT-UNSET}\"\n"
		"  printf 'LD_PRELOAD=%s\\n' \"${LD_PRELOAD-UNSET}\"\n"
		"  printf 'LD_LIBRARY_PATH=%s\\n' \"${LD_LIBRARY_PATH-UNSET}\"\n"
		"  printf 'LD_ORIGIN_PATH=%s\\n' \"${LD_ORIGIN_PATH-UNSET}\"\n"
		"  printf 'HOME=%s\\n' \"${HOME-UNSET}\"\n"
		"  printf 'XDG_CONFIG_HOME=%s\\n' \"${XDG_CONFIG_HOME-UNSET}\"\n"
		"  printf 'SSL_CERT_FILE=%s\\n' \"${SSL_CERT_FILE-UNSET}\"\n"
		"} > '" + envFile.string() + "'\n"
		"mkdir -p '" + (cfgRoot / "SLSsteam" / "patterns" / "steamclient").string() + "' "
		"'" + (cfgRoot / "SLSsteam" / "patterns" / "steamui").string() + "'\n"
		"printf 'schema = 1\\n' > '" + (cfgRoot / "SLSsteam" / "patterns" / "steamclient" / "fresh.toml").string() + "'\n"
		"printf 'schema = 1\\n' > '" + (cfgRoot / "SLSsteam" / "patterns" / "steamui" / "fresh.toml").string() + "'\n"
		"exit 0\n",
		0700
	);

	OnDemand::Options opts;
	opts.steamModulePath = (steamRoot / "steamrt64" / "steamclient.so").string();
	opts.helperOverride = goodHelper;
	opts.configRootOverride = cfgRoot;
	opts.hostExecServiceOverride = std::string();

	bool reloadCalled = false;
	const auto hitResult = OnDemand::refreshIfMissed(
		{true, true, true, true},
		opts,
		[&](bool, bool) { reloadCalled = true; }
	);
	check(hitResult.status == OnDemand::Status::Skipped && !reloadCalled && !fs::exists(countFile),
	      "warm boot cache hit skips helper and reload completely");
	check(!OnDemand::needsRefresh({true, true, false, false}),
	      "unloaded steamui does not trigger refresh when steamclient hits");

	// --- 3. Cache miss runs helper once, strips LD_*, passes roots, reloads catalogs ---
	setenv("LD_AUDIT", "/tmp/fake_audit.so", 1);
	setenv("LD_PRELOAD", "/tmp/fake_preload.so", 1);
	setenv("LD_LIBRARY_PATH", "/tmp/fake_libs", 1);
	setenv("LD_ORIGIN_PATH", "/tmp/fake_origin", 1);
	setenv("HOME", tmpRoot.c_str(), 1);
	setenv("XDG_CONFIG_HOME", cfgRoot.c_str(), 1);
	setenv("SSL_CERT_FILE", "/etc/ssl/certs/ca-certificates.crt", 1);

	bool reloadedClient = false;
	bool reloadedUi = false;
	bool sawClientToml = false;
	bool sawUiToml = false;
	const auto missResult = OnDemand::refreshIfMissed(
		{true, false, true, false},
		opts,
		[&](bool clientMissed, bool uiMissed)
		{
			reloadedClient = clientMissed;
			reloadedUi = uiMissed;
			sawClientToml = fs::exists(cfgRoot / "SLSsteam" / "patterns" / "steamclient" / "fresh.toml");
			sawUiToml = fs::exists(cfgRoot / "SLSsteam" / "patterns" / "steamui" / "fresh.toml");
		}
	);
	check(missResult.status == OnDemand::Status::Exited && missResult.exitCode == 0,
	      "cache miss invokes helper and observes exit 0");
	check(countLines(slurp(countFile)) == 1,
	      "both-module cache miss invokes helper exactly once");
	check(reloadedClient && reloadedUi && sawClientToml && sawUiToml,
	      "reload callback runs after helper populates both catalogs");

	const std::string recordedArgs = slurp(argsFile);
	const std::string expectedArgs =
		"--steam-root\n" + steamRoot.string() + "\n--config-root\n" + cfgRoot.string() + "\n";
	check(recordedArgs == expectedArgs,
	      "helper receives expected --steam-root and --config-root arguments");

	const std::string recordedEnv = slurp(envFile);
	check(recordedEnv.find("LD_AUDIT=UNSET\n") != std::string::npos
	      && recordedEnv.find("LD_PRELOAD=UNSET\n") != std::string::npos
	      && recordedEnv.find("LD_LIBRARY_PATH=UNSET\n") != std::string::npos
	      && recordedEnv.find("LD_ORIGIN_PATH=UNSET\n") != std::string::npos,
	      "LD_AUDIT, LD_PRELOAD, LD_LIBRARY_PATH, LD_ORIGIN_PATH are stripped in child env");
	check(recordedEnv.find("HOME=" + tmpRoot.string() + "\n") != std::string::npos
	      && recordedEnv.find("XDG_CONFIG_HOME=" + cfgRoot.string() + "\n") != std::string::npos
	      && recordedEnv.find("SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt\n") != std::string::npos,
	      "HOME, XDG_CONFIG_HOME, SSL_CERT_FILE are preserved in child env");

	// --- 4. Timeout kills and reaps a hung helper promptly without zombies ---
	const fs::path hungPidFile = tmpRoot / "hung.pid";
	const fs::path hungHelper = binDir / "hung-refresh";
	writeScript(
		hungHelper,
		"#!/bin/sh\n"
		"trap '' TERM\n"
		"printf '%d\\n' \"$$\" > '" + hungPidFile.string() + "'\n"
		"sleep 60\n",
		0700
	);

	OnDemand::Options timeoutOpts = opts;
	timeoutOpts.helperOverride = hungHelper;
	timeoutOpts.timeout = std::chrono::milliseconds(200);

	const auto t0 = std::chrono::steady_clock::now();
	const auto timeoutResult = OnDemand::invoke(timeoutOpts);
	const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - t0
	).count();

	check(timeoutResult.status == OnDemand::Status::TimedOut,
	      "hung helper returns TimedOut");
	check(elapsedMs < 2000,
	      "timeout kills hung helper promptly");

	const std::string pidText = slurp(hungPidFile);
	const pid_t hungPid = static_cast<pid_t>(std::atoi(pidText.c_str()));
	int reapStatus = 0;
	const bool noZombie = hungPid > 0
	    && kill(hungPid, 0) == -1 && errno == ESRCH
	    && waitpid(hungPid, &reapStatus, WNOHANG) == -1 && errno == ECHILD;
	check(noZombie,
	      "hung helper is killed and reaped with no zombie left behind");

	// --- 5. Untrusted / symlink / group-writable / missing helpers fail closed ---
	const fs::path markerFile = tmpRoot / "should_not_exist";
	const fs::path targetHelper = binDir / "target-helper";
	writeScript(
		targetHelper,
		"#!/bin/sh\n"
		"printf 'ran\\n' > '" + markerFile.string() + "'\n",
		0700
	);

	// Symlink helper
	const fs::path symlinkHelper = binDir / "symlink-refresh";
	fs::create_symlink(targetHelper, symlinkHelper);
	OnDemand::Options untrustedOpts = opts;
	untrustedOpts.helperOverride = symlinkHelper;
	const auto symRes = OnDemand::invoke(untrustedOpts);
	check(symRes.status == OnDemand::Status::Skipped && !fs::exists(markerFile),
	      "symlink helper fails closed without executing");

	// Group-writable helper
	const fs::path groupWritableHelper = binDir / "gw-refresh";
	writeScript(groupWritableHelper, "#!/bin/sh\nprintf 'ran\\n' > '" + markerFile.string() + "'\n", 0770);
	untrustedOpts.helperOverride = groupWritableHelper;
	const auto gwRes = OnDemand::invoke(untrustedOpts);
	check(gwRes.status == OnDemand::Status::Skipped && !fs::exists(markerFile),
	      "group-writable helper fails closed without executing");

	// World-writable helper
	const fs::path worldWritableHelper = binDir / "ww-refresh";
	writeScript(worldWritableHelper, "#!/bin/sh\nprintf 'ran\\n' > '" + markerFile.string() + "'\n", 0707);
	untrustedOpts.helperOverride = worldWritableHelper;
	const auto wwRes = OnDemand::invoke(untrustedOpts);
	check(wwRes.status == OnDemand::Status::Skipped && !fs::exists(markerFile),
	      "world-writable helper fails closed without executing");

	// Non-executable helper
	const fs::path nonExecHelper = binDir / "noexec-refresh";
	writeScript(nonExecHelper, "#!/bin/sh\nprintf 'ran\\n' > '" + markerFile.string() + "'\n", 0600);
	untrustedOpts.helperOverride = nonExecHelper;
	const auto noExecRes = OnDemand::invoke(untrustedOpts);
	check(noExecRes.status == OnDemand::Status::Skipped && !fs::exists(markerFile),
	      "non-executable helper fails closed without executing");

	// Group-writable parent directory
	const fs::path badDir = tmpRoot / "bad_dir";
	fs::create_directories(badDir);
	chmod(badDir.c_str(), 0770);
	const fs::path badDirHelper = badDir / "pattern-refresh";
	writeScript(badDirHelper, "#!/bin/sh\nprintf 'ran\\n' > '" + markerFile.string() + "'\n", 0700);
	untrustedOpts.helperOverride = badDirHelper;
	const auto badDirRes = OnDemand::invoke(untrustedOpts);
	check(badDirRes.status == OnDemand::Status::Skipped && !fs::exists(markerFile),
	      "helper in group-writable directory fails closed without executing");

	// Missing helper
	untrustedOpts.helperOverride = binDir / "does-not-exist";
	const auto missingRes = OnDemand::invoke(untrustedOpts);
	check(missingRes.status == OnDemand::Status::Skipped && !fs::exists(markerFile),
	      "missing helper fails closed cleanly");

	std::error_code cleanupErr;
	fs::remove_all(tmpRoot, cleanupErr);

	std::printf("%d failure(s)\n", g_failures);
	return g_failures ? 1 : 0;
}
