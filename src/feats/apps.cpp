#include "apps.hpp"
#include "stats_policy.hpp"

#include "../sdk/CNetPacket.hpp"
#include "../sdk/CProtoBufMsgBase.hpp"
#include "../sdk/CSteamEngine.hpp"
#include "../sdk/CUser.hpp"
#include "../sdk/CUtl.hpp"
#include "../sdk/IClientApps.hpp"
#include "../sdk/IClientUtils.hpp"
#include "../sdk/IClientAppManager.hpp"
#include "../sdk/IClientUser.hpp"

#include "../config.hpp"
#include "../globals.hpp"

#include "appinfo_provision.hpp"
#include "appinfo_vdf.hpp"
#include "appinfostate.hpp"
#include "fakeappid.hpp"
#include "manifestdonor.hpp"
#include "pics.hpp"
#include "synthmark.hpp"
#include "../utils/ManifestFetch.hpp"

#include "base64/base64.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ctime>
#include <mutex>
#include <random>
#include <sstream>
#include <unordered_map>
#include <sys/stat.h>
#include <unordered_set>
#include <vector>
#include <string>
#include <string_view>

namespace
{
	// --- pin-aware update suppression helpers (apps.cpp-local) -------------
	//
	// A locked, pinned app must let Steam run the update ONCE to install the
	// pinned build, then freeze.  If we suppress unconditionally Steam never
	// applies the pin (it stays on the installed/public build); if we never
	// suppress Steam loops forever reconciling the pinned gid against appinfo's
	// public gid.  So suppress IFF the app's installed depots already match its
	// pins.  That needs the installed manifest gids, read from the app's
	// appmanifest_<appId>.acf across all Steam library folders.

	std::string steamRootForManifests()
	{
		const char* home = std::getenv("HOME");
		if (!home) return {};
		const std::string roots[] = {
			std::string(home) + "/.steam/steam",
			std::string(home) + "/.steam/debian-installation",
			std::string(home) + "/.local/share/Steam",
		};
		for (const auto& r : roots)
		{
			struct stat st{};
			if (stat((r + "/steamapps/libraryfolders.vdf").c_str(), &st) == 0)
				return r;
		}
		return {};
	}

	// All library steamapps dirs (main root + every "path" in libraryfolders).
	std::vector<std::string> librarySteamappsDirs()
	{
		std::vector<std::string> dirs;
		const std::string root = steamRootForManifests();
		if (root.empty()) return dirs;
		dirs.push_back(root + "/steamapps");

		std::ifstream f(root + "/steamapps/libraryfolders.vdf");
		if (!f) return dirs;
		std::string line;
		while (std::getline(f, line))
		{
			// "path"  "/some/library"
			const auto k = line.find("\"path\"");
			if (k == std::string::npos) continue;
			const auto q1 = line.find('"', k + 6);
			if (q1 == std::string::npos) continue;
			const auto q2 = line.find('"', q1 + 1);
			if (q2 == std::string::npos) continue;
			dirs.push_back(line.substr(q1 + 1, q2 - q1 - 1) + "/steamapps");
		}
		return dirs;
	}

	std::string findAppManifestPath(uint32_t appId)
	{
		const std::string name = "/appmanifest_" + std::to_string(appId) + ".acf";
		for (const auto& d : librarySteamappsDirs())
		{
			const std::string p = d + name;
			struct stat st{};
			if (stat(p.c_str(), &st) == 0) return p;
		}
		return {};
	}

	// depot -> installed manifest gid, parsed from the .acf InstalledDepots
	// block.  Each depot block opens with `"<depot>" {` and (per Steam's
	// writer) lists `"manifest" "<gid>"` first; no nested braces inside.
	std::unordered_map<uint32_t, uint64_t> installedDepotGids(uint32_t appId)
	{
		std::unordered_map<uint32_t, uint64_t> out;
		const std::string path = findAppManifestPath(appId);
		if (path.empty()) return out;

		std::ifstream f(path);
		if (!f) return out;
		std::stringstream ss;
		ss << f.rdbuf();
		const std::string s = ss.str();

		const auto idStart = s.find("\"InstalledDepots\"");
		if (idStart == std::string::npos) return out;
		// Scope to the InstalledDepots block: from its '{' to the matching '}'.
		auto pos = s.find('{', idStart);
		if (pos == std::string::npos) return out;
		int depth = 1;
		size_t i = pos + 1;
		uint32_t curDepot = 0;
		while (i < s.size() && depth > 0)
		{
			const char c = s[i];
			if (c == '{') { ++depth; ++i; continue; }
			if (c == '}') { --depth; ++i; continue; }
			if (c == '"')
			{
				const auto end = s.find('"', i + 1);
				if (end == std::string::npos) break;
				const std::string tok = s.substr(i + 1, end - i - 1);
				i = end + 1;
				if (depth == 1)
				{
					// depot id key
					try { curDepot = static_cast<uint32_t>(std::stoul(tok)); }
					catch (...) { curDepot = 0; }
				}
				else if (depth == 2 && tok == "manifest" && curDepot)
				{
					const auto v1 = s.find('"', i);
					if (v1 == std::string::npos) break;
					const auto v2 = s.find('"', v1 + 1);
					if (v2 == std::string::npos) break;
					try {
						out[curDepot] =
						    std::stoull(s.substr(v1 + 1, v2 - v1 - 1));
					} catch (...) {}
					i = v2 + 1;
				}
				continue;
			}
			++i;
		}
		return out;
	}

