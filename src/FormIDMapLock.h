#pragma once

namespace FastSave
{
	// ── FormIDMapLock — race-free BGSSaveLoadFormIDMap::AddFormID ──────────────
	//
	// AsyncVMSerializer runs the Papyrus VM save on a background thread while
	// form serialization continues on the main save thread.  Both call into
	// BGSSaveLoadFormIDMap::AddFormID to record formIDs they reference; the
	// engine's hashmap insert is not thread-safe.  Concurrent inserts can
	// corrupt a hash bucket and produce an unloadable save.
	//
	// We MinHook AddFormID and wrap the original call in a std::atomic_flag
	// spinlock — same fix Seamless Saving SKSE applies.  Contention is brief:
	// AddFormID is a few hundred ns per call; the bg thread's VM save and the
	// main thread's form save rarely race on the exact same call window.
	//
	// Address per runtime (verified via Ghidra against each binary's matching
	// (this, formID) → uint32_t hash-then-insert-into-forward-and-reverse-maps
	// implementation):
	//   OG  1.10.163: 0xCDB160
	//   NG  1.10.984: 0xB694A0   (Steamless-unpacked binary)
	//   AE  1.11.191: 0xBEA620
	//   VR  1.2.72:   0xD249D0

	class FormIDMapLock
	{
	public:
		static void Install();
		static void Uninstall();

		// True once the spinlock is live. AsyncVMSerializer must NOT run bg
		// saves without this — concurrent AddFormID would corrupt the save.
		static bool IsActive() { return g_installed.load(); }

	private:
		using AddFormID_t = std::uint32_t (*)(void* thiz, std::uint32_t formID);

		static std::uint32_t DetourAddFormID(void* thiz, std::uint32_t formID);

		static std::uintptr_t ResolveAddress();

		static inline AddFormID_t          g_origAddFormID{ nullptr };
		static inline std::atomic<bool>    g_installed{ false };
		static inline std::atomic_flag     g_lock = ATOMIC_FLAG_INIT;
	};
}
