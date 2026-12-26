// SPDX-License-Identifier: AGPL-3.0-only
//
// See reconnectclamp.hpp for the design.

#include "reconnectclamp.hpp"

#include "../config.hpp"
#include "../globals.hpp"
#include "../log.hpp"
#include "../patterns.hpp"

#include "libmem/libmem.h"

#include <cstdint>

namespace ReconnectClamp
{
	void setup()
	{
		if (!g_config.disableFamilyLock.get())
			return;

		const lm_address_t match =
		    Patterns::CClientConnection::ReconnectDelayImul.address;
		if (match == LM_ADDRESS_BAD)
		{
			g_pLog->warn("%s", "ReconnectClamp: reconnect-delay block not found; "
			                   "borrower keeps the vanilla 7-10s backoff\n");
			return;
		}

		// Block layout from the match (cvttss2si start):
		//   +0  cvttss2si xmm0, eax   (4 bytes)
		//   +4  movslq    eax, rbp    (3 bytes)
		//   +7  imul      rbp, rbp, imm32  (7 bytes; imm32 at +10)
		//   +14 test      rbp, rbp    (3 bytes)
		lm_address_t imm = match + 10;
		uint8_t replacement[4] = {0x01, 0x00, 0x00, 0x00};

		lm_prot_t oldProt = LM_PROT_NONE;
		if (!LM_ProtMemory(imm, sizeof(replacement), LM_PROT_XRW, &oldProt))
		{
			g_pLog->warn("%s", "ReconnectClamp: failed to make the imul immediate "
			                   "writable; clamped backoff disabled\n");
			return;
		}
		const bool wrote =
		    LM_WriteMemory(imm, replacement, sizeof(replacement))
		    == sizeof(replacement);
		LM_ProtMemory(imm, sizeof(replacement), oldProt, nullptr);
		if (!wrote)
		{
			g_pLog->warn("%s", "ReconnectClamp: failed to write the imul immediate; "
			                   "clamped backoff disabled\n");
			return;
		}
		g_pLog->info("ReconnectClamp: borrower reconnect backoff clamped to "
		             "immediate at %p (imul multiplier 1000000 -> 1)\n",
		             reinterpret_cast<void*>(imm));
	}
}