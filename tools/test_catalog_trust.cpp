// A published locator catalog names a target only while the bytes it matched
// still match the compiled signature; otherwise the embedded resolver runs for
// that locator and every later one.
// Build: make test-catalog-trust (links the whole object set).
#include "../src/globals.hpp"
#include "../src/log.hpp"
#include "../src/pattern_catalog.hpp"
#include "../src/patterns.hpp"
#include "../src/utils.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <memory>
#include <string>

extern "C" char __executable_start;
extern "C" char etext;

// Linked with -Wl,--wrap=LM_EnumSegments: counts reads of the process
// segments (libmem's LM_FindSegment walks them too).
static int g_segmentWalks = 0;
extern "C" lm_bool_t __real_LM_EnumSegments(
	lm_bool_t (*callback)(lm_segment_t*, lm_void_t*), lm_void_t* arg);
extern "C" lm_bool_t __wrap_LM_EnumSegments(
	lm_bool_t (*callback)(lm_segment_t*, lm_void_t*), lm_void_t* arg)
{
	++g_segmentWalks;
	return __real_LM_EnumSegments(callback, arg);
}

static int g_failures = 0;
#define CHECK(cond, msg)                                               \
	do {                                                               \
		if (!(cond)) { std::printf("FAIL: %s\n", msg); ++g_failures; } \
		else         { std::printf("ok:   %s\n", msg); }               \
	} while (0)

namespace
{

// Executable bytes that match no compiled signature.
__attribute__((noinline)) int anchor(int value)
{
	return value * 3 + 1;
}

const char* followModeName(MemHlp::SigFollowMode mode)
{
	switch (mode)
	{
		case MemHlp::SigFollowMode::Relative: return "Relative";
		case MemHlp::SigFollowMode::PrologueUpwards: return "PrologueUpwards";
		default: return "None";
	}
}

// A catalog for this binary in which every steamclient locator, matched or
// targeted, points at `anchor`.
std::string catalogFor(const std::string& path, std::uint64_t rva,
                       const char* source = "deterministic",
                       const char* resolver = "signature",
                       bool includeMatchRva = true,
                       std::uint64_t revision = 1,
                       const char* overrideSignature = nullptr)
{
	const auto size = std::filesystem::file_size(path);
	std::string body = "schema = 1\nplatform = \"linux64\"\ncomponent = \"steamclient\"\n"
	                   "module_name = \"steamclient.so\"\nmodule_sha256 = \"" +
	                   Utils::getFileSHA256(path.c_str()) + "\"\nmodule_size = " +
	                   std::to_string(size) + "\ngnu_build_id = \"" +
	                   Utils::getBuildId(path.c_str()) + "\"\nsteam_version = 1\n"
	                   "consumer_commit = \"" + std::string(40, 'a') + "\"\n"
	                   "minimum_consumer_schema = 1\nrevision = " +
	                   std::to_string(revision) + "\nsource = \"" + source + "\"\n";
	for (const Pattern_t* pattern : Patterns::patterns())
	{
		// Unported locators carry no signature, so a refresh never lists them.
		if (pattern->module == &g_modSteamUI || pattern->pattern.empty()) continue;
		const std::string sig = overrideSignature ? overrideSignature : pattern->pattern;
		body += "\n[[locators]]\nsymbol = \"" + pattern->symbol + "\"\nname = \"" +
		        pattern->name + "\"\ntarget_rva = " + std::to_string(rva) + "\n";
		if (includeMatchRva)
			body += "match_rva = " + std::to_string(rva) + "\n";
		body += "signature = \"" + sig + "\"\nfollow_mode = \"" +
		        followModeName(pattern->followMode) + "\"\nresolver = \"" + resolver +
		        "\"\nrequired = " + (pattern->optional ? "false" : "true") +
		        "\nmatch_count = 1\ntarget_count = 1\n";
	}
	return body;
}

} // namespace

