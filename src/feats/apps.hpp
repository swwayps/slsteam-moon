#pragma once

#include "../mtvar.hpp"
#include "../sdk/types.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>

class CNetPacket;
class CSteamId;

template<typename T> class CUtlVector;

struct AppOwnershipInfo_t;
struct AppStateInfo_t;
struct DepotInfo_t;

namespace Apps
{
	extern bool applistRequested;
	// Written by the config-store detour, read by the presence sender.
	extern MTVariable<std::unordered_set<uint32_t>> privateApps;

	bool unlockApp(uint32_t appId, AppOwnershipInfo_t* info, const CSteamId& ownerId);
	bool unlockApp(uint32_t appId, AppOwnershipInfo_t* info);

	void buildDepotDependency(uint32_t appId, CUtlVector<DepotInfo_t>* depots, CUtlVector<DepotInfo_t>* sharedDepots);
	bool checkAppOwnership(uint32_t appId, AppOwnershipInfo_t* info);
	void getAppStateInfo(uint32_t appId, AppStateInfo_t* info);
	void setLegacyCDKey(uint32_t appId, const char* currentKey = nullptr);
	// The generated key for an app without a configured one: 4 * 4 A-Z/0-9.
	std::string makeLegacyCDKey(uint32_t accountId, uint32_t appId);
	// Generated key for apps/DLCs with extended/LegacyKeyProofOfPurchaseTicket.
	// Base64 of 78 bytes (104 chars, > 99): version=1, universe, little-endian
	// uint16 revision >= ProofOfPurchaseTicketRevision, deterministic body.
	std::string makeLegacyProofOfPurchaseTicket(
		uint32_t accountId, uint32_t appId, uint8_t universe, uint16_t revision);
	void getSubscribedApps(uint32_t* appList, uint32_t size, uint32_t& count);
	void spawnGame(const GameId_t* gameId, std::string& cmd, std::string& cmdline);

	// Publish the two independent sources behind the managed-DLC membership
	// query. Appinfo refreshes replace only discoveries; config reloads replace
	// only explicit DlcData entries.
	void setDiscoveredAppDlcIds(const std::vector<uint32_t>& dlcIds);
	void setConfiguredAppDlcIds(const std::vector<uint32_t>& dlcIds);
	bool isAddedAppDlcId(uint32_t appId);

	bool shouldDisableCloud(uint32_t appId);
	bool shouldDisableUpdates(uint32_t appId);

	void sendGamesPlayed(CNetPacket* packet);
	void sendPICSInfoRequest(CNetPacket* packet);
	void sendMsg(CNetPacket* packet);
	// Drop an outbound CM frame before Steam sends it: Rich Presence uploads
	// for family-shared apps leak the borrowed session to the CM servers and
	// start the 180s family-lock timer ("This account logged in on another
	// computer"). SLSsteam PR #175.
	bool shouldChokeSendPacket(const CNetPacket* packet);

	void setConfigStoreString(const char* key, const char* value);
};
