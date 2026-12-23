// Host regression test for the live IClientCompat bridge.

#include "sdk/IClientCompat.hpp"
#include "feats/compatlive.hpp"
#include "vftableinfo.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>

namespace
{
int failures = 0;

void check(bool condition, const char* message)
{
	if (condition) std::printf("ok:   %s\n", message);
	else { std::printf("FAIL: %s\n", message); ++failures; }
}

struct FakeCompat
{
	void** vtable = nullptr;
	std::string appMapping;
	std::string defaultMapping;
	std::unordered_map<std::string, std::string> registeredTools;
	std::uint32_t specifiedAppId = 0;
	std::string specifiedName;
	std::string specifiedConfig;
	int specifiedPriority = 0;
	unsigned int specifyCalls = 0;
	bool reflectSpecified = false;
};

const char* fakeGetDisplayName(void* self, const char* name)
{
	if (!name || !name[0]) return nullptr;
	auto& fake = *static_cast<FakeCompat*>(self);
	const auto it = fake.registeredTools.find(name);
	if (it == fake.registeredTools.end()) return nullptr;
	return it->second.c_str();
}

const char* fakeGetCompatToolName(void* self, std::uint32_t appId)
{
	auto& fake = *static_cast<FakeCompat*>(self);
	const std::string& value = appId == 0
		? fake.defaultMapping : fake.appMapping;
	return value.c_str();
}

void fakeSpecifyCompatTool(
	void* self,
	std::uint32_t appId,
	const char* name,
	const char* config,
	int priority)
{
	auto& fake = *static_cast<FakeCompat*>(self);
	fake.specifiedAppId = appId;
	fake.specifiedName = name ? name : "";
	fake.specifiedConfig = config ? config : "";
	fake.specifiedPriority = priority;
	++fake.specifyCalls;
	if (fake.reflectSpecified) fake.appMapping = fake.specifiedName;
}

}

// The registry resolves these slots by name from IClientCompatMap at boot
// (1 and 4 on the 2026-09 client, 4 and 7 before); the wrapper is tested
// against the slot it is handed.
VFTableInfo_t::VFTableInfo_t(const char* type, const char* function, unsigned int slot, unsigned int subClass)
	: typeName(type), functionName(function), address(0), index(slot), subClassIndex(subClass) {}
