// SPDX-License-Identifier: AGPL-3.0-only
//
// ReconcilePin — the downgrade-loop fix.
//
// Hooks the target-vector builder call inside CDepotDownloadMgr::EvaluateConfigChanges
// — the reconcile that diffs an app's installed depots (CAppUpdateInfo::m_vecInstalledDepots
// at [ctx+0x108]) against its appinfo-derived TARGET depot vector built on the stack
// ([rbp-0x110]) by CUserAppManager::BuildDepotDependency.
//
// IMPORTANT: [ctx+0x108] is ALWAYS m_vecInstalledDepots (the ACTIVE/installed side
// serialized to "InstalledDepots" in appmanifest_<appid>.acf). It must NEVER be
// mutated here: rewriting it masks pending downgrades (making installed==target so
// Steam skips the delta download) and flushes the pinned gid to appmanifest without
// downloading the pinned build's files.
//
// Only EvaluateConfigChanges' own call to CUserAppManager::BuildDepotDependency is
// redirected (`hkBuildTarget`), patching the local TARGET vector after it is filled:
//  - Managed size-zero depots are dropped so post-commit reconcile matches the plan.
//  - Configured app-scoped ManifestPins rewrite target gids + sizes to the pin.
//
// Together: a still-public install (installed=public != target=pin) detects
// "config changed : updated depots" and downloads the real delta to the pinned build;
// after commit (installed=pin == target=pin) the reconcile sees no changes and the
// perpetual "Update Required" loop never starts. Other callers of BuildDepotDependency
// stay untouched.
//
// Gating: the empty-depot filter is always active and only recognizes depots
// imported as managed. The gid rewrite acts for any configured app-scoped pin
// and honours SLSSTEAM_RECONCILE_PIN. The separate locked-app policy in
// shouldDisableUpdates controls update suppression, not this rewrite.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ReconcilePin
{
	// Resolve EvaluateConfigChanges and install the detour. Returns false when
	// the pattern or hook fails to resolve.
	bool setup();

	// Tear the detour back down (called from Hooks::remove).
	void remove();

	namespace detail
	{
		// RE'd offset of the target-vector builder `call rel32`, relative to the
		// EvaluateConfigChanges entry (x86-64 betas 1792711043 and 1793235415
		// and the 2026-10-21 stable client; i386 cfe99f0c had +0x183).
		inline constexpr std::size_t kBuilderCallOff = 0x19e;
		// How far to look on either side of kBuilderCallOff when the function
		// body was recompiled and the call moved.
		inline constexpr std::size_t kBuilderCallWindow = 0x40;

		// Locate the `call rel32` (opcode 0xE8) to the target-vector builder.
		//
		// The exact offset drifts when Steam recompiles EvaluateConfigChanges
		// (the byte at kBuilderCallOff may not be the call), so instead of
		// giving up on any drift this searches around it.
		// `code`/`len` is the readable function prologue, `codeAddr` its runtime
		// base (to decode the near-call target), and `targetOk(addr)` accepts
		// a decoded absolute target.
		//
		// Returns the offset of the call, -1 when no call qualifies, or -2 when
		// more than one does. Either failure keeps the target-local fix off:
		// a guessed-address hook could corrupt the reconcile.
		template <typename TargetOk>
		inline long findBuilderCallRel32(
			const std::uint8_t* code, std::size_t len, std::uintptr_t codeAddr,
			std::size_t expectedOff, std::size_t window, TargetOk targetOk)
		{
			// On x86-64 the builder's eight arguments travel in registers and
			// two stack slots the caller pops later, so no cleanup right after
			// the call marks it; the decoded target alone decides.
			const auto callTargetOk = [&](std::size_t off) -> bool
			{
				if (off + 5 > len) return false;
				if (code[off] != 0xE8) return false;
				std::int32_t rel = 0;
				std::memcpy(&rel, code + off + 1, sizeof(rel));
				const std::uintptr_t target = codeAddr + off + 5 +
					static_cast<std::uintptr_t>(static_cast<std::intptr_t>(rel));
				return targetOk(target);
			};

			// Fast path: the RE'd offset still holds (unambiguous by design).
			if (callTargetOk(expectedOff)) return static_cast<long>(expectedOff);

			// Drift: accept a nearby call ONLY if it is the unique valid one in
			// the window. Two candidates are ambiguous and a wrong hook is worse
			// than none, so give up safely.
			long found = -1;
			const std::size_t lo = expectedOff > window ? expectedOff - window : 0;
			const std::size_t hi = expectedOff + window;
			for (std::size_t off = lo; off <= hi; ++off)
			{
				if (off == expectedOff) continue;  // tried above, it failed
				if (!callTargetOk(off)) continue;
				if (found != -1) return -2;         // ambiguous
				found = static_cast<long>(off);
			}
			return found;
		}

		// The builder is CUserAppManager::BuildDepotDependency; only a call to
		// it qualifies. Without that locator (`builder` == 0) nothing tells the
		// builder call from its neighbours, so no call is redirected.
		inline long findBuilderCall(
			const std::uint8_t* code, std::size_t len, std::uintptr_t codeAddr,
			std::uintptr_t builder)
		{
			if (builder == 0) return -1;
			return findBuilderCallRel32(
				code, len, codeAddr, kBuilderCallOff, kBuilderCallWindow,
				[builder](std::uintptr_t target) { return target == builder; });
		}

		// Largest context offset accepted for the depot vector; the struct is
		// a few hundred bytes, so anything beyond this is a mis-decode.
		inline constexpr std::size_t kMaxCtxDepotVectorOff = 0x1000;
		// Bytes of EvaluateConfigChanges searched for the depot-vector loop
		// (+0x318 on the x86-64 clients).
		inline constexpr std::size_t kCtxDepotLoopScanLen = 0x600;

		// Decode the content-update context's DepotEntry vector offset from
		// EvaluateConfigChanges' per-entry loop (rbx = ctx, r15 = index):
		//
		//   mov r11,[rbx+disp] ; mov r14,r15 ; shl r14,5 ; add r14,r11
		//
		// The context grows between client builds (i386 0x78 -> 0x90; 0xc0 on
		// the x86-64 clients), so pinning the offset silently aims the patch at
		// another field.  Accepts the disp8 (4C 8B 5B) and disp32 (4C 8B 9B)
		// forms.  Returns the offset, or -1 when the load is absent, ambiguous,
		// truncated, or implausible, so the caller keeps the patch disabled.
		inline long findCtxDepotVectorOffset(
			const std::uint8_t* code, std::size_t len)
		{
			static constexpr std::uint8_t kTail[] = {
				0x4D, 0x89, 0xFE, 0x49, 0xC1, 0xE6, 0x05, 0x4D, 0x01, 0xDE};
			long found = -1;
			for (std::size_t off = 0; off + 4 <= len; ++off)
			{
				if (code[off] != 0x4C || code[off + 1] != 0x8B) continue;
				std::uint32_t disp = 0;
				std::size_t tail = 0;
				if (code[off + 2] == 0x5B)
				{
					// disp8 is signed: 0x80 and up address below the context.
					if (code[off + 3] >= 0x80) return -1;
					disp = code[off + 3];
					tail = off + 4;
				}
				else if (code[off + 2] == 0x9B && off + 7 <= len)
				{
					std::memcpy(&disp, code + off + 3, sizeof(disp));
					tail = off + 7;
				}
				else
				{
					continue;
				}
				if (tail + sizeof(kTail) > len ||
				    std::memcmp(code + tail, kTail, sizeof(kTail)) != 0)
					continue;
				if (found != -1) return -1;  // ambiguous
				if (disp == 0 || disp % alignof(void*) != 0 ||
				    disp > kMaxCtxDepotVectorOff)
					return -1;
				found = static_cast<long>(disp);
			}
			return found;
		}
	}
}