	// True iff every pinned depot Steam ACTUALLY installs is on its pinned
	// gid.  A pin map can legitimately list depots Steam never mounts for this
	// machine: a depot with no usable key, a different-OS depot, or one pruned
	// from the public branch / dropped in a newer build than the pinned one.
	// Such a depot is never in InstalledDepots, so requiring EVERY pinned depot
	// to be installed made this return false forever -> shouldDisableUpdates
	// never froze the app -> Steam re-planned endlessly (the scheduled/
	// unscheduled "Update Required" loop, content_log "0 updated files").
	// Only the pinned depots that are installed must match; require at least
	// one so a not-yet-installed app doesn't freeze vacuously.
	bool appAtPinnedGids(uint32_t appId)
	{
		const auto pins = g_config.getAppPinnedDepots(appId);
		if (pins.empty()) return false;
		const auto installed = installedDepotGids(appId);
		if (installed.empty()) return false;

		bool anyInstalledPinMatched = false;
		for (const auto& [depot, gid] : pins)
		{
			const auto it = installed.find(depot);
			if (it == installed.end()) continue;   // depot not installed here
			if (it->second != gid) return false;    // installed but wrong gid
			anyInstalledPinMatched = true;
		}
		return anyInstalledPinMatched;
	}

	bool stripInstallEligible(uint32_t appId)
	{
		const bool appManagerResolved = g_pClientAppManager != nullptr;
		bool fullyInstalled = false;
		if (appManagerResolved)
		{
			fullyInstalled = (g_pClientAppManager->getAppInstallState(appId) &
			                  k_EAppStateFullyInstalled) != 0;
		}
		// Hide only apps this process spliced into appinfo.vdf: we have an entry
		// to protect from a denied refresh and to answer metadata requests with.
		const bool locallyAuthoritative = AppInfoVdf::hasSplicedEntry(appId);
		return SynthMark::installStateAllowsStrip(
		    locallyAuthoritative,
		    g_config.isAddedAppId(appId), appManagerResolved, fullyInstalled);
	}

	bool permitSynthStrip(uint32_t appId)
	{
		return stripInstallEligible(appId);
	}
}

bool Apps::applistRequested;
MTVariable<std::unordered_set<AppId_t>> Apps::privateApps;

bool Apps::unlockApp(uint32_t appId, AppOwnershipInfo_t* info, const CSteamId& ownerId)
{
	if (!info->familyShared)
	{
		//Changing the purchased field is enough, but just for nicety in the Steamclient UI we change the owner too
		info->owner = ownerId.accountId();
		info->realOwner = 0;
		info->familyShared = info->owner != g_currentSteamId.accountId();
	}
	else if (g_config.disableFamilyLock.get())
	{
		// Family bypass: present the borrowed title as natively owned. The
		// client then skips the borrowed-app flow entirely — no free-license
		// request under the lender's package, no running-apps reconciliation
		// against the lender, and the server sees a native-owner session in
		// GamesPlayed instead of a borrower one. Combined with the incoming
		// 9406/NotifyRunningApps chokes this is what lets two family members
		// sit in the same game at once.
		g_pLog->once("Taking ownership of family shared title %u (family lock disabled)\n", appId);
		info->owner = g_currentSteamId.accountId();
		info->realOwner = 0;
		info->familyShared = false;
	}
	else
	{
		g_pLog->once("Not taking ownership of %u since it's a family shared title\n", appId);
	}

	info->licensePermanent = !info->familyShared;
	info->retailLicense = false;
	info->licenseExpired = false;
	info->licensePending = false;
	info->licenseLocked = false;

	info->releaseState = EAppReleaseState::Released;
	info->ownsLicense = true;

	info->lowViolence = false;
	info->regionRestricted = false;

	info->autoGrant = false;
	info->trialTime = 0;
	info->fromFreeWeekend = false;
	info->freeLicense = info->familyShared;
	info->siteLicense = false;

	g_pLog->debugOnce("Unlocked %u\n", appId);
	return true;
}

