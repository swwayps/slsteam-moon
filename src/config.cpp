#include "config.hpp"
#include "config_path.hpp"

#include "confload.hpp"
#include "config_default.hpp"

#include "sdk/IClientApps.hpp"

#include "filewatcher.hpp"
#include "log.hpp"
#include "utils.hpp"

#include "yaml-cpp/yaml.h"

#include "feats/appinfo_provision.hpp"
#include "feats/apps.hpp"
#include "feats/depotkey.hpp"
#include "config_discovery.hpp"
#include "feats/hotreload.hpp"
#include "feats/manifestdonor_policy.hpp"
#include "feats/ticket.hpp"

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace
{
	// Non-throwing uint64 parse for pin gids (std::stoull throws on an empty,
	// non-numeric or overflowing string). Returns false on any bad input so
	// the caller skips the entry.
	bool parsePinGid(const std::string& s, uint64_t& out)
	{
		if (s.empty()) return false;
		errno = 0;
		char* end = nullptr;
		const unsigned long long v = std::strtoull(s.c_str(), &end, 10);
		if (errno != 0 || end == s.c_str() || *end != '\0') return false;
		out = static_cast<uint64_t>(v);
		return true;
	}

	// Read a whole file into `out`. Returns false if the file can't be opened.
	// Uses streams (no yaml-cpp), so it never throws a parser exception.
	bool readFileText(const std::string& path, std::string& out)
	{
		std::ifstream f(path, std::ios::binary);
		if (!f.is_open()) return false;
		std::ostringstream ss;
		ss << f.rdbuf();
		out = ss.str();
		return true;
	}

	// Persist `text` to `path` atomically (write a sibling temp file, then
	// rename over the target) so a crash mid-write can never leave a truncated
	// config. Returns false on any IO error.
	bool writeFileTextAtomic(const std::string& path, const std::string& text)
	{
		const std::string tmp = path + ".slsheal.tmp";
		{
			std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
			if (!f.is_open()) return false;
			f << text;
			f.flush();
			if (!f.good()) return false;
		}
		std::error_code ec;
		std::filesystem::rename(tmp, path, ec);
		if (ec)
		{
			std::filesystem::remove(tmp, ec);
			return false;
		}
		return true;
	}
}


std::string CConfig::getDir()
{
	return ConfigPath::slsteamConfigDir(
	    std::getenv("XDG_CONFIG_HOME"), std::getenv("HOME"));
}

std::string CConfig::getPath()
{
	return getDir() + "/config.yaml";
}

std::string CConfig::getLuaAppIdsPath()
{
	return getDir().append("/luaappids.yaml");
}

static std::string findSteamRootForConfig()
{
	const char* home = std::getenv("HOME");
	if (!home) return "";
	const std::vector<std::string> candidates = {
		std::string(home) + "/.steam/steam",
		std::string(home) + "/.steam/debian-installation",
		std::string(home) + "/.local/share/Steam"
	};
	for (const auto& candidate : candidates)
	{
		// A candidate that cannot be stat-ed (a symlink loop) is skipped.
		std::error_code ec;
		if (std::filesystem::exists(candidate + "/steam.sh", ec))
		{
			return candidate;
		}
	}
	return "";
}

// Discover installable MAIN apps from the SteamTools-format scripts under
// <Steam>/config/stplug-in.  A file is named after the app it unlocks
// (e.g. 250900.lua); everything INSIDE it describes that app's components
// (keyed `addappid(depot,1,"hex")` = depot keys, bare `addappid(dlc)` = DLC
// ownership grants, `setManifestid` = pins) and MUST NOT be treated as
// separate main apps — doing so inflates the set with hundreds of
// DLC/depot ids that can't be provisioned.  So the only reliable main-app
// signal is the numeric filename stem.  Depot keys are ingested separately
// by DepotKey::importLuaScripts; DLC appids are injected from the base
// app's appinfo.  This is the PRIMARY source for the new version.
std::unordered_set<uint32_t> CConfig::discoverStPluginAppIds()
{
	std::unordered_set<uint32_t> result;
	const auto steamRoot = findSteamRootForConfig();
	if (steamRoot.empty()) return result;

	const auto stplug = steamRoot + "/config/stplug-in";
	std::error_code ec;
	if (!std::filesystem::exists(stplug, ec)) return result;

	for (std::filesystem::directory_iterator it(stplug, ec), end; !ec && it != end;
	     it.increment(ec))
	{
		const auto& entry = *it;
		std::error_code fileEc;
		if (!entry.is_regular_file(fileEc) || fileEc) continue;
		const auto& path = entry.path();
		if (path.extension() != ".lua") continue;

		// A script's stem is its main app id, even when that id is also one
		// of its depots.
		const uint32_t appIdStem =
		    ConfigDiscovery::appIdFromScriptName(path.filename().string());
		if (appIdStem != 0)
		{
			result.insert(appIdStem);
		}
	}

	// The plugin adds a game by writing <id>.lua into this directory while
	// Steam runs, so the scan above races live writes/renames: a single
	// directory_iterator pass (or a failed `ec` walk) can drop a still-present
	// entry. Taken at face value that reads as a removal, and the watcher then
	// quarantines the app's cache + re-provisions it on the next scan — the
	// remove/re-add flap. Confirm each apparent drop against its actual file so
	// a transient short scan cannot be misread as a removal; a genuinely
	// deleted <id>.lua is still absent here and is correctly not recovered.
	for (const uint32_t appId : ConfigDiscovery::recoverRacyScanDrops(
	         result, managedAppIds.get(),
	         [&](uint32_t id) {
		         std::error_code fex;
		         return std::filesystem::exists(
		             stplug + "/" + std::to_string(id) + ".lua", fex);
	         }))
	{
		result.insert(appId);
	}
	return result;
}

