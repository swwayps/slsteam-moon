// Generated legacy CD keys (Apps::makeLegacyCDKey, used by the GetLegacyCDKey
// hook). Build and run: make test-legacy-cdkey
#include "../src/feats/apps.hpp"
#include "../src/log.hpp"

#include "base64/base64.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

namespace
{
int failures = 0;

void check(bool condition, const char* message)
{
	std::printf("%s: %s\n", condition ? "ok" : "FAIL", message);
	if (!condition) ++failures;
}

bool hasKeyShape(const std::string& key)
{
	if (key.size() != 19)
	{
		return false;
	}

	for (std::size_t i = 0; i < key.size(); i++)
	{
		const char c = key[i];
		const bool dash = (i + 1) % 5 == 0;
		const bool valid = dash
			? c == '-'
			: (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
		if (!valid)
		{
			return false;
		}
	}
	return true;
}
}

std::unique_ptr<CLog> g_pLog = std::make_unique<CLog>("");
CLog::CLog(const char*) {}
CLog::~CLog() = default;
LogLevel CLog::getMinLevel() { return LogLevel::Warn; }

int main()
{
	const std::string key = Apps::makeLegacyCDKey(12345678u, 298110u);
	check(hasKeyShape(key), "a key is four dash-separated groups of four A-Z/0-9");
	check(Apps::makeLegacyCDKey(12345678u, 298110u) == key,
	      "the same account and app always get the same key");
	check(Apps::makeLegacyCDKey(12345678u, 47780u) != key,
	      "another app gets another key");

	// steamclient.so and steamui.so draw from the C library generator, so
	// making a key must leave its sequence alone.
	std::srand(7);
	const int expected = std::rand();
	std::srand(7);
	(void)Apps::makeLegacyCDKey(12345678u, 298110u);
	check(std::rand() == expected, "making a key leaves the process rand() sequence alone");

	const std::string pop = Apps::makeLegacyProofOfPurchaseTicket(12345678u, 2857020u, 1u, 2u);
	check(pop.size() > 99 && pop.size() < 0x200,
	      "proof-of-purchase ticket length satisfies steamclient (> 99, < 0x200)");
	check(pop.find('=') == std::string::npos,
	      "proof-of-purchase ticket has no Base64 padding");
	const std::string header = base64::from_base64(pop.substr(0, 8));
	check(header.size() == 6, "first 8 Base64 chars decode to 6 header bytes");
	check(static_cast<uint8_t>(header[0]) == 1u, "ticket header version is 1");
	check(static_cast<uint8_t>(header[1]) == 1u, "ticket header universe matches Public (1)");
	const uint16_t decodedRev = static_cast<uint16_t>(
		static_cast<uint8_t>(header[2]) |
		(static_cast<uint16_t>(static_cast<uint8_t>(header[3])) << 8));
	check(decodedRev == 2u, "ticket header little-endian revision matches requested revision");
	check(Apps::makeLegacyProofOfPurchaseTicket(12345678u, 2857020u, 1u, 2u) == pop,
	      "same account, app, universe, revision yields same proof-of-purchase ticket");
	check(Apps::makeLegacyProofOfPurchaseTicket(12345678u, 2857030u, 1u, 2u) != pop,
	      "another app gets another proof-of-purchase ticket");

	const std::string popDefaultUniv = Apps::makeLegacyProofOfPurchaseTicket(12345678u, 2857020u, 0u, 0x1234u);
	const std::string hdrDefault = base64::from_base64(popDefaultUniv.substr(0, 8));
	check(static_cast<uint8_t>(hdrDefault[1]) == 1u,
	      "unset universe (0) defaults to Public (1)");
	const uint16_t decodedRev2 = static_cast<uint16_t>(
		static_cast<uint8_t>(hdrDefault[2]) |
		(static_cast<uint16_t>(static_cast<uint8_t>(hdrDefault[3])) << 8));
	check(decodedRev2 == 0x1234u, "multi-byte revision is encoded little-endian");

	std::srand(7);
	(void)Apps::makeLegacyProofOfPurchaseTicket(12345678u, 2857020u, 1u, 1u);
	check(std::rand() == expected, "making a proof-of-purchase ticket leaves rand() alone");

	std::printf("%d failure(s)\n", failures);
	return failures == 0 ? 0 : 1;
}
