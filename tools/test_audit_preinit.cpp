// Regression test for issue #49 (glibc 2.44 _dl_audit_preinit SIGABRT).
// Verifies at runtime that la_preinit() / setup() performs ZERO dlopen(),
// ZERO pthread_create(), and ZERO system() calls even with un-cached managed
// apps and AsyncProvision: no, and that watcher startup + cold-start caching
// work cleanly on the post-init path.
// Build: make test-audit-preinit (links the whole object set, as SLSsteam.so).
#include "../src/config.hpp"
#include "../src/config_default.hpp"
#include "../src/feats/appinfo_provision.hpp"
#include "../src/feats/hotreload.hpp"
#include "../src/feats/provision_schedule.hpp"
#include "libmem/libmem.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

extern "C" void la_preinit(uintptr_t* cookie);

namespace
{
std::atomic<int> g_dlopenCalls{0};
std::atomic<int> g_pthreadCreateCalls{0};
std::atomic<int> g_systemCalls{0};
std::atomic<bool> g_tracking{false};

int g_failures = 0;

void check(bool condition, const std::string& message)
{
	std::printf("%s %s\n", condition ? "ok:  " : "FAIL:", message.c_str());
	if (!condition) ++g_failures;
}
} // namespace

extern "C" void* __real_dlopen(const char* filename, int flags);
extern "C" void* __wrap_dlopen(const char* filename, int flags)
{
	if (g_tracking.load(std::memory_order_acquire))
		g_dlopenCalls.fetch_add(1, std::memory_order_relaxed);
	return __real_dlopen(filename, flags);
}

extern "C" int __real_pthread_create(pthread_t* thread, const pthread_attr_t* attr,
                                     void* (*start_routine)(void*), void* arg);
extern "C" int __wrap_pthread_create(pthread_t* thread, const pthread_attr_t* attr,
                                     void* (*start_routine)(void*), void* arg)
{
	if (g_tracking.load(std::memory_order_acquire))
		g_pthreadCreateCalls.fetch_add(1, std::memory_order_relaxed);
	return __real_pthread_create(thread, attr, start_routine, arg);
}

extern "C" int __real_system(const char* command);
extern "C" int __wrap_system(const char* command)
{
	if (g_tracking.load(std::memory_order_acquire))
	{
		g_systemCalls.fetch_add(1, std::memory_order_relaxed);
		return 0;
	}
	return __real_system(command);
}

extern "C" lm_bool_t __wrap_LM_GetProcess(lm_process_t* out)
{
	if (!out) return LM_FALSE;
	*out = {};
	out->pid = getpid();
	std::snprintf(out->name, sizeof out->name, "steam");
	return LM_TRUE;
}

