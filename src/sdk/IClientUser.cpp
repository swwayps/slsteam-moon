#include "IClientUser.hpp"

#include "CSteamEngine.hpp"
#include "CUser.hpp"
#include "../globals.hpp"
#include "../hooks.hpp"
#include "../log.hpp"
#include "../memhlp.hpp"
#include "../vftableinfo.hpp"

#include <cstring>


bool IClientUser::loggedOn()
{
	const auto original = Hooks::IClientUser_BLoggedOn.originalFn.fn;
	return original && original(this);
}

CSteamId IClientUser::getSteamId()
{
	const auto original = Hooks::IClientUser_GetSteamId.originalFn.fn;
	return original ? original(this) : CSteamId();
}

bool IClientUser::setLegacyCDKey(const AppId_t appId, const char* key)
{
	const bool success = MemHlp::callVFunc<bool(*)(void*, AppId_t, const char*)>(VFTIndexes::IClientUser::SetLegacyCDKey.index, this, appId, key);

	if (!success)
	{
		return false;
	}

	LegacyCDKeyRegistered_t cb {};
	cb.result = k_EResultOK;
	cb.appId = appId;

	const size_t size = std::strlen(key);
	const size_t maxSize = sizeof(cb.key);

	if (size < maxSize)
	{
		std::memcpy(cb.key, key, size + 1);
	}
	else
	{
		LOG_ERROR("CDKey for %u too big to post callback! Skipping...\n", appId);
		return true;
	}

	if (CUser* user = getLocalUser())
	{
		user->postCallback(ECallbackType::LegacyCDKeyReceived_t, &cb, sizeof(cb));
	}

	return true;
}


bool IClientUser::updateAppOwnershipTicket(const AppId_t appId, const bool staleOnly)
{
	return Hooks::IClientUser_BUpdateAppOwnershipTicket.originalFn.fn(this, appId, staleOnly);
}
