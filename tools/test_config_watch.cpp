// The config watcher reloads for config.yaml and luaappids.yaml, including a
// luaappids.yaml first created after boot, and ignores every other file in the
// config folder (make test-config-watch). A config that does not parse and a
// callback that throws do not end the watcher thread.
#include "../src/config.hpp"
#include "../src/config_default.hpp"
#include "../src/feats/hotreload.hpp"
#include "../src/filewatcher.hpp"
#include "../src/feats/packagepatch.hpp"
#include "../src/feats/ticket.hpp"
#include "../src/log.hpp"
#include "../src/sdk/IClientCompat.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <vector>

// Collaborators of the reload callback that this test does not link.
namespace Apps
{
	void setConfiguredAppDlcIds(const std::vector<uint32_t>&) {}
}
namespace AppInfoProvision
{
	bool forgetApp(uint32_t) { return true; }
	bool forgetManagedSourceApp(uint32_t) { return true; }
}
namespace Ticket
{
	std::unordered_map<AppId_t, SavedTicket> ticketMap;
	std::unordered_map<AppId_t, SavedTicket> encryptedTicketMap;
}
namespace
{
	std::mutex g_mutex;
	std::vector<std::unordered_set<uint32_t>> g_published;
	std::atomic<int> g_throwingCalls{0};
	void throwingCallback()
	{
		++g_throwingCalls;
		throw std::runtime_error("callback failed");
	}
	std::atomic<int> g_countingCalls{0};
	void countingCallback()
	{
		++g_countingCalls;
	}
}
namespace HotReload
{
	void publish(const std::unordered_set<std::uint32_t>& managed) noexcept
	{
		const std::lock_guard lock(g_mutex);
		g_published.push_back(managed);
	}
	bool publishPreparedBase(std::uint32_t, std::uint64_t, bool*) noexcept { return true; }
}
// Steam-side work the watcher's idle tick can reach; nothing is queued here.
namespace PackagePatch
{
	void synchronizePackage0(const PackageSnapshot&) {}
}
IClientCompat* g_pClientCompat = nullptr;
const char* IClientCompat::getCompatToolName(const AppId_t) { return ""; }
void IClientCompat::specifyCompatTool(const AppId_t, const char*, const char*, int32_t) {}

namespace
{
	int failures = 0;
	void check(bool condition, const std::string& message)
	{
		std::printf("%s: %s\n", condition ? "ok" : "FAIL", message.c_str());
		if (!condition) ++failures;
	}

	std::size_t publishCount()
	{
		const std::lock_guard lock(g_mutex);
		return g_published.size();
	}

	// Wait until more than `seen` reloads happened, up to `limit`.
	bool reloadedAfter(std::size_t seen, std::chrono::milliseconds limit)
	{
		const auto end = std::chrono::steady_clock::now() + limit;
		while (std::chrono::steady_clock::now() < end)
		{
			if (publishCount() > seen) return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		return publishCount() > seen;
	}

	// Write through a temporary file and rename, as editors and the plugin do.
	void replaceFile(const std::string& path, const std::string& text)
	{
		const std::string temp = path + ".part";
		std::ofstream(temp) << text;
		std::filesystem::rename(temp, path);
	}
}

int main()
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	const std::string root = "/tmp/slssteam-config-watch." + std::to_string(getpid());
	const std::string dir = root + "/config/SLSsteam";
	std::filesystem::create_directories(dir);
	setenv("HOME", root.c_str(), 1);
	setenv("XDG_CONFIG_HOME", (root + "/config").c_str(), 1);
	g_pLog = std::unique_ptr<CLog>(new CLog((root + "/test.log").c_str()));

	std::string text = defaultConfig;
	text.replace(text.find("Notifications: yes"), std::string("Notifications: yes").size(),
	             "Notifications: no");
	std::ofstream(dir + "/config.yaml") << text;
	check(g_config.init(), "config loads without luaappids.yaml");
	// Watcher thread start is deferred out of init() (la_preinit safety).
	std::size_t seen = publishCount();
	replaceFile(dir + "/config.yaml", text);
	check(!reloadedAfter(seen, std::chrono::milliseconds(400)),
	      "init() does not start the watcher thread during preinit");
	check(g_config.startWatcher(), "deferred startWatcher() starts the watcher thread");
	check(g_config.startWatcher(), "startWatcher() is idempotent");
	// Drain the queued inotify event written before startWatcher().
	(void)reloadedAfter(seen, std::chrono::seconds(2));

	seen = publishCount();
	replaceFile(dir + "/library-added-times.txt", "unrelated\n");
	check(!reloadedAfter(seen, std::chrono::milliseconds(800)),
	      "an unrelated file in the config folder does not reload");

	seen = publishCount();
	replaceFile(dir + "/luaappids.yaml", "AdditionalApps:\n  - 42\n");
	bool sawApp = reloadedAfter(seen, std::chrono::seconds(3));
	{
		const std::lock_guard lock(g_mutex);
		sawApp = sawApp && g_published.back().contains(42);
	}
	check(sawApp, "a luaappids.yaml created after boot is published");

	for (int round = 1; round <= 2; ++round)
	{
		seen = publishCount();
		replaceFile(dir + "/config.yaml", text);
		check(reloadedAfter(seen, std::chrono::seconds(3)),
		      "config.yaml replaced by rename reloads (round " + std::to_string(round) + ")");
	}

	seen = publishCount();
	replaceFile(dir + "/config.yaml", "just text\n");
	check(reloadedAfter(seen, std::chrono::seconds(3)), "a config.yaml that is not a map reloads");
	seen = publishCount();
	replaceFile(dir + "/config.yaml", text);
	check(reloadedAfter(seen, std::chrono::seconds(3)), "the watcher still reloads after it");

	const std::string watched = root + "/watched.txt";
	std::ofstream(watched) << "0\n";
	CFileWatcher watcher(&throwingCallback);
	check(watcher.addFile(watched.c_str()) && watcher.start(), "a second watcher starts");
	for (int round = 1; round <= 2; ++round)
	{
		std::ofstream(watched, std::ios::app) << round << "\n";
		const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (g_throwingCalls < round && std::chrono::steady_clock::now() < end)
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	check(g_throwingCalls >= 2, "a callback that throws does not stop the watcher");
	// The plugin folder counts only *.lua files, so a plugin that writes its
	// own state next to itself does not reload every plugin forever.
	{
		const std::string plugins = root + "/plugins";
		std::filesystem::create_directories(plugins);
		CFileWatcher pluginWatcher(countingCallback);
		check(pluginWatcher.addFile(plugins.c_str(), {}, ".lua") && pluginWatcher.start(),
		      "a plugin folder watcher starts");
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		std::ofstream(plugins + "/state.json") << "{}\n";
		std::this_thread::sleep_for(std::chrono::milliseconds(800));
		check(g_countingCalls.load() == 0, "a non-Lua file in the plugin folder does not reload");
		std::ofstream(plugins + "/x.lua") << "-- plugin\n";
		const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (g_countingCalls.load() == 0 && std::chrono::steady_clock::now() < end)
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		check(g_countingCalls.load() >= 1, "a Lua file in the plugin folder reloads");
		// stop() cancels the thread: let the last burst finish first.
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		pluginWatcher.stop();
	}
	watcher.stop();

	std::filesystem::remove_all(root);
	std::printf("%s\n", failures == 0 ? "config watch: all passed" : "config watch: FAILED");
	return failures == 0 ? 0 : 1;
}