bool Apps::unlockApp(uint32_t appId, AppOwnershipInfo_t* info)
{
	return unlockApp(appId, info, g_currentSteamId);
}

void Apps::buildDepotDependency(uint32_t appId, CUtlVector<DepotInfo_t>* depots, CUtlVector<DepotInfo_t>* sharedDepots)
{
	LOG_DEBUG("Vec Alloc %u, Grow %u, Size %u\n", depots->memory.alloc, depots->memory.growSize, depots->size);

	const auto depotBlacklist = g_config.depotBlacklist.get();
	const auto manifestOverrides = g_config.manifestIds.get();

	for (unsigned int i = 0; i < depots->size;)
	{
		const auto depot = depots->at(i);

		if (depotBlacklist.contains(depot->depotId))
		{
			LOG_DEBUG("Removing %u with %lu\n", depot->depotId, depot->manifestId);
			// The last entry moves into slot i and is checked next.
			depots->swap(i, depots->size - 1);
			depots->size--;
			continue;
		}

		if (manifestOverrides.contains(depot->depotId))
		{
			// ManifestPins own the depots they name: the download manager
			// stages and plans that exact gid later, so a second, global
			// override here would plan a build other than the staged one.
			if (g_config.getManifestPinForPlanner(appId, depot->depotId))
			{
				g_pLog->debug("ManifestIds entry for %u skipped, ManifestPins owns it\n", depot->depotId);
			}
			else
			{
				const uint64_t oldId = depot->manifestId;
				depot->manifestId = manifestOverrides.at(depot->depotId);
				g_pLog->debug("Overrode %u's manifest %lu with %lu\n", depot->depotId, oldId, depot->manifestId);
			}
		}

		LOG_DEBUG("Depot %u for %u -> %lu\n", depot->depotId, depot->appId, depot->manifestId);
		i++;
	}

	for (unsigned int i = 0; i < sharedDepots->size; i++)
	{
		const auto depot = sharedDepots->at(i);
		LOG_DEBUG("Shared Depot %u for %u -> %lu\n", depot->depotId, depot->appId, depot->manifestId);
	}

}

bool Apps::checkAppOwnership(uint32_t appId, AppOwnershipInfo_t* pInfo)
{
	if (!applistRequested || !pInfo || !g_currentSteamId.isSet())
	{
		return false;
	}

	const CSteamId denuvoOwner = g_config.getDenuvoGameOwner(appId);

	//Do not modify Denuvo enabled Games
	if (denuvoOwner.isSet() && denuvoOwner.steamId64 != g_currentSteamId.steamId64)
	{
		g_pLog->debugOnce("Skipping %u because it's a Denuvo game from someone else\n", appId);
		return false;
	}

	if (g_config.shouldExcludeAppId(appId))
	{
		return false;
	}

	const bool added = g_config.isAddedAppId(appId);
	const bool famBypass = g_config.disableFamilyLock.get();

	// Only LuaTools-managed apps are unlocked; everything else keeps Steam's
	// answer untouched — except under the family bypass, where a borrowed /
	// family-shared title is forced to native ownership even when it isn't a
	// managed app (DBD, Sally Face, ...). Without this, the server's license
	// strip after the lock timer flips the borrower to not-owned and the
	// game's steamapi connection drops ("no connection to Steam servers").
	if (!added && !famBypass)
	{
		return false;
	}

	if (!added)
	{
		const uint32_t self = g_currentSteamId.accountId();
		const bool familyShared =
			pInfo->familyShared ||
			(pInfo->owner != 0 && pInfo->owner != self) ||
			ManifestDonor::appHasFamilySharedLicense(appId);
		if (!familyShared)
		{
			// Private or genuinely unowned: keep Steam's real answer.
			return false;
		}
	}

	if (added && StatsPolicy::hasNativeLicense(appId))
	{
		return false;
	}

	if (pInfo->lowViolence)
	{
		pInfo->lowViolence = false;
		g_pLog->debugOnce("Decensoring %u\n", appId);
	}
	if (pInfo->regionRestricted)
	{
		pInfo->regionRestricted = false;
		g_pLog->debugOnce("Bypassing region restriction for %u\n", appId);
	}

	const auto times = g_config.subscriptionTimestamps.get();
	if (times.contains(appId))
	{
		pInfo->purchaseTime = times.at(appId);
	}
	else if (pInfo->subId == 0 ||
	         (pInfo->subId == UINT32_MAX && !pInfo->ownsLicense))
	{
		// Package 0 contributes its license date to every appended app. That
		// date is unrelated to library inclusion and breaks "recently added".
		// Preserve real package dates; 0 means unknown if discovery has not run.
		pInfo->purchaseTime = g_config.libraryDates.get(appId);
	}

	unlockApp(appId, pInfo);

	return true;
}

