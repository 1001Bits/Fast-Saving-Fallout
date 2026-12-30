#pragma once

// Windows.h must be included early to get the real Windows API types.
// CommonLibF4 may redefine some of these names; we pull in the originals first.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include "VirtualBuffer.h"

// ── SaveIOAccelerator ────────────────────────────────────────────────────────
// Adapted from save-load-accelerator-for-skse-cosaves (S.L.A.C.K.)
//
// Uses MinHook to intercept Windows file I/O functions.  When a save file
// (.fos or .f4se) is being written, all WriteFile calls are buffered into a
// VirtualBuffer and flushed to disk as a single large write on CloseHandle.
// For loading, the entire file is pre-read into a buffer so subsequent
// ReadFile calls are served from memory with zero system-call overhead.
//
// This turns hundreds of small kernel transitions into one, which is the
// primary source of speedup in the original D-language reference.

// ── Windows API hook signatures (declared outside class to avoid type conflicts) ──
// These use fully-qualified Windows types to prevent conflicts with CommonLibF4.

namespace FastSave
{
	// Forward-declare the class so free-function declarations can reference it
	class SaveIOAccelerator;

	namespace detail
	{
		// Hook trampolines — declared as free functions to avoid parsing issues
		// inside the class body where CommonLibF4 type redefinitions may conflict.
		::HANDLE WINAPI HookedCreateFileW_Impl(::LPCWSTR, ::DWORD, ::DWORD, ::LPSECURITY_ATTRIBUTES, ::DWORD, ::DWORD, ::HANDLE);
		::HANDLE WINAPI HookedCreateFileA_Impl(::LPCSTR, ::DWORD, ::DWORD, ::LPSECURITY_ATTRIBUTES, ::DWORD, ::DWORD, ::HANDLE);
		::BOOL   WINAPI HookedWriteFile_Impl(::HANDLE, ::LPCVOID, ::DWORD, ::LPDWORD, ::LPOVERLAPPED);
		::BOOL   WINAPI HookedReadFile_Impl(::HANDLE, ::LPVOID, ::DWORD, ::LPDWORD, ::LPOVERLAPPED);
		::BOOL   WINAPI HookedCloseHandle_Impl(::HANDLE);
		::DWORD  WINAPI HookedSetFilePointer_Impl(::HANDLE, ::LONG, ::PLONG, ::DWORD);
		::BOOL   WINAPI HookedSetFilePointerEx_Impl(::HANDLE, ::LARGE_INTEGER, ::PLARGE_INTEGER, ::DWORD);
		::LONG   WINAPI ExceptionHandler_Impl(::EXCEPTION_POINTERS* info);
	}

	// ── Original function pointer types ──────────────────────────────────
	using CreateFileW_t       = decltype(&::CreateFileW);
	using CreateFileA_t       = decltype(&::CreateFileA);
	using WriteFile_t         = decltype(&::WriteFile);
	using ReadFile_t          = decltype(&::ReadFile);
	using CloseHandle_t       = decltype(&::CloseHandle);
	using SetFilePointer_t    = decltype(&::SetFilePointer);
	using SetFilePointerEx_t  = decltype(&::SetFilePointerEx);

	class SaveIOAccelerator
	{
	public:
		static SaveIOAccelerator& GetSingleton();

		bool Install();
		void Uninstall();

		// Load window gating — only intercept .fos reads during active loads
		static void SetLoadingActive(bool active);

		// ── Metrics ──────────────────────────────────────────────────────
		struct Metrics
		{
			std::atomic<uint32_t> totalSaves{ 0 };
			std::atomic<uint32_t> totalLoads{ 0 };
			double   lastSaveTimeMs{ 0 };
			double   lastLoadTimeMs{ 0 };
			uint64_t lastSaveBytes{ 0 };
			uint64_t lastLoadBytes{ 0 };
			uint64_t totalBufferedWriteCalls{ 0 };
			uint64_t totalBufferedReadCalls{ 0 };
		};

		const Metrics& GetMetrics() const { return metrics_; }

	private:
		SaveIOAccelerator();
		~SaveIOAccelerator();