namespace VFTIndexes::IClientCompat
{
VFTableInfo_t BIsCompatibilityToolEnabled{"16IClientCompatMap", "BIsCompatibilityToolEnabled", 3};
VFTableInfo_t GetCompatToolDisplayName{"16IClientCompatMap", "GetCompatToolDisplayName", 6};
VFTableInfo_t GetCompatToolName{"16IClientCompatMap", "GetCompatToolName", 4};
VFTableInfo_t SpecifyCompatTool{"16IClientCompatMap", "SpecifyCompatTool", 1};
}
int main()
{
	void* vtable[8]{};
	vtable[VFTIndexes::IClientCompat::SpecifyCompatTool.index] =
		reinterpret_cast<void*>(&fakeSpecifyCompatTool);
	vtable[VFTIndexes::IClientCompat::GetCompatToolName.index] =
		reinterpret_cast<void*>(&fakeGetCompatToolName);
	vtable[VFTIndexes::IClientCompat::GetCompatToolDisplayName.index] =
		reinterpret_cast<void*>(&fakeGetDisplayName);
	FakeCompat fake;
	fake.vtable = vtable;
	auto* compat = reinterpret_cast<IClientCompat*>(&fake);

	compat->specifyCompatTool(582010, "proton-cachyos", "", 250);
	check(fake.specifyCalls == 1 && fake.specifiedAppId == 582010,
	      "the registry slot dispatches SpecifyCompatTool for the requested app");
	check(fake.specifiedName == "proton-cachyos" &&
	      fake.specifiedConfig.empty() && fake.specifiedPriority == 250,
	      "SpecifyCompatTool preserves name, config, and priority ABI arguments");

	fake.defaultMapping = "proton-cachyos";
	check(std::string(compat->getCompatToolName(0)) == "proton-cachyos",
	      "the registry slot reads the default compatibility mapping");

	fake.appMapping = "GE-Proton";
	const auto existing = CompatLive::step(compat, 582010);
	check(existing.status == CompatLive::StepStatus::Ready &&
	      fake.specifyCalls == 1,
	      "an existing per-app mapping is ready without being overwritten");

	fake.appMapping.clear();
	const auto requested = CompatLive::step(compat, 582010);
	check(requested.status == CompatLive::StepStatus::Requested &&
	      fake.specifyCalls == 2 && fake.specifiedName == "proton-cachyos",
	      "an absent mapping requests the user's default tool exactly once");
	const auto retried = CompatLive::step(compat, 582010);
	check(retried.status == CompatLive::StepStatus::Requested &&
	      fake.specifyCalls == 3 && fake.specifiedName == "proton-cachyos",
	      "a retry while no mapping resolves specifies the same tool again");
	fake.reflectSpecified = true;
	fake.appMapping.clear();
	const auto immediate = CompatLive::step(compat, 582010);
	check(immediate.status == CompatLive::StepStatus::Ready &&
	      fake.appMapping == "proton-cachyos",
	      "a synchronously visible mapping completes without another owner frame");
	fake.reflectSpecified = false;
	fake.appMapping.clear();

	fake.defaultMapping.clear();
	const auto fallback = CompatLive::step(compat, 238320);
	check(fallback.status == CompatLive::StepStatus::Requested &&
	      fake.specifiedName == "proton_experimental",
	      "Proton Experimental is used only when the default mapping is empty");
	check(CompatLive::step(nullptr, 582010).status ==
	      CompatLive::StepStatus::Unavailable,
	      "a missing live interface fails closed");

	// Hot-add of a re-added Windows-only title with a stale override clears
	// the dead per-app override when a global default is configured.
	fake.defaultMapping = "active-global-tool";
	fake.appMapping.clear();
	const auto clearedHot = CompatLive::step(compat, 2369390, /*clearStaleOverride=*/true);
	check(clearedHot.status == CompatLive::StepStatus::Requested &&
	      fake.specifiedAppId == 2369390 && fake.specifiedName.empty() &&
	      fake.specifiedPriority == CompatLive::kMappingPriority,
	      "hot-add with clearStaleOverride unsets the dead per-app entry at priority 250");

	// Dynamic runtime reconciliation via IClientCompat::GetCompatToolDisplayName.
	fake.registeredTools["active-global-tool"] = "Active Global Tool";
	fake.registeredTools["custom-user-tool"] = "Custom User Tool";
	fake.registeredTools["builtin-fallback"] = "Built-in Fallback";
	check(CompatLive::isToolRegistered(compat, "active-global-tool"),
	      "isToolRegistered returns true for a live registered tool");
	check(!CompatLive::isToolRegistered(compat, "removed-tool"),
	      "isToolRegistered returns false for an uninstalled tool");

	// 1) Valid user/existing override is never touched.
	const unsigned int beforePreserved = fake.specifyCalls;
	check(CompatLive::applyReconcile(
	          compat, 3751950, "custom-user-tool",
	          AppInfoProvision::ProtonNeed::DefaultOrOverride,
	          "active-global-tool", true) == CompatLive::ReconcileKind::None &&
	      fake.specifyCalls == beforePreserved,
	      "a registered per-app tool is preserved untouched");

	// 2) Stale per-app tool on pure Windows-only app -> cleared so global "0" takes over.
	check(CompatLive::applyReconcile(
	          compat, 2369390, "removed-tool",
	          AppInfoProvision::ProtonNeed::DefaultOrOverride,
	          "active-global-tool", true) == CompatLive::ReconcileKind::ClearOverride &&
	      fake.specifiedAppId == 2369390 && fake.specifiedName.empty() &&
	      fake.specifiedPriority == CompatLive::kMappingPriority,
	      "stale per-app tool on Windows-only app is cleared at priority 250 to inherit global default");

	// 3) Stale per-app tool on hybrid Linux-dropped app -> updated to current global tool.
	check(CompatLive::applyReconcile(
	          compat, 1501310, "removed-tool",
	          AppInfoProvision::ProtonNeed::ExplicitOverride,
	          "active-global-tool", true) == CompatLive::ReconcileKind::SetOverride &&
	      fake.specifiedAppId == 1501310 &&
	      fake.specifiedName == "active-global-tool" &&
	      fake.specifiedPriority == CompatLive::kMappingPriority,
	      "stale per-app tool on hybrid Linux-dropped app updates to valid global tool");

	// 4) Stale per-app tool on native Linux app -> cleared cleanly.
	check(CompatLive::applyReconcile(
	          compat, 105600, "removed-tool",
	          AppInfoProvision::ProtonNeed::None,
	          "active-global-tool", true) == CompatLive::ReconcileKind::ClearOverride &&
	      fake.specifiedAppId == 105600 && fake.specifiedName.empty() &&
	      fake.specifiedPriority == CompatLive::kMappingPriority,
	      "stale per-app tool on native Linux app is cleared at priority 250");

	// 5) Missing per-app entry on Windows-only app when global "0" resolves -> no-op.
	fake.appMapping = "active-global-tool";
	const unsigned int beforeGlobalOk = fake.specifyCalls;
	check(CompatLive::applyReconcile(
	          compat, 47780, "",
	          AppInfoProvision::ProtonNeed::DefaultOrOverride,
	          "active-global-tool", true) == CompatLive::ReconcileKind::None &&
	      fake.specifyCalls == beforeGlobalOk,
	      "Windows-only app already resolved by global default is not pinned");

	// 6) Missing per-app entry on hybrid Linux-dropped app -> set to valid global tool.
	fake.appMapping.clear();
	check(CompatLive::applyReconcile(
	          compat, 3431300, "",
	          AppInfoProvision::ProtonNeed::ExplicitOverride,
	          "active-global-tool", true) == CompatLive::ReconcileKind::SetOverride &&
	      fake.specifiedAppId == 3431300 &&
	      fake.specifiedName == "active-global-tool" &&
	      fake.specifiedPriority == CompatLive::kMappingPriority,
	      "hybrid Linux-dropped app missing a mapping gets an explicit override");

	// 7) Stale per-app tool when global tool is NOT registered and no fallback -> fails closed.
	const unsigned int beforeClosed = fake.specifyCalls;
	check(CompatLive::applyReconcile(
	          compat, 999001, "removed-tool",
	          AppInfoProvision::ProtonNeed::DefaultOrOverride,
	          "also-removed", false, "", false) == CompatLive::ReconcileKind::None &&
	      fake.specifyCalls == beforeClosed,
	      "reconcile refuses to replace when no registered replacement exists");

	// 8) No global tool set, but registered fallback exists -> heals stale Windows-only app.
	check(CompatLive::applyReconcile(
	          compat, 999002, "removed-tool",
	          AppInfoProvision::ProtonNeed::DefaultOrOverride,
	          "", false, "builtin-fallback", true) == CompatLive::ReconcileKind::SetOverride &&
	      fake.specifiedAppId == 999002 &&
	      fake.specifiedName == "builtin-fallback" &&
	      fake.specifiedPriority == CompatLive::kMappingPriority,
	      "without global default, stale override heals to verified fallback tool");

	if (failures == 0)
	{
		std::printf("client compat tests passed\n");
		return 0;
	}
	std::printf("%d client compat check(s) failed\n", failures);
	return 1;
}