namespace
{
int runChild(const std::string& mode)
{
	g_dlopenCalls.store(0);
	g_pthreadCreateCalls.store(0);
	g_systemCalls.store(0);
	g_tracking.store(true, std::memory_order_release);

	la_preinit(nullptr);

	const int preinitDlopen = g_dlopenCalls.load(std::memory_order_relaxed);
	const int preinitPthread = g_pthreadCreateCalls.load(std::memory_order_relaxed);
	const int preinitSystem = g_systemCalls.load(std::memory_order_relaxed);

	check(preinitDlopen == 0,
	      mode + ": la_preinit() made 0 dlopen() calls (got " + std::to_string(preinitDlopen) + ")");
	check(preinitPthread == 0,
	      mode + ": la_preinit() made 0 pthread_create() calls (got " + std::to_string(preinitPthread) + ")");
	check(preinitSystem == 0,
	      mode + ": la_preinit() made 0 system() calls (got " + std::to_string(preinitSystem) + ")");

	const auto managed = g_config.managedAppIds.get();
	check(managed.contains(999001) && managed.contains(999002),
	      mode + ": setup() discovered un-cached managed apps locally");

	// Post-init watcher startup must be deferred and idempotent.
	check(g_config.startWatcher(), mode + ": post-init startWatcher() succeeds");
	const int afterFirstStart = g_pthreadCreateCalls.load(std::memory_order_relaxed);
	check(afterFirstStart == 1,
	      mode + ": first startWatcher() spawned 1 thread (got " + std::to_string(afterFirstStart) + ")");
	check(g_config.startWatcher(), mode + ": second startWatcher() is idempotent");
	const int afterSecondStart = g_pthreadCreateCalls.load(std::memory_order_relaxed);
	check(afterSecondStart == 1,
	      mode + ": second startWatcher() spawned no extra thread (got " + std::to_string(afterSecondStart) + ")");

	// Post-init cold-start scheduling via HotReload::initialize() + takeMissingCacheRepairRequests().
	HotReload::initialize();
	const auto repairs = HotReload::takeMissingCacheRepairRequests();
	std::unordered_set<std::uint32_t> repairIds;
	std::unordered_map<std::uint32_t, std::uint64_t> generations;
	bool allCacheRepairRuntime = !repairs.empty();
	for (const auto& req : repairs)
	{
		repairIds.insert(req.appId);
		generations[req.appId] = req.managedGeneration;
		if ((req.reasons & AppInfoProvision::reasonMask(AppInfoProvision::RefreshReason::CacheRepair)) == 0
		    || !req.publishRuntime)
		{
			allCacheRepairRuntime = false;
		}
	}
	check(repairIds.contains(999001) && repairIds.contains(999002) && allCacheRepairRuntime,
	      mode + ": un-cached cold-start apps are queued as runtime-publishable CacheRepair requests");

	const auto publishable = AppInfoProvision::selectRuntimePublishCandidates(
		repairs, managed, {}, generations);
	check(publishable.size() == 2 && publishable[0] == 999001 && publishable[1] == 999002,
	      mode + ": selectRuntimePublishCandidates admits cold-start CacheRepair requests");

	std::fflush(stdout);
	std::_Exit(g_failures == 0 ? 0 : 1);
}

int spawnCase(const std::string& root, const std::string& mode, bool asyncOn)
{
	const std::string home = root + "/" + mode;
	const std::string cfgDir = home + "/config/SLSsteam";
	const std::string steamRoot = home + "/.steam/steam";
	std::filesystem::create_directories(cfgDir);
	std::filesystem::create_directories(steamRoot + "/appcache");
	std::filesystem::create_directories(steamRoot + "/config/stplug-in");
	mkdir((home + "/run").c_str(), 0700);

	// Minimal fake Steam root + appinfo.vdf + two un-cached managed Lua scripts.
	std::ofstream(steamRoot + "/steam.sh") << "#!/bin/sh\n";
	std::ofstream(steamRoot + "/appcache/appinfo.vdf", std::ios::binary) << "VDF";
	std::ofstream(steamRoot + "/config/stplug-in/999001.lua") << "addappid(999001)\n";
	std::ofstream(steamRoot + "/config/stplug-in/999002.lua") << "addappid(999002)\n";

	std::string cfg = defaultConfig;
	if (!asyncOn)
	{
		const auto pos = cfg.find("AsyncProvision: yes");
		if (pos != std::string::npos)
			cfg.replace(pos, std::strlen("AsyncProvision: yes"), "AsyncProvision: no");
	}
	std::ofstream(cfgDir + "/config.yaml") << cfg;

	std::fflush(stdout);
	const pid_t pid = fork();
	if (pid == 0)
	{
		setenv("HOME", home.c_str(), 1);
		setenv("XDG_CONFIG_HOME", (home + "/config").c_str(), 1);
		setenv("XDG_RUNTIME_DIR", (home + "/run").c_str(), 1);
		setenv("container", "pressure-vessel", 1);
		if (!asyncOn)
			setenv("SLSSTEAM_ASYNC_PROVISION", "0", 1);
		else
			unsetenv("SLSSTEAM_ASYNC_PROVISION");
		execl("/proc/self/exe", "test_audit_preinit", "case", mode.c_str(), nullptr);
		_exit(127);
	}
	int status = 0;
	waitpid(pid, &status, 0);
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
} // namespace

int main(int argc, char** argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	if (argc > 2 && std::string(argv[1]) == "case")
		return runChild(argv[2]);

	char root[] = "/tmp/test_audit_preinit_XXXXXX";
	if (!mkdtemp(root)) return 2;

	const int rcAsync = spawnCase(root, "async-on", true);
	const int rcSync = spawnCase(root, "async-off", false);

	std::filesystem::remove_all(root);
	if (rcAsync != 0 || rcSync != 0)
	{
		std::fprintf(stderr, "test_audit_preinit FAILED (async-on=%d, async-off=%d)\n",
		             rcAsync, rcSync);
		return 1;
	}
	std::puts("all audit preinit safety checks passed");
	return 0;
}