// Read manual/plugin AdditionalApps overrides from luaappids.yaml.  This
// file is authored by the user or the LuaTools plugin; we only READ it (we
// never mirror the discovered set back into it, which is what previously
// let a bad pass persist as permanent pollution).  Entries are main-app
// ids, even when an id is also a depot.
std::unordered_set<uint32_t> CConfig::loadLuaAppIdsYaml()
{
	std::unordered_set<uint32_t> result;
	const auto path = getLuaAppIdsPath();
	std::error_code existsError;
	const bool exists = std::filesystem::exists(path, existsError);
	// A missing file, an empty document and a map without the key are an empty
	// list. Anything else that does not read as a list keeps the last one.
	bool readable = !exists && !existsError;
	if (exists)
	{
		try
		{
			const YAML::Node node = YAML::LoadFile(path);
			const YAML::Node apps = node.IsMap() ? node["AdditionalApps"] : YAML::Node();
			readable = node.IsNull() ||
				(node.IsMap() && (!apps || apps.IsNull() || apps.IsSequence()));
			if (readable && apps && apps.IsSequence())
			{
				for (const auto subNode : apps)
				{
					try
					{
						const uint32_t val = subNode.as<uint32_t>();
						if (val != 0)
						{
							result.insert(val);
						}
					}
					catch (...) {}
				}
			}
		}
		catch (...)
		{
			readable = false;
		}
	}

	if (readable)
	{
		if (luaAppIdsUnreadable.exchange(false))
			g_pLog->info("luaappids.yaml reads again (%zu apps)\n", result.size());
		lastLuaAppIds.set(result);
		return result;
	}
	result = lastLuaAppIds.get();
	if (!luaAppIdsUnreadable.exchange(true))
		g_pLog->warn("luaappids.yaml could not be read as a list of apps; keeping the "
		             "%zu apps it listed until it reads again\n", result.size());
	return result;
}

// Runs inside the loader's preinit callback, where a throw terminates Steam:
// only the error_code filesystem overloads are used here.
bool CConfig::createFile()
{
	std::string path = getPath();
	std::error_code ec;
	if (!std::filesystem::exists(path, ec))
	{
		std::string dir = getDir();
		if (std::filesystem::create_directories(dir, ec))
		{
			g_pLog->debug("Created config directory at %s\n", dir.c_str());
		}
		else if (ec)
		{
			g_pLog->notify("Unable to create config directory at %s: %s\n",
			               dir.c_str(), ec.message().c_str());
			g_pLog->notifyUser(UserMsg::ConfigWriteFailed);
			return false;
		}

		auto config = std::ofstream(path);
		if (!config.is_open())
		{
			g_pLog->notify("Unable to create config at %s!\n", path.c_str());
			g_pLog->notifyUser(UserMsg::ConfigWriteFailed);
			return false;
		}

		config << defaultConfig;
		config.close();
	}

	return true;
}