void Apps::getAppStateInfo(uint32_t appId, AppStateInfo_t* info)
{
	// Games read their borrowed state here (upstream 5882bed); the Steam
	// client's own calls (app id 0) keep the real answer.
	if (!info)
	{
		return;
	}

	if (g_config.shouldExcludeAppId(appId))
	{
		return;
	}

	if (!g_pClientUtils || !g_pClientUtils->getAppId())
	{
		return;
	}

	info->ownerAccountId = g_currentSteamId.accountId();
	info->realOwner = 0;
	info->ownershipFlags = static_cast<EAppOwnershipFlags>(info->ownershipFlags & ~k_EAppOwnershipFlagsBorrowed);

	g_pLog->infoOnce("Spoof ownership from %u\n", appId);
}

std::string Apps::makeLegacyCDKey(uint32_t accountId, uint32_t appId)
{
	constexpr std::string_view CHARS = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";

	//Some games use 5 SEGMENT_CHARS/5 SEGMENT_NUM or a mix of both
	//4 * 4 is the most common one though
	constexpr unsigned int SEGMENT_CHARS = 4;
	constexpr unsigned int SEGMENT_NUM = 4;

	constexpr unsigned int SEGMENT_SIZE = SEGMENT_CHARS + 1; //AAAA-, BBBB-, etc
	constexpr unsigned int KEY_SIZE = SEGMENT_SIZE * SEGMENT_NUM - 1; //Do not end with -

	// A private engine: srand()/rand() would reseed the generator steamclient
	// and steamui draw from, and their draws on other threads would change the
	// key between calls.
	std::minstd_rand engine(accountId + appId);
	std::string key(KEY_SIZE, '-');
	for (unsigned int i = 0; i < KEY_SIZE; i++)
	{
		if ((i + 1) % SEGMENT_SIZE != 0)
		{
			key[i] = CHARS[engine() % CHARS.size()];
		}
	}

	return key;
}

std::string Apps::makeLegacyProofOfPurchaseTicket(
	const uint32_t accountId,
	const uint32_t appId,
	const uint8_t universe,
	const uint16_t revision)
{
	// steamclient's GetLegacyCDKey validates extended/LegacyKeyProofOfPurchaseTicket
	// entries by checking strlen > 99, Base64-decoding the first 8 chars into 6 bytes,
	// requiring byte[0] == 1 (version), byte[1] == EUniverse, and little-endian
	// uint16 at bytes[2..3] >= extended/ProofOfPurchaseTicketRevision.
	// 78 raw bytes -> 104 Base64 chars (no padding, < 0x200 LegacyCDKeyRegistered_t::key).
	constexpr std::size_t RAW_SIZE = 78;
	std::array<char, RAW_SIZE> raw {};
	raw[0] = static_cast<char>(1);
	raw[1] = static_cast<char>(universe ? universe : 1);
	raw[2] = static_cast<char>(revision & 0xffu);
	raw[3] = static_cast<char>((revision >> 8) & 0xffu);

	std::minstd_rand engine(accountId + appId);
	for (std::size_t i = 4; i < RAW_SIZE; ++i)
	{
		raw[i] = static_cast<char>(engine() & 0xffu);
	}

	return base64::to_base64(std::string_view(raw.data(), raw.size()));
}

namespace
{
int readExtendedAppInt(const uint32_t appId, const char* key)
{
	if (g_pClientApps == nullptr)
	{
		return 0;
	}

	char buf[32] {};
	const int32_t len = g_pClientApps->getAppData(appId, key, buf, sizeof(buf));
	if (len <= 0)
	{
		return 0;
	}
	buf[sizeof(buf) - 1] = '\0';
	return std::atoi(buf);
}
}

