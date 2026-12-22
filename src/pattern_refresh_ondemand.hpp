#pragma once
// Bounded, synchronous on-demand pattern-refresh fallback for SLSsteam.so.
//
// When Steam self-updates (exit 42), it restarts itself inside steam.sh without
// re-running our outer launcher wrapper, so the new steamclient.so / steamui.so
// can hit a catalog cache miss on the first boot.  When loadActiveCatalogs()
// observes a miss for either loaded module, this helper runs pattern-refresh at
// most once synchronously with a sanitized environment and hard deadline, then
// lets the caller retry loadCatalog().  Warm boots (cache hits) never touch
// this path.

#include "hostexec.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace PatternRefreshOnDemand
{
	inline constexpr std::chrono::milliseconds kDefaultTimeout{12000};
	inline constexpr std::chrono::milliseconds kPollInterval{20};
	inline constexpr std::chrono::milliseconds kHostExecTermGrace{300};

	enum class Status
	{
		Skipped,
		Exited,
		Reaped,
		Signaled,
		TimedOut,
		SpawnFailed,
	};

	struct Result
	{
		Status status = Status::Skipped;
		int exitCode = -1;
		int termSignal = 0;
		std::string reason;
	};

	struct Options
	{
		std::string steamModulePath;
		std::string fallbackModulePath;
		std::optional<std::filesystem::path> helperOverride;
		std::optional<std::filesystem::path> configRootOverride;
		std::optional<std::string> hostExecServiceOverride;
		std::chrono::milliseconds timeout = kDefaultTimeout;
	};

	// True when `entry` ("KEY=VALUE") names a dynamic-linker variable that must
	// not leak into pattern-refresh or steam-runtime-launch-client.
	inline bool isStrippedEnvVar(std::string_view entry) noexcept
	{
		return entry.starts_with("LD_AUDIT=")
		    || entry.starts_with("LD_PRELOAD=")
		    || entry.starts_with("LD_LIBRARY_PATH=")
		    || entry.starts_with("LD_ORIGIN_PATH=");
	}

	// Copy `rawEnviron` while stripping LD_AUDIT, LD_PRELOAD, LD_LIBRARY_PATH,
	// and LD_ORIGIN_PATH.  Preserves HOME, XDG_CONFIG_HOME, PATH, TLS CA vars,
	// proxy vars, and DBUS_SESSION_BUS_ADDRESS.
	inline std::vector<std::string> buildSanitizedEnv(char* const* rawEnviron)
	{
		std::vector<std::string> out;
		if (rawEnviron == nullptr)
			return out;
		for (char* const* entry = rawEnviron; *entry != nullptr; ++entry)
		{
			const std::string_view value(*entry);
			if (isStrippedEnvVar(value))
				continue;
			out.emplace_back(value);
		}
		return out;
	}

	// Derive Steam root from `<steamRoot>/steamrt64/steamclient.so` (or
	// `ubuntu12_32` / `steamui.so`).
	inline std::optional<std::filesystem::path> deriveSteamRoot(std::string_view modulePath)
	{
		if (modulePath.empty())
			return std::nullopt;
		const std::filesystem::path path(modulePath);
		if (!path.is_absolute())
			return std::nullopt;
		const auto fileName = path.filename();
		if (fileName != "steamclient.so" && fileName != "steamui.so")
			return std::nullopt;
		const auto archDir = path.parent_path();
		const auto archName = archDir.filename();
		if (archName != "steamrt64" && archName != "ubuntu12_32")
			return std::nullopt;
		const auto steamRoot = archDir.parent_path();
		if (steamRoot.empty() || !steamRoot.is_absolute())
			return std::nullopt;
		return steamRoot;
	}

	inline std::optional<std::filesystem::path> deriveConfigRoot(
		const char* xdgConfigHome,
		const char* home
	)
	{
		if (xdgConfigHome != nullptr && xdgConfigHome[0] != '\0')
		{
			std::filesystem::path root(xdgConfigHome);
			if (root.is_absolute())
				return root;
			return std::nullopt;
		}
		if (home != nullptr && home[0] != '\0')
		{
			std::filesystem::path root(home);
			if (root.is_absolute())
				return root / ".config";
		}
		return std::nullopt;
	}

	// Trust hygiene: helper must be an absolute path to a regular, executable
	// file (not a symlink) owned by `euid` without group/other write bits,
	// inside a non-symlink directory owned by `euid` without group/other write
	// bits.
	inline bool isTrustedHelperFile(
		const std::filesystem::path& helperPath,
		uid_t euid,
		std::string* reasonOut = nullptr
	)
	{
		if (helperPath.empty() || !helperPath.is_absolute())
		{
			if (reasonOut) *reasonOut = "helper path is not absolute";
			return false;
		}
		for (const auto& part : helperPath)
		{
			if (part == "..")
			{
				if (reasonOut) *reasonOut = "helper path contains parent traversal";
				return false;
			}
		}

		struct stat fileStat {};
		if (lstat(helperPath.c_str(), &fileStat) != 0)
		{
			if (reasonOut) *reasonOut = (errno == ENOENT) ? "helper not found" : "helper stat failed";
			return false;
		}
		if (!S_ISREG(fileStat.st_mode))
		{
			if (reasonOut) *reasonOut = "helper is not a regular file";
			return false;
		}
		if (fileStat.st_uid != euid)
		{
			if (reasonOut) *reasonOut = "helper is not owned by current user";
			return false;
		}
		if ((fileStat.st_mode & (S_IWGRP | S_IWOTH)) != 0)
		{
			if (reasonOut) *reasonOut = "helper is writable by group or others";
			return false;
		}
		if ((fileStat.st_mode & S_IXUSR) == 0 || access(helperPath.c_str(), X_OK) != 0)
		{
			if (reasonOut) *reasonOut = "helper is not executable";
			return false;
		}

		const auto parentDir = helperPath.parent_path();
		struct stat dirStat {};
		if (parentDir.empty() || lstat(parentDir.c_str(), &dirStat) != 0)
		{
			if (reasonOut) *reasonOut = "helper parent directory unreadable";
			return false;
		}
		if (!S_ISDIR(dirStat.st_mode))
		{
			if (reasonOut) *reasonOut = "helper parent is not a directory";
			return false;
		}
		if (dirStat.st_uid != euid)
		{
			if (reasonOut) *reasonOut = "helper parent directory is not owned by current user";
			return false;
		}
		if ((dirStat.st_mode & (S_IWGRP | S_IWOTH)) != 0)
		{
			if (reasonOut) *reasonOut = "helper parent directory is writable by group or others";
			return false;
		}
		return true;
	}

	inline std::optional<std::filesystem::path> siblingHelperPath(const void* symbolAddress)
	{
		Dl_info info {};
		if (dladdr(symbolAddress, &info) == 0 || info.dli_fname == nullptr || info.dli_fname[0] != '/')
			return std::nullopt;
		const std::filesystem::path modulePath(info.dli_fname);
		const auto dir = modulePath.parent_path();
		if (dir.empty())
			return std::nullopt;
		return dir / "pattern-refresh";
	}

	inline std::optional<std::filesystem::path> findTrustedHelper(
		const std::optional<std::filesystem::path>& helperOverride,
		const void* symbolAddress,
		const char* home,
		std::string* reasonOut = nullptr
	)
	{
		const uid_t euid = geteuid();
		if (helperOverride)
		{
			if (isTrustedHelperFile(*helperOverride, euid, reasonOut))
				return *helperOverride;
			return std::nullopt;
		}

		std::string lastReason = "helper not found";
		auto tryCandidate = [&](const std::filesystem::path& candidate, bool* existedOut)
			-> std::optional<std::filesystem::path>
		{
			struct stat probe {};
			const bool exists = (lstat(candidate.c_str(), &probe) == 0);
			if (existedOut) *existedOut = exists;
			if (!exists)
				return std::nullopt;
			std::string why;
			if (isTrustedHelperFile(candidate, euid, &why))
				return candidate;
			lastReason = std::move(why);
			return std::nullopt;
		};

		if (const auto sibling = siblingHelperPath(symbolAddress))
		{
			bool existed = false;
			if (auto found = tryCandidate(*sibling, &existed))
				return found;
			if (existed)
			{
				// Fail closed if the sibling helper next to SLSsteam.so exists
				// but fails trust validation rather than silently falling back.
				if (reasonOut) *reasonOut = lastReason;
				return std::nullopt;
			}
		}

		if (home != nullptr && home[0] == '/')
		{
			const std::filesystem::path fallback =
				std::filesystem::path(home) / ".local" / "share" / "SLSsteam" / "pattern-refresh";
			if (auto found = tryCandidate(fallback, nullptr))
				return found;
		}

		if (reasonOut) *reasonOut = lastReason;
		return std::nullopt;
	}

	inline std::vector<std::string> buildCommand(
		const std::string& hostExecService,
		const std::filesystem::path& helperPath,
		const std::filesystem::path& steamRoot,
		const std::filesystem::path& configRoot
	)
	{
		if (!hostExecService.empty())
		{
			return {
				HostExec::kLaunchClient,
				"--bus-name=" + hostExecService,
				"--unset-env=LD_AUDIT",
				"--unset-env=LD_PRELOAD",
				"--unset-env=LD_LIBRARY_PATH",
				"--unset-env=LD_ORIGIN_PATH",
				"--",
				helperPath.string(),
				"--steam-root",
				steamRoot.string(),
				"--config-root",
				configRoot.string(),
			};
		}
		return {
			helperPath.string(),
			"--steam-root",
			steamRoot.string(),
			"--config-root",
			configRoot.string(),
		};
	}

	inline void sleepMs(std::chrono::milliseconds duration) noexcept
	{
		struct timespec req {};
		req.tv_sec = static_cast<time_t>(duration.count() / 1000);
		req.tv_nsec = static_cast<long>((duration.count() % 1000) * 1000000L);
		while (nanosleep(&req, &req) == -1 && errno == EINTR) {}
	}

	inline Result invoke(const Options& options)
	{
		Result result;

		auto steamRoot = deriveSteamRoot(options.steamModulePath);
		if (!steamRoot && !options.fallbackModulePath.empty())
			steamRoot = deriveSteamRoot(options.fallbackModulePath);
		if (!steamRoot)
		{
			result.status = Status::Skipped;
			result.reason = "could not derive steam root from loaded module path";
			return result;
		}

		const auto configRoot = options.configRootOverride
			? options.configRootOverride
			: deriveConfigRoot(std::getenv("XDG_CONFIG_HOME"), std::getenv("HOME"));
		if (!configRoot)
		{
			result.status = Status::Skipped;
			result.reason = "could not derive config root";
			return result;
		}

		std::string helperReason;
		const auto helperPath = findTrustedHelper(
			options.helperOverride,
			reinterpret_cast<const void*>(&invoke),
			std::getenv("HOME"),
			&helperReason
		);
		if (!helperPath)
		{
			result.status = Status::Skipped;
			result.reason = helperReason.empty() ? "helper unavailable" : std::move(helperReason);
			return result;
		}

		const std::string hostService = options.hostExecServiceOverride
			? *options.hostExecServiceOverride
			: HostExec::route().service;
		const bool useHostExec = !hostService.empty();

		std::vector<std::string> words = buildCommand(hostService, *helperPath, *steamRoot, *configRoot);
		std::vector<char*> argv;
		argv.reserve(words.size() + 1);
		for (auto& word : words)
			argv.push_back(word.data());
		argv.push_back(nullptr);

		std::vector<std::string> envStorage = buildSanitizedEnv(environ);
		std::vector<char*> envp;
		envp.reserve(envStorage.size() + 1);
		for (auto& entry : envStorage)
			envp.push_back(entry.data());
		envp.push_back(nullptr);

		const char* program = useHostExec ? HostExec::kLaunchClient : helperPath->c_str();

		const pid_t pid = fork();
		if (pid < 0)
		{
			result.status = Status::SpawnFailed;
			result.reason = "fork failed";
			return result;
		}

		if (pid == 0)
		{
			// Async-signal-safe only between fork() and execve().
			(void)setpgid(0, 0);
			const int devNull = open("/dev/null", O_RDWR);
			if (devNull >= 0)
			{
				(void)dup2(devNull, STDIN_FILENO);
				(void)dup2(devNull, STDOUT_FILENO);
				(void)dup2(devNull, STDERR_FILENO);
				if (devNull > STDERR_FILENO)
					close(devNull);
			}
			execve(program, argv.data(), envp.data());
			_exit(127);
		}

		(void)setpgid(pid, pid);

		const auto deadline = std::chrono::steady_clock::now() + options.timeout;
		int waitStatus = 0;
		for (;;)
		{
			const pid_t waited = waitpid(pid, &waitStatus, WNOHANG);
			if (waited == pid)
			{
				if (WIFEXITED(waitStatus))
				{
					result.status = Status::Exited;
					result.exitCode = WEXITSTATUS(waitStatus);
				}
				else
				{
					result.status = Status::Signaled;
					result.termSignal = WIFSIGNALED(waitStatus) ? WTERMSIG(waitStatus) : 0;
				}
				return result;
			}
			if (waited < 0)
			{
				if (errno == EINTR)
					continue;
				if (errno == ECHILD)
				{
					result.status = Status::Reaped;
					return result;
				}
				result.status = Status::SpawnFailed;
				result.reason = "waitpid failed";
				return result;
			}
			if (std::chrono::steady_clock::now() >= deadline)
				break;
			sleepMs(kPollInterval);
		}

		// Timed out: inside pressure-vessel send SIGTERM first so the launch
		// client can forward it to the host helper, then SIGKILL and reap.
		if (useHostExec)
		{
			if (kill(-pid, SIGTERM) != 0)
				(void)kill(pid, SIGTERM);
			const auto termDeadline = std::chrono::steady_clock::now() + kHostExecTermGrace;
			for (;;)
			{
				const pid_t waited = waitpid(pid, &waitStatus, WNOHANG);
				if (waited == pid || (waited < 0 && errno == ECHILD))
				{
					result.status = Status::TimedOut;
					return result;
				}
				if (waited < 0 && errno == EINTR)
					continue;
				if (std::chrono::steady_clock::now() >= termDeadline)
					break;
				sleepMs(kPollInterval);
			}
		}

		if (kill(-pid, SIGKILL) != 0)
			(void)kill(pid, SIGKILL);
		while (waitpid(pid, &waitStatus, 0) < 0 && errno == EINTR) {}

		result.status = Status::TimedOut;
		return result;
	}

	struct MissState
	{
		bool clientLoaded = false;
		bool clientHasCatalog = false;
		bool uiLoaded = false;
		bool uiHasCatalog = false;
	};

	inline bool needsRefresh(const MissState& state) noexcept
	{
		const bool clientMissed = state.clientLoaded && !state.clientHasCatalog;
		const bool uiMissed = state.uiLoaded && !state.uiHasCatalog;
		return clientMissed || uiMissed;
	}

	// Runs `invoke(options)` at most once when at least one loaded component
	// missed its catalog cache, then invokes `reload(clientMissed, uiMissed)`
	// if the helper ran.  On warm boots (both loaded components hit), returns
	// Status::Skipped immediately without touching the filesystem or spawning.
	template <typename ReloadFn>
	inline Result refreshIfMissed(
		const MissState& state,
		const Options& options,
		ReloadFn&& reload
	)
	{
		const bool clientMissed = state.clientLoaded && !state.clientHasCatalog;
		const bool uiMissed = state.uiLoaded && !state.uiHasCatalog;
		if (!clientMissed && !uiMissed)
			return {};

		Result result = invoke(options);
		if (result.status != Status::Skipped && result.status != Status::SpawnFailed)
			reload(clientMissed, uiMissed);
		return result;
	}
}
