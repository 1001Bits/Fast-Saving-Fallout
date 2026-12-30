#include "PCH.h"
#include "StringTableCache.h"
#include "Settings.h"

#include <RE/Bethesda/BSFixedString.h>
#include <RE/Bethesda/BSScript/Internal/WritableStringTable.h>
#include <RE/Bethesda/BSTObjectArena.h>

#include <MinHook.h>

#include <mutex>
#include <unordered_map>
#include <vector>

namespace FastSave
{
	// ── Cache state ────────────────────────────────────────────────────────────
	//
	// DetourWrite snapshots the engine's BSTObjectArena (the source of truth for
	// indices) into g_strings in arena order. Because the engine builds the
	// arena strictly *before* calling Write — every AddToStringTable runs first,
	// then Write, then WriteStrings — the snapshot is complete and our index
	// equals the engine's index. DetourWriteString then does a pointer-keyed
	// lookup against the snapshot and writes that index.
	//
	// The cache lives only for the duration of one Write/WriteString phase, so
	// there's no cross-save persistence (no benefit from caching once we mirror
	// the arena per save anyway). The optimization is reduced to: skip the
	// engine's CRC32 + hashmap chain walk in WriteString, replace with a flat
	// unordered_map lookup keyed by the BSFixedString's interned char* pointer.

	namespace
	{
		std::vector<RE::BSFixedString>                  g_strings;
		std::unordered_map<const char*, std::uint32_t>  g_lookup;
		std::mutex                                       g_mu;

		std::atomic<std::uint64_t> g_hits{ 0 };
		std::atomic<std::uint64_t> g_misses{ 0 };
		std::atomic<double>        g_lastWriteMs{ 0.0 };

		// WritableStringTable layout (CommonLibF4):
		//   +0x00: unique_ptr<BSTObjectArena<BSFixedString>>  stringTable
		//   +0x08: unique_ptr<BSTScrapHashMap<...>>           stringReferenceMap
		//   +0x10: EnumSet<StringIndexSize, int32>            indexSize
		constexpr std::size_t INDEX_SIZE_OFFSET = 0x10;

		// BSStorage::Write is vtable slot 5 — matches our MallocBSStorage layout.
		using StorageWrite_t = std::uint32_t (*)(void* thiz, std::size_t numBytes, const void* bytes);

		inline StorageWrite_t StorageWriter(void* storage)
		{
			auto** vtbl = *reinterpret_cast<void***>(storage);
			return reinterpret_cast<StorageWrite_t>(vtbl[5]);
		}

		// usingStreambuffer flag at +0x18 of BSStorage. Toggle off so each Write()
		// dispatches directly through the vtable rather than buffering through the
		// engine's stream. Splice already does the same trick on the real storage.
		constexpr std::size_t USING_STREAMBUFFER_OFFSET = 0x18;
	}

	// ── Address resolution ─────────────────────────────────────────────────────

	// EXACT version match only; unknown runtime → 0 → the cache disables itself.
	// 1.11.221 shifted these functions vs 1.11.191, so the old `ver >= 1.11`
	// catch-all would have fed 1.11.221 the wrong addresses and corrupted saves.
	std::uintptr_t StringTableCache::ResolveWriteAddress()
	{
		const auto base = REL::Module::get().base();
		const auto ver  = REL::Module::get().version();

		if (REL::Module::IsVR()) {
			return base + 0x26dcfc0;     // VR 1.2.72
		}
		if (ver == REL::Version{ 1, 11, 221, 0 }) {
			return base + 0x20fadc0;     // AE 1.11.221 (byte-sig + decomp verified)
		}
		if (ver == REL::Version{ 1, 11, 191, 0 }) {
			return base + 0x20face0;     // AE 1.11.191
		}
		if (ver == REL::Version{ 1, 10, 984, 0 }) {
			return base + 0x1fa5600;     // NG 1.10.984
		}
		if (ver == REL::Version{ 1, 10, 980, 0 }) {
			return base + 0x1fa4ee0;     // NG 1.10.980 (distinct from 984)
		}
		if (ver == REL::Version{ 1, 10, 163, 0 }) {
			return base + 0x270e8d0;     // OG
		}
		return 0;  // unknown
	}

	std::uintptr_t StringTableCache::ResolveWriteStringAddress()
	{
		const auto base = REL::Module::get().base();
		const auto ver  = REL::Module::get().version();

		if (REL::Module::IsVR()) {
			return base + 0x26dd0d0;     // VR 1.2.72
		}
		if (ver == REL::Version{ 1, 11, 221, 0 }) {
			return base + 0x20fafe0;     // AE 1.11.221 (byte-sig + decomp verified)
		}
		if (ver == REL::Version{ 1, 11, 191, 0 }) {
			return base + 0x20faf00;     // AE 1.11.191
		}
		if (ver == REL::Version{ 1, 10, 984, 0 }) {
			return base + 0x1fa5820;     // NG 1.10.984
		}
		if (ver == REL::Version{ 1, 10, 980, 0 }) {
			return base + 0x1fa5100;     // NG 1.10.980 (distinct from 984)
		}
		if (ver == REL::Version{ 1, 10, 163, 0 }) {
			return base + 0x270e9e0;     // OG
		}
		return 0;  // unknown
	}

	// ── Detours ────────────────────────────────────────────────────────────────

