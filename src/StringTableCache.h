#pragma once

#include <cstdint>

#include "RE/Bethesda/BSFixedString.h"

namespace FastSave
{
	// ── StringTableCache (Seamless Saving FO4 port — string-table optimization) ─
	//
	// Hooks BSScript::Internal::WritableStringTable::WriteString and ::Write to
	// dedupe BSFixedString writes across saves and skip the engine's per-call
	// CRC32 + hashmap probe.
	//
	// During save, every string-typed Papyrus reference (script name, property
	// name, var name, ...) is funneled through WriteString. The engine builds
	// its own hashmap keyed by CRC32(str) and writes an index back. We replace
	// that hashmap with a global vector + ptr→index map keyed off the
	// BSFixedString string pool's stable interned pointer (no CRC32 needed —
	// pointer equality is sufficient because BSFixedString is interned).
	//
	// The cache persists across saves in the same game session. ::Write is
	// hooked to serialize OUR cache instead of the engine's per-save table, so
	// the saved file's indices stay consistent with what WriteString wrote.
	//
	// Reset on game load (kPreLoadGame F4SE message) — a fresh load may bring
	// in new strings and the prior session's indices have no meaning.

	class StringTableCache
	{
	public:
		static void Install();
		static void Reset();  // call on kPreLoadGame / kNewGame

		struct Metrics
		{
			std::uint64_t hits{ 0 };
			std::uint64_t misses{ 0 };
			std::uint64_t cacheSize{ 0 };
			// Duration of the engine's WritableStringTable::Write (table
			// serialization) on the most recent save — bg_work breakdown.
			double        lastWriteMs{ 0.0 };
		};
		static Metrics GetMetrics();

	private:
		// Resolved per-runtime function addresses.
		static std::uintptr_t ResolveWriteAddress();
		static std::uintptr_t ResolveWriteStringAddress();

		// Detours.
		static bool DetourWrite(void* thiz, void* storage);
		static bool DetourWriteString(void* thiz, void* storage, RE::BSFixedString* str);

		using Write_t       = bool (*)(void* thiz, void* storage);
		using WriteString_t = bool (*)(void* thiz, void* storage, RE::BSFixedString* str);

		// Original trampolines populated by MinHook (we don't actually call them
		// once installed; kept for potential fallback / uninstall).
		static inline Write_t       g_origWrite{ nullptr };
		static inline WriteString_t g_origWriteString{ nullptr };

		static inline std::atomic<bool> g_installed{ false };
	};
}