		// detail:: free functions are friends so they can access private state
		friend ::HANDLE WINAPI detail::HookedCreateFileW_Impl(::LPCWSTR, ::DWORD, ::DWORD, ::LPSECURITY_ATTRIBUTES, ::DWORD, ::DWORD, ::HANDLE);
		friend ::HANDLE WINAPI detail::HookedCreateFileA_Impl(::LPCSTR, ::DWORD, ::DWORD, ::LPSECURITY_ATTRIBUTES, ::DWORD, ::DWORD, ::HANDLE);
		friend ::BOOL   WINAPI detail::HookedWriteFile_Impl(::HANDLE, ::LPCVOID, ::DWORD, ::LPDWORD, ::LPOVERLAPPED);
		friend ::BOOL   WINAPI detail::HookedReadFile_Impl(::HANDLE, ::LPVOID, ::DWORD, ::LPDWORD, ::LPOVERLAPPED);
		friend ::BOOL   WINAPI detail::HookedCloseHandle_Impl(::HANDLE);
		friend ::DWORD  WINAPI detail::HookedSetFilePointer_Impl(::HANDLE, ::LONG, ::PLONG, ::DWORD);
		friend ::BOOL   WINAPI detail::HookedSetFilePointerEx_Impl(::HANDLE, ::LARGE_INTEGER, ::PLARGE_INTEGER, ::DWORD);
		friend ::LONG   WINAPI detail::ExceptionHandler_Impl(::EXCEPTION_POINTERS* info);

		// ── Original function pointers (populated by MinHook) ────────────
		static inline CreateFileW_t       origCreateFileW_{ nullptr };
		static inline CreateFileA_t       origCreateFileA_{ nullptr };
		static inline WriteFile_t         origWriteFile_{ nullptr };
		static inline ReadFile_t          origReadFile_{ nullptr };
		static inline CloseHandle_t       origCloseHandle_{ nullptr };
		static inline SetFilePointer_t    origSetFilePointer_{ nullptr };
		static inline SetFilePointerEx_t  origSetFilePointerEx_{ nullptr };

		// ── Vectored exception handler handle ────────────────────────────
		void* vehHandle_{ nullptr };

		// ── Active file tracking ─────────────────────────────────────────
		// Only one save and one load happen at a time in the engine.

		struct ActiveFile
		{
			// Atomic so the hot hooks (ReadFile/WriteFile/CloseHandle/seek — which
			// fire for EVERY file in the process) can check "is this one of ours?"
			// without taking mutex_. Only handle matches enter the locked slow path.
			std::atomic<void*> handle{ INVALID_HANDLE_VALUE };
			std::wstring path;
			size_t   filePointer{ 0 };   // virtual position for seek support
			uint64_t callCount{ 0 };
			std::chrono::steady_clock::time_point startTime;
		};

		std::shared_mutex mutex_;
		ActiveFile  activeSave_;       // .fos.tmp game save
		ActiveFile  activeCosave_;     // .f4se cosave write (can overlap with activeSave_)
		ActiveFile  activeLoad_;       // .fos game load
		ActiveFile  activeCosaveLoad_; // .f4se cosave load (can overlap with activeLoad_)
		VirtualBuffer saveBuffer_;
		VirtualBuffer cosaveBuffer_;
		VirtualBuffer loadBuffer_;
		VirtualBuffer cosaveLoadBuffer_;

		Metrics metrics_;
		bool    installed_{ false };
		static inline std::atomic<bool> loadingActive_{ false };

		// Targets we passed to MH_CreateHook — used so Uninstall can disable
		// only our hooks (never MH_ALL_HOOKS, which would tear down siblings).
		std::vector<void*> hookedTargets_;

		// ── Helpers ──────────────────────────────────────────────────────
		static bool IsSaveFilePath(const std::wstring& path);
		static std::wstring ToWide(const char* str);

		// Shared CreateFileA/W tracking logic: registers a freshly opened save
		// or load handle (and pre-reads load files). `trackLoads=false` for the
		// A path — load pre-reading on CreateFileA is unproven against the
		// engine's load pipeline (a mid-load crash surfaced when it was first
		// enabled) so the A hook only tracks save writes, its long-verified
		// behavior. Revisit for MO2 load accel after isolated testing.
		static void TrackOpenedFile(::HANDLE h, const std::wstring& path, ::DWORD dwAccess, bool trackLoads);

		// Tee-mode read-back (bVerifyFileBytes): reopen the just-closed file
		// via the unhooked originals and memcmp it against our buffer.
		static void VerifyFileAgainstBuffer(
			const std::wstring& path, const VirtualBuffer& buf, const char* label);
	};

}  // namespace FastSave
