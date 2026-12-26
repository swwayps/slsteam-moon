// SPDX-License-Identifier: AGPL-3.0-only
//
// ReconnectClamp — the borrower-side zero-blip fix.
//
// When the CM server force-closes the BORROWER's session during single-copy
// lock resolution (the "Disconnected By Remote Host" every ~3 minutes), the
// client's CClientConnection::StartAutoReconnect computes a backoff delay:
//
//	delay_us = trunc(WeakRandomFloat(0.5, 1.5) * base) * 1000000
//
// with base coming from per-state float constants / int tables (5.0, 15.0,
// 300.0, 900.0, tables of 5..900). Observed on the wire: 7.0 / 8.0 / 10.0
// seconds before the reconnect timer fires. During that window steamapi is
// down, the game's lobby peer sees the drop and ejects the borrower
// ("NOT ENOUGH PLAYERS TO CONTINUE THE GAME"), even though the recv-side
// choke already eats the 9406/757/706/146 messages.
//
// The fix rewrites the imul multiplier (seconds -> microseconds) from
// 1000000 to 1 at the single unique site in steamclient.so:
//
//	cvttss2si  xmm0, eax     ; trunc(rand * base) -> whole seconds
//	movslq    eax, rbp
//	imul      rbp, rbp, 1000000   <-- patched to imul rbp, rbp, 1
//	test      rbp, rbp
//
// The reconnect timer then fires ~immediately after the close, so the
// steamapi blip is too short for the lobby peer to notice. The second
// timer (scheduled at this+0x9e8 with delay-5000000) goes negative; the
// vanilla fast path (connection member 0x600 == 2 schedules 20000us with
// the same negative watchdog) proves a negative watchdog is handled fine.
//
// Gated by DisableFamilyShareLock: only the family-shared borrower needs it.

#pragma once

namespace ReconnectClamp
{
	void setup();
}