#pragma once

namespace FastSave
{
	// ── Layout-compatible BSStorage (manual vtable) ────────────────────────────
	//
	// We can't `: public RE::BSStorage` because CommonLibF4 declares its dtor
	// without providing a definition — link error.  Instead we mirror BSStorage's
	// layout (size = 0x20) and supply our own 6-slot vtable.  The engine's VM
	// SaveGame routine accesses this via virtual dispatch only, so layout match
	// + vtable correctness is sufficient.

	struct MallocBSStorage
	{
		// ── vtable layout (matches RE::BSStorage virtuals) ──
		//   slot 0: ~BSStorage()
		//   slot 1: GetSize()
		//   slot 2: GetPosition()
		//   slot 3: Seek(offset, mode)
		//   slot 4: Read(numBytes, bytes)
		//   slot 5: Write(numBytes, bytes)

		// ── data layout (matches RE::BSStorage 0x20 base, then our extension) ──
		const void**   vptr;               // +0x00
		std::uint32_t  refCount;           // +0x08 (BSIntrusiveRefCounted)
		std::uint32_t  pad0C;              // +0x0C
		void*          streamBuf;          // +0x10 (BSStorageDefs::StreamBuffer*)
		std::uint64_t  flags18;            // +0x18 (usingStreambuffer + padding)
		// — extension data, beyond BSStorage's 0x20 size —
		std::byte*     buffer;             // +0x20
		std::size_t    capacity;           // +0x28
		std::size_t    size;               // +0x30
		mutable std::size_t position;      // +0x38

		void Init(std::size_t initialCapacity);
		void Destroy();

		void EnsureCapacity(std::size_t additional);

		// vtable thunks (called via virtual dispatch from the VM)
		static void                          ThunkDtor(MallocBSStorage* self, std::uint32_t flags);
		static std::size_t                   ThunkGetSize(const MallocBSStorage* self);
		static std::size_t                   ThunkGetPosition(const MallocBSStorage* self);
		static std::uint32_t                 ThunkSeek(const MallocBSStorage* self, std::size_t offset, std::uint32_t mode);
		static std::uint32_t                 ThunkRead(const MallocBSStorage* self, std::size_t numBytes, std::byte* bytes);
		static std::uint32_t                 ThunkWrite(MallocBSStorage* self, std::size_t numBytes, const std::byte* bytes);
	};

	// ── AsyncVMSerializer (Seamless Saving FO4 port) ───────────────────────────
	//
	// Runs the Papyrus VM's save serialization on a background thread, writing
	// into a malloc-backed BSStorage.  When the engine reaches its main-thread
	// IVMSaveLoadInterface::SaveGame call (vtable-hooked), we wait for the bg
	// thread's future and splice the produced bytes into the real storage via
	// BSStorage::Write — same trick as Seamless Saving SKSE.
	//
	// The bg thread is spawned from kPreSaveGame; the engine's form serialization
	// runs on the main save thread in parallel.

	class AsyncVMSerializer
	{
	public:
		static void Install();
		static void Uninstall();

		static void OnPreSave();    // spawn bg thread
		static void OnPostSave();   // cleanup

		struct Metrics
		{
			std::atomic<std::uint32_t> totalSplices{ 0 };
			std::atomic<std::uint64_t> bytesPushed{ 0 };
			double                     lastBgWaitMs{ 0.0 };
			double                     lastBgWorkMs{ 0.0 };
			double                     lastSpliceMs{ 0.0 };
			// Time spent inside the engine's VirtualMachine::PreSave (GC + save
			// handle assignment + writable table rebuild) — the dominant
			// candidate for a Seamless-style ResetState optimization. Captured
			// by a timing-only MinHook; 0 when the hook isn't installed.
			double                     lastPreSaveMs{ 0.0 };
			// Portion of PreSave spent in ForceFullGarbageCollection.
			double                     lastGCMs{ 0.0 };
			std::size_t                lastBgBytes{ 0 };
			bool                       lastBgRan{ false };  // false = pass-through (async OFF or no bg)
		};
		static const Metrics& GetMetrics();

	private:
		// Vtable target on VTABLE::BSScript__Internal__VirtualMachine[2] slot 1.
		// `thiz` is the IVMSaveLoadInterface portion of VirtualMachine (already +0x18).
		using SaveGame_t = bool (*)(void* thiz, void* storage, const void* handler, bool flag);
		static bool DetourSaveGame(void* thiz, void* storage, const void* handler, bool flag);

		// Timing-only hook on VirtualMachine::PreSave — measures the GC + table
		// rebuild cost per save so we know whether a ResetState-style port is
		// worth it. Engine signature: void(VirtualMachine*).
		using PreSave_t = void (*)(void* vm);
		static void DetourPreSave(void* vm);
		static void InstallPreSaveTimer();
		static inline PreSave_t g_origPreSave{ nullptr };

		// Same for VirtualMachine::ForceFullGarbageCollection (called inside
		// PreSave) — splits presave time into gc vs walk/rebuild.
		static void DetourForceGC(void* vm);
		static inline PreSave_t g_origForceGC{ nullptr };

		static bool SpliceIntoRealStorage(void* realStorage, MallocBSStorage& bgStorage);

		static inline SaveGame_t                              g_origSaveGame{ nullptr };
		static inline std::atomic<bool>                       g_installed{ false };
		static inline std::atomic<bool>                       g_active{ false };
		static inline std::future<bool>                       g_bgFuture;
		// Persistent across saves — allocated on first bg save, reset (not
		// freed) between saves so hot pages stay committed.
		static inline std::shared_ptr<MallocBSStorage>        g_bgStorage;
		static inline Metrics                                 g_metrics{};

		// Captured IVMSaveLoadInterface*. Set the first time DetourSaveGame fires;
		// reused by OnPreSave to spawn the bg thread without depending on
		// CommonLibF4's RE::GameVM::GetSingleton (which silently maps to a wrong
		// address on AE 1.11.191 because version-1-11-191-0.bin doesn't contain
		// the singleton ID — see IDDB.cpp lookup behavior).
		static inline std::atomic<void*>                      g_cachedSaveLoadIface{ nullptr };

		// TLS redirect — Fallout4.exe's TLS index, captured at install,
		// + main-thread TLS slot value, captured in OnPreSave.
		// `g_engineTlsResolved` is a separate sentinel because index 0 is a
		// legitimate loader-assigned slot (the EXE typically gets slot 0 when
		// it's the first module with __declspec(thread) data).
		static inline std::uint32_t                           g_engineTlsIndex{ 0 };
		static inline bool                                    g_engineTlsResolved{ false };
		static inline void*                                   g_mainThreadTlsSlot{ nullptr };
		static inline bool                                    g_mainThreadTlsCaptured{ false };
	};
}