void Apps::setLegacyCDKey(uint32_t appId, const char* currentKey)
{
	// Package 0 makes every managed app read as subscribed, so Steam's own
	// answer cannot tell them from a real license. Only managed apps and their
	// DLC without a native license get a key; owned titles keep Steam's.
	if (!(g_config.isAddedAppId(appId) || isAddedAppDlcId(appId)) ||
	    StatsPolicy::hasNativeLicense(appId))
	{
		return;
	}

	CUser* user = getLocalUser();
	if (user == nullptr)
	{
		return;
	}

	std::string newKey;

	const auto keys = g_config.cdKeys.get();
	if (keys.contains(appId))
	{
		newKey = keys.at(appId);
		LOG_DEBUG("Using key from config for %u\n", appId);
	}
	else if (readExtendedAppInt(appId, "extended/LegacyKeyProofOfPurchaseTicket") != 0)
	{
		const int rawRev = readExtendedAppInt(appId, "extended/ProofOfPurchaseTicketRevision");
		const uint16_t revision = rawRev > 0
			? static_cast<uint16_t>(std::min<int>(rawRev, 0xffff))
			: static_cast<uint16_t>(1);
		const uint8_t universe = static_cast<uint8_t>(
			g_currentSteamId.universe() ? g_currentSteamId.universe() : 1);
		newKey = makeLegacyProofOfPurchaseTicket(
			g_currentSteamId.steamId.accountId, appId, universe, revision);
		LOG_DEBUG("Generated proof-of-purchase ticket (rev %u) for %u\n", revision, appId);
	}
	else
	{
		newKey = makeLegacyCDKey(g_currentSteamId.steamId.accountId, appId);
		LOG_DEBUG("Generated random key %s for %u\n", newKey.c_str(), appId);
	}

	// Recursion prevention for GetLegacyCDKey
	if (currentKey && newKey == currentKey)
	{
		return;
	}

	const auto clientUser = user->getClientUser();
	if (clientUser == nullptr)
	{
		return;
	}

	//Wrapper function for CUser::SetLegacyCDKey, which gets called
	//from CCMInterface when a legacy cd key packet arrives
	//Injecting them only in GetLegacyCDKey doesn't work right, so we set it instead
	if (!clientUser->setLegacyCDKey(appId, newKey.c_str()))
	{
		LOG_ERROR("Failed to set CDKey for %u\n", appId);
	}
}

void Apps::getSubscribedApps(uint32_t* appList, uint32_t size, uint32_t& count)
{
	const auto& added = g_config.addedAppIds.get();
	if (!size || !appList)
	{
		// Probe call: report how many extra ids we would append so Steam sizes
		// the real buffer to fit them.
		count = count + added.size();
		return;
	}

	// Append our ids, but never write past the caller's buffer.  `count` still
	// advances to the true total so Steam re-queries with a larger buffer when
	// truncated, matching Steam's own GetSubscribedApps contract.  Writing
	// unconditionally overflowed the buffer whenever the real subscribed set
	// plus our ids exceeded `size` — e.g. a game added (hot-reload) between the
	// size probe and this fill — corrupting adjacent client heap.
	for (const auto& appId : added)
	{
		if (count < size)
			appList[count] = appId;
		++count;
	}

	applistRequested = true;
}

void Apps::spawnGame(const GameId_t* gameId, std::string& cmd, std::string& cmdline)
{
	if (!gameId || (*gameId & GAME_TYPE_SHORTCUT))
	{
		return;
	}

	// LaunchOptions (upstream 1bbcbc8). Package 0 makes managed apps read as
	// subscribed, so the "no own license" key uses the managed set instead.
	const auto appId = static_cast<uint32_t>(*gameId);
	const auto options = g_config.launchOptions.get();
	std::string option;

	if (options.contains(appId))
	{
		option = options.at(appId);
	}
	else if (options.contains(UINT32_MAX - 1) && g_config.isAddedAppId(appId)
		&& !StatsPolicy::hasNativeLicense(appId))
	{
		option = options.at(UINT32_MAX - 1);
	}
	else if (options.contains(UINT32_MAX))
	{
		option = options.at(UINT32_MAX);
	}

	if (option.empty())
	{
		return;
	}

	static const auto CMD_ARG = std::string("%command%");
	const size_t cmdPos = option.find(CMD_ARG);

	//Find and replace
	if (cmdPos != std::string::npos)
	{
		option.replace(cmdPos, CMD_ARG.size(), cmdline);
	}

	cmdline = option;
	cmd = cmdline.substr(0, cmdline.find_first_of(' '));
}

bool Apps::shouldDisableCloud(uint32_t appId)
{
	// Managed apps are injected into package 0 so Steam treats them as
	// owned.  Cloud saves still can't sync: Valve's cloud backend validates
	// ownership server-side and rejects the upload with "Access Denied"
	// (visible in cloud_log.txt).  Disable cloud for them explicitly so Steam
	// doesn't attempt the doomed sync and surface a cloud error to the user.
	// Steam's own ownership answer is never consulted: it flips to "not owned"
	// for genuinely owned apps while the client rebuilds its license set.
	return g_config.disableCloud.get() && g_config.isAddedAppId(appId);
}