static void onFileChange()
{
	// The config watcher, the plugin watcher and the API's reloadlua all
	// reload through here; the before/after bookkeeping must not interleave.
	static std::mutex reloadMutex;
	const std::lock_guard reloadLock(reloadMutex);

	// This runs on the inotify watcher pthread. Everything below is local
	// bookkeeping EXCEPT the package-0 sync and the compatibility mapping,
	// which enter Steam-owned code — those are handed to the owner IPC thread
	// (see ownerwork.hpp).

	// Snapshot the active and managed sets BEFORE reloading so source removal
	// can be distinguished from removal of an active compatibility entry.
	const auto before = g_config.addedAppIds.get();
	const auto beforeManaged = g_config.managedAppIds.get();

	g_config.loadSettings();

	const auto after = g_config.addedAppIds.get();
	const auto afterManaged = g_config.managedAppIds.get();
	const auto removals = ConfigDiscovery::classifyReloadRemovals(
	    beforeManaged, afterManaged, before, after);

	// Active removals revoke ownership/package state and invalidate the
	// app-scoped cache. A managed-source removal that remains active through
	// compatibility state invalidates only the cache; ownership is retained.
	for (const uint32_t appId : removals.active)
	{
		const bool ticketsForgotten = Ticket::forgetApp(appId);
		const bool cacheForgotten = AppInfoProvision::forgetApp(appId);
		g_pLog->info("Config watcher: removed app=%u cache=%s tickets=%s\n",
		             appId, cacheForgotten ? "cleared" : "partial",
		             ticketsForgotten ? "cleared" : "rejected");
	}

	for (const uint32_t appId : removals.managed)
	{
		bool alsoActiveRemoved = false;
		for (const uint32_t activeId : removals.active)
		{
			if (activeId == appId)
			{
				alsoActiveRemoved = true;
				break;
			}
		}
		if (alsoActiveRemoved) continue;

		const bool cacheForgotten =
			AppInfoProvision::forgetManagedSourceApp(appId);
		g_pLog->info("Config watcher: removed managed source app=%u cache=%s "
		             "tickets=retained\n",
		             appId, cacheForgotten ? "cleared" : "partial");
	}

	// Re-scan keys for every watcher event, not only when the app-id set
	// changes: editing an existing <appid>.lua can change its depot/key
	// relations without changing managed-source membership.
	DepotKey::reloadLuaScripts();

	// Restore ticket artifacts before publishing a newly active managed id.
	// Compatibility-only entries remain outside HotReload's package snapshot.
	for (uint32_t appId : after)
	{
		if (!before.contains(appId))
		{
			Ticket::restoreApp(appId);
		}
	}

	// Steam-owned package and license work is serialized by OwnerWork.  Only
	// the stplug-in/luaappids union enters this complete desired-state snapshot.
	HotReload::publish(afterManaged);
	g_pLog->notify("Config reloaded!");
}

void CConfig::reload()
{
	onFileChange();
}

YAML::Node CConfig::readTree()
{
	YAML::Node node;
	std::string raw;
	std::string repaired;
	if (readFileText(getPath(), raw))
	{
		(void)ConfLoad::parseWithRepair(raw, node, repaired);
	}
	return node;
}

bool CConfig::init()
{
	const bool ok = createFile();
	// Establish the first complete source union before the watcher can observe
	// an event.  HotReload binds later, after hooks are placed, and reads this
	// already-initialized value.
	loadSettings();

	if (ok)
	{
		watcher = new CFileWatcher(onFileChange);
		// The folder, not the files: a luaappids.yaml created after boot is
		// then seen too. Other files there (caches, state) do not reload.
		watcher->addFile(getDir().c_str(), {"config.yaml", "luaappids.yaml"});

		// Also watch stplug-in, so adding a game (a .lua dropped in)
		// hot-reloads without a Steam restart.
		const auto steamRoot = findSteamRootForConfig();
		if (!steamRoot.empty())
		{
			// Create the directory when it is missing instead of skipping the
			// watch. inotify cannot watch a path that does not exist yet and
			// nothing re-adds it later, so on an install where no game has been
			// added yet the FIRST add produced no event at all and needed a Steam
			// restart. The plugin writes its scripts here regardless, so creating
			// it is the same state a first add would have produced.
			const auto stplug = steamRoot + "/config/stplug-in";
			std::error_code stplugError;
			std::filesystem::create_directories(stplug, stplugError);
			if (!watcher->addFile(stplug.c_str()))
			{
				// Losing THIS watch is losing hot reload for adding games. The
				// common cause is the per-user inotify watch limit, which is a
				// host setting the user can raise, so it must not be silent.
				g_pLog->warn(
				    "Config watcher: cannot watch %s (%s); adding a game will "
				    "need a Steam restart\n",
				    stplug.c_str(),
				    stplugError ? stplugError.message().c_str()
				                : "inotify_add_watch failed");
			}
		}
		else
		{
			g_pLog->warn("Config watcher: no Steam root; adding a game will need "
			             "a Steam restart\n");
		}
	}

	return true;
}

bool CConfig::startWatcher()
{
	if (watcherStarted.load(std::memory_order_acquire))
	{
		return true;
	}
	std::lock_guard<std::mutex> lock(watcherMu);
	if (watcherStarted.load(std::memory_order_relaxed))
	{
		return true;
	}
	if (!watcher)
	{
		return false;
	}
	if (!watcher->start())
	{
		g_pLog->warn("Config watcher: watcher thread did not start; every "
		             "change will need a Steam restart\n");
		return false;
	}
	watcherStarted.store(true, std::memory_order_release);
	return true;
}

CConfig::~CConfig()
{
	if (watcher)
	{
		delete watcher;
		watcher = nullptr;
	}
	watcherStarted.store(false, std::memory_order_relaxed);
}