int main()
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	char home[] = "/tmp/test_catalog_trust_XXXXXX";
	if (!mkdtemp(home)) return 2;
	setenv("HOME", home, 1);
	setenv("XDG_CONFIG_HOME", home, 1);
	const std::string logPath = std::string(home) + "/test.log";
	g_pLog = std::unique_ptr<CLog>(new CLog(logPath.c_str()));

	// This binary stands in for steamclient.so.
	const std::string self = std::filesystem::read_symlink("/proc/self/exe");
	g_modSteamClient.base = reinterpret_cast<lm_address_t>(&__executable_start);
	g_modSteamClient.end = reinterpret_cast<lm_address_t>(&etext);
	g_modSteamClient.size = g_modSteamClient.end - g_modSteamClient.base;
	std::strncpy(g_modSteamClient.path, self.c_str(), sizeof(g_modSteamClient.path) - 1);

	// The first pass applies the compiled optional flags the catalog must repeat.
	g_segmentWalks = 0;
	(void)Patterns::init();
	const int coldWalks = g_segmentWalks;
	const std::uint64_t rva =
		reinterpret_cast<lm_address_t>(&anchor) - g_modSteamClient.base;
	const auto dir = std::filesystem::path(home) / "SLSsteam" / "patterns" / "steamclient";
	std::filesystem::create_directories(dir);
	std::ofstream(dir / (Utils::getFileSHA256(self.c_str()) + ".toml"), std::ios::binary)
		<< catalogFor(self, rva);

	g_segmentWalks = 0;
	(void)Patterns::init();
	const int catalogWalks = g_segmentWalks;
	CHECK(coldWalks == 1 && catalogWalks == 1,
	      ("one locator pass reads the process segments once (cold " +
	       std::to_string(coldWalks) + ", catalog " + std::to_string(catalogWalks) + ")").c_str());
	const lm_address_t named = g_modSteamClient.base + static_cast<lm_address_t>(rva);
	bool used = false;
	for (const Pattern_t* pattern : Patterns::patterns())
		used = used || pattern->address == named;
	CHECK(!used, "a catalog target whose bytes no longer match the signature is not used");
	std::ifstream logFile(logPath);
	std::stringstream log;
	log << logFile.rdbuf();
	std::size_t rejected = 0;
	for (auto at = log.str().find("Pattern catalog entry for"); at != std::string::npos;
	     at = log.str().find("Pattern catalog entry for", at + 1))
		++rejected;
	CHECK(rejected == 1, "the first rejected entry drops the rest of the catalog");
	CHECK(anchor(1) == 4, "the stand-in code still runs");

	// A model-validated catalog delivers target_rva without match_rva because
	// the compiled signature drifted on a newer Steam build; executable targets
	// are accepted, while deterministic catalogs cannot smuggle matchless entries.
	const auto catalogPath = dir / (Utils::getFileSHA256(self.c_str()) + ".toml");
	std::ofstream(catalogPath, std::ios::binary | std::ios::trunc)
		<< catalogFor(self, rva, "deterministic", "model-validated", false, 2);
	(void)Patterns::init();
	bool usedFromDeterministic = false;
	for (const Pattern_t* pattern : Patterns::patterns())
		usedFromDeterministic = usedFromDeterministic || pattern->address == named;
	CHECK(!usedFromDeterministic,
	      "deterministic catalog cannot use matchless model-validated entries");

	std::ofstream(catalogPath, std::ios::binary | std::ios::trunc)
		<< catalogFor(self, rva, "model-validated", "model-validated", false, 3);
	(void)Patterns::init();
	bool usedFromModel = false;
	for (const Pattern_t* pattern : Patterns::patterns())
		usedFromModel = usedFromModel || pattern->address == named;
	CHECK(usedFromModel,
	      "model-validated catalog accepts executable target_rva without match_rva");
	const auto localCacheDir = dir.parent_path() / "local" / "steamclient";
	CHECK(!std::filesystem::exists(localCacheDir) || std::filesystem::is_empty(localCacheDir),
	      "matchless model-validated pass does not write a partial local cache that shadows it");

	// A signed catalog published against an older compiled signature literal
	// still resolves executable targets cleanly after patterns.cpp evolves.
	std::ofstream(catalogPath, std::ios::binary | std::ios::trunc)
		<< catalogFor(self, rva, "deterministic", "signature", true, 4, "90 90 90");
	(void)Patterns::init();
	bool usedFromEvolved = false;
	for (const Pattern_t* pattern : Patterns::patterns())
		usedFromEvolved = usedFromEvolved || pattern->address == named;
	CHECK(usedFromEvolved,
	      "signed catalog with older signature literal still resolves executable target_rva");
	CHECK(!std::filesystem::exists(localCacheDir) || std::filesystem::is_empty(localCacheDir),
	      "evolved-signature catalog pass does not write a mismatched local cache");

	if (g_failures == 0) std::printf("\nall catalog trust checks passed\n");
	else std::printf("\n%d catalog trust check(s) FAILED\n", g_failures);
	std::fflush(stdout);
	std::_Exit(g_failures == 0 ? 0 : 1);
}