bool Apps::shouldDisableUpdates(uint32_t appId)
{
	if (!g_config.disableUpdates.get())
	{
		return false;
	}

	const bool added = g_config.isAddedAppId(appId);
	if (!added)
	{
		CUser* user = getLocalUser();
		if (user == nullptr)
		{
			return false;
		}
		return !user->isSubscribed(appId);
	}

	// For AdditionalApps we want to suppress UPDATES (so Steam doesn't
	// re-fetch and overwrite the staged build) — but NOT suppress the
	// initial INSTALL.  Returning false from GetUpdateInfo
	// unconditionally made Steam think a not-yet-installed AddedApp had
	// "nothing to download", so the install hung in "Reconfiguring"
	// and got Suspended.  Only disable updates once the app is already
	// fully installed; while it's uninstalled / update-required, let
	// the real update info through so the download proceeds.
	if (g_pClientAppManager != nullptr)
	{
		const EAppState state = g_pClientAppManager->getAppInstallState(appId);
		if (!(state & k_EAppStateFullyInstalled))
		{
			return false;  // allow the install/download to start
		}
	}

	// Locked apps freeze on their pinned build.  But suppressing updates
	// UNCONDITIONALLY means Steam never installs the pinned build in the first
	// place (it stays on whatever is installed); allowing them unconditionally
	// makes Steam loop forever reconciling the pinned depot gid against
	// appinfo's public gid (commit pinned -> "Update Required" -> re-plan ->
	// commit -> ...).  Resolve both: suppress IFF the app's installed depots
	// already match its pins.  Not-yet-pinned -> allow the ONE downgrade to
	// run; once installed==pinned -> suppress so it freezes without looping.
	if (!g_config.isAppLocked(appId))
	{
		if (ManifestFetch::areProvidersOffline())
		{
			return true;  // providers offline: suppress updates
		}
		if (!g_config.autoUpdateApps.get())
		{
			// Global "auto-update apps" is off: freeze this unpinned app on
			// whatever build is installed (mirrors LuaTools' toggle).  Safe:
			// we are past the FULLY_INSTALLED gate so the initial install
			// already ran, and with no pin there is no gid rewrite -> no
			// reconcile loop.  A per-app pin takes the locked branch below
			// and is unaffected by this switch.
			return true;
		}
		return false;  // unlocked AddedApp: updates enabled (grab latest)
	}

	const bool atPinned = appAtPinnedGids(appId);
	g_pLog->infoOnce("Pin-lock %u: installed%s at pinned build -> updates %s\n",
	                 appId, atPinned ? "" : " NOT",
	                 atPinned ? "frozen" : "allowed (apply pin)");
	return atPinned;
}

/*
 * True when the app is being used through Family Sharing (legacy or New Steam
 * Families / FamilyGroups) without a directly owned license. SLSsteam PR #175:
 * forwarding such a borrowed session to the CM servers makes Valve start the
 * 180s family-lock timer, which terminates the game and disconnects the client
 * with "This account logged in on another computer" every 3-5 minutes.
 *
 * New Steam Families reports borrowed apps as self-owned in CheckAppOwnership
 * (owner == self), but the 0x35 "borrowed" byte is still set (PR #188), and the
 * GamesPlayed packet carries the lender as owner_id for borrowed sessions.
 */
static bool isFamilySharedApp(
	CUser* usr, const uint32_t appId, const uint32_t packetOwnerId = 0)
{
	if (!appId)
	{
		return false;
	}

	const bool hasSelf = g_currentSteamId.isSet();
	const uint32_t selfAccountId = g_currentSteamId.accountId();

	if (packetOwnerId && hasSelf && packetOwnerId != selfAccountId)
	{
		return true;
	}

	// Owner's own pooled copy: CheckAppOwnership reports owner == self with the
	// borrowed byte clear, but the license carries Steam's family-shared flag
	// (0x4000). Hiding these sessions too makes the CM servers blind to the
	// whole family pool, so the single-copy lock timer never starts — even if
	// the other member runs a vanilla client.
	if (ManifestDonor::appHasFamilySharedLicense(appId))
	{
		return true;
	}

	if (!usr)
	{
		return false;
	}

	AppOwnershipInfo_t info {};
	// Raw trampoline answer: not moon's mutated ownership state.
	if (!usr->checkAppOwnership(appId, &info))
	{
		return false;
	}

	// Legacy Family Sharing: Steam directly flags the ownership info.
	if (info.familyShared)
	{
		return true;
	}

	if (info.owner && hasSelf && info.owner != selfAccountId)
	{
		return true;
	}

	// New Steam Families: owner == self and the legacy flag cleared, but the
	// borrowed byte (0x35, surfaced as familyShared by the SDK struct) is set.
	return usr->isFamilyShared(appId);
}

