// SPDX-License-Identifier: AGPL-3.0-only
// Pure policy for live Steam compatibility mappings.
#pragma once

#include "pending_proton.hpp"
#include "../sdk/IClientCompat.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace CompatLive
{
inline constexpr int kMappingPriority = 250;
inline constexpr std::uint32_t kMaxPollAttempts = 20;

enum class StepStatus : std::uint8_t
{
	Unavailable,
	Ready,
	Requested,
};

struct StepResult
{
	StepStatus status = StepStatus::Unavailable;
};

enum class ReconcileKind : std::uint8_t
{
	None = 0,
	ClearOverride = 1,
	SetOverride = 2,
};

struct ReconcileAction
{
	ReconcileKind kind = ReconcileKind::None;
	std::string tool;
};

// Query Steam's live tool registry via IClientCompat::GetCompatToolDisplayName
// (which resolves through CCompatManager::FindCompatToolByName). Non-empty
// means Steam recognizes the tool as installed/registered.
inline bool isToolRegistered(IClientCompat* compat, const char* name) noexcept
{
	if (compat == nullptr || name == nullptr || name[0] == '\0')
		return false;
	try
	{
		const char* display = compat->getDisplayName(name);
		return display != nullptr && display[0] != '\0';
	}
	catch (...)
	{
		return false;
	}
}

// Pure policy for reconciling one managed app's CompatToolMapping against
// Steam's live registered tool set without hardcoding any tool names.
inline ReconcileAction decideReconcile(
	std::string_view configuredTool,
	bool configuredToolRegistered,
	AppInfoProvision::ProtonNeed need,
	std::string_view globalTool,
	bool globalToolRegistered,
	std::string_view currentResolvedTool,
	std::string_view fallbackTool = {},
	bool fallbackToolRegistered = false)
{
	if (!configuredTool.empty())
	{
		if (configuredToolRegistered)
			return {ReconcileKind::None, {}};

		// The per-app mapping points to a tool Steam no longer recognizes.
		if (need == AppInfoProvision::ProtonNeed::ExplicitOverride)
		{
			if (globalToolRegistered && !globalTool.empty())
				return {ReconcileKind::SetOverride, std::string(globalTool)};
			if (fallbackToolRegistered && !fallbackTool.empty())
				return {ReconcileKind::SetOverride, std::string(fallbackTool)};
			return {ReconcileKind::None, {}};
		}
		if (need == AppInfoProvision::ProtonNeed::DefaultOrOverride)
		{
			// Clearing the dead per-app override lets Steam's valid global "0"
			// default take over and follow any future global tool changes.
			if (globalToolRegistered && !globalTool.empty())
				return {ReconcileKind::ClearOverride, {}};
			if (fallbackToolRegistered && !fallbackTool.empty())
				return {ReconcileKind::SetOverride, std::string(fallbackTool)};
			return {ReconcileKind::None, {}};
		}
		// Native-Linux app carrying a dead override left from an older build.
		return {ReconcileKind::ClearOverride, {}};
	}

	// No explicit per-app override in config.vdf.
	if (!currentResolvedTool.empty())
		return {ReconcileKind::None, {}};

	if (need == AppInfoProvision::ProtonNeed::ExplicitOverride)
	{
		if (globalToolRegistered && !globalTool.empty())
			return {ReconcileKind::SetOverride, std::string(globalTool)};
		if (fallbackToolRegistered && !fallbackTool.empty())
			return {ReconcileKind::SetOverride, std::string(fallbackTool)};
		return {ReconcileKind::None, {}};
	}
	if (need == AppInfoProvision::ProtonNeed::DefaultOrOverride)
	{
		if (!globalToolRegistered && fallbackToolRegistered &&
		    !fallbackTool.empty())
		{
			return {ReconcileKind::SetOverride, std::string(fallbackTool)};
		}
	}
	return {ReconcileKind::None, {}};
}

// Execute one managed app's live compatibility reconciliation on the owner
// thread. Returns the action applied (or None on no-op/fault).
inline ReconcileKind applyReconcile(
	IClientCompat* compat,
	std::uint32_t appId,
	std::string_view configuredTool,
	AppInfoProvision::ProtonNeed need,
	std::string_view globalTool,
	bool globalToolRegistered,
	std::string_view fallbackTool = {},
	bool fallbackToolRegistered = false) noexcept
{
	if (compat == nullptr || appId == 0)
		return ReconcileKind::None;
	try
	{
		bool configuredRegistered = false;
		std::string_view currentResolved;
		if (!configuredTool.empty())
		{
			const std::string owned(configuredTool);
			configuredRegistered = isToolRegistered(compat, owned.c_str());
		}
		else
		{
			const char* resolved = compat->getCompatToolName(appId);
			if (resolved != nullptr)
				currentResolved = resolved;
		}

		const ReconcileAction action = decideReconcile(
			configuredTool, configuredRegistered, need,
			globalTool, globalToolRegistered, currentResolved,
			fallbackTool, fallbackToolRegistered);
		switch (action.kind)
		{
			case ReconcileKind::None:
				return ReconcileKind::None;
			case ReconcileKind::ClearOverride:
				// Steam's CCompatManager checks priority against the existing
				// user entry (250) before unmapping it in memory; passing 0
				// removes the key from config.vdf but skips the live unmap.
				compat->specifyCompatTool(appId, "", "", kMappingPriority);
				return ReconcileKind::ClearOverride;
			case ReconcileKind::SetOverride:
				compat->specifyCompatTool(
					appId, action.tool.c_str(), "", kMappingPriority);
				return ReconcileKind::SetOverride;
		}
		return ReconcileKind::None;
	}
	catch (...)
	{
		return ReconcileKind::None;
	}
}

// Specifies the mapping whenever none resolves: a retry follows a missing or
// faulting compat manager, so no earlier request can be relied on. Repeating
// the same tool and priority is the same write. When `clearStaleOverride` is
// true and a global default is configured, clearing the dead per-app override
// lets Steam's global default take over without pinning a new priority-250 copy.
inline StepResult step(
	IClientCompat* compat,
	std::uint32_t appId,
	bool clearStaleOverride = false) noexcept
{
	if (compat == nullptr || appId == 0)
		return {StepStatus::Unavailable};
	try
	{
		const char* current = compat->getCompatToolName(appId);
		if (current != nullptr && current[0] != '\0')
			return {StepStatus::Ready};

		const char* selected = compat->getCompatToolName(0);
		if (clearStaleOverride && selected != nullptr && selected[0] != '\0')
		{
			compat->specifyCompatTool(appId, "", "", kMappingPriority);
			current = compat->getCompatToolName(appId);
			if (current != nullptr && current[0] != '\0')
				return {StepStatus::Ready};
			return {StepStatus::Requested};
		}
		if (selected == nullptr || selected[0] == '\0')
			selected = "proton_experimental";
		compat->specifyCompatTool(appId, selected, "", kMappingPriority);
		current = compat->getCompatToolName(appId);
		if (current != nullptr && current[0] != '\0')
			return {StepStatus::Ready};
		return {StepStatus::Requested};
	}
	catch (...)
	{
		return {StepStatus::Unavailable};
	}
}
}