void CConfig::setError(const ELoadError err, const char* keyName)
{
	const auto prev = __loadErrors.get();
	std::ostringstream msg;

	if (!prev.size())
	{
		msg << "Config loading errors:\n";
	}
	else
	{
		msg << prev << "\n";
	}

	switch(err)
	{
		case ELoadError::MissingKey:
			msg << "Missing " << keyName;
			break;
	
		case ELoadError::ParsingException:
			msg << "Failed to parse " << keyName;
			break;

		default:
			break;
	}

	__loadErrors = msg.str();
}

bool CConfig::loadSettings()
{
	// Load config.yaml WITHOUT ever letting a parser exception abort the client.
	//
	// A malformed config (most commonly the LuaTools AdditionalApps writer
	// leaving inconsistent list indentation) used to make YAML::LoadFile throw
	// YAML::ParserException, and while a second audit module was loaded that
	// throw aborted Steam at startup -> boot loop. We now:
	//   1. read the file as plain text (no throw),
	//   2. hand it to ConfLoad::parseWithRepair, which normalises inconsistent
	//      block-sequence indentation and parses the fixed text FIRST (so the
	//      throwing path isn't even reached for the common breakage), never
	//      throwing itself,
	//   3. self-heal the file on disk when a repair was applied, so the user's
	//      game list survives and the file is clean for the FileWatcher/plugin,
	//   4. fall back to built-in defaults (and boot) if nothing parses.
	YAML::Node node;
	std::string raw;
	if (!readFileText(getPath(), raw))
	{
		g_pLog->notifyLong("Can not read config.yaml!\nUsing defaults");
		g_pLog->notifyUser(UserMsg::ConfigUnreadable);
		node = YAML::Node(); //Create empty node and let defaults kick in
	}
	else
	{
		std::string repaired;
		const ConfLoad::Outcome outcome =
		    ConfLoad::parseWithRepair(raw, node, repaired);

		if (outcome == ConfLoad::Outcome::Failed)
		{
			g_pLog->notifyLong("Error parsing config.yaml!\nUsing defaults");
			g_pLog->notifyUser(UserMsg::ConfigParseFailed);
			node = YAML::Node(); //Create empty node and let defaults kick in
		}
		else if (outcome == ConfLoad::Outcome::Repaired)
		{
			if (writeFileTextAtomic(getPath(), repaired))
				g_pLog->notify("Config had inconsistent list indentation; auto-repaired on disk\n");
			else
				g_pLog->notify("Config had inconsistent list indentation; repaired in memory (disk write failed)\n");
			g_pLog->notifyUser(UserMsg::ConfigRepaired);
		}
	}

	if (const auto loading = pluginConfigLoading.load())
	{
		loading(node);
	}

	__loadErrors = std::string("");

	// Default ON: the family lock kick (SharedLibraryStopPlaying soft-kills
	// the game ~100s in when two family members share a title) is the whole
	// reason this option exists. Lumen's settings schema also defaults it to
	// true; a mismatch here meant a regenerated config silently re-enabled
	// the lock.
	disableFamilyLock = getSetting<bool>(node, "DisableFamilyShareLock", true);
	disableParentalRestrictions = getSetting<bool>(node, "DisableParentalRestrictions", false);
	useWhiteList = getSetting<bool>(node, "UseWhitelist", false);
	maxSchemaTries = getSetting<uint32_t>(node, "MaxSchemaTries", 10);
	notifications = getSetting<bool>(node, "Notifications", true);
	notifyInit = getSetting<bool>(node, "NotifyInit", true);
	api = getSetting<bool>(node, "API", false);
	plugins = getSetting<bool>(node, "Plugins", false);
	fakeName = getSetting<std::string>(node, "FakeName", "");
	fakeEmail = getSetting<std::string>(node, "FakeEmail", "");
	fakeWalletBalance = getSetting<int32_t>(node, "FakeWalletBalance", 0);
	disableCloud = getSetting<bool>(node, "DisableCloud", false);
	autoUpdateApps = getSetting<bool>(node, "AutoUpdateApps", true);
	DonateSettings donateSettings;
	const YAML::Node donateNode = node["Donate"];
	if (donateNode && donateNode.IsMap())
	{
		donateSettings.enabled = donateNode["Enabled"].as<bool>(donateSettings.enabled);
		const std::string url = donateNode["Url"].as<std::string>(donateSettings.url);
		if (ManifestDonor::isBaseUrlAllowed(url) && url.size() <= 2048)
		{
			donateSettings.url = url;
			while (donateSettings.url.size() > 8 && donateSettings.url.back() == '/')
				donateSettings.url.pop_back();
		}
		auto bounded = [&](const char* key, uint32_t low, uint32_t high, uint32_t& field)
		{
			const uint64_t value = donateNode[key].as<uint64_t>(field);
			if (value >= low && value <= high) field = static_cast<uint32_t>(value);
		};
		bounded("IntervalSecs", 30, 86400, donateSettings.intervalSecs);
		bounded("WantedRefreshSecs", 30, 86400, donateSettings.wantedRefreshSecs);
		bounded("MaxMintsPerCycle", 1, 500, donateSettings.maxMintsPerCycle);
		bounded("MinMintIntervalMs", 0, 60000, donateSettings.minMintIntervalMs);
		bounded("MaxMintsPerSession", 0, 100000, donateSettings.maxMintsPerSession);
	}
	donate.set(donateSettings);
	injectAllAdvertisedDlc = getSetting<bool>(node, "InjectAllAdvertisedDlc", false);
	achievements = getSetting<bool>(node, "Achievements", true);
	// The template ships 0; configs written before it carried the key keep the
	// account they have been using.
	achievementOwnerId = getSetting<uint64_t>(node, "AchievementOwnerId", 76561198028121353ULL);
	disableUpdates = getSetting<bool>(node, "DisableUpdates", true);
	dumpInterfaceMaps = getSetting<bool>(node, "DumpClientInterfaces", false);
	extendedLogging = getSetting<bool>(node, "ExtendedLogging", false);
	patternCache = getSetting<bool>(node, "PatternCache", true);
	asyncProvision = getSetting<bool>(node, "AsyncProvision", true);
	logLevel = getSetting<unsigned int>(node, "LogLevel", 2);
	// Safety valve only (see config_discovery.hpp). Sits far above any realistic
	// library; 0 disables it for users who deliberately manage huge sets.
	maxManagedApps = static_cast<std::size_t>(getSetting<uint64_t>(
		node, "MaxManagedApps",
		static_cast<uint64_t>(ConfigDiscovery::kMaxManagedSourceApps)));

	//TODO: Create smart logging function to log them automatically via getSetting
	g_pLog->info(
		"Config: DisableFamilyShareLock=%i DisableParentalRestrictions=%i "
		"UseWhitelist=%i "
		"Notifications=%i NotifyInit=%i API=%i "
		"FakeName=%s FakeEmail=%s FakeWalletBalance=%i DisableCloud=%i DisableUpdates=%i Donate=%i "
		"InjectAllAdvertisedDlc=%i Achievements=%i PatternCache=%i "
		"AsyncProvision=%i ExtendedLogging=%i AutoUpdateApps=%i LogLevel=%u "
		"MaxSchemaTries=%u DumpClientInterfaces=%i\n",
		disableFamilyLock.get(), disableParentalRestrictions.get(),
		useWhiteList.get(),
		notifications.get(),
		notifyInit.get(), api.get(), fakeName.get().c_str(), fakeEmail.get().c_str(),
		fakeWalletBalance.get(), disableCloud.get(), disableUpdates.get(),
		donate.get().enabled,
		injectAllAdvertisedDlc.get(),
		achievements.get(), patternCache.get(), asyncProvision.get(),
		extendedLogging.get(), autoUpdateApps.get(), logLevel.get(),
		maxSchemaTries.get(), dumpInterfaceMaps.get());


	appIds = getList<uint32_t>(node, "AppIds");

	// Only stplug-in and luaappids.yaml are managed sources: their ids may
	// enter appinfo acquisition. Existing Accela installs are rediscovered by
	// appmanifest + .DepotDownloader, while old config entries survive only
	// when their install directory still contains content. Those ids keep
	// ownership/package behavior but never trigger CM or HTTP provider calls.
	{
		auto stplugApps  = discoverStPluginAppIds();
		auto luaYamlApps = loadLuaAppIdsYaml();
		auto legacyApps  = getList<uint32_t>(node, "AdditionalApps");
		ConfigDiscovery::InstalledApps installed;
		const auto steamRoot = findSteamRootForConfig();
		if (!steamRoot.empty())
		{
			const auto steamAppsRoots =
			    ConfigDiscovery::steamAppsRootsFor(steamRoot);
			installed = ConfigDiscovery::scanInstalledApps(steamAppsRoots);

			// Steam rewrites appmanifests during boot/update, so the whole-
			// directory walk above can transiently skip a still-installed app.
			// Confirm each apparent disappearance against its specific manifest:
			// a scan artifact (manifest still present) is recovered so it is not
			// mistaken for an uninstall — which would drop the app from the
			// active set and revoke its ownership/tickets + quarantine its
			// cache. A genuinely removed manifest is still absent here and is
			// correctly not recovered.
			for (const uint32_t appId : ConfigDiscovery::recoverRacyScanDrops(
			         installed.all, installedAppIds.get(),
			         [&](uint32_t id) {
				         bool acc = false;
				         return ConfigDiscovery::confirmInstalledApp(
				             steamAppsRoots, id, acc);
			         }))
			{
				bool isAccela = false;
				if (ConfigDiscovery::confirmInstalledApp(
				        steamAppsRoots, appId, isAccela))
				{
					installed.all.insert(appId);
					if (isAccela) installed.accela.insert(appId);
				}
			}
			installedAppIds = installed.all;
		}
		// A cap of 0 means "no safety valve": pass the full discovered size so
		// nothing is deferred. Installed apps are handed in so titles with
		// content on disk are never displaced by an unrelated bulk copy.
		const std::size_t configuredCap = maxManagedApps.get();
		const std::size_t effectiveCap = configuredCap != 0
			? configuredCap
			: stplugApps.size() + luaYamlApps.size();
		const auto selected = ConfigDiscovery::selectManagedSources(
			stplugApps, luaYamlApps, managedAppIds.get(), effectiveCap,
			installed.all);
		const auto ids = ConfigDiscovery::classifyAppIds(
		    selected.active, {}, legacyApps, installed.all, installed.accela);

		std::size_t installedLegacy = 0;
		for (uint32_t appId : legacyApps)
			if (installed.all.contains(appId)) ++installedLegacy;

		g_pLog->info("App sources: stplug-in=%zu luaappids.yaml=%zu managed=%zu "
		             "ignored-over-limit=%zu limit=%zu "
		             "Accela-installed=%zu legacy-installed=%zu legacy-stale=%zu "
		             "-> active=%zu\n",
		             stplugApps.size(), luaYamlApps.size(), ids.managed.size(),
		             selected.ignored, effectiveCap,
		             installed.accela.size(), installedLegacy,
		             legacyApps.size() - installedLegacy, ids.active.size());
		// Loads are serialized (reload mutex, init); a popup only when the
		// number of inactive scripts changes, not on every reload.
		static std::size_t reportedIgnored = 0;
		if (selected.ignored != 0)
		{
			g_pLog->notify(
			    "%zu script(s) exceed the MaxManagedApps safety limit (%zu) and "
			    "are inactive this session; the files are untouched on disk. "
			    "Raise MaxManagedApps in config.yaml (0 disables the limit) if "
			    "this is intentional.\n",
			    selected.ignored, effectiveCap);
			if (selected.ignored != reportedIgnored)
			{
				g_pLog->notifyUser(UserMsg::ManagedAppsCapped,
				                   std::to_string(selected.ignored));
			}
		}
		reportedIgnored = selected.ignored;

		// Publish stable local dates before the new app set becomes visible to
		// ownership queries. Keep these out of the user-authored override map.
		std::string dateError;
		if (!libraryDates.refresh(getDir(),
		        steamRoot.empty() ? "" : steamRoot + "/config/stplug-in",
		        ids.active, static_cast<uint32_t>(std::time(nullptr)), dateError))
		{
			g_pLog->infoOnce("Library dates: using session dates (%s)\n", dateError.c_str());
		}
		managedAppIds = ids.managed;
		addedAppIds = ids.active;
	}

	fakeOffline = getList<uint32_t>(node, "FakeOffline");
	depotBlacklist = getList<uint32_t>(node, "DepotBlacklist");

	fakeAppIds = getMap<uint32_t, uint32_t>(node, "FakeAppIds");
	familyShareFakeAppId = getSetting<uint32_t>(node, "FamilyShareFakeAppId", 0);
	manifestIds = getMap<uint32_t, uint64_t>(node, "ManifestIds");
	appTokens = getMap<uint32_t, uint64_t>(node, "AppTokens");
	// getMap only logs numeric values, so keys stay out of the log.
	cdKeys = getMap<uint32_t, std::string>(node, "CDKeys");
	achievementOwners = getMap<uint32_t, uint64_t>(node, "AchievementOwners");
	gameTitles = getMap<uint32_t, std::string>(node, "GameTitles");
	subscriptionTimestamps = getMap<uint32_t, uint32_t>(node, "SubscriptionTimestamps");
	steamIdOverride = getMap<AppId_t, uint64_t>(node, "SteamIdOverride");
	launchOptions = getMap<AppId_t, std::string>(node, "LaunchOptions");

	//Do not log the keys themself
	for (const auto& key : cdKeys.get())
	{
		LOG_CUSTOM(k_ELogLevelInfo | k_ELogLevelOnce, "Added CDKey for %u\n", key.first);
	}

	//Do not warn for these (yet?)
	const auto idleStatusNode = node["IdleStatus"];
	if (idleStatusNode)
	{
		try
		{
			auto appId = idleStatusNode["AppId"].as<uint32_t>();
			auto title = idleStatusNode["Title"].as<std::string>();

			idleStatus = FakeGame_t
			{
				appId,
				title
			};

			g_pLog->info("Idle status %s with AppId %u\n", title.c_str(), appId);
		}
		catch(...)
		{
			//g_pLog->warn("Failed to parse IdleStatus!");A
			setError(ELoadError::ParsingException, "IdleStatus");
		}
	}

	const auto dlcDataNode = node["DlcData"];
	if(dlcDataNode)
	{
		auto _dlcData = dlcData.empty();

		for(auto& app : dlcDataNode)
		{
			try
			{
				const uint32_t parentId = app.first.as<uint32_t>();

				CDlcData data;
				data.parentId = parentId;
				g_pLog->info("Adding DlcData for %u\n", parentId);

				for(auto& dlc : app.second)
				{
					const uint32_t dlcId = dlc.first.as<uint32_t>();
					//There's more efficient types to store strings, but they mostly do not work
					const std::string dlcName = dlc.second.as<std::string>();

					data.dlcIds[dlcId] = dlcName;
					g_pLog->debug("DlcId %u -> %s\n", dlcId, dlcName.c_str());
				}

				_dlcData[parentId] = data;
			}
			catch(...)
			{
				//g_pLog->notify("Failed to parse DlcData!");
				setError(ELoadError::ParsingException, "DlcData");
				break;
			}
		}

		auto configuredDlcIds = selectConfiguredDlcIds(
			managedAppIds.get(), _dlcData);
		dlcData = _dlcData;
		Apps::setConfiguredAppDlcIds(configuredDlcIds);
		if (!configuredDlcIds.empty())
		{
			g_pLog->info(
				"Config: authorized %zu explicit DLC id(s) for managed parents\n",
				configuredDlcIds.size());
		}
	}
	else
	{
		//g_pLog->notify("Missing DlcData entry in config!");
		setError(ELoadError::MissingKey, "DlcData");
		// The configured scope is replace-only: a removed block revokes it.
		dlcData = dlcData.empty();
		Apps::setConfiguredAppDlcIds({});
	}

	const auto denuvoGamesNode = node["DenuvoGames"];
	if (denuvoGamesNode)
	{
		auto _denuvoGames = denuvoGames.empty();

		for (auto& steamIdNode : denuvoGamesNode)
		{
			try
			{
				const uint64_t steamId = steamIdNode.first.as<uint64_t>();
				_denuvoGames[steamId] = std::unordered_set<AppId_t>();

				for (auto& appIdNode : steamIdNode.second)
				{
					const uint32_t appId = appIdNode.as<uint32_t>();
					_denuvoGames[steamId].emplace(appId);

					//Again, not loggin SteamId because of privacy
					g_pLog->debug("Added DenuvoGame %u\n", appId);
				}
			}
			catch (...)
			{
				//g_pLog->notify("Failed to parse DenuvoGames!");
				setError(ELoadError::ParsingException, "DenuvoGames");
			}
		}

		denuvoGames.set(_denuvoGames);
	}
	else
	{
		//g_pLog->notify("Missing DenuvoGames entry in config!");
		setError(ELoadError::MissingKey, "DenuvoGames");
	}

	// ManifestPins: nested  appid -> { locked, depots: {depot: "gid"} }.
	// gids are STRINGS (uint64 exceeds YAML int safety).  Missing key is fine.
	//
	// Parse defensively with non-throwing accessors and explicit node-type
	// guards: a malformed block (a scalar where a map is expected, a stray
	// "<depot>: gid" line at app level, a non-numeric gid) must be SKIPPED, not
	// thrown.  The catch (...) below is a last resort only, not the path for
	// routine bad input.
	{
		ManifestPins::PinMap pinMap;
		const auto pinsNode = node["ManifestPins"];
		if (pinsNode && pinsNode.IsMap())
		{
			for (auto& appNode : pinsNode)
			{
				try
				{
					const auto& idNode = appNode.first;
					const auto& body = appNode.second;

					// The app key must be a number; skip junk keys.
					const uint32_t appId =
					    idNode.IsScalar() ? idNode.as<uint32_t>(0) : 0;
					if (appId == 0) continue;

					// A pin entry is a map { locked, depots, ... }.  A scalar
					// value here means a malformed/legacy line (e.g. a stray
					// "<depot>: gid" emitted at app level) -- skip it instead of
					// indexing a non-map node, which can throw.
					if (!body.IsMap()) continue;

					ManifestPins::AppPins app;
					app.locked = body["locked"].as<bool>(false);

					const auto depotsNode = body["depots"];
					if (depotsNode.IsMap())
					{
						for (auto& d : depotsNode)
						{
							if (!d.first.IsScalar() || !d.second.IsScalar())
								continue;
							const uint32_t depotId = d.first.as<uint32_t>(0);
							if (depotId == 0) continue;
							uint64_t gid = 0;
							if (parsePinGid(d.second.as<std::string>(""), gid) &&
							    gid != 0)
							{
								app.depots[depotId] = gid;
							}
						}
					}
					pinMap[appId] = app;
				}
				catch (...)
				{
					setError(ELoadError::ParsingException, "ManifestPins");
				}
			}
		}

		// Belt-and-suspenders: drop pins for apps no longer in
		// AdditionalApps (plugin remove-game is the primary purge).
		ManifestPins::purgeOrphans(pinMap, addedAppIds.get());

		manifestPinsByApp.set(pinMap);
		lockedApps.set(ManifestPins::lockedAppSet(pinMap));
	}

	// The watcher reloads on every game add: write the block again only when
	// it changed. Loads are serialized, so the static needs no lock.
	static std::string reportedErrors;
	const auto errors = __loadErrors.get();
	if (errors != reportedErrors)
	{
		reportedErrors = errors;
		if (!errors.empty())
			g_pLog->notify("%s\n", errors.c_str());
	}

	if (const auto loaded = pluginConfigLoaded.load())
	{
		loaded();
	}

	return true;
}

