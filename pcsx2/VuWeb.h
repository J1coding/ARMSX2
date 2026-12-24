// SPDX-FileCopyrightText: 2026 ARMSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "VuWebLink.h"

#include <functional>
#include <span>
#include <string>

/*	VU1 in a web view, for systems where only the web engine may generate code.

	The page in the web view holds a translator from VU1 programs to WebAssembly. While it is there and Fast VU1 Math is
	on, the VU thread sends it the items of its ring and gets the packets, the cycle counts and VU1's state back. When
	anything goes wrong the VU thread goes on by itself from the last state it got: the items stay in the ring until their
	answer is there. */
namespace VuWeb
{
	/// Main thread. `parent` is the UIView or NSView to put the web view in: WebKit slows down a page that is in none.
	/// On macOS it can be null, for a window of its own. `folder` has page.html, worker.js and engine.wasm.
	void Start(void* parent, std::string folder);
	void Stop();
	/// Main thread, before it waits for the game: no answer can come in meanwhile. If the VU thread is waiting for one it goes
	/// on by itself, and the page is loaded again when the app comes back.
	void LetGo();

	/// For command line tools: opens the page and runs `work` on another thread once the translator is there.
	int RunWithPage(std::string folder, std::function<int()> work);

	/// The number of the translator that is connected, 0 without one.
	u32 Connection();

	// The rest is the VU thread's.

	/// Lets go of the translator and starts a new one, a few times, or once if it `hung`.
	void Disconnect(const char* why, bool hung);
	/// `state` can be null while the translator that got the last one is there, and `micro` then too.
	/// `mode` is VU_WEB_ flags.
	void Send(u32 mode, const VuWebState* state, const u8* micro, const u32* items, u32 words);
	enum class Answer
	{
		Here,
		NotYet,
		Lost, // the translator is gone
		Never,
	};
	/// Waits for the answer to the oldest message, but only half a millisecond if `briefly`. It is there until the next call.
	Answer Receive(std::span<const u8>* answer, bool briefly);
} // namespace VuWeb
