// Unit tests for CompatTool::parseDefaultTool — reading the user's default
// Steam Play compatibility tool (the "0" key in CompatToolMapping) out of a
// config.vdf text body.
//
// Build (from repo root):
//   g++ -std=c++20 -I include tools/test_compattool.cpp -o /tmp/test_compattool && /tmp/test_compattool

#include "../src/feats/compattool.hpp"

#include <cstdio>
#include <string>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK_EQ(got, want, msg)                                              \
	do {                                                                      \
		++g_checks;                                                           \
		std::string g = (got), w = (want);                                    \
		if (g != w) {                                                         \
			std::printf("FAIL: %s (got \"%s\", want \"%s\")\n",               \
			            msg, g.c_str(), w.c_str());                           \
			++g_failures;                                                     \
		}                                                                     \
	} while (0)

int main()
{
	// Realistic config.vdf slice: per-app entries plus the "0" default.
	const std::string full =
		"\"InstallConfigStore\"\n{\n\t\"Software\"\n\t{\n\t\t\"Valve\"\n"
		"\t\t{\n\t\t\t\"Steam\"\n\t\t\t{\n"
		"\t\t\t\t\"CompatToolMapping\"\n\t\t\t\t{\n"
		"\t\t\t\t\t\"3949040\"\n\t\t\t\t\t{\n"
		"\t\t\t\t\t\t\"name\"\t\t\"proton_experimental\"\n"
		"\t\t\t\t\t\t\"config\"\t\t\"\"\n"
		"\t\t\t\t\t\t\"priority\"\t\t\"250\"\n\t\t\t\t\t}\n"
		"\t\t\t\t\t\"0\"\n\t\t\t\t\t{\n"
		"\t\t\t\t\t\t\"name\"\t\t\"proton-cachyos\"\n"
		"\t\t\t\t\t\t\"config\"\t\t\"\"\n"
		"\t\t\t\t\t\t\"priority\"\t\t\"75\"\n\t\t\t\t\t}\n"
		"\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n}\n";
	CHECK_EQ(CompatTool::parseDefaultTool(full), "proton-cachyos",
	         "reads the default tool from the \"0\" key");

	// Default appears before any per-app entry.
	const std::string defaultFirst =
		"\"CompatToolMapping\"\n{\n"
		"\t\"0\"\n\t{\n\t\t\"name\"\t\t\"proton_9\"\n\t\t\"priority\"\t\t\"75\"\n\t}\n"
		"\t\"638510\"\n\t{\n\t\t\"name\"\t\t\"proton_experimental\"\n\t}\n}\n";
	CHECK_EQ(CompatTool::parseDefaultTool(defaultFirst), "proton_9",
	         "default-first layout");

	// No "0" default set -> empty (caller falls back to experimental).
	const std::string noDefault =
		"\"CompatToolMapping\"\n{\n"
		"\t\"284160\"\n\t{\n\t\t\"name\"\t\t\"proton_experimental\"\n\t}\n}\n";
	CHECK_EQ(CompatTool::parseDefaultTool(noDefault), "",
	         "no default key -> empty");

	// Empty mapping block -> empty.
	CHECK_EQ(CompatTool::parseDefaultTool("\"CompatToolMapping\"\n{\n}\n"), "",
	         "empty mapping -> empty");

	// No CompatToolMapping at all -> empty.
	CHECK_EQ(CompatTool::parseDefaultTool("\"Steam\"\n{\n}\n"), "",
	         "no mapping block -> empty");

	// App ids containing the digit 0 must not be mistaken for the "0" key.
	const std::string trickyIds =
		"\"CompatToolMapping\"\n{\n"
		"\t\"100\"\n\t{\n\t\t\"name\"\t\t\"a\"\n\t}\n"
		"\t\"284160\"\n\t{\n\t\t\"name\"\t\t\"b\"\n\t}\n"
		"\t\"3949040\"\n\t{\n\t\t\"name\"\t\t\"c\"\n\t}\n}\n";
	CHECK_EQ(CompatTool::parseDefaultTool(trickyIds), "",
	         "ids with 0 digits are not the default key");

	// Malformed (unbalanced) input must not crash and returns empty.
	CHECK_EQ(CompatTool::parseDefaultTool("\"CompatToolMapping\"\n{\n\t\"0\"\n\t{"), "",
	         "unbalanced object -> empty (no crash)");

	// An app counts as mapped only through a key directly inside the block.
	// The same id later in config.vdf (here a depots entry) or as a value
	// must not suppress the Proton mapping.
	const std::string laterDepot =
		"\"Steam\"\n{\n"
		"\t\"CompatToolMapping\"\n\t{\n"
		"\t\t\"7\"\n\t\t{\n\t\t\t\"name\"\t\t\"x\"\n\t\t\t\"priority\"\t\t\"42\"\n\t\t}\n"
		"\t}\n"
		"\t\"depots\"\n\t{\n\t\t\"42\"\n\t\t{\n\t\t\t\"CDN\"\t\t\"1\"\n\t\t}\n\t}\n}\n";
	CHECK_EQ(CompatTool::hasAppMapping(laterDepot, 42) ? "mapped" : "absent", "absent",
	         "an id outside the block or used as a value is not a mapping");
	CHECK_EQ(CompatTool::hasAppMapping(laterDepot, 7) ? "mapped" : "absent", "mapped",
	         "a key inside the block is a mapping");
	CHECK_EQ(CompatTool::hasAppMapping("\"Steam\"\n{\n}\n", 7) ? "mapped" : "absent", "absent",
	         "no mapping block -> not mapped");

	// parseAppTool and parseAllMappings read exact per-app tool names inside
	// CompatToolMapping and ignore entries outside the block or braces in values.
	{
		const std::string mixed =
			"\"Steam\"\n{\n"
			"\t\"CompatToolMapping\"\n\t{\n"
			"\t\t\"0\"\n\t\t{\n\t\t\t\"name\"\t\t\"default-tool\"\n\t\t\t\"config\"\t\t\"{}\"\n\t\t\t\"priority\"\t\t\"75\"\n\t\t}\n"
			"\t\t\"2369390\"\n\t\t{\n\t\t\t\"name\"\t\t\"removed-tool\"\n\t\t\t\"config\"\t\t\"\"\n\t\t\t\"priority\"\t\t\"250\"\n\t\t}\n"
			"\t\t\"3751950\"\n\t\t{\n\t\t\t\"name\"\t\t\"valid-custom\"\n\t\t\t\"config\"\t\t\"\"\n\t\t\t\"priority\"\t\t\"250\"\n\t\t}\n"
			"\t\t\"non_numeric\"\n\t\t{\n\t\t\t\"name\"\t\t\"ignored\"\n\t\t}\n"
			"\t}\n"
			"\t\"depots\"\n\t{\n\t\t\"999\"\n\t\t{\n\t\t\t\"name\"\t\t\"outside\"\n\t\t}\n\t}\n"
			"}\n";
		CHECK_EQ(CompatTool::parseAppTool(mixed, 2369390), "removed-tool",
		         "parseAppTool extracts per-app tool name");
		CHECK_EQ(CompatTool::parseAppTool(mixed, 999), "",
		         "parseAppTool ignores keys outside CompatToolMapping");
		const auto all = CompatTool::parseAllMappings(mixed);
		CHECK_EQ(std::to_string(all.size()), "3",
		         "parseAllMappings collects all numeric entries including 0");
		CHECK_EQ(all.at(0), "default-tool",
		         "parseAllMappings preserves quoted braces in config");
		CHECK_EQ(all.at(2369390), "removed-tool",
		         "parseAllMappings reads app 2369390");
		CHECK_EQ(all.at(3751950), "valid-custom",
		         "parseAllMappings reads app 3751950");
	}

	// Preinit policy: pure non-Linux apps skip priority-250 pinning when a
	// global "0" default exists; hybrid Linux-dropped apps still get pinned.
	CHECK_EQ(CompatTool::shouldWritePreinitMapping(
	             AppInfoProvision::ProtonNeed::DefaultOrOverride, false, "default-tool")
	             ? "write" : "skip",
	         "skip",
	         "pure non-Linux app skips preinit pin when global default exists");
	CHECK_EQ(CompatTool::shouldWritePreinitMapping(
	             AppInfoProvision::ProtonNeed::DefaultOrOverride, false, "")
	             ? "write" : "skip",
	         "write",
	         "pure non-Linux app writes preinit pin when no global default exists");
	CHECK_EQ(CompatTool::shouldWritePreinitMapping(
	             AppInfoProvision::ProtonNeed::ExplicitOverride, false, "default-tool")
	             ? "write" : "skip",
	         "write",
	         "hybrid Linux-dropped app writes explicit override even with global default");
	CHECK_EQ(CompatTool::shouldWritePreinitMapping(
	             AppInfoProvision::ProtonNeed::ExplicitOverride, true, "default-tool")
	             ? "write" : "skip",
	         "skip",
	         "existing mapping is not overwritten at preinit");
	CHECK_EQ(CompatTool::shouldWritePreinitMapping(
	             AppInfoProvision::ProtonNeed::None, false, "")
	             ? "write" : "skip",
	         "skip",
	         "native app never writes a preinit mapping");

	// compatibilitytool.vdf parser handles comments, multiple tools, aliases, and case-folding.
	{
		const std::string manifest =
			"\"compatibilitytools\"\n{\n"
			"  \"compat_tools\"\n  {\n"
			"    \"GE-Proton10-34\" // Internal name\n"
			"    {\n"
			"      // nested comment\n"
			"      \"install_path\" \".\"\n"
			"      \"display_name\" \"GE-Proton10-34\"\n"
			"      \"aliases\" \"ge-10, custom-alias\"\n"
			"    }\n"
			"  }\n"
			"}\n";
		std::unordered_set<std::string> tools;
		CHECK_EQ(CompatTool::parseCompatToolManifestNames(manifest, tools) ? "ok" : "fail", "ok",
		         "parseCompatToolManifestNames reads tool + aliases with comments");
		CHECK_EQ(tools.count("ge-proton10-34") ? "yes" : "no", "yes",
		         "tool name is lowercased");
		CHECK_EQ(tools.count("ge-10") && tools.count("custom-alias") ? "yes" : "no", "yes",
		         "csv aliases are extracted and lowercased");
	}

	// Preinit reconciliation heals stale tools dynamically in one pass, preserves
	// valid tools, skips pinning pure Windows apps when global "0" exists, and
	// fails closed when the known-tool set is unavailable.
	{
		std::string cfg =
			"\"Steam\"\n{\n"
			"\t\"CompatToolMapping\"\n\t{\n"
			"\t\t\"0\"\n\t\t{\n\t\t\t\"name\"\t\t\"active-global\"\n\t\t\t\"config\"\t\t\"\"\n\t\t\t\"priority\"\t\t\"75\"\n\t\t}\n"
			"\t\t\"2369390\"\n\t\t{\n\t\t\t\"name\"\t\t\"removed-tool\"\n\t\t\t\"config\"\t\t\"\"\n\t\t\t\"priority\"\t\t\"250\"\n\t\t}\n"
			"\t\t\"1501310\"\n\t\t{\n\t\t\t\"name\"\t\t\"removed-tool\"\n\t\t\t\"config\"\t\t\"\"\n\t\t\t\"priority\"\t\t\"250\"\n\t\t}\n"
			"\t\t\"105600\"\n\t\t{\n\t\t\t\"name\"\t\t\"removed-tool\"\n\t\t\t\"config\"\t\t\"\"\n\t\t\t\"priority\"\t\t\"250\"\n\t\t}\n"
			"\t\t\"3751950\"\n\t\t{\n\t\t\t\"name\"\t\t\"Custom-Valid\"\n\t\t\t\"config\"\t\t\"\"\n\t\t\t\"priority\"\t\t\"250\"\n\t\t}\n"
			"\t\t\"9999999\"\n\t\t{\n\t\t\t\"name\"\t\t\"removed-tool\"\n\t\t\t\"config\"\t\t\"\"\n\t\t\t\"priority\"\t\t\"250\"\n\t\t}\n"
			"\t}\n}\n";
		const std::unordered_map<std::uint32_t, AppInfoProvision::ProtonNeed> needs = {
			{2369390, AppInfoProvision::ProtonNeed::DefaultOrOverride}, // stale win -> clear
			{1501310, AppInfoProvision::ProtonNeed::ExplicitOverride},  // stale hybrid -> update
			{105600,  AppInfoProvision::ProtonNeed::None},              // stale native -> clear
			{3751950, AppInfoProvision::ProtonNeed::DefaultOrOverride}, // valid custom -> keep
			{47780,   AppInfoProvision::ProtonNeed::DefaultOrOverride}, // absent win -> skip (global covers)
			{3431300, AppInfoProvision::ProtonNeed::ExplicitOverride},  // absent hybrid -> insert
		};

		// Fail-closed: empty knownTools never touches existing mappings.
		std::string failClosed = cfg;
		CompatTool::PreinitReconcileStats fcStats;
		CompatTool::reconcilePreinitConfig(failClosed, needs, {}, &fcStats);
		CHECK_EQ(std::to_string(fcStats.cleared) + "/" + std::to_string(fcStats.updated) + "/" + std::to_string(fcStats.added),
		         "0/0/1",
		         "fail-closed preinit never alters existing entries and only adds missing hybrid");
		CHECK_EQ(CompatTool::parseAppTool(failClosed, 2369390), "removed-tool",
		         "fail-closed preserves unknown tool when registry unavailable");

		// With knownTools loaded dynamically (case-insensitive):
		const std::unordered_set<std::string> known = {"active-global", "custom-valid", "proton_experimental"};
		CompatTool::PreinitReconcileStats stats;
		const bool changed = CompatTool::reconcilePreinitConfig(cfg, needs, known, &stats);
		CHECK_EQ(changed ? "yes" : "no", "yes", "preinit reconcile reports changes");
		CHECK_EQ(std::to_string(stats.cleared) + "/" + std::to_string(stats.updated) + "/" + std::to_string(stats.added),
		         "2/1/1",
		         "preinit clears 2 (win+native), updates 1 (hybrid), adds 1 (missing hybrid)");
		CHECK_EQ(CompatTool::hasAppMapping(cfg, 2369390) ? "yes" : "no", "no",
		         "stale pure Windows-only app mapping removed so global default applies");
		CHECK_EQ(CompatTool::hasAppMapping(cfg, 105600) ? "yes" : "no", "no",
		         "stale native Linux app mapping removed");
		CHECK_EQ(CompatTool::parseAppTool(cfg, 1501310), "active-global",
		         "stale hybrid app updated to active global tool");
		CHECK_EQ(CompatTool::parseAppTool(cfg, 3431300), "active-global",
		         "missing hybrid app inserted with active global tool");
		CHECK_EQ(CompatTool::hasAppMapping(cfg, 47780) ? "yes" : "no", "no",
		         "missing pure Windows-only app not pinned when global default exists");
		CHECK_EQ(CompatTool::parseAppTool(cfg, 3751950), "Custom-Valid",
		         "valid user custom tool preserved untouched (case-insensitive match)");
		CHECK_EQ(CompatTool::parseAppTool(cfg, 9999999), "removed-tool",
		         "unmanaged app entry is never modified");
		CHECK_EQ(CompatTool::parseDefaultTool(cfg), "active-global",
		         "global 0 entry stays intact and valid");

		// Second pass is a pure idempotent no-op.
		CompatTool::PreinitReconcileStats secondStats;
		CHECK_EQ(CompatTool::reconcilePreinitConfig(cfg, needs, known, &secondStats) ? "yes" : "no",
		         "no",
		         "second preinit reconcile pass is a complete no-op");
	}
	if (g_failures == 0)
		std::printf("OK: %d checks passed\n", g_checks);
	else
		std::printf("FAILED: %d/%d checks failed\n", g_failures, g_checks);
	return g_failures == 0 ? 0 : 1;
}