void CConfig::setAdditionalApps(const std::unordered_set<uint32_t>& appIds,
                                __attribute__((unused)) bool firstLoad)
{
	// Upstream semantics (an in-memory replacement the next reload resets),
	// except that managed apps cannot be dropped: HotReload has published
	// them into package ownership.
	auto active = appIds;
	for (const uint32_t appId : managedAppIds.get())
	{
		active.insert(appId);
	}
	g_pLog->info("Plugin set %zu additional apps (%zu active)\n", appIds.size(), active.size());
	addedAppIds.set(active);
}

bool CConfig::isAddedAppId(uint32_t appId)
{
	return addedAppIds.contains(appId);
}

uint64_t CConfig::getManifestPin(uint32_t appId, uint32_t depotId)
{
	return manifestPinsByApp.read([&](const ManifestPins::PinMap& pins) {
		return ManifestPins::getPinForContext(pins, appId, depotId);
	});
}

uint64_t CConfig::getManifestPinForPlanner(uint32_t appId, uint32_t depotId)
{
	return manifestPinsByApp.read([&](const ManifestPins::PinMap& pins) {
		return ManifestPins::getPinForPlannerEntry(pins, appId, depotId);
	});
}

bool CConfig::isAppLocked(uint32_t appId)
{
	return ManifestPins::isLocked(lockedApps.get(), appId);
}