void Apps::sendGamesPlayed(CNetPacket* pkt)
{
	auto msg = pkt->deserializeBody<CMsgClientGamesPlayed>();

	auto titles = g_config.gameTitles.get();
	const bool famBypass = g_config.disableFamilyLock.get();
	const uint32_t localAccountId = g_currentSteamId.accountId();
	CUser* usr = getLocalUser();

	// Report mode: every session stays in the packet (no hiding) so the client
	// shows in-game and the SteamNetworking/matchmaking session establishes —
	// coop needs both members visible to each other. Family-shared/borrowed
	// titles are presented as native owners; the incoming 9406/146 recv choke
	// is what neutralizes the single-copy lock kick, not presence hiding.
	for (int i = 0; i < msg.games_played_size(); i++)
	{
		auto game = msg.mutable_games_played(i);
		if (!game->game_id())
		{
			continue;
		}

		const uint64_t gameId = game->game_id();

		// Leave a non-Steam shortcut's title and 64-bit ID untouched.
		if (gameId & GAME_TYPE_SHORTCUT)
		{
			LOG_DEBUG("Preserving non-Steam shortcut %lu\n", gameId);
			continue;
		}

		const uint32_t fakeAppId = FakeAppIds::getFakeAppId(gameId);

		// Masked games run under their fake AppId (setAppIdForCurrentPipe), so
		// report that AppId in GamesPlayed as well. The CM servers then never
		// correlate this session with the real shared license — no family-lock
		// borrower sign-out, no recurring CM connection closes. Both family
		// members set the same FamilyShareFakeAppId, so matchmaking/p2p still
		// see a matching AppId on both sides and invites work.
		if (fakeAppId && static_cast<uint64_t>(fakeAppId) != gameId)
		{
			g_pLog->debugOnce("GamesPlayed %lu -> fake AppId %u (family mask)\n",
			                  gameId, fakeAppId);
			game->set_game_id(fakeAppId);
		}

		if (famBypass && !fakeAppId &&
		    isFamilySharedApp(usr, static_cast<uint32_t>(gameId), game->owner_id()))
		{
			if (!game->has_owner_id() || game->owner_id() != localAccountId)
			{
				g_pLog->debugOnce("Reporting family-shared app %lu as native owner (owner %u -> %u)\n",
				                  gameId, game->owner_id(), localAccountId);
				game->set_owner_id(localAccountId);
			}
		}

		if (titles.contains(gameId))
		{
			game->set_game_extra_info(titles[gameId]);
		}
		//This probably belongs into FakeAppIds, but the GameTitles does not so it stays here
		else if (fakeAppId)
		{
			char name[256] {}; //No clue how long titles can get
			int len = 0;

			if (privateApps.contains(static_cast<AppId_t>(gameId)))
			{
				strcpy(name, "Redacted");
				len = strlen(name);
			}
			else if (g_pClientApps)
			{
				len = g_pClientApps->getAppData(gameId, "common/name", name, sizeof(name));
			}

			if (len > 0)
			{
				LOG_DEBUG("AppName %s (%i)\n", name, len);
				game->set_game_extra_info(name);
			}
		}

		//msg->mutable_games_played(i)->ParseFromString(game.SerializeAsString());

		LOG_DEBUG("Playing game %lu with flags %u & pid %u\n", gameId, game->game_flags(), game->process_id());
	}

	if (msg.games_played_size() < 1)
	{
		const auto statusApp = g_config.idleStatus.get();
		if (statusApp.appId)
		{
			auto game = msg.add_games_played();
			game->set_game_id(statusApp.appId);
			game->set_game_extra_info(statusApp.title);
			game->set_game_flags(0);
			//game->set_game_flags(k_EGameFlagMultiplayer);

			AppOwnershipInfo_t info{};
			CUser* usr = getLocalUser();
			if (usr && usr->checkAppOwnership(statusApp.appId, &info))
			{
				//Lock the selected license
				game->set_owner_id(info.owner);
			}
			else
			{
				game->set_owner_id(g_currentSteamId.accountId());
			}
		}
	}

	pkt->serialize(msg);
}

