// SPDX-License-Identifier: AGPL-3.0-only
//
// Standalone tests for strict parsing of the deferred Proton mapping file.

#include "../src/feats/pending_proton.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string_view>

static int g_failures = 0;

#define CHECK(cond, msg)                                                     \
	do {                                                                     \
		if (!(cond)) { std::printf("FAIL: %s\n", msg); ++g_failures; }       \
		else         { std::printf("ok:   %s\n", msg); }                     \
	} while (0)

static bool has(const std::set<uint32_t>& ids, uint32_t id)
{
	return ids.find(id) != ids.end();
}

int main()
{
	CHECK(AppInfoProvision::requiresProtonMapping(
	          /*keptDepots=*/1, {}, "windows"),
	      "windows-only common metadata covers depots without an oslist");
	CHECK(!AppInfoProvision::requiresProtonMapping(
	          /*keptDepots=*/1, {}, "windows,linux"),
	      "common metadata with native Linux support does not force Proton");
	CHECK(!AppInfoProvision::requiresProtonMapping(
	          /*keptDepots=*/1, {}, ""),
	      "unknown platform metadata does not alter synthetic app behavior");
	CHECK(!AppInfoProvision::requiresProtonMapping(
	          /*keptDepots=*/0, {}, "windows"),
	      "an app without usable content is not made installable by Proton alone");
	CHECK(AppInfoProvision::requiresProtonMapping(
	          /*keptDepots=*/1, {"linux"}, "windows"),
	      "app metadata that excludes Linux forces Proton even for a Linux-tagged depot");
	// Regression: a Windows/macOS-only title whose Windows depot is mis-tagged
	// "windows,linux" (app 2497920) must still force Proton — common.oslist is
	// authoritative over the unreliable per-depot union.
	CHECK(AppInfoProvision::requiresProtonMapping(
	          /*keptDepots=*/1, {"windows", "linux", "macos"}, "windows,macos"),
	      "mis-tagged windows,linux depot does not defeat a non-Linux app list");
	// A genuine native Linux depot with matching app-level support is untouched.
	CHECK(!AppInfoProvision::requiresProtonMapping(
	          /*keptDepots=*/1, {"windows", "linux"}, "windows,macos,linux"),
	      "native Linux depot with app-level Linux support is not forced");
	// App declares Linux but no surviving depot provides it (linux depot dropped
	// for a missing key): only non-Linux content installs, so force Proton.
	CHECK(AppInfoProvision::requiresProtonMapping(
	          /*keptDepots=*/1, {"windows"}, "windows,macos,linux"),
	      "app-level Linux without a surviving Linux depot still forces Proton");
	// Regression: BeamNG.drive (284160) ships its only content depot without an
	// oslist next to Windows-tagged redistributables; that depot serves Linux.
	{
		std::set<std::string> os;
		AppInfoProvision::addDepotPlatforms(os, "windows");
		AppInfoProvision::addDepotPlatforms(os, "");
		CHECK(!AppInfoProvision::requiresProtonMapping(
		          /*keptDepots=*/3, os, "windows,linux"),
		      "a depot without an oslist provides the app's native Linux build");
		CHECK(AppInfoProvision::requiresProtonMapping(
		          /*keptDepots=*/3, os, "windows"),
		      "a depot without an oslist does not invent Linux support");
		// GTA IV (12210): no common.oslist, untagged content beside Windows depots.
		CHECK(AppInfoProvision::requiresProtonMapping(
		          /*keptDepots=*/3, os, ""),
		      "without app-level Linux an untagged depot does not prove native");
		std::set<std::string> untagged;
		AppInfoProvision::addDepotPlatforms(untagged, "");
		CHECK(!AppInfoProvision::requiresProtonMapping(
		          /*keptDepots=*/1, untagged, ""),
		      "only untagged depots and no platform metadata keep native behavior");
		// Shared untagged content beside a Windows depot, while the Linux depot
		// was dropped for having no key: the untagged depot is not the build.
		CHECK(AppInfoProvision::requiresProtonMapping(
		          /*keptDepots=*/3, os, "windows,linux", /*linuxDepotDropped=*/true),
		      "an untagged depot is not the Linux build when the Linux depot was dropped");
	}
	CHECK(AppInfoProvision::classifyProtonNeed(
	          /*keptDepots=*/1, {}, "windows") ==
	          AppInfoProvision::ProtonNeed::DefaultOrOverride,
	      "pure windows app can inherit Steam's global default");
	CHECK(AppInfoProvision::classifyProtonNeed(
	          /*keptDepots=*/1, {"windows", "macos"}, "windows,macos") ==
	          AppInfoProvision::ProtonNeed::DefaultOrOverride,
	      "windows+macos app without linux can inherit Steam's global default");
	CHECK(AppInfoProvision::classifyProtonNeed(
	          /*keptDepots=*/1, {"windows"}, "windows,macos,linux") ==
	          AppInfoProvision::ProtonNeed::ExplicitOverride,
	      "hybrid app whose linux depot is missing needs an explicit override");
	CHECK(AppInfoProvision::classifyProtonNeed(
	          /*keptDepots=*/1, {"windows", "*"}, "windows,linux",
	          /*linuxDepotDropped=*/true) ==
	          AppInfoProvision::ProtonNeed::ExplicitOverride,
	      "hybrid app with dropped linux depot + untagged shared depot needs explicit override");
	CHECK(AppInfoProvision::classifyProtonNeed(
	          /*keptDepots=*/1, {"windows", "*"}, "") ==
	          AppInfoProvision::ProtonNeed::ExplicitOverride,
	      "missing common.oslist stays conservative with an explicit override");
	CHECK(AppInfoProvision::classifyProtonNeed(
	          /*keptDepots=*/1, {"windows", "linux"}, "windows,linux") ==
	          AppInfoProvision::ProtonNeed::None,
	      "native linux app needs no Proton mapping");
	CHECK(AppInfoProvision::classifyProtonNeed(
	          /*keptDepots=*/0, {}, "windows") ==
	          AppInfoProvision::ProtonNeed::None,
	      "zero content depots need no Proton mapping");

	std::ifstream provisionSource("src/feats/appinfo_provision.cpp");
	const std::string provisionText(
		(std::istreambuf_iterator<char>(provisionSource)),
		std::istreambuf_iterator<char>());
	CHECK(provisionText.find("requiresProtonMapping(") != std::string::npos &&
	          provisionText.find("keptContent") != std::string::npos,
	      "depot pruning uses the platform fallback only for retained content");
	CHECK(provisionText.find("cachedWireRequiresProton(wire)") !=
	          std::string::npos,
	      "startup migrates validated caches created before the platform fix");

	{
		const auto parsed = AppInfoProvision::parsePendingProtonText(
		    "  123\n4294967295\n123\t\n");
		CHECK(parsed.status == AppInfoProvision::PendingProtonParseStatus::Valid,
		      "valid mapping file accepts whitespace and duplicate ids");
		CHECK(parsed.ids.size() == 2 && has(parsed.ids, 123) &&
		          has(parsed.ids, 4294967295u),
		      "valid mapping file keeps the complete uint32 id set");
	}

	{
		const auto parsed = AppInfoProvision::parsePendingProtonText(
		    "123\nnot-an-appid\n456\n");
		CHECK(parsed.status == AppInfoProvision::PendingProtonParseStatus::Invalid,
		      "malformed token invalidates the whole mapping file");
	}

	{
		const auto parsed = AppInfoProvision::parsePendingProtonText("0\n");
		CHECK(parsed.status == AppInfoProvision::PendingProtonParseStatus::Invalid,
		      "zero is not a valid Proton mapping appid");
	}

	{
		const auto parsed = AppInfoProvision::parsePendingProtonText(
		    "4294967296\n");
		CHECK(parsed.status == AppInfoProvision::PendingProtonParseStatus::Invalid,
		      "overflowing appids are rejected instead of truncated");
	}

	{
		const auto parsed = AppInfoProvision::parsePendingProtonText("+123\n");
		CHECK(parsed.status == AppInfoProvision::PendingProtonParseStatus::Invalid,
		      "non-decimal token syntax is rejected");
	}

	{
		const auto parsed = AppInfoProvision::parsePendingProtonText(" \n\t");
		CHECK(parsed.status == AppInfoProvision::PendingProtonParseStatus::Valid &&
		          parsed.ids.empty(),
		      "an empty mapping file is valid and contains no ids");
	}

	if (g_failures == 0) { std::printf("\nALL PASS\n"); return 0; }
	std::printf("\n%d CHECK(S) FAILED\n", g_failures);
	return 1;
}