	bool StringTableCache::DetourWrite(void* thiz, void* storage)
	{
		using Arena = RE::BSTObjectArena<RE::BSFixedString>;

		// Engine layout: WritableStringTable starts with a unique_ptr to the
		// arena. msvc::unique_ptr is just a wrapper around a raw pointer, so the
		// first 8 bytes of the table are the arena pointer.
		Arena* arena = *reinterpret_cast<Arena**>(thiz);

		const auto arenaSize = arena ? arena->size() : 0u;

		// Snapshot the arena into our cache, preserving insertion order — this
		// makes our index equal the engine's index. Then later WriteString calls
		// can map BSFixedString -> our index via pointer-keyed lookup.
		//
		// Note: replacing the engine's Write entirely (writing count + strings
		// ourselves and skipping g_origWrite) breaks bg-thread SaveGame on F4 —
		// the engine evidently performs internal state mutations during its own
		// Write that subsequent SaveGame logic depends on. So we just populate
		// the cache and let the engine do the actual serialization.
		{
			std::lock_guard l(g_mu);
			g_lookup.clear();
			g_strings.clear();
			if (arena) {
				g_strings.reserve(arenaSize);
				g_lookup.reserve(static_cast<std::size_t>(arenaSize) * 2);
				std::uint32_t idx = 0;
				for (const auto& s : *arena) {
					const char* k = s.data();
					if (k) {
						g_lookup.try_emplace(k, idx);
					}
					g_strings.push_back(s);
					++idx;
				}
			}
		}

		if (!g_origWrite) return false;
		const auto t0 = std::chrono::steady_clock::now();
		const bool ok = g_origWrite(thiz, storage);
		g_lastWriteMs.store(std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - t0).count(), std::memory_order_relaxed);
		return ok;
	}

	bool StringTableCache::DetourWriteString(
		void* thiz, void* storage, RE::BSFixedString* str)
	{
		// Engine semantics: null/empty strings → write nothing, return success.
		if (!str) return true;
		const char* k = str->data();
		if (!k) return true;

		std::uint32_t idx = 0;
		bool found = false;
		{
			std::lock_guard l(g_mu);
			auto it = g_lookup.find(k);
			if (it != g_lookup.end()) {
				idx = it->second;
				found = true;
			}
		}

		if (!found) {
			// Miss: defer to engine. Its CRC32+hashmap may resolve a string
			// added to the arena after our snapshot. Safer than guessing an
			// index — wrong indices corrupt scripts on load. Always counted —
			// misses are rare and are the signal that the snapshot was stale.
			g_misses.fetch_add(1, std::memory_order_relaxed);
			return g_origWriteString ? g_origWriteString(thiz, storage, str) : false;
		}

		// Hit counting only when stats are shown — this runs ~150K times per
		// save, and the atomic RMWs add ~1ms we don't spend in production.
		if (Settings::showStats) {
			g_hits.fetch_add(1, std::memory_order_relaxed);
		}

		const auto indexSize = *reinterpret_cast<const std::int32_t*>(
			static_cast<const std::byte*>(thiz) + INDEX_SIZE_OFFSET);
		const auto write = StorageWriter(storage);

		std::uint32_t err;
		if (indexSize == 0) {
			std::uint16_t v = static_cast<std::uint16_t>(idx);
			err = write(storage, 2, &v);
		} else {
			err = write(storage, 4, &idx);
		}
		return err == 0;
	}

	// ── Install ────────────────────────────────────────────────────────────────

	void StringTableCache::Install()
	{
		if (g_installed.load()) return;
		if (!Settings::Seamless::cacheStringTable) {
			logger::info("StringTableCache: Disabled by config");
			return;
		}

		const auto initStatus = MH_Initialize();
		if (initStatus != MH_OK && initStatus != MH_ERROR_ALREADY_INITIALIZED) {
			logger::error("StringTableCache: MH_Initialize failed ({})", static_cast<int>(initStatus));
			return;
		}

		const auto wAddr  = ResolveWriteAddress();
		const auto wsAddr = ResolveWriteStringAddress();
		if (!wAddr || !wsAddr) {
			logger::warn("StringTableCache: No Write/WriteString offset for runtime v{} — "
				"string cache disabled", REL::Module::get().version().string());
			return;
		}

		logger::info("StringTableCache: Hooking Write @ 0x{:X}, WriteString @ 0x{:X} (runtime v{})",
			wAddr, wsAddr, REL::Module::get().version().string());

		auto hook = [](std::uintptr_t target, void* detour, void** orig, const char* name) {
			if (MH_CreateHook(reinterpret_cast<void*>(target), detour, orig) != MH_OK) {
				logger::error("StringTableCache: MH_CreateHook({}) failed", name);
				return false;
			}
			if (MH_EnableHook(reinterpret_cast<void*>(target)) != MH_OK) {
				logger::error("StringTableCache: MH_EnableHook({}) failed", name);
				return false;
			}
			return true;
		};

		bool ok = true;
		ok &= hook(wAddr,  reinterpret_cast<void*>(&DetourWrite),
			reinterpret_cast<void**>(&g_origWrite), "Write");
		ok &= hook(wsAddr, reinterpret_cast<void*>(&DetourWriteString),
			reinterpret_cast<void**>(&g_origWriteString), "WriteString");

		if (!ok) {
			logger::error("StringTableCache: Install failed");
			return;
		}

		g_installed.store(true);
		logger::info("StringTableCache: Installed");
	}

	void StringTableCache::Reset()
	{
		std::lock_guard l(g_mu);
		g_strings.clear();
		g_lookup.clear();
		g_hits.store(0, std::memory_order_relaxed);
		g_misses.store(0, std::memory_order_relaxed);
	}

	StringTableCache::Metrics StringTableCache::GetMetrics()
	{
		std::lock_guard l(g_mu);
		return Metrics{
			g_hits.load(std::memory_order_relaxed),
			g_misses.load(std::memory_order_relaxed),
			g_strings.size(),
			g_lastWriteMs.load(std::memory_order_relaxed),
		};
	}
}
