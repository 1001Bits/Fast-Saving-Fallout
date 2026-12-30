#pragma once

// ── F4SE Serialization API Hooks (S.L.A.C.K.-style) ─────────────────────────
//
// Intercepts the F4SE serialization interface at the API level, exactly how
// S.L.A.C.K. intercepts SKSE's SerialisationProvider.  Instead of hooking
// Win32 WriteFile/ReadFile (which fires for ALL files), we redirect F4SE's
// WriteRecordData / OpenRecord / ReadRecordData / GetNextRecordInfo to use
// our in-memory VirtualBuffer.
//
// g_F4SESerializationInterface is a global const struct inside F4SE.dll with
// function pointers pointing to Serialization::WriteRecordData etc.  We
// overwrite those pointers with our buffered implementations.  Plugins call
// intfc->WriteRecordData(...) without knowing the difference.
//
// The VirtualBuffer accumulates all serialization data in RAM, then flushes
// as a single write on save completion.  On load, the entire file is
// pre-read into a buffer and served from memory.

namespace FastSave
{
	class F4SESerializationHook
	{
	public:
		// Call once during plugin load.  Finds F4SE.dll and patches the
		// serialization function pointers.
		static bool Install();
		static void Uninstall();

		// Metrics
		struct Metrics
		{
			uint64_t totalRecordsWritten{ 0 };
			uint64_t totalBytesBuffered{ 0 };
			uint64_t totalPluginsSaved{ 0 };
			uint64_t totalWriteFileCallsSaved{ 0 };
		};
		static const Metrics& GetMetrics();

		// Called by SaveIOAccelerator to know whether to skip buffering
		// for .f4se files (since we handle it at the API level now).
		static bool IsActive();

		// Lifecycle — called from message handlers
		static void OnSaveBegin();
		static void OnSaveEnd();
		static void OnLoadBegin();
		static void OnLoadEnd();

	private:
		F4SESerializationHook() = default;

		// ── Original function pointers (saved before patching) ─────────
		using OpenRecord_t       = bool (__cdecl*)(uint32_t, uint32_t);
		using WriteRecordData_t  = bool (__cdecl*)(const void*, uint32_t);
		using GetNextRecordInfo_t = bool(__cdecl*)(uint32_t*, uint32_t*, uint32_t*);
		using ReadRecordData_t   = uint32_t(__cdecl*)(void*, uint32_t);

		static inline OpenRecord_t        origOpenRecord{ nullptr };
		static inline WriteRecordData_t   origWriteRecordData{ nullptr };
		static inline GetNextRecordInfo_t origGetNextRecordInfo{ nullptr };
		static inline ReadRecordData_t    origReadRecordData{ nullptr };

		// ── Our detours ────────────────────────────────────────────────
		static bool __cdecl DetourOpenRecord(uint32_t type, uint32_t version);
		static bool __cdecl DetourWriteRecordData(const void* buf, uint32_t length);
		static bool __cdecl DetourGetNextRecordInfo(uint32_t* type, uint32_t* version, uint32_t* length);
		static uint32_t __cdecl DetourReadRecordData(void* buf, uint32_t length);

		// ── F4SE.dll resolution ────────────────────────────────────────
		static uintptr_t FindSerializationInterface();

		// Pointer to the function pointer slots inside g_F4SESerializationInterface
		static inline uintptr_t g_f4seWriteRecordDataSlot{ 0 };
		static inline uintptr_t g_f4seOpenRecordSlot{ 0 };
		static inline uintptr_t g_f4seGetNextRecordInfoSlot{ 0 };
		static inline uintptr_t g_f4seReadRecordDataSlot{ 0 };

		// ── State ──────────────────────────────────────────────────────
		static inline std::atomic<bool> g_installed{ false };
		static inline std::atomic<bool> g_savingActive{ false };
		static inline std::atomic<bool> g_loadingActive{ false };

		// ── Save buffer ────────────────────────────────────────────────
		static inline std::unique_ptr<class VirtualBuffer> g_saveBuffer;
		static inline std::mutex g_saveMutex;
		static inline std::atomic<uint32_t> g_pluginUID{ 0 };
		static inline std::atomic<uint32_t> g_currentRecordType{ 0 };
		static inline std::atomic<uint32_t> g_currentRecordVersion{ 0 };
		static inline std::atomic<uint32_t> g_currentRecordLength{ 0 };
		static inline std::atomic<bool>     g_chunkOpen{ false };

		// ── Load buffer ────────────────────────────────────────────────
		static inline std::unique_ptr<class VirtualBuffer> g_loadBuffer;
		static inline std::mutex g_loadMutex;
		static inline std::atomic<size_t> g_loadPosition{ 0 };
		static inline std::atomic<uint32_t> g_loadChunkType{ 0 };
		static inline std::atomic<uint32_t> g_loadChunkVersion{ 0 };
		static inline std::atomic<uint32_t> g_loadChunkRemaining{ 0 };
		static inline std::atomic<bool>     g_loadChunkOpen{ false };

		// ── Metrics ────────────────────────────────────────────────────
		static inline Metrics g_metrics{};
	};

}  // namespace FastSave
