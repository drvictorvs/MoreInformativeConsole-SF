#pragma once

namespace MIC::ConsolePanel
{
	// Hooks the console menu's per-frame call (vtable slot 0x0B, see GameIDs.h), where all work on the
	// console movie happens: on the thread that advances that movie, once the game has loaded it.
	// Returns false (and logs why) when the vtable can't be confirmed; the panel then stays off.
	bool Install();

	// Every SFSE task run, from any thread: settings changes, the game's console tint, and taking
	// the highlight off when the console closes. Never touches the console movie.
	void OnTask();

	// Exposed for unit-style checks: pulls the form ID out of the console's
	// selection line, e.g. "Sarah Morgan (00005791)". Returns 0 when none is found.
	RE::TESFormID ParseSelection(std::string_view a_text);
}