std::unordered_map<uint32_t, uint64_t>
CConfig::getAppPinnedDepots(uint32_t appId)
{
	const auto pinMap = manifestPinsByApp.get();
	const auto it = pinMap.find(appId);
	if (it == pinMap.end()) return {};
	return it->second.depots;
}

bool CConfig::shouldExcludeAppId(uint32_t appId, bool ignoreAdditionalApps)
{
	bool exclude = false;
	//Proper way would be with getAppType, but that seems broken so we need to do this instead
	constexpr uint32_t ONE_BILLION = 1E9; //Implicit cast from double to unsigned int, hopefully this does not break anything
	if (appId >= ONE_BILLION) //Higher and equal to 10^9 gets used by Steam Internally
	{
		exclude = true;
	}
	else
	{
		const bool whitelist = useWhiteList.get();
		bool found = appIds.get().contains(appId);
		exclude = (!isAddedAppId(appId) || ignoreAdditionalApps) && ((whitelist && !found) || (!whitelist && found));

		if (!ignoreAdditionalApps)
		{
			//Might be worth to check for k_EAppTypeDLC, but knowing Valve & individual gamedevs
			//surely not every DLC will be tagged as such
			char chParent[16] { };
			const int len = g_pClientApps ? g_pClientApps->getAppData(appId, "parent", chParent, sizeof(chParent)) : 0;
			//Do not blindly trust len, nor the str included. Some devs just like to mess with Valve or something (for example appId 221300)
			uint32_t parentId = 0;
			if (len > 0 && Utils::tryConvertToNumber(chParent, parentId))
			{
				//g_pLog->debug("AppId %i, parent %s (%i)\n", appId, chParent, len);

				if (whitelist && !shouldExcludeAppId(parentId, true))
				{
					//g_pLog->debug("Override exclude %i with false, because parent %u isn't excluded\n", exclude, parentId);
					exclude = false;
				}
				else if(!whitelist && shouldExcludeAppId(parentId, true))
				{
					//g_pLog->debug("Override exclude %i with true, because parent %u is excluded\n", exclude, parentId);
					exclude = true;
				}
			}
		}
	}

	g_pLog->debugOnce("shouldExcludeAppId(%u) -> %i\n", appId, exclude);
	return exclude;
}

CSteamId CConfig::getDenuvoGameOwner(const AppId_t appId)
{
	for(const auto& tpl : denuvoGames.get())
	{
		if (tpl.second.contains(appId))
		{
			//g_pLog->once("%u is DenuvoGame\n", appId);
			return CSteamId(tpl.first);
		}
	}

	return CSteamId();
}

CConfig g_config = CConfig();