void Apps::sendPICSInfoRequest(CNetPacket* pkt)
{
	const auto tokens = g_config.appTokens.get();
	auto msg = pkt->deserializeBody<CMsgClientPICSProductInfoRequest>();

	// Strip locally authoritative AddedApps from Steam's outgoing product-info
	// request. Their account access token may be denied even when our anonymous
	// CM fetch returned complete metadata; the resulting empty refresh clobbers
	// the startup splice. Protection is gated off after full installation and
	// deliberately has no time/count limit.
	{
		std::vector<uint32_t> requested;
		requested.reserve(static_cast<size_t>(msg.apps_size()));
		for (int i = 0; i < msg.apps_size(); ++i)
			requested.push_back(msg.apps(i).appid());

		const auto strip = SynthMark::stripIndices(
		    requested, [](uint32_t appId) { return permitSynthStrip(appId); });

		std::vector<uint32_t> hidden;
		hidden.reserve(strip.size());
		for (int idx : strip) // descending, safe for in-place delete
		{
			g_pLog->debugOnce("PICS-request: stripping locally authoritative app %u\n",
			                  msg.apps(idx).appid());
			hidden.push_back(msg.apps(idx).appid());
			msg.mutable_apps()->DeleteSubrange(idx, 1);
		}
		// Steam asks for an app's metadata until it gets an answer, so the
		// answer to this request also carries the hidden apps' metadata.
		CMsgProtoBufHeader header;
		if (!hidden.empty() && msg.meta_data_only() &&
		    pkt->deserializeHeader(header) && header.has_jobid_source())
			PICS::noteHiddenApps(header.jobid_source(), std::move(hidden));
	}

	// We intentionally do NOT add AdditionalApps to Steam's outgoing PICS
	// product-info requests.  This mirrors the upstream LumaCore design:
	// ownership is established purely by the package-0 AppIdVec injection in
	// PackagePatch plus the CheckAppOwnership patch, and Steam fetches the
	// product info for those apps through its own normal request/response
	// handshake.  Injecting appids here (or forcing meta_data_only=false)
	// makes Steam follow up forever for buffers it never asked for, which
	// hangs the client at "Loading user data".  We only attach an access
	// token to apps Steam is ALREADY asking about, so the CM returns a real
	// product-info buffer for them.
	for (int i = 0; i < msg.apps_size(); i++)
	{
		auto app = msg.mutable_apps(i);
		if (tokens.contains(app->appid()))
		{
			app->set_access_token(tokens.at(app->appid()));
			g_pLog->debug("PICS-request: attached access token for %u\n", app->appid());
		}
	}

	std::stringstream sentIds;
	for (int i = 0; i < msg.apps_size(); ++i)
	{
		if (i) sentIds << ',';
		sentIds << msg.apps(i).appid();
	}
	g_pLog->debugOnce("PICS-request: apps=%d packages=%d ids=[%s]\n",
	                  msg.apps_size(), msg.packages_size(), sentIds.str().c_str());
	pkt->serialize(msg);
}

void Apps::sendMsg(CNetPacket *pkt)
{
	switch(pkt->getProtoBufType())
	{
		case k_EMsgClientPICSProductInfoRequest:
			sendPICSInfoRequest(pkt);
			break;

		case k_EMsgClientGamesPlayed:
		case k_EMsgClientGamesPlayedNoDataBlob:
		case k_EMsgClientGamesPlayedWithDataBlob:
			sendGamesPlayed(pkt);
			break;
		default:
			break;
	}
}

/*
 * Send-side drop for outbound CM frames. Report mode keeps everything: the
 * session, the in-game status and the RichPresence upload all go through so
 * both family members see each other in-game and their SteamNetworking /
 * matchmaking / p2p sessions establish (coop off one license). The single-copy
 * lock kick is neutralized on the recv side instead — EMsg 9406
 * (SharedLibraryStopPlaying) and the 146 FamilyGroups pushes are choked before
 * Steam dispatches them, so the timer's soft-kill never lands.
 */
bool Apps::shouldChokeSendPacket(const CNetPacket* pkt)
{
	if (!pkt || !pkt->isValid() || !pkt->isProtoBuf())
	{
		return false;
	}

	if (!g_config.disableFamilyLock.get())
	{
		return false;
	}

	// Report mode: no outbound frames dropped. RichPresenceUpload (7501) and
	// GamesPlayed (742/5410) all reach the CM servers.
	return false;
}

void Apps::setConfigStoreString(const char* key, const char* value)
{
	if (!key || !value || !std::string_view(key).starts_with("WebStorage\\PrivateApps"))
	{
		return;
	}

	LOG_DEBUG("%s -> %s\n", key, value);

	// Steam stores the list as a JSON array ([730,240,440]). Anything that is
	// not a plain app id is skipped: this runs inside a Steam caller, so a
	// throw would unwind into the client.
	std::string_view list(value);
	if (list.starts_with('['))
	{
		list.remove_prefix(1);
	}
	if (list.ends_with(']'))
	{
		list.remove_suffix(1);
	}

	std::unordered_set<AppId_t> apps;
	while (!list.empty())
	{
		const auto comma = list.find(',');
		const auto item = list.substr(0, comma);
		list.remove_prefix(comma == std::string_view::npos ? list.size() : comma + 1);

		AppId_t appId = 0;
		const auto [end, ec] = std::from_chars(item.data(), item.data() + item.size(), appId);
		if (ec != std::errc() || end != item.data() + item.size() || !appId)
		{
			g_pLog->debug("%.*s is not an app id! Skipping\n", static_cast<int>(item.size()), item.data());
			continue;
		}

		apps.emplace(appId);
		g_pLog->debug("Added %u to privateApps\n", appId);
	}

	privateApps.set(std::move(apps));
}
